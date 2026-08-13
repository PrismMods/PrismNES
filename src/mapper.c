/* PrismNES - cartridge mappers.
 *
 * Banking is resolved into pointer tables (four 8K PRG slots, eight 1K CHR
 * slots) so that a PRG or CHR access stays one indexed load no matter how
 * complicated the mapper is. Mapper writes just recompute the tables. */

static inline uint8_t prg_read(NES *n, uint16_t a)
{
    return n->cart.prg_map[(a >> 13) & 3][a & 0x1FFF];
}

static inline uint8_t chr_read(NES *n, uint16_t a)
{
    return n->cart.chr_map[(a >> 10) & 7][a & 0x03FF];
}

static inline void chr_write(NES *n, uint16_t a, uint8_t v)
{
    if (n->cart.chr_is_ram) n->cart.chr_map[(a >> 10) & 7][a & 0x03FF] = v;
}

/* ------------------------------------------------------------ bank setup */

static void map_prg8(Cart *c, int slot, int bank)
{
    int count = (int)(c->prg_size / 0x2000);
    if (count <= 0) return;
    bank %= count;
    if (bank < 0) bank += count;
    c->prg_map[slot] = c->prg + (size_t)bank * 0x2000;
}

static void map_prg16(Cart *c, int slot, int bank)
{
    map_prg8(c, slot * 2 + 0, bank * 2 + 0);
    map_prg8(c, slot * 2 + 1, bank * 2 + 1);
}

static void map_prg32(Cart *c, int bank)
{
    for (int i = 0; i < 4; i++) map_prg8(c, i, bank * 4 + i);
}

static void map_chr1(Cart *c, int slot, int bank)
{
    int count = (int)(c->chr_size / 0x400);
    if (count <= 0) return;
    bank %= count;
    if (bank < 0) bank += count;
    c->chr_map[slot] = c->chr + (size_t)bank * 0x400;
}

static void map_chr2(Cart *c, int slot, int bank)
{
    map_chr1(c, slot * 2 + 0, bank * 2 + 0);
    map_chr1(c, slot * 2 + 1, bank * 2 + 1);
}

static void map_chr4(Cart *c, int slot, int bank)
{
    for (int i = 0; i < 4; i++) map_chr1(c, slot * 4 + i, bank * 4 + i);
}

static void map_chr8(Cart *c, int bank)
{
    for (int i = 0; i < 8; i++) map_chr1(c, i, bank * 8 + i);
}

/* ------------------------------------------------------------------ MMC1 */

static void mmc1_apply(NES *n)
{
    Cart *c = &n->cart;
    switch (c->ctrl & 3) {
    case 0: c->mirroring = MIRROR_SINGLE0; break;
    case 1: c->mirroring = MIRROR_SINGLE1; break;
    case 2: c->mirroring = MIRROR_VERTICAL; break;
    default: c->mirroring = MIRROR_HORIZONTAL; break;
    }

    int prg_mode = (c->ctrl >> 2) & 3;
    int bank = c->prgbank & 0x0F;
    int last = (int)(c->prg_size / 0x4000) - 1;
    switch (prg_mode) {
    case 0: case 1: map_prg32(c, (bank & 0x0E) >> 1); break;
    case 2: map_prg16(c, 0, 0);    map_prg16(c, 1, bank); break;
    default: map_prg16(c, 0, bank); map_prg16(c, 1, last); break;
    }

    if (c->ctrl & 0x10) {           /* two 4K CHR banks */
        map_chr4(c, 0, c->chr0);
        map_chr4(c, 1, c->chr1);
    } else {
        map_chr8(c, c->chr0 >> 1);
    }

    /* SUROM and friends use CHR bank bit 4 as PRG A18. */
    if (c->prg_size > 0x40000) {
        int outer = (c->chr0 >> 4) & 1;
        int base = outer * 16;
        switch (prg_mode) {
        case 0: case 1: map_prg32(c, base / 4 + ((bank & 0x0E) >> 1)); break;
        case 2: map_prg16(c, 0, base); map_prg16(c, 1, base + bank); break;
        default: map_prg16(c, 0, base + bank); map_prg16(c, 1, base + 15); break;
        }
    }
}

static void mmc1_write(NES *n, uint16_t a, uint8_t v)
{
    Cart *c = &n->cart;
    if (v & 0x80) {                 /* reset clears the shifter, sets PRG mode 3 */
        c->shift = 0;
        c->shift_count = 0;
        c->ctrl |= 0x0C;
        mmc1_apply(n);
        return;
    }
    /* Consecutive-cycle writes are ignored by the real shift register. */
    if (n->cycle == c->last_write_cycle + 1) { c->last_write_cycle = n->cycle; return; }
    c->last_write_cycle = n->cycle;

    c->shift = (uint8_t)((c->shift >> 1) | ((v & 1) << 4));
    if (++c->shift_count < 5) return;

    uint8_t value = (uint8_t)(c->shift & 0x1F);
    c->shift = 0;
    c->shift_count = 0;
    switch ((a >> 13) & 3) {
    case 0: c->ctrl = value; break;
    case 1: c->chr0 = value; break;
    case 2: c->chr1 = value; break;
    default: c->prgbank = value; break;
    }
    mmc1_apply(n);
}

/* ------------------------------------------------------------------ MMC3 */

