/* PrismNES - 6502 core (2A03), cycle accurate including dummy accesses,
 * unofficial opcodes, interrupt hijacking and DMA cycle stealing. */

/* Magic constant used by the unstable immediate opcodes ANE/LXA. Real chips
 * vary; $EE is what most NTSC 2A03s produce at room temperature. */
#define ANE_LXA_MAGIC 0xFF

static void cpu_end_cycle(NES *n)
{
    CPU *c = &n->cpu;
    controller_tick(n);
    /* Both signals are sampled one cycle late, which is why an interrupt
     * taken at an instruction boundary reflects the state as of the
     * second-to-last cycle of the instruction. */
    c->prev_need_nmi = c->need_nmi;

    /* Edge detector on the /NMI line: it latches when the line goes active
     * between two cycles, and stays latched until the NMI is serviced. */
    bool level = n->ppu.nmi_out;
    if (level && !c->nmi_line) c->need_nmi = true;
    c->nmi_line = level;

    c->prev_run_irq  = c->run_irq;
    c->run_irq = c->irq_sample && !(c->p & FLAG_I);
}

/* A raw bus cycle: no DMA arbitration (used by the DMA engine itself). */
static uint8_t cpu_cycle_read(NES *n, uint16_t a)
{
    n->cycle++;
    apu_tick(n);
    ppu_tick(n);
    ppu_tick(n);
    /* The level detector is wired to the IRQ line during phi2, so a read that
     * acknowledges an IRQ still leaves this cycle's sample asserted. */
    n->cpu.irq_sample = (n->cpu.irq_lines != 0);
    uint8_t v = bus_read(n, a);
    ppu_tick(n);
    cpu_end_cycle(n);
    return v;
}

static void cpu_cycle_write(NES *n, uint16_t a, uint8_t v)
{
    n->cycle++;
    apu_tick(n);
    ppu_tick(n);
    ppu_tick(n);
    ppu_tick(n);
    n->cpu.irq_sample = (n->cpu.irq_lines != 0);
    bus_write(n, a, v);
    cpu_end_cycle(n);
}

/* A cycle where the CPU is stopped and nothing is driven onto the bus. */
static void cpu_cycle_idle(NES *n)
{
    n->cycle++;
    apu_tick(n);
    ppu_tick(n);
    ppu_tick(n);
    ppu_tick(n);
    n->cpu.irq_sample = (n->cpu.irq_lines != 0);
    cpu_end_cycle(n);
}

/* ------------------------------------------------------------------- DMA */

static void oam_dma_start(NES *n, uint8_t page)
{
    n->dma.oam_running = true;
    n->dma.oam_page = page;
    n->dma.need_halt = true;
}

/* Runs the DMC and/or OAM DMA. `addr` is the address the CPU was about to
 * read; it stays on the bus during halt and alignment cycles, so those
 * cycles re-read it - which is what makes DMA visible to $2007, $4015 and
 * the controller ports. */
static void dma_process(NES *n, uint16_t addr)
{
    DMA *d = &n->dma;
    if (!d->need_halt) return;
    d->ran = true;

    /* Halt cycle: the pending read happens and its result is discarded. */
    cpu_cycle_read(n, addr);
    d->need_halt = false;

    uint16_t oam_counter = 0;
    uint8_t  oam_read_addr = 0;
    uint8_t  latch = 0;

    while (d->dmc_running || d->oam_running) {
        bool get_cycle = (n->cycle & 1) == 0;

        /* Sprite DMA cycles double as the DMC's halt/alignment cycles. */
        bool was_halt = d->need_halt, was_dummy = d->need_dummy_read;
        if (d->need_halt)            d->need_halt = false;
        else if (d->need_dummy_read) d->need_dummy_read = false;

        if (get_cycle) {
            if (d->dmc_running && !was_halt && !was_dummy) {
                if (d->dmc_abort) {
                    /* The fetch was cancelled after RDY went low; the bus
                     * cycles leading up to it still happened. */
                    d->dmc_abort = false;
                    d->dmc_running = false;
                    continue;
                }
                uint8_t v = cpu_cycle_read(n, n->apu.dmc.cur_addr);
                dmc_fill_buffer(n, v);
                d->dmc_running = false;
            } else if (d->oam_running) {
                latch = cpu_cycle_read(n, (uint16_t)((d->oam_page << 8) | oam_read_addr));
                oam_read_addr++;
                oam_counter++;
            } else {
                cpu_cycle_read(n, addr);          /* alignment dummy read */
            }
        } else {
            if (d->oam_running && (oam_counter & 1)) {
                cpu_cycle_write(n, 0x2004, latch);
                oam_counter++;
                if (oam_counter == 0x200) d->oam_running = false;
            } else {
                cpu_cycle_read(n, addr);          /* put-cycle dummy read */
            }
        }
    }
    d->need_dummy_read = false;
}

/* ------------------------------------------------------------ bus helpers */

static inline uint8_t rd(NES *n, uint16_t a)
{
    if (n->dma.need_halt) dma_process(n, a);
    return cpu_cycle_read(n, a);
}

static inline void wr(NES *n, uint16_t a, uint8_t v)
{
    cpu_cycle_write(n, a, v);
}

static inline void push(NES *n, uint8_t v) { wr(n, (uint16_t)(0x100 | n->cpu.s), v); n->cpu.s--; }
static inline uint8_t pull(NES *n) { n->cpu.s++; return rd(n, (uint16_t)(0x100 | n->cpu.s)); }

