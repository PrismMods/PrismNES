/* PrismNES - PPU (2C02), dot accurate */

/* NTSC master palette (2C02, "FBX Smooth"-ish), 0xAARRGGBB */
const uint32_t nes_palette_argb[64] = {
    0xFF666666,0xFF002A88,0xFF1412A7,0xFF3B00A4,0xFF5C007E,0xFF6E0040,0xFF6C0600,0xFF561D00,
    0xFF333500,0xFF0B4800,0xFF005200,0xFF004F08,0xFF00404D,0xFF000000,0xFF000000,0xFF000000,
    0xFFADADAD,0xFF155FD9,0xFF4240FF,0xFF7527FE,0xFFA01ACC,0xFFB71E7B,0xFFB53120,0xFF994E00,
    0xFF6B6D00,0xFF388700,0xFF0C9300,0xFF008F32,0xFF007C8D,0xFF000000,0xFF000000,0xFF000000,
    0xFFFFFEFF,0xFF64B0FF,0xFF9290FF,0xFFC676FF,0xFFF36AFF,0xFFFE6ECC,0xFFFE8170,0xFFEA9E22,
    0xFFBCBE00,0xFF88D800,0xFF5CE430,0xFF45E082,0xFF48CDDE,0xFF4F4F4F,0xFF000000,0xFF000000,
    0xFFFFFEFF,0xFFC0DFFF,0xFFD3D2FF,0xFFE8C8FF,0xFFFBC2FF,0xFFFEC4EA,0xFFFECCC5,0xFFF7D8A5,
    0xFFE4E594,0xFFCFEF96,0xFFBDF4AB,0xFFB3F3CC,0xFFB5EBF2,0xFFB8B8B8,0xFF000000,0xFF000000,
};

/* ------------------------------------------------------------------ vram */

static uint16_t nt_mirror(const Cart *c, uint16_t a)
{
    a &= 0x0FFF;
    switch (c->mirroring) {
    case MIRROR_HORIZONTAL: return (uint16_t)(((a >> 1) & 0x400) | (a & 0x3FF));
    case MIRROR_VERTICAL:   return (uint16_t)(a & 0x7FF);
    case MIRROR_SINGLE0:    return (uint16_t)(a & 0x3FF);
    case MIRROR_SINGLE1:    return (uint16_t)(0x400 | (a & 0x3FF));
    default:                return (uint16_t)(a & 0x7FF);
    }
}

static uint8_t pal_index(uint16_t a)
{
    a &= 0x1F;
    if ((a & 0x13) == 0x10) a &= ~0x10;   /* $3F10/14/18/1C mirror $3F00/04/08/0C */
    return (uint8_t)a;
}

static uint8_t ppu_bus_read(NES *n, uint16_t a)
{
    a &= 0x3FFF;
    if (a < 0x2000) {
        mmc3_clock_a12(n, a);
        return chr_read(n, a);
    }
    if (a < 0x3F00) return n->ppu.vram[nt_mirror(&n->cart, a)];
    return n->ppu.palette[pal_index(a)];
}

static void ppu_bus_write(NES *n, uint16_t a, uint8_t v)
{
    a &= 0x3FFF;
    if (a < 0x2000) {
        mmc3_clock_a12(n, a);
        chr_write(n, a, v);      /* CHR ROM is not writable; CHR RAM is */
        return;
    }
    if (a < 0x3F00) { n->ppu.vram[nt_mirror(&n->cart, a)] = v; return; }
    n->ppu.palette[pal_index(a)] = (uint8_t)(v & 0x3F);
}

/* ------------------------------------------------------------- open bus */

/* The PPU data bus holds its last value for roughly 600ms. Tests only care
 * that it decays eventually, so a coarse per-byte timer is enough. */
#define PPU_DECAY_DOTS (5369318u / 2u)   /* ~0.6 s of PPU dots */

static void ppu_set_open_bus(PPU *p, uint8_t mask, uint8_t value)
{
    p->open_bus = (uint8_t)((p->open_bus & ~mask) | (value & mask));
    for (int i = 0; i < 8; i++)
        if (mask & (1u << i)) p->open_bus_decay[i] = PPU_DECAY_DOTS;
}

