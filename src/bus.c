/* PrismNES - CPU address decoding, cartridge, controllers */

/* ------------------------------------------------------------ controller */

static uint8_t controller_read(NES *n, int port)
{
    if (n->ctrl_strobe) n->ctrl_shift[port] = n->ctrl_state[port];
    uint8_t bit = (uint8_t)(n->ctrl_shift[port] & 1);
#ifdef PRISM_DEBUG
    if (getenv("PRISM_PAD"))
        fprintf(stderr, "4016 read port%d bit=%d shift=%02X state=%02X strobe=%d cyc=%llu\n",
                port, bit, n->ctrl_shift[port], n->ctrl_state[port], n->ctrl_strobe,
                (unsigned long long)n->cycle);
#endif
    /* After the 8th read a real pad reports 1s forever. */
    n->ctrl_shift[port] = (uint8_t)((n->ctrl_shift[port] >> 1) | 0x80);
    return bit;
}

/* The parallel load into the pad's shift register is clocked by the put half
 * of the CPU cycle, so a strobe that is only high across a get cycle never
 * actually latches the buttons. */
static void controller_write(NES *n, uint8_t v)
{
    bool strobe = (v & 1) != 0;
    if (n->ctrl_strobe && !strobe) {
        n->ctrl_shift[0] = n->ctrl_state[0];
        n->ctrl_shift[1] = n->ctrl_state[1];
    }
    n->ctrl_strobe = strobe;
    if (strobe) {
        n->ctrl_shift[0] = n->ctrl_state[0];
        n->ctrl_shift[1] = n->ctrl_state[1];
    }
}


/* ------------------------------------------------------------- cartridge */

static uint8_t cart_read(NES *n, uint16_t a)
{
    Cart *c = &n->cart;
    if (a >= 0x8000) {
        uint32_t off = (uint32_t)(a - 0x8000);
        if (c->prg_size == 0x4000) off &= 0x3FFF;     /* NROM-128 mirror */
        else if (c->prg_size) off %= c->prg_size;
        return c->prg[off];
    }
    if (a >= 0x6000) return c->prg_ram[a - 0x6000];
    return n->open_bus;
}

static void cart_write(NES *n, uint16_t a, uint8_t v)
{
    Cart *c = &n->cart;
    if (a >= 0x8000) return;                 /* PRG ROM is not writable */
    if (a >= 0x6000) c->prg_ram[a - 0x6000] = v;
}

/* ------------------------------------------------------------- bus decode */

static uint8_t bus_read(NES *n, uint16_t a)
{
    uint8_t v;
    if (a < 0x2000) {
        v = n->ram[a & 0x07FF];
    } else if (a < 0x4000) {
        v = ppu_read_reg(n, (uint16_t)(a & 7));
    } else if (a < 0x4020) {
        switch (a) {
        case 0x4015:
            /* $4015 is answered from inside the 2A03; nothing is driven onto
             * the external data bus, so open bus keeps its previous value. */
            return (uint8_t)((apu_read_status(n) & 0xDF) | (n->open_bus & 0x20));
        case 0x4016: v = (uint8_t)((n->open_bus & 0xE0) | controller_read(n, 0)); break;
        case 0x4017: v = (uint8_t)((n->open_bus & 0xE0) | controller_read(n, 1)); break;
        default:     v = n->open_bus; break;   /* write-only / disabled regs */
        }
    } else {
        v = cart_read(n, a);
    }
    n->open_bus = v;
    return v;
}

static void oam_dma_start(NES *n, uint8_t page);

static void bus_write(NES *n, uint16_t a, uint8_t v)
{
    n->open_bus = v;
    if (a < 0x2000) {
        n->ram[a & 0x07FF] = v;
    } else if (a < 0x4000) {
        ppu_write_reg(n, (uint16_t)(a & 7), v);
    } else if (a < 0x4020) {
        if (a == 0x4014)      oam_dma_start(n, v);
        else if (a == 0x4016) controller_write(n, v);
        else                  apu_write(n, a, v);
    } else {
        cart_write(n, a, v);
    }
}

/* ------------------------------------------------------------ iNES loader */

bool nes_load_ines(NES *n, const uint8_t *data, size_t len, const char **err)
{
    const char *dummy;
    if (!err) err = &dummy;

    if (len < 16 || data[0] != 'N' || data[1] != 'E' || data[2] != 'S' || data[3] != 0x1A) {
        *err = "not an iNES file";
        return false;
    }
    uint32_t prg16 = data[4];
    uint32_t chr8  = data[5];
    uint8_t  f6 = data[6], f7 = data[7];
    bool trainer = (f6 & 0x04) != 0;
    int mapper = (f6 >> 4) | (f7 & 0xF0);

    size_t off = 16 + (trainer ? 512 : 0);
    size_t prg_size = (size_t)prg16 * 16384;
    size_t chr_size = (size_t)chr8 * 8192;
    if (prg_size == 0) { *err = "no PRG ROM"; return false; }
    if (off + prg_size + chr_size > len) { *err = "file truncated"; return false; }

    Cart *c = &n->cart;
    c->prg = (uint8_t *)malloc(prg_size);
    if (!c->prg) { *err = "out of memory"; return false; }
    memcpy(c->prg, data + off, prg_size);
    c->prg_size = (uint32_t)prg_size;

    if (chr_size) {
        c->chr = (uint8_t *)malloc(chr_size);
        if (!c->chr) { *err = "out of memory"; return false; }
        memcpy(c->chr, data + off + prg_size, chr_size);
        c->chr_size = (uint32_t)chr_size;
        c->chr_is_ram = false;
    } else {
        c->chr_size = 8192;
        c->chr = (uint8_t *)calloc(1, c->chr_size);
        if (!c->chr) { *err = "out of memory"; return false; }
        c->chr_is_ram = true;
    }

    c->mapper = mapper;
    if (f6 & 0x08)      c->mirroring = MIRROR_FOUR;
    else if (f6 & 0x01) c->mirroring = MIRROR_VERTICAL;
    else                c->mirroring = MIRROR_HORIZONTAL;

    if (mapper != 0) {
        *err = "unsupported mapper";
        /* still loaded; caller may choose to continue for mapper 0-like carts */
        return mapper == 0;
    }
    return true;
}

void nes_free(NES *n)
{
    free(n->cart.prg);
    free(n->cart.chr);
    n->cart.prg = n->cart.chr = NULL;
}

void nes_set_buttons(NES *n, int pad, uint8_t state)
{
    if (pad < 0 || pad > 1) return;
    n->ctrl_state[pad] = state;
    if (n->ctrl_strobe) n->ctrl_shift[pad] = state;
}