/* --------------------------------------------------------- flag helpers */

static inline void set_zn(CPU *c, uint8_t v)
{
    c->p = (uint8_t)((c->p & ~(FLAG_Z | FLAG_N)) | (v ? 0 : FLAG_Z) | (v & 0x80));
}

static inline void set_flag(CPU *c, uint8_t f, bool on)
{
    if (on) c->p |= f; else c->p = (uint8_t)(c->p & ~f);
}

/* ------------------------------------------------------- addressing modes */

static inline uint16_t am_imm(NES *n) { return n->cpu.pc++; }
static inline uint16_t am_zp(NES *n)  { return rd(n, n->cpu.pc++); }

static inline uint16_t am_zpx(NES *n)
{
    uint8_t b = rd(n, n->cpu.pc++);
    rd(n, b);                                  /* dummy read, unindexed */
    return (uint8_t)(b + n->cpu.x);
}

static inline uint16_t am_zpy(NES *n)
{
    uint8_t b = rd(n, n->cpu.pc++);
    rd(n, b);
    return (uint8_t)(b + n->cpu.y);
}

static inline uint16_t am_abs(NES *n)
{
    uint8_t lo = rd(n, n->cpu.pc++);
    uint8_t hi = rd(n, n->cpu.pc++);
    return (uint16_t)(lo | (hi << 8));
}

/* always_dummy: writes and read-modify-writes always perform the dummy read
 * at the un-fixed address, plain reads only do it on a page crossing. */
static inline uint16_t am_absi(NES *n, uint8_t idx, bool always_dummy)
{
    uint8_t lo = rd(n, n->cpu.pc++);
    uint8_t hi = rd(n, n->cpu.pc++);
    uint16_t base = (uint16_t)(lo | (hi << 8));
    uint16_t addr = (uint16_t)(base + idx);
    if (always_dummy || ((base ^ addr) & 0xFF00))
        rd(n, (uint16_t)((base & 0xFF00) | (addr & 0x00FF)));
    return addr;
}

static inline uint16_t am_izx(NES *n)
{
    uint8_t p = rd(n, n->cpu.pc++);
    rd(n, p);
    uint8_t lo = rd(n, (uint8_t)(p + n->cpu.x));
    uint8_t hi = rd(n, (uint8_t)(p + n->cpu.x + 1));
    return (uint16_t)(lo | (hi << 8));
}

static inline uint16_t am_izy(NES *n, bool always_dummy)
{
    uint8_t p = rd(n, n->cpu.pc++);
    uint8_t lo = rd(n, p);
    uint8_t hi = rd(n, (uint8_t)(p + 1));
    uint16_t base = (uint16_t)(lo | (hi << 8));
    uint16_t addr = (uint16_t)(base + n->cpu.y);
    if (always_dummy || ((base ^ addr) & 0xFF00))
        rd(n, (uint16_t)((base & 0xFF00) | (addr & 0x00FF)));
    return addr;
}

/* ------------------------------------------------------------- operations */

static inline void op_adc(NES *n, uint8_t v)
{
    CPU *c = &n->cpu;
    unsigned sum = (unsigned)c->a + v + (c->p & FLAG_C);
    set_flag(c, FLAG_C, sum > 0xFF);
    set_flag(c, FLAG_V, (~(c->a ^ v) & (c->a ^ (uint8_t)sum) & 0x80) != 0);
    c->a = (uint8_t)sum;
    set_zn(c, c->a);
}

static inline void op_sbc(NES *n, uint8_t v) { op_adc(n, (uint8_t)~v); }

static inline void op_cmp(NES *n, uint8_t reg, uint8_t v)
{
    CPU *c = &n->cpu;
    set_flag(c, FLAG_C, reg >= v);
    set_zn(c, (uint8_t)(reg - v));
}

static inline uint8_t op_asl(NES *n, uint8_t v)
{
    set_flag(&n->cpu, FLAG_C, (v & 0x80) != 0);
    v = (uint8_t)(v << 1);
    set_zn(&n->cpu, v);
    return v;
}

static inline uint8_t op_lsr(NES *n, uint8_t v)
{
    set_flag(&n->cpu, FLAG_C, (v & 1) != 0);
    v = (uint8_t)(v >> 1);
    set_zn(&n->cpu, v);
    return v;
}

static inline uint8_t op_rol(NES *n, uint8_t v)
{
    uint8_t carry = (uint8_t)(n->cpu.p & FLAG_C);
    set_flag(&n->cpu, FLAG_C, (v & 0x80) != 0);
    v = (uint8_t)((v << 1) | carry);
    set_zn(&n->cpu, v);
    return v;
}

static inline uint8_t op_ror(NES *n, uint8_t v)
{
    uint8_t carry = (uint8_t)((n->cpu.p & FLAG_C) << 7);
    set_flag(&n->cpu, FLAG_C, (v & 1) != 0);
    v = (uint8_t)((v >> 1) | carry);
    set_zn(&n->cpu, v);
    return v;
}

static inline void op_bit(NES *n, uint8_t v)
{
    CPU *c = &n->cpu;
    set_flag(c, FLAG_Z, (c->a & v) == 0);
    c->p = (uint8_t)((c->p & 0x3F) | (v & 0xC0));
}