static void mmc3_apply(NES *n)
{
    Cart *c = &n->cart;
    int last = (int)(c->prg_size / 0x2000) - 1;
    if (c->bank_select & 0x40) {
        map_prg8(c, 0, last - 1);
        map_prg8(c, 1, c->banks[7]);
        map_prg8(c, 2, c->banks[6]);
    } else {
        map_prg8(c, 0, c->banks[6]);
        map_prg8(c, 1, c->banks[7]);
        map_prg8(c, 2, last - 1);
    }
    map_prg8(c, 3, last);

    int inv = (c->bank_select & 0x80) ? 4 : 0;
    map_chr2(c, (0 ^ inv) >> 1, c->banks[0] >> 1);
    map_chr2(c, (2 ^ inv) >> 1, c->banks[1] >> 1);
    map_chr1(c, 4 ^ inv, c->banks[2]);
    map_chr1(c, 5 ^ inv, c->banks[3]);
    map_chr1(c, 6 ^ inv, c->banks[4]);
    map_chr1(c, 7 ^ inv, c->banks[5]);
}

static void mmc3_write(NES *n, uint16_t a, uint8_t v)
{
    Cart *c = &n->cart;
    switch (a & 0xE001) {
    case 0x8000: c->bank_select = v; mmc3_apply(n); break;
    case 0x8001: c->banks[c->bank_select & 7] = v; mmc3_apply(n); break;
    case 0xA000:
        if (c->mirroring != MIRROR_FOUR)
            c->mirroring = (v & 1) ? MIRROR_HORIZONTAL : MIRROR_VERTICAL;
        break;
    case 0xA001: c->prg_ram_protect = v; break;
    case 0xC000: c->irq_latch = v; break;
    case 0xC001: c->irq_counter = 0; c->irq_reload = true; break;
    case 0xE000:
        c->irq_enable = false;
        n->cpu.irq_lines &= (uint8_t)~IRQ_EXTERNAL;
        break;
    case 0xE001: c->irq_enable = true; break;
    default: break;
    }
}

/* The MMC3 counts rising edges of PPU A12. An edge only registers once A12
 * has been low for long enough, which is what keeps the sprite and background
 * fetches of a scanline from clocking it more than once. */
static void mmc3_clock_a12(NES *n, uint16_t addr)
{
    Cart *c = &n->cart;
    if (c->mapper != 4) return;
    bool level = (addr & 0x1000) != 0;

    if (!level) {
        if (c->a12_state) c->a12_fall_pclk = n->ppu.pclk;
        c->a12_state = false;
        return;
    }
    /* A rising edge only registers once A12 has been low for long enough,
     * measured in PPU dots - that filter is what stops the background and
     * sprite fetches of one scanline clocking the counter twice. */
    bool rising = !c->a12_state && (n->ppu.pclk - c->a12_fall_pclk) >= 8;
    c->a12_state = true;
    if (!rising) return;

    if (c->irq_counter == 0 || c->irq_reload) {
        c->irq_counter = c->irq_latch;
        c->irq_reload = false;
    } else {
        c->irq_counter--;
    }
    if (c->irq_counter == 0 && c->irq_enable)
        n->cpu.irq_lines |= IRQ_EXTERNAL;
}

/* ------------------------------------------------------------- dispatch */

static void mapper_reset(NES *n)
{
    Cart *c = &n->cart;
    c->prg_map[0] = c->prg;
    for (int i = 0; i < 8; i++) c->chr_map[i] = c->chr + (size_t)i * 0x400 % (c->chr_size ? c->chr_size : 1);

    switch (c->mapper) {
    case 1:
        c->ctrl = 0x0C;
        c->shift = 0;
        c->shift_count = 0;
        c->chr0 = c->chr1 = c->prgbank = 0;
        mmc1_apply(n);
        break;
    case 4:
        c->bank_select = 0;
        for (int i = 0; i < 8; i++) c->banks[i] = 0;
        c->banks[6] = 0; c->banks[7] = 1;
        c->irq_enable = false;
        c->irq_counter = c->irq_latch = 0;
        mmc3_apply(n);
        break;
    case 2: case 94: case 180:
        map_prg16(c, 0, 0);
        map_prg16(c, 1, (int)(c->prg_size / 0x4000) - 1);
        map_chr8(c, 0);
        break;
    case 7:
        map_prg32(c, 0);
        map_chr8(c, 0);
        break;
    case 3: case 11: case 66: case 0:
    default:
        map_prg32(c, 0);
        if (c->prg_size == 0x4000) { map_prg16(c, 0, 0); map_prg16(c, 1, 0); }
        map_chr8(c, 0);
        break;
    }
}

static void mapper_write(NES *n, uint16_t a, uint8_t v)
{
    Cart *c = &n->cart;
    switch (c->mapper) {
    case 1: mmc1_write(n, a, v); break;
    case 4: mmc3_write(n, a, v); break;
    case 2:  map_prg16(c, 0, v & 0x0F); break;                 /* UxROM */
    case 180: map_prg16(c, 1, v & 0x0F); break;                /* Crazy Climber */
    case 3:  map_chr8(c, v & 3); break;                        /* CNROM */
    case 7:                                                    /* AxROM */
        map_prg32(c, v & 0x07);
        c->mirroring = (v & 0x10) ? MIRROR_SINGLE1 : MIRROR_SINGLE0;
        break;
    case 11:                                                   /* Color Dreams */
        map_prg32(c, v & 0x03);
        map_chr8(c, (v >> 4) & 0x0F);
        break;
    case 66:                                                   /* GxROM */
        map_prg32(c, (v >> 4) & 3);
        map_chr8(c, v & 3);
        break;
    case 94:  map_prg16(c, 0, (v >> 2) & 0x0F); break;
    default: break;
    }
}

static bool mapper_supported(int mapper)
{
    switch (mapper) {
    case 0: case 1: case 2: case 3: case 4: case 7: case 11: case 66:
    case 94: case 180:
        return true;
    default:
        return false;
    }
}