static void ppu_decay_tick(PPU *p)
{
    for (int i = 0; i < 8; i++) {
        if (p->open_bus_decay[i]) {
            if (--p->open_bus_decay[i] == 0) p->open_bus &= (uint8_t)~(1u << i);
        }
    }
}

/* --------------------------------------------------------- loopy helpers */

static inline bool rendering_enabled(const PPU *p) { return (p->mask & 0x18) != 0; }

static void inc_coarse_x(PPU *p)
{
    if ((p->v & 0x001F) == 31) { p->v &= (uint16_t)~0x001F; p->v ^= 0x0400; }
    else p->v++;
}

static void inc_y(PPU *p)
{
    if ((p->v & 0x7000) != 0x7000) { p->v += 0x1000; return; }
    p->v &= (uint16_t)~0x7000;
    int y = (p->v & 0x03E0) >> 5;
    if (y == 29)      { y = 0; p->v ^= 0x0800; }
    else if (y == 31) { y = 0; }
    else              { y++; }
    p->v = (uint16_t)((p->v & ~0x03E0) | (y << 5));
}

/* --------------------------------------------------------- CPU registers */

/* Drives the /NMI output level. The CPU edge-detects this at the end of every
 * cycle, so a $2002 read that clears vblank inside the same cycle the PPU set
 * it leaves no edge behind and the NMI never happens. */
static void ppu_update_nmi(NES *n)
{
    n->ppu.nmi_out = (n->ppu.status & 0x80) && (n->ppu.ctrl & 0x80);
}

static uint8_t ppu_read_reg(NES *n, uint16_t reg)
{
    PPU *p = &n->ppu;
    uint8_t r = p->open_bus;

    switch (reg) {
    case 2: {
        /* Race window around the start of vblank. (scanline,dot) is the dot
         * that has just been processed when the read strobe lands. */
        if (p->scanline == 241 && p->dot == 0) {
            /* One dot early: the flag never gets set and no NMI happens. */
            p->status &= (uint8_t)~0x80;
            p->suppress_vbl = true;
        }
        r = (uint8_t)((p->status & 0xE0) | (p->open_bus & 0x1F));
        ppu_set_open_bus(p, 0xE0, p->status);
        p->status &= (uint8_t)~0x80;
        p->w = false;
        ppu_update_nmi(n);
        break;
    }
    case 4: {
        if (rendering_enabled(p) && (p->scanline < 240 || p->scanline == 261)) {
            if (p->dot >= 1 && p->dot <= 64) r = 0xFF;          /* secondary OAM clear */
            else r = p->oam_latch;                              /* whatever eval saw */
        } else {
            r = p->oam[p->oam_addr];
        }
        ppu_set_open_bus(p, 0xFF, r);
        break;
    }
    case 7: {
        uint16_t a = (uint16_t)(p->v & 0x3FFF);
        if (a >= 0x3F00) {
            uint8_t pal = p->palette[pal_index(a)];
            if (p->mask & 0x01) pal &= 0x30;
            r = (uint8_t)((p->open_bus & 0xC0) | (pal & 0x3F));
            ppu_set_open_bus(p, 0x3F, pal);
            /* The read buffer still gets the nametable byte underneath. */
            p->read_buffer = ppu_bus_read(n, (uint16_t)(a & 0x2FFF));
        } else {
            r = p->read_buffer;
            p->read_buffer = ppu_bus_read(n, a);
            ppu_set_open_bus(p, 0xFF, r);
        }
        if (rendering_enabled(p) && (p->scanline < 240 || p->scanline == 261)) {
            inc_coarse_x(p);
            inc_y(p);
        } else {
            p->v = (uint16_t)((p->v + ((p->ctrl & 0x04) ? 32 : 1)) & 0x7FFF);
            mmc3_clock_a12(n, (uint16_t)(p->v & 0x3FFF));
        }
        break;
    }
    default:
        break;   /* write-only registers return open bus */
    }
    return r;
}