static void branch(NES *n, bool taken)
{
    int8_t off = (int8_t)rd(n, n->cpu.pc++);
    if (!taken) return;

    /* Branches poll for interrupts before cycle 2 and, if the branch crosses a
     * page, again before cycle 4. A taken branch that stays inside the page
     * never reaches that second poll, so its interrupt decision is the one
     * made before cycle 2 - the source of the "branch interrupt delay". */
    bool poll_irq = n->cpu.prev_run_irq;
    bool poll_nmi = n->cpu.prev_need_nmi;

    rd(n, n->cpu.pc);                       /* dummy fetch of the next opcode */
    uint16_t target = (uint16_t)(n->cpu.pc + off);
    if ((target & 0xFF00) != (n->cpu.pc & 0xFF00)) {
        rd(n, (uint16_t)((n->cpu.pc & 0xFF00) | (target & 0x00FF)));
    } else {
        n->cpu.prev_run_irq  = poll_irq;
        n->cpu.prev_need_nmi = poll_nmi;
    }
    n->cpu.pc = target;
}

/* The SH* family: value = reg & (high byte of base + 1). A page crossing
 * corrupts the target address' high byte with the value being written.
 *
 * The AND with H only happens because the high byte is still sitting on the
 * bus during the dummy read. If a DMA steals that cycle the term is lost and
 * the register value is written unmodified. */
static void sh_store(NES *n, uint8_t reg, uint16_t base, uint16_t addr)
{
    n->dma.ran = false;
    rd(n, (uint16_t)((base & 0xFF00) | (addr & 0x00FF)));   /* dummy read */
    uint8_t val = n->dma.ran ? reg : (uint8_t)(reg & (uint8_t)((base >> 8) + 1));
    if ((base ^ addr) & 0xFF00) addr = (uint16_t)((val << 8) | (addr & 0x00FF));
    wr(n, addr, val);
}

static void op_sh(NES *n, uint8_t reg, uint8_t idx)
{
    uint8_t lo = rd(n, n->cpu.pc++);
    uint8_t hi = rd(n, n->cpu.pc++);
    uint16_t base = (uint16_t)(lo | (hi << 8));
    sh_store(n, reg, base, (uint16_t)(base + idx));
}

/* ------------------------------------------------------------ interrupts */

static void cpu_interrupt(NES *n)
{
    CPU *c = &n->cpu;
    rd(n, c->pc);
    rd(n, c->pc);
    push(n, (uint8_t)(c->pc >> 8));
    push(n, (uint8_t)(c->pc));

    /* The vector is latched around the flag push, so an NMI asserted during
     * an IRQ sequence hijacks it. */
    bool nmi = c->need_nmi;
    push(n, (uint8_t)((c->p | FLAG_U) & ~FLAG_B));
    c->p |= FLAG_I;
    uint16_t vec = nmi ? 0xFFFA : 0xFFFE;
    if (nmi) c->need_nmi = false;
    uint8_t lo = rd(n, vec);
    uint8_t hi = rd(n, (uint16_t)(vec + 1));
    c->pc = (uint16_t)(lo | (hi << 8));
    c->prev_need_nmi = false;
    c->prev_run_irq = false;
}

static void cpu_brk(NES *n)
{
    CPU *c = &n->cpu;
    rd(n, c->pc++);                              /* padding byte */
    push(n, (uint8_t)(c->pc >> 8));
    push(n, (uint8_t)(c->pc));
    bool nmi = c->need_nmi;
    push(n, (uint8_t)(c->p | FLAG_U | FLAG_B));
    c->p |= FLAG_I;
    uint16_t vec = nmi ? 0xFFFA : 0xFFFE;
    if (nmi) c->need_nmi = false;
    uint8_t lo = rd(n, vec);
    uint8_t hi = rd(n, (uint16_t)(vec + 1));
    c->pc = (uint16_t)(lo | (hi << 8));
    c->prev_need_nmi = false;
    c->prev_run_irq = false;
}

static void cpu_reset_sequence(NES *n)
{
    CPU *c = &n->cpu;
    rd(n, c->pc);
    rd(n, c->pc);
    rd(n, (uint16_t)(0x100 | c->s)); c->s--;
    rd(n, (uint16_t)(0x100 | c->s)); c->s--;
    rd(n, (uint16_t)(0x100 | c->s)); c->s--;
    c->p |= FLAG_I;
    uint8_t lo = rd(n, 0xFFFC);
    uint8_t hi = rd(n, 0xFFFD);
    c->pc = (uint16_t)(lo | (hi << 8));
}

/* ------------------------------------------------------------ instruction */

/* Read-modify-write: read, write the unmodified value back (the dummy
 * write real hardware performs), then write the result. */
#define RMW_BEGIN(ADDR)  do { uint16_t _a = (ADDR); uint8_t v = rd(n, _a); wr(n, _a, v);
#define RMW_END          wr(n, _a, v); } while (0)