static void ppu_write_reg(NES *n, uint16_t reg, uint8_t v)
{
    PPU *p = &n->ppu;
    ppu_set_open_bus(p, 0xFF, v);

    switch (reg) {
    case 0:
        if (p->warmup) break;
        p->ctrl = v;
        p->t = (uint16_t)((p->t & 0xF3FF) | ((v & 0x03) << 10));
        ppu_update_nmi(n);
        break;
    case 1: {
        if (p->warmup) break;
        bool was = rendering_enabled(p);
        p->mask = v;
        /* Switching rendering off during the visible part of a line leaves
         * one OAM row primed to be overwritten with row 0. */
#ifdef PRISM_DEBUG
        if (getenv("PRISM_OAM") && was && !rendering_enabled(p))
            fprintf(stderr, "render off at sl=%d dot=%d\n", p->scanline, p->dot);
#endif
        if (was && !rendering_enabled(p) &&
            (p->scanline < 240 || p->scanline == 261) &&
            p->dot >= 1 && p->dot <= 256) {
            uint8_t row = (uint8_t)((p->dot + 2) / 2);
            if (row >= 1 && row < 32) {
                p->oam_corrupt_pending = true;
                p->oam_corrupt_row = row;
            }
#ifdef PRISM_DEBUG
            if (getenv("PRISM_OAM"))
                fprintf(stderr, "seed corrupt: sl=%d dot=%d row=%d\n", p->scanline, p->dot, row);
#endif
        }
        break;
    }
    case 3:
        p->oam_addr = v;
        break;
    case 4:
        if (rendering_enabled(p) && (p->scanline < 240 || p->scanline == 261)) {
            /* Writes during rendering do not land, but OAMADDR still bumps
             * by one object. */
            p->oam_addr = (uint8_t)(p->oam_addr + 4);
        } else {
            if ((p->oam_addr & 3) == 2) v &= 0xE3;   /* unused attribute bits */
            p->oam[p->oam_addr++] = v;
        }
        break;
    case 5:
        if (p->warmup) break;
        if (!p->w) {
            p->t = (uint16_t)((p->t & 0xFFE0) | (v >> 3));
            p->fine_x = (uint8_t)(v & 7);
            p->w = true;
        } else {
            p->t = (uint16_t)((p->t & 0x8FFF) | ((v & 0x07) << 12));
            p->t = (uint16_t)((p->t & 0xFC1F) | ((v & 0xF8) << 2));
            p->w = false;
        }
        break;
    case 6:
        if (p->warmup) break;
        if (!p->w) {
            p->t = (uint16_t)((p->t & 0x00FF) | ((v & 0x3F) << 8));
            p->w = true;
        } else {
            p->t = (uint16_t)((p->t & 0xFF00) | v);
            p->v = p->t;
            p->w = false;
            mmc3_clock_a12(n, (uint16_t)(p->v & 0x3FFF));
        }
        break;
    case 7:
        ppu_bus_write(n, (uint16_t)(p->v & 0x3FFF), v);
        if (rendering_enabled(p) && (p->scanline < 240 || p->scanline == 261)) {
            inc_coarse_x(p);
            inc_y(p);
        } else {
            p->v = (uint16_t)((p->v + ((p->ctrl & 0x04) ? 32 : 1)) & 0x7FFF);
            mmc3_clock_a12(n, (uint16_t)(p->v & 0x3FFF));
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------- sprite evaluation */

static inline int sprite_height(const PPU *p) { return (p->ctrl & 0x20) ? 16 : 8; }

/* Sprite evaluation also runs on the pre-render line, but the scanline counter
 * reads as -1 there so nothing is ever in range - which is why no sprite can
 * show up on scanline 0. */
static void sprite_eval(NES *n)
{
    PPU *p = &n->ppu;
    int dot = p->dot;
    int scanline = (p->scanline == 261) ? -1 : p->scanline;

    if (dot <= 64) {
        /* Secondary OAM initialised to $FF, one byte every other dot. */
        if (dot & 1) p->oam_latch = 0xFF;
        else p->sec_oam[(dot >> 1) - 1] = 0xFF;
        if (dot == 64) {
            p->eval_n = 0;
            p->eval_m = 0;
            p->sec_oam_idx = 0;
            p->eval_state = 0;
            p->sprite_count = 0;
            p->sprite0_next = false;
        }
        return;
    }
    if (dot > 256) return;

    /* Odd dots read from primary OAM, even dots act on what was read. The
     * read address is OAMADDR plus the evaluation counters, so a non-zero
     * OAMADDR shifts which object counts as sprite zero. */
    if (dot & 1) {
        p->eval_addr = (uint8_t)(p->oam_addr + p->eval_n * 4 + p->eval_m);
        p->oam_latch = p->oam[p->eval_addr];
        return;
    }

    int h = sprite_height(p);
    switch (p->eval_state) {
    case 0: {   /* reading Y of sprite n, deciding whether it is in range */
        int diff = scanline - (int)p->oam_latch;
        bool in_range = (diff >= 0 && diff < h);
        if (p->sec_oam_idx < 32) {
            p->sec_oam[p->sec_oam_idx] = p->oam_latch;
            if (in_range) {
                if (p->eval_n == 0) p->sprite0_next = true;
                p->sec_oam_idx++;
                p->eval_m = 1;
                p->eval_state = 1;
                break;
            }
        } else if (in_range) {
            /* A ninth in-range sprite sets the overflow flag. */
            p->status |= 0x20;
            p->eval_m = 1;
            p->eval_state = 3;
            break;
        } else {
            /* The overflow scan increments m as well as n - the hardware bug
             * that makes it compare the wrong byte against the scanline. */
            p->eval_m = (uint8_t)((p->eval_m + 1) & 3);
        }
        if (++p->eval_n >= 64) { p->eval_n = 0; p->eval_state = 4; }
        break;
    }
    case 1:     /* copying tile / attribute / X into secondary OAM */
        p->sec_oam[p->sec_oam_idx] = p->oam_latch;
        p->sec_oam_idx++;
        if (++p->eval_m == 4) {
            p->eval_m = 0;
            p->sprite_count++;
            if (++p->eval_n >= 64) { p->eval_n = 0; p->eval_state = 4; }
            else p->eval_state = 0;
        }
        break;
    case 3:     /* overflow flagged: read out the rest of the object */
        if (++p->eval_m == 4) {
            p->eval_m = 0;
            if (++p->eval_n >= 64) { p->eval_n = 0; p->eval_state = 4; }
            else p->eval_state = 0;
        }
        break;
    default:    /* 4: all 64 objects seen; reads continue with no effect */
        p->eval_n = (uint8_t)((p->eval_n + 1) & 63);
        break;
    }
}

static void sprite_fetch(NES *n)
{
    PPU *p = &n->ppu;
    int dot = p->dot;
    int slot = (dot - 257) >> 3;
    int step = (dot - 257) & 7;
    if (slot < 0 || slot > 7) return;

    SpriteUnit *u = &p->sprites[slot];
    const uint8_t *e = &p->sec_oam[slot * 4];

    switch (step) {
    case 0: p->oam_latch = e[0];                              /* Y */
            ppu_bus_read(n, (uint16_t)(0x2000 | (p->v & 0x0FFF)));   /* garbage NT */
            break;
    case 1: p->oam_latch = e[1]; break;                       /* tile */
    case 2: u->attr = e[2]; p->oam_latch = e[2];
            ppu_bus_read(n, (uint16_t)(0x23C0 | (p->v & 0x0C00) |
                                       ((p->v >> 4) & 0x38) | ((p->v >> 2) & 0x07)));
            break;
    case 3: u->x_latch = e[3]; p->oam_latch = e[3];
            u->is_sprite0 = (slot == 0) && p->sprite0_cur;
            break;
    case 4:
    case 6: {
        int h = sprite_height(p);
        /* The fetch phase compares against the low 8 bits of the scanline
         * counter, so the pre-render line behaves as scanline 5 here. That is
         * how leftover secondary OAM can put a sprite on scanline 0. */
        int row = (p->scanline & 255) - (int)e[0];
        bool in_range = (row >= 0 && row < h);
        if (!in_range) row = 0;
        if (u->attr & 0x80) row = h - 1 - row;
        uint16_t addr;
        if (h == 16) {
            uint16_t tile = (uint16_t)(e[1] & 0xFE);
            uint16_t bank = (uint16_t)((e[1] & 1) << 12);
            if (row >= 8) { tile += 1; row -= 8; }
            addr = (uint16_t)(bank + tile * 16 + row);
        } else {
            addr = (uint16_t)(((p->ctrl & 0x08) ? 0x1000 : 0) + e[1] * 16 + row);
        }
        uint8_t d = ppu_bus_read(n, (uint16_t)(addr + (step == 6 ? 8 : 0)));
        if (u->attr & 0x40) {                                  /* horizontal flip */
            d = (uint8_t)(((d & 0xF0) >> 4) | ((d & 0x0F) << 4));
            d = (uint8_t)(((d & 0xCC) >> 2) | ((d & 0x33) << 2));
            d = (uint8_t)(((d & 0xAA) >> 1) | ((d & 0x55) << 1));
        }
        if (!in_range) d = 0;   /* out of range slots shift in zeroes */
        if (step == 4) u->shift_lo = d; else u->shift_hi = d;
        break;
    }
    default: break;
    }
}

/* ----------------------------------------------------------- background */

static void bg_shift(PPU *p)
{
    p->bg_shift_lo = (uint16_t)(p->bg_shift_lo << 1);
    p->bg_shift_hi = (uint16_t)(p->bg_shift_hi << 1);
    p->at_shift_lo = (uint16_t)(p->at_shift_lo << 1);
    p->at_shift_hi = (uint16_t)(p->at_shift_hi << 1);
}

static void bg_reload(PPU *p)
{
    p->bg_shift_lo = (uint16_t)((p->bg_shift_lo & 0xFF00) | p->bg_lo_latch);
    p->bg_shift_hi = (uint16_t)((p->bg_shift_hi & 0xFF00) | p->bg_hi_latch);
    p->at_shift_lo = (uint16_t)((p->at_shift_lo & 0xFF00) | ((p->at_latch & 1) ? 0xFF : 0));
    p->at_shift_hi = (uint16_t)((p->at_shift_hi & 0xFF00) | ((p->at_latch & 2) ? 0xFF : 0));
}

static void bg_fetch(NES *n)
{
    PPU *p = &n->ppu;
    switch (p->dot & 7) {
    case 1:
        bg_reload(p);
        p->nt_latch = ppu_bus_read(n, (uint16_t)(0x2000 | (p->v & 0x0FFF)));
        break;
    case 3: {
        uint16_t a = (uint16_t)(0x23C0 | (p->v & 0x0C00) | ((p->v >> 4) & 0x38) | ((p->v >> 2) & 0x07));
        uint8_t at = ppu_bus_read(n, a);
        if (p->v & 0x0040) at >>= 4;
        if (p->v & 0x0002) at >>= 2;
        p->at_latch = (uint8_t)(at & 3);
        break;
    }
    case 5: {
        uint16_t a = (uint16_t)(((p->ctrl & 0x10) ? 0x1000 : 0) + p->nt_latch * 16 + ((p->v >> 12) & 7));
        p->bg_lo_latch = ppu_bus_read(n, a);
        break;
    }
    case 7: {
        uint16_t a = (uint16_t)(((p->ctrl & 0x10) ? 0x1000 : 0) + p->nt_latch * 16 + ((p->v >> 12) & 7) + 8);
        p->bg_hi_latch = ppu_bus_read(n, a);
        break;
    }
    case 0:
        inc_coarse_x(p);
        break;
    default:
        break;
    }
}

/* The sprite X down-counters are free running - disabling rendering does not
 * halt them - but the shifters they gate do stop during forced blank. */
static void sprite_counters_tick(PPU *p, bool render)
{
    for (int i = 0; i < 8; i++) {
        SpriteUnit *u = &p->sprites[i];
        if (u->x > 0) {
            u->x--;
        } else if (render) {
            u->shift_lo = (uint8_t)(u->shift_lo << 1);
            u->shift_hi = (uint8_t)(u->shift_hi << 1);
        }
    }
}

/* -------------------------------------------------------------- pixel out */

static void render_pixel(NES *n)
{
    PPU *p = &n->ppu;
    int x = p->dot - 1;
    int y = p->scanline;

    uint8_t bg = 0, bg_at = 0;
    if ((p->mask & 0x08) && (x >= 8 || (p->mask & 0x02))) {
        int bit = 15 - p->fine_x;
        bg = (uint8_t)((((p->bg_shift_hi >> bit) & 1) << 1) | ((p->bg_shift_lo >> bit) & 1));
        bg_at = (uint8_t)((((p->at_shift_hi >> bit) & 1) << 1) | ((p->at_shift_lo >> bit) & 1));
    }

    uint8_t sp = 0, sp_at = 0;
    bool sp_priority = false, sp_zero = false;
    if ((p->mask & 0x10) && (x >= 8 || (p->mask & 0x04))) {
        for (int i = 0; i < 8; i++) {
            SpriteUnit *u = &p->sprites[i];
            if (u->x != 0) continue;
            uint8_t c = (uint8_t)((((u->shift_hi >> 7) & 1) << 1) | ((u->shift_lo >> 7) & 1));
            if (c == 0) continue;
            sp = c;
            sp_at = (uint8_t)(u->attr & 3);
            sp_priority = (u->attr & 0x20) != 0;
            sp_zero = u->is_sprite0;
            break;
        }
    }

#ifdef PRISM_DEBUG
    if (getenv("PRISM_ROW") && y >= 0 && y <= 7 && x >= 14 && x <= 26)
        fprintf(stderr, "px y=%d x=%d bg=%d at=%d sp=%d v=%04X fx=%d\n",
                y, x, bg, bg_at, sp, p->v, p->fine_x);
#endif
    if (sp_zero && bg && sp && x != 255 && (p->mask & 0x18) == 0x18) {
#ifdef PRISM_DEBUG
        if (!(p->status & 0x40) && getenv("PRISM_S0"))
            fprintf(stderr, "sprite0 hit x=%d y=%d bg=%d sp=%d\n", x, y, bg, sp);
#endif
        p->status |= 0x40;
    }

    uint8_t pal;
    if (bg == 0 && sp == 0) {
        pal = 0;
    } else if (bg == 0) {
        pal = (uint8_t)(0x10 | (sp_at << 2) | sp);
    } else if (sp == 0) {
        pal = (uint8_t)((bg_at << 2) | bg);
    } else {
        pal = sp_priority ? (uint8_t)((bg_at << 2) | bg)
                          : (uint8_t)(0x10 | (sp_at << 2) | sp);
    }

    uint8_t idx = p->palette[pal_index(pal)];
    if (p->mask & 0x01) idx &= 0x30;
    uint32_t rgb = nes_palette_argb[idx & 0x3F];

    if (p->mask & 0xE0) {   /* colour emphasis */
        uint32_t r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
        double rf = 1.0, gf = 1.0, bf = 1.0;
        if (p->mask & 0x20) { gf *= 0.85; bf *= 0.85; }
        if (p->mask & 0x40) { rf *= 0.85; bf *= 0.85; }
        if (p->mask & 0x80) { rf *= 0.85; gf *= 0.85; }
        r = (uint32_t)(r * rf); g = (uint32_t)(g * gf); b = (uint32_t)(b * bf);
        rgb = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
    p->fb[y * NES_W + x] = rgb;
}

/* Rendering disabled: if the VRAM address happens to point into palette
 * space, the PPU emits that colour instead of the backdrop. */
static void render_pixel_blank(NES *n)
{
    PPU *p = &n->ppu;
    int x = p->dot - 1, y = p->scanline;
    uint8_t idx;
    if ((p->v & 0x3F00) == 0x3F00) idx = p->palette[pal_index(p->v)];
    else                           idx = p->palette[0];
    if (p->mask & 0x01) idx &= 0x30;
    p->fb[y * NES_W + x] = nes_palette_argb[idx & 0x3F];
}

/* ------------------------------------------------------------------ tick */

static void ppu_tick(NES *n)
{
    PPU *p = &n->ppu;

    /* Advance first, then process: after this call (scanline,dot) names the
     * dot that has just been executed. */
    if (++p->dot > 340) {
        p->dot = 0;
        if (++p->scanline > 261) {
            p->scanline = 0;
            p->frame++;
            p->odd_frame = !p->odd_frame;
            p->frame_ready = true;
        }
    }
    p->pclk++;
    ppu_decay_tick(p);
    if (p->warmup) p->warmup--;

    bool render = rendering_enabled(p);
    bool visible = p->scanline < 240;
    bool prerender = p->scanline == 261;

    /* Pending OAM corruption lands on the first dot of a rendering line. */
    if (render && p->dot == 0 && (visible || prerender) && p->oam_corrupt_pending) {
        p->oam_corrupt_pending = false;
        uint8_t *dst = &p->oam[p->oam_corrupt_row * 8];
        for (int i = 0; i < 8; i++) dst[i] = p->oam[i];
    }

    if (!render && visible && p->dot >= 1 && p->dot <= 256) {
        render_pixel_blank(n);
        sprite_counters_tick(p, false);
    }

    /* Odd-frame short pre-render line (dot 340 is skipped when rendering). */
    if (prerender && p->dot == 339 && p->odd_frame && render) {
        p->dot = 340;   /* consume the idle dot now so the line ends early */
    }

    if (p->scanline == 241 && p->dot == 1) {
        if (!p->suppress_vbl) {
            p->status |= 0x80;
            ppu_update_nmi(n);
        }
        p->suppress_vbl = false;
    }
    if (prerender && p->dot == 1) {
        p->status &= (uint8_t)~0xE0;
        p->suppress_vbl = false;
        ppu_update_nmi(n);
    }

    /* The shift registers advance from dot 2 onwards; dot 1 only reloads them.
     * Shifting on dot 1 as well puts the whole background one pixel right. */
    if (render && (visible || prerender)) {
        if ((p->dot >= 2 && p->dot <= 257) || (p->dot >= 322 && p->dot <= 337))
            bg_shift(p);
        if ((p->dot >= 1 && p->dot <= 256) || (p->dot >= 321 && p->dot <= 336)) {
            bg_fetch(n);
        } else if (p->dot == 337 || p->dot == 339) {
            p->nt_latch = ppu_bus_read(n, (uint16_t)(0x2000 | (p->v & 0x0FFF)));
        }

        if (visible && p->dot >= 1 && p->dot <= 256) {
            render_pixel(n);
            sprite_counters_tick(p, true);
        }

        if (p->dot >= 1 && p->dot <= 256) sprite_eval(n);


        if (p->dot >= 257 && p->dot <= 320) {
            p->oam_addr = 0;
            sprite_fetch(n);
        }

        if (p->dot == 256) inc_y(p);
        if (p->dot == 257) {
            p->v = (uint16_t)((p->v & 0x7BE0) | (p->t & 0x041F));   /* copy X */
            p->sprite_count_cur = p->sprite_count;
            p->sprite0_cur = p->sprite0_next;
        }
        if (prerender && p->dot >= 280 && p->dot <= 304)
            p->v = (uint16_t)((p->v & 0x041F) | (p->t & 0x7BE0));   /* copy Y */

        /* The X down-counters are loaded here. If rendering was off at this
         * dot they keep whatever they held - zero, after a full scanline of
         * counting down - so every sprite behaves as though X were 0. */
        if (p->dot == 339)
            for (int i = 0; i < 8; i++) p->sprites[i].x = p->sprites[i].x_latch;
    }
}

/* ------------------------------------------------------------------ init */

static void ppu_power_on(NES *n)
{
    PPU *p = &n->ppu;
    for (size_t i = 0; i < sizeof p->vram; i++) p->vram[i] = 0;
    for (int i = 0; i < 256; i++) p->oam[i] = 0;
    static const uint8_t pal_init[32] = {
        0x09,0x01,0x00,0x01,0x00,0x02,0x02,0x0D,0x08,0x10,0x08,0x24,0x00,0x00,0x04,0x2C,
        0x09,0x01,0x34,0x03,0x00,0x04,0x00,0x14,0x08,0x3A,0x00,0x02,0x00,0x20,0x2C,0x08,
    };
    for (int i = 0; i < 32; i++) p->palette[i] = pal_init[i];
    p->scanline = 0;
    p->dot = 0;
    p->status = 0;
    p->ctrl = p->mask = 0;
    p->v = p->t = 0;
    p->w = false;
    p->odd_frame = false;
    p->warmup = 29658 * 3;
    p->reset_flag = true;
}

static void ppu_reset(NES *n)
{
    PPU *p = &n->ppu;
    p->ctrl = 0;
    p->mask = 0;
    p->w = false;
    p->read_buffer = 0;
    p->odd_frame = false;
    p->warmup = 29658 * 3;
    p->reset_flag = true;
    p->scanline = 0;
    p->dot = 0;
}