static void cpu_step(NES *n)
{
    CPU *c = &n->cpu;

    if (c->jammed) { cpu_cycle_idle(n); return; }

    /* cpu_interrupt() latches the vector itself, and clears need_nmi only if
     * it actually served the NMI - clearing it here would make every NMI take
     * the IRQ vector. */
    if (c->prev_need_nmi || c->prev_run_irq) { cpu_interrupt(n); return; }

    uint8_t op = rd(n, c->pc++);

    switch (op) {
    /* --------------------------------------------------------- loads */
    case 0xA9: c->a = rd(n, am_imm(n)); set_zn(c, c->a); break;
    case 0xA5: c->a = rd(n, am_zp(n));  set_zn(c, c->a); break;
    case 0xB5: c->a = rd(n, am_zpx(n)); set_zn(c, c->a); break;
    case 0xAD: c->a = rd(n, am_abs(n)); set_zn(c, c->a); break;
    case 0xBD: c->a = rd(n, am_absi(n, c->x, false)); set_zn(c, c->a); break;
    case 0xB9: c->a = rd(n, am_absi(n, c->y, false)); set_zn(c, c->a); break;
    case 0xA1: c->a = rd(n, am_izx(n)); set_zn(c, c->a); break;
    case 0xB1: c->a = rd(n, am_izy(n, false)); set_zn(c, c->a); break;

    case 0xA2: c->x = rd(n, am_imm(n)); set_zn(c, c->x); break;
    case 0xA6: c->x = rd(n, am_zp(n));  set_zn(c, c->x); break;
    case 0xB6: c->x = rd(n, am_zpy(n)); set_zn(c, c->x); break;
    case 0xAE: c->x = rd(n, am_abs(n)); set_zn(c, c->x); break;
    case 0xBE: c->x = rd(n, am_absi(n, c->y, false)); set_zn(c, c->x); break;

    case 0xA0: c->y = rd(n, am_imm(n)); set_zn(c, c->y); break;
    case 0xA4: c->y = rd(n, am_zp(n));  set_zn(c, c->y); break;
    case 0xB4: c->y = rd(n, am_zpx(n)); set_zn(c, c->y); break;
    case 0xAC: c->y = rd(n, am_abs(n)); set_zn(c, c->y); break;
    case 0xBC: c->y = rd(n, am_absi(n, c->x, false)); set_zn(c, c->y); break;

    /* -------------------------------------------------------- stores */
    case 0x85: wr(n, am_zp(n),  c->a); break;
    case 0x95: wr(n, am_zpx(n), c->a); break;
    case 0x8D: wr(n, am_abs(n), c->a); break;
    case 0x9D: wr(n, am_absi(n, c->x, true), c->a); break;
    case 0x99: wr(n, am_absi(n, c->y, true), c->a); break;
    case 0x81: wr(n, am_izx(n), c->a); break;
    case 0x91: wr(n, am_izy(n, true), c->a); break;

    case 0x86: wr(n, am_zp(n),  c->x); break;
    case 0x96: wr(n, am_zpy(n), c->x); break;
    case 0x8E: wr(n, am_abs(n), c->x); break;

    case 0x84: wr(n, am_zp(n),  c->y); break;
    case 0x94: wr(n, am_zpx(n), c->y); break;
    case 0x8C: wr(n, am_abs(n), c->y); break;

    /* ---------------------------------------------------- transfers */
    case 0xAA: rd(n, c->pc); c->x = c->a; set_zn(c, c->x); break;
    case 0xA8: rd(n, c->pc); c->y = c->a; set_zn(c, c->y); break;
    case 0x8A: rd(n, c->pc); c->a = c->x; set_zn(c, c->a); break;
    case 0x98: rd(n, c->pc); c->a = c->y; set_zn(c, c->a); break;
    case 0xBA: rd(n, c->pc); c->x = c->s; set_zn(c, c->x); break;
    case 0x9A: rd(n, c->pc); c->s = c->x; break;

    /* -------------------------------------------------------- stack */
    case 0x48: rd(n, c->pc); push(n, c->a); break;
    case 0x08: rd(n, c->pc); push(n, (uint8_t)(c->p | FLAG_U | FLAG_B)); break;
    case 0x68: rd(n, c->pc); rd(n, (uint16_t)(0x100 | c->s)); c->a = pull(n); set_zn(c, c->a); break;
    case 0x28: rd(n, c->pc); rd(n, (uint16_t)(0x100 | c->s));
               c->p = (uint8_t)((pull(n) & ~FLAG_B) | FLAG_U); break;

    /* ------------------------------------------------------ logical */
    case 0x29: c->a &= rd(n, am_imm(n)); set_zn(c, c->a); break;
    case 0x25: c->a &= rd(n, am_zp(n));  set_zn(c, c->a); break;
    case 0x35: c->a &= rd(n, am_zpx(n)); set_zn(c, c->a); break;
    case 0x2D: c->a &= rd(n, am_abs(n)); set_zn(c, c->a); break;
    case 0x3D: c->a &= rd(n, am_absi(n, c->x, false)); set_zn(c, c->a); break;
    case 0x39: c->a &= rd(n, am_absi(n, c->y, false)); set_zn(c, c->a); break;
    case 0x21: c->a &= rd(n, am_izx(n)); set_zn(c, c->a); break;
    case 0x31: c->a &= rd(n, am_izy(n, false)); set_zn(c, c->a); break;

    case 0x09: c->a |= rd(n, am_imm(n)); set_zn(c, c->a); break;
    case 0x05: c->a |= rd(n, am_zp(n));  set_zn(c, c->a); break;
    case 0x15: c->a |= rd(n, am_zpx(n)); set_zn(c, c->a); break;
    case 0x0D: c->a |= rd(n, am_abs(n)); set_zn(c, c->a); break;
    case 0x1D: c->a |= rd(n, am_absi(n, c->x, false)); set_zn(c, c->a); break;
    case 0x19: c->a |= rd(n, am_absi(n, c->y, false)); set_zn(c, c->a); break;
    case 0x01: c->a |= rd(n, am_izx(n)); set_zn(c, c->a); break;
    case 0x11: c->a |= rd(n, am_izy(n, false)); set_zn(c, c->a); break;

    case 0x49: c->a ^= rd(n, am_imm(n)); set_zn(c, c->a); break;
    case 0x45: c->a ^= rd(n, am_zp(n));  set_zn(c, c->a); break;
    case 0x55: c->a ^= rd(n, am_zpx(n)); set_zn(c, c->a); break;
    case 0x4D: c->a ^= rd(n, am_abs(n)); set_zn(c, c->a); break;
    case 0x5D: c->a ^= rd(n, am_absi(n, c->x, false)); set_zn(c, c->a); break;
    case 0x59: c->a ^= rd(n, am_absi(n, c->y, false)); set_zn(c, c->a); break;
    case 0x41: c->a ^= rd(n, am_izx(n)); set_zn(c, c->a); break;
    case 0x51: c->a ^= rd(n, am_izy(n, false)); set_zn(c, c->a); break;

    case 0x24: op_bit(n, rd(n, am_zp(n)));  break;
    case 0x2C: op_bit(n, rd(n, am_abs(n))); break;

    /* --------------------------------------------------- arithmetic */
    case 0x69: op_adc(n, rd(n, am_imm(n))); break;
    case 0x65: op_adc(n, rd(n, am_zp(n)));  break;
    case 0x75: op_adc(n, rd(n, am_zpx(n))); break;
    case 0x6D: op_adc(n, rd(n, am_abs(n))); break;
    case 0x7D: op_adc(n, rd(n, am_absi(n, c->x, false))); break;
    case 0x79: op_adc(n, rd(n, am_absi(n, c->y, false))); break;
    case 0x61: op_adc(n, rd(n, am_izx(n))); break;
    case 0x71: op_adc(n, rd(n, am_izy(n, false))); break;

    case 0xE9: case 0xEB: op_sbc(n, rd(n, am_imm(n))); break;
    case 0xE5: op_sbc(n, rd(n, am_zp(n)));  break;
    case 0xF5: op_sbc(n, rd(n, am_zpx(n))); break;
    case 0xED: op_sbc(n, rd(n, am_abs(n))); break;
    case 0xFD: op_sbc(n, rd(n, am_absi(n, c->x, false))); break;
    case 0xF9: op_sbc(n, rd(n, am_absi(n, c->y, false))); break;
    case 0xE1: op_sbc(n, rd(n, am_izx(n))); break;
    case 0xF1: op_sbc(n, rd(n, am_izy(n, false))); break;

    case 0xC9: op_cmp(n, c->a, rd(n, am_imm(n))); break;
    case 0xC5: op_cmp(n, c->a, rd(n, am_zp(n)));  break;
    case 0xD5: op_cmp(n, c->a, rd(n, am_zpx(n))); break;
    case 0xCD: op_cmp(n, c->a, rd(n, am_abs(n))); break;
    case 0xDD: op_cmp(n, c->a, rd(n, am_absi(n, c->x, false))); break;
    case 0xD9: op_cmp(n, c->a, rd(n, am_absi(n, c->y, false))); break;
    case 0xC1: op_cmp(n, c->a, rd(n, am_izx(n))); break;
    case 0xD1: op_cmp(n, c->a, rd(n, am_izy(n, false))); break;

    case 0xE0: op_cmp(n, c->x, rd(n, am_imm(n))); break;
    case 0xE4: op_cmp(n, c->x, rd(n, am_zp(n)));  break;
    case 0xEC: op_cmp(n, c->x, rd(n, am_abs(n))); break;
    case 0xC0: op_cmp(n, c->y, rd(n, am_imm(n))); break;
    case 0xC4: op_cmp(n, c->y, rd(n, am_zp(n)));  break;
    case 0xCC: op_cmp(n, c->y, rd(n, am_abs(n))); break;

    /* -------------------------------------------- inc / dec (memory) */
    case 0xE6: RMW_BEGIN(am_zp(n))                 v++; set_zn(c, v); RMW_END; break;
    case 0xF6: RMW_BEGIN(am_zpx(n))                v++; set_zn(c, v); RMW_END; break;
    case 0xEE: RMW_BEGIN(am_abs(n))                v++; set_zn(c, v); RMW_END; break;
    case 0xFE: RMW_BEGIN(am_absi(n, c->x, true))   v++; set_zn(c, v); RMW_END; break;

    case 0xC6: RMW_BEGIN(am_zp(n))                 v--; set_zn(c, v); RMW_END; break;
    case 0xD6: RMW_BEGIN(am_zpx(n))                v--; set_zn(c, v); RMW_END; break;
    case 0xCE: RMW_BEGIN(am_abs(n))                v--; set_zn(c, v); RMW_END; break;
    case 0xDE: RMW_BEGIN(am_absi(n, c->x, true))   v--; set_zn(c, v); RMW_END; break;

    case 0xE8: rd(n, c->pc); c->x++; set_zn(c, c->x); break;
    case 0xCA: rd(n, c->pc); c->x--; set_zn(c, c->x); break;
    case 0xC8: rd(n, c->pc); c->y++; set_zn(c, c->y); break;
    case 0x88: rd(n, c->pc); c->y--; set_zn(c, c->y); break;

    /* ------------------------------------------------ shifts (memory) */
    case 0x06: RMW_BEGIN(am_zp(n))               v = op_asl(n, v); RMW_END; break;
    case 0x16: RMW_BEGIN(am_zpx(n))              v = op_asl(n, v); RMW_END; break;
    case 0x0E: RMW_BEGIN(am_abs(n))              v = op_asl(n, v); RMW_END; break;
    case 0x1E: RMW_BEGIN(am_absi(n, c->x, true)) v = op_asl(n, v); RMW_END; break;

    case 0x46: RMW_BEGIN(am_zp(n))               v = op_lsr(n, v); RMW_END; break;
    case 0x56: RMW_BEGIN(am_zpx(n))              v = op_lsr(n, v); RMW_END; break;
    case 0x4E: RMW_BEGIN(am_abs(n))              v = op_lsr(n, v); RMW_END; break;
    case 0x5E: RMW_BEGIN(am_absi(n, c->x, true)) v = op_lsr(n, v); RMW_END; break;

    case 0x26: RMW_BEGIN(am_zp(n))               v = op_rol(n, v); RMW_END; break;
    case 0x36: RMW_BEGIN(am_zpx(n))              v = op_rol(n, v); RMW_END; break;
    case 0x2E: RMW_BEGIN(am_abs(n))              v = op_rol(n, v); RMW_END; break;
    case 0x3E: RMW_BEGIN(am_absi(n, c->x, true)) v = op_rol(n, v); RMW_END; break;

    case 0x66: RMW_BEGIN(am_zp(n))               v = op_ror(n, v); RMW_END; break;
    case 0x76: RMW_BEGIN(am_zpx(n))              v = op_ror(n, v); RMW_END; break;
    case 0x6E: RMW_BEGIN(am_abs(n))              v = op_ror(n, v); RMW_END; break;
    case 0x7E: RMW_BEGIN(am_absi(n, c->x, true)) v = op_ror(n, v); RMW_END; break;

    case 0x0A: rd(n, c->pc); c->a = op_asl(n, c->a); break;
    case 0x4A: rd(n, c->pc); c->a = op_lsr(n, c->a); break;
    case 0x2A: rd(n, c->pc); c->a = op_rol(n, c->a); break;
    case 0x6A: rd(n, c->pc); c->a = op_ror(n, c->a); break;

    /* -------------------------------------------------------- flags */
    case 0x18: rd(n, c->pc); c->p &= (uint8_t)~FLAG_C; break;
    case 0x38: rd(n, c->pc); c->p |= FLAG_C; break;
    case 0x58: rd(n, c->pc); c->p &= (uint8_t)~FLAG_I; break;
    case 0x78: rd(n, c->pc); c->p |= FLAG_I; break;
    case 0xB8: rd(n, c->pc); c->p &= (uint8_t)~FLAG_V; break;
    case 0xD8: rd(n, c->pc); c->p &= (uint8_t)~FLAG_D; break;
    case 0xF8: rd(n, c->pc); c->p |= FLAG_D; break;

    /* ---------------------------------------------------- branching */
    case 0x10: branch(n, !(c->p & FLAG_N)); break;
    case 0x30: branch(n,  (c->p & FLAG_N) != 0); break;
    case 0x50: branch(n, !(c->p & FLAG_V)); break;
    case 0x70: branch(n,  (c->p & FLAG_V) != 0); break;
    case 0x90: branch(n, !(c->p & FLAG_C)); break;
    case 0xB0: branch(n,  (c->p & FLAG_C) != 0); break;
    case 0xD0: branch(n, !(c->p & FLAG_Z)); break;
    case 0xF0: branch(n,  (c->p & FLAG_Z) != 0); break;

    /* ------------------------------------------------------- jumps */
    case 0x4C: c->pc = am_abs(n); break;
    case 0x6C: {
        uint16_t ptr = am_abs(n);
        uint8_t lo = rd(n, ptr);
        /* The pointer's high byte fetch wraps inside the page. */
        uint8_t hi = rd(n, (uint16_t)((ptr & 0xFF00) | ((ptr + 1) & 0x00FF)));
        c->pc = (uint16_t)(lo | (hi << 8));
        break;
    }
    case 0x20: {
        uint8_t lo = rd(n, c->pc++);
        rd(n, (uint16_t)(0x100 | c->s));           /* internal stack read */
        push(n, (uint8_t)(c->pc >> 8));
        push(n, (uint8_t)(c->pc));
        uint8_t hi = rd(n, c->pc);                 /* fetched after the pushes */
        c->pc = (uint16_t)(lo | (hi << 8));
        break;
    }
    case 0x60: {
        rd(n, c->pc);
        rd(n, (uint16_t)(0x100 | c->s));
        uint8_t lo = pull(n);
        uint8_t hi = pull(n);
        c->pc = (uint16_t)(lo | (hi << 8));
        rd(n, c->pc);
        c->pc++;
        break;
    }
    case 0x40: {
        rd(n, c->pc);
        rd(n, (uint16_t)(0x100 | c->s));
        c->p = (uint8_t)((pull(n) & ~FLAG_B) | FLAG_U);
        uint8_t lo = pull(n);
        uint8_t hi = pull(n);
        c->pc = (uint16_t)(lo | (hi << 8));
        break;
    }
    case 0x00: cpu_brk(n); break;

    /* --------------------------------------------------------- nops */
    case 0xEA: case 0x1A: case 0x3A: case 0x5A: case 0x7A: case 0xDA: case 0xFA:
        rd(n, c->pc); break;
    case 0x80: case 0x82: case 0x89: case 0xC2: case 0xE2:
        rd(n, am_imm(n)); break;
    case 0x04: case 0x44: case 0x64:
        rd(n, am_zp(n)); break;
    case 0x14: case 0x34: case 0x54: case 0x74: case 0xD4: case 0xF4:
        rd(n, am_zpx(n)); break;
    case 0x0C:
        rd(n, am_abs(n)); break;
    case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC:
        rd(n, am_absi(n, c->x, false)); break;

    /* ---------------------------------------------------- SLO (ASL+ORA) */
    case 0x07: RMW_BEGIN(am_zp(n))               v = op_asl(n, v); c->a |= v; set_zn(c, c->a); RMW_END; break;
    case 0x17: RMW_BEGIN(am_zpx(n))              v = op_asl(n, v); c->a |= v; set_zn(c, c->a); RMW_END; break;
    case 0x0F: RMW_BEGIN(am_abs(n))              v = op_asl(n, v); c->a |= v; set_zn(c, c->a); RMW_END; break;
    case 0x1F: RMW_BEGIN(am_absi(n, c->x, true)) v = op_asl(n, v); c->a |= v; set_zn(c, c->a); RMW_END; break;
    case 0x1B: RMW_BEGIN(am_absi(n, c->y, true)) v = op_asl(n, v); c->a |= v; set_zn(c, c->a); RMW_END; break;
    case 0x03: RMW_BEGIN(am_izx(n))              v = op_asl(n, v); c->a |= v; set_zn(c, c->a); RMW_END; break;
    case 0x13: RMW_BEGIN(am_izy(n, true))        v = op_asl(n, v); c->a |= v; set_zn(c, c->a); RMW_END; break;

    /* ---------------------------------------------------- RLA (ROL+AND) */
    case 0x27: RMW_BEGIN(am_zp(n))               v = op_rol(n, v); c->a &= v; set_zn(c, c->a); RMW_END; break;
    case 0x37: RMW_BEGIN(am_zpx(n))              v = op_rol(n, v); c->a &= v; set_zn(c, c->a); RMW_END; break;
    case 0x2F: RMW_BEGIN(am_abs(n))              v = op_rol(n, v); c->a &= v; set_zn(c, c->a); RMW_END; break;
    case 0x3F: RMW_BEGIN(am_absi(n, c->x, true)) v = op_rol(n, v); c->a &= v; set_zn(c, c->a); RMW_END; break;
    case 0x3B: RMW_BEGIN(am_absi(n, c->y, true)) v = op_rol(n, v); c->a &= v; set_zn(c, c->a); RMW_END; break;
    case 0x23: RMW_BEGIN(am_izx(n))              v = op_rol(n, v); c->a &= v; set_zn(c, c->a); RMW_END; break;
    case 0x33: RMW_BEGIN(am_izy(n, true))        v = op_rol(n, v); c->a &= v; set_zn(c, c->a); RMW_END; break;

    /* ---------------------------------------------------- SRE (LSR+EOR) */
    case 0x47: RMW_BEGIN(am_zp(n))               v = op_lsr(n, v); c->a ^= v; set_zn(c, c->a); RMW_END; break;
    case 0x57: RMW_BEGIN(am_zpx(n))              v = op_lsr(n, v); c->a ^= v; set_zn(c, c->a); RMW_END; break;
    case 0x4F: RMW_BEGIN(am_abs(n))              v = op_lsr(n, v); c->a ^= v; set_zn(c, c->a); RMW_END; break;
    case 0x5F: RMW_BEGIN(am_absi(n, c->x, true)) v = op_lsr(n, v); c->a ^= v; set_zn(c, c->a); RMW_END; break;
    case 0x5B: RMW_BEGIN(am_absi(n, c->y, true)) v = op_lsr(n, v); c->a ^= v; set_zn(c, c->a); RMW_END; break;
    case 0x43: RMW_BEGIN(am_izx(n))              v = op_lsr(n, v); c->a ^= v; set_zn(c, c->a); RMW_END; break;
    case 0x53: RMW_BEGIN(am_izy(n, true))        v = op_lsr(n, v); c->a ^= v; set_zn(c, c->a); RMW_END; break;

    /* ---------------------------------------------------- RRA (ROR+ADC) */
    case 0x67: RMW_BEGIN(am_zp(n))               v = op_ror(n, v); op_adc(n, v); RMW_END; break;
    case 0x77: RMW_BEGIN(am_zpx(n))              v = op_ror(n, v); op_adc(n, v); RMW_END; break;
    case 0x6F: RMW_BEGIN(am_abs(n))              v = op_ror(n, v); op_adc(n, v); RMW_END; break;
    case 0x7F: RMW_BEGIN(am_absi(n, c->x, true)) v = op_ror(n, v); op_adc(n, v); RMW_END; break;
    case 0x7B: RMW_BEGIN(am_absi(n, c->y, true)) v = op_ror(n, v); op_adc(n, v); RMW_END; break;
    case 0x63: RMW_BEGIN(am_izx(n))              v = op_ror(n, v); op_adc(n, v); RMW_END; break;
    case 0x73: RMW_BEGIN(am_izy(n, true))        v = op_ror(n, v); op_adc(n, v); RMW_END; break;

    /* ---------------------------------------------------- DCP (DEC+CMP) */
    case 0xC7: RMW_BEGIN(am_zp(n))               v--; op_cmp(n, c->a, v); RMW_END; break;
    case 0xD7: RMW_BEGIN(am_zpx(n))              v--; op_cmp(n, c->a, v); RMW_END; break;
    case 0xCF: RMW_BEGIN(am_abs(n))              v--; op_cmp(n, c->a, v); RMW_END; break;
    case 0xDF: RMW_BEGIN(am_absi(n, c->x, true)) v--; op_cmp(n, c->a, v); RMW_END; break;
    case 0xDB: RMW_BEGIN(am_absi(n, c->y, true)) v--; op_cmp(n, c->a, v); RMW_END; break;
    case 0xC3: RMW_BEGIN(am_izx(n))              v--; op_cmp(n, c->a, v); RMW_END; break;
    case 0xD3: RMW_BEGIN(am_izy(n, true))        v--; op_cmp(n, c->a, v); RMW_END; break;

    /* ---------------------------------------------------- ISC (INC+SBC) */
    case 0xE7: RMW_BEGIN(am_zp(n))               v++; op_sbc(n, v); RMW_END; break;
    case 0xF7: RMW_BEGIN(am_zpx(n))              v++; op_sbc(n, v); RMW_END; break;
    case 0xEF: RMW_BEGIN(am_abs(n))              v++; op_sbc(n, v); RMW_END; break;
    case 0xFF: RMW_BEGIN(am_absi(n, c->x, true)) v++; op_sbc(n, v); RMW_END; break;
    case 0xFB: RMW_BEGIN(am_absi(n, c->y, true)) v++; op_sbc(n, v); RMW_END; break;
    case 0xE3: RMW_BEGIN(am_izx(n))              v++; op_sbc(n, v); RMW_END; break;
    case 0xF3: RMW_BEGIN(am_izy(n, true))        v++; op_sbc(n, v); RMW_END; break;

    /* --------------------------------------------------------- LAX */
    case 0xA7: c->a = c->x = rd(n, am_zp(n));  set_zn(c, c->a); break;
    case 0xB7: c->a = c->x = rd(n, am_zpy(n)); set_zn(c, c->a); break;
    case 0xAF: c->a = c->x = rd(n, am_abs(n)); set_zn(c, c->a); break;
    case 0xBF: c->a = c->x = rd(n, am_absi(n, c->y, false)); set_zn(c, c->a); break;
    case 0xA3: c->a = c->x = rd(n, am_izx(n)); set_zn(c, c->a); break;
    case 0xB3: c->a = c->x = rd(n, am_izy(n, false)); set_zn(c, c->a); break;

    /* --------------------------------------------------------- SAX */
    case 0x87: wr(n, am_zp(n),  (uint8_t)(c->a & c->x)); break;
    case 0x97: wr(n, am_zpy(n), (uint8_t)(c->a & c->x)); break;
    case 0x8F: wr(n, am_abs(n), (uint8_t)(c->a & c->x)); break;
    case 0x83: wr(n, am_izx(n), (uint8_t)(c->a & c->x)); break;

    /* ------------------------------------------- unstable immediates */
    case 0x0B: case 0x2B:   /* ANC */
        c->a &= rd(n, am_imm(n));
        set_zn(c, c->a);
        set_flag(c, FLAG_C, (c->a & 0x80) != 0);
        break;
    case 0x4B:              /* ASR / ALR */
        c->a &= rd(n, am_imm(n));
        c->a = op_lsr(n, c->a);
        break;
    case 0x6B: {            /* ARR */
        c->a &= rd(n, am_imm(n));
        c->a = (uint8_t)((c->a >> 1) | ((c->p & FLAG_C) << 7));
        set_zn(c, c->a);
        set_flag(c, FLAG_C, (c->a & 0x40) != 0);
        set_flag(c, FLAG_V, (((c->a >> 6) ^ (c->a >> 5)) & 1) != 0);
        break;
    }
    case 0x8B:              /* ANE / XAA */
        c->a = (uint8_t)((c->a | ANE_LXA_MAGIC) & c->x & rd(n, am_imm(n)));
        set_zn(c, c->a);
        break;
    case 0xAB:              /* LXA */
        c->a = c->x = (uint8_t)((c->a | ANE_LXA_MAGIC) & rd(n, am_imm(n)));
        set_zn(c, c->a);
        break;
    case 0xCB: {            /* AXS / SBX */
        uint8_t v = rd(n, am_imm(n));
        uint8_t t = (uint8_t)(c->a & c->x);
        set_flag(c, FLAG_C, t >= v);
        c->x = (uint8_t)(t - v);
        set_zn(c, c->x);
        break;
    }
    case 0xBB: {            /* LAE / LAS */
        uint8_t v = rd(n, am_absi(n, c->y, false));
        c->a = c->x = c->s = (uint8_t)(v & c->s);
        set_zn(c, c->a);
        break;
    }

    /* ------------------------------------------------------- SH group */
    case 0x9C: op_sh(n, c->y, c->x); break;                        /* SHY abs,X */
    case 0x9E: op_sh(n, c->x, c->y); break;                        /* SHX abs,Y */
    case 0x9F: op_sh(n, (uint8_t)(c->a & c->x), c->y); break;      /* SHA abs,Y */
    case 0x9B:                                                     /* SHS abs,Y */
        c->s = (uint8_t)(c->a & c->x);
        op_sh(n, c->s, c->y);
        break;
    case 0x93: {                                                   /* SHA (zp),Y */
        uint8_t p = rd(n, c->pc++);
        uint8_t lo = rd(n, p);
        uint8_t hi = rd(n, (uint8_t)(p + 1));
        uint16_t base = (uint16_t)(lo | (hi << 8));
        sh_store(n, (uint8_t)(c->a & c->x), base, (uint16_t)(base + c->y));
        break;
    }

    /* --------------------------------------------------------- JAM */
    default:
        /* $02,$12,$22,$32,$42,$52,$62,$72,$92,$B2,$D2,$F2 lock the CPU up. */
        c->jammed = true;
        rd(n, c->pc);
        break;
    }
}

#undef RMW_BEGIN
#undef RMW_END
