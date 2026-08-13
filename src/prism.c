/* PrismNES - core translation unit.
 *
 * Everything is compiled as one unit on purpose: the CPU's bus accesses call
 * straight into the PPU and APU tick functions millions of times a second and
 * we want all of that inlined without relying on LTO. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nes.h"

#include "mapper.c"
#include "ppu.c"
#include "apu.c"
#include "bus.c"
#include "cpu.c"

/* ------------------------------------------------------------ lifecycle */

void nes_power_on(NES *n)
{
    memset(n->ram, 0x00, sizeof n->ram);
    memset(&n->cpu, 0, sizeof n->cpu);
    memset(&n->dma, 0, sizeof n->dma);
    n->open_bus = 0;
    n->cycle = 0;
    n->ctrl_shift[0] = n->ctrl_shift[1] = 0;
    n->ctrl_strobe = false;

    mapper_reset(n);
    ppu_power_on(n);
    apu_power_on(n);

    n->cpu.a = n->cpu.x = n->cpu.y = 0;
    n->cpu.s = 0x00;
    n->cpu.p = FLAG_I | FLAG_U;
    n->cpu.pc = 0;
    cpu_reset_sequence(n);
}

void nes_reset(NES *n)
{
    ppu_reset(n);
    n->cpu.p |= FLAG_I;
    n->cpu.jammed = false;
    n->cpu.need_nmi = n->cpu.prev_need_nmi = false;
    n->cpu.run_irq = n->cpu.prev_run_irq = false;
    memset(&n->dma, 0, sizeof n->dma);
    apu_write(n, 0x4015, 0x00);
    cpu_reset_sequence(n);
}

/* ---------------------------------------------------------------- runner */

const uint32_t *nes_run_frame(NES *n)
{
    n->ppu.frame_ready = false;
    while (!n->ppu.frame_ready) cpu_step(n);
    return n->ppu.fb;
}

/* ----------------------------------------------------------- save states */

/* The NES struct is plain data apart from a handful of pointers, so a state is
 * the struct itself with every pointer rewritten as an offset. */
#define PRISM_STATE_MAGIC 0x314D5250u   /* "PRM1" */

typedef struct {
    uint32_t magic;
    uint32_t size;
    uint32_t prg_off[4];
    uint32_t chr_off[8];
} StateHeader;

size_t nes_state_size(void) { return sizeof(StateHeader) + sizeof(NES); }

bool nes_save_state(const NES *n, void *buf, size_t len)
{
    if (len < nes_state_size()) return false;
    StateHeader h;
    h.magic = PRISM_STATE_MAGIC;
    h.size = (uint32_t)sizeof(NES);
    for (int i = 0; i < 4; i++)
        h.prg_off[i] = n->cart.prg ? (uint32_t)(n->cart.prg_map[i] - n->cart.prg) : 0;
    for (int i = 0; i < 8; i++)
        h.chr_off[i] = n->cart.chr ? (uint32_t)(n->cart.chr_map[i] - n->cart.chr) : 0;
    memcpy(buf, &h, sizeof h);
    memcpy((uint8_t *)buf + sizeof h, n, sizeof *n);
    return true;
}

bool nes_load_state(NES *n, const void *buf, size_t len)
{
    StateHeader h;
    if (len < nes_state_size()) return false;
    memcpy(&h, buf, sizeof h);
    if (h.magic != PRISM_STATE_MAGIC || h.size != sizeof(NES)) return false;

    /* Keep the live cartridge and audio buffers; everything else is restored. */
    uint8_t *prg = n->cart.prg, *chr = n->cart.chr;
    uint32_t prg_size = n->cart.prg_size, chr_size = n->cart.chr_size;
    float *out = n->apu.out;
    uint32_t out_cap = n->apu.out_cap;
    double step = n->apu.sample_step;

    memcpy(n, (const uint8_t *)buf + sizeof h, sizeof *n);

    n->cart.prg = prg;
    n->cart.chr = chr;
    n->cart.prg_size = prg_size;
    n->cart.chr_size = chr_size;
    n->apu.out = out;
    n->apu.out_cap = out_cap;
    n->apu.out_len = 0;
    n->apu.sample_step = step;
    for (int i = 0; i < 4; i++) n->cart.prg_map[i] = prg + (h.prg_off[i] % (prg_size ? prg_size : 1));
    for (int i = 0; i < 8; i++) n->cart.chr_map[i] = chr + (h.chr_off[i] % (chr_size ? chr_size : 1));
    return true;
}

/* ------------------------------------------------------------- debug peek */

uint8_t nes_peek(NES *n, uint16_t a)
{
    if (a < 0x2000) return n->ram[a & 0x7FF];
    if (a >= 0x4020) {
        if (a >= 0x8000) return prg_read(n, a);
        if (a >= 0x6000 && n->cart.prg_ram_size)
            return n->cart.prg_ram[(a - 0x6000) & (n->cart.prg_ram_size - 1)];
    }
    if (a >= 0x2000 && a < 0x4000) {
        /* Registers have read side effects, so report the shadow state. */
        switch (a & 7) {
        case 2: return n->ppu.status;
        case 4: return n->ppu.oam[n->ppu.oam_addr];
        case 7: return n->ppu.read_buffer;
        default: return n->ppu.open_bus;
        }
    }
    return n->open_bus;
}

void nes_poke(NES *n, uint16_t a, uint8_t v)
{
    if (a < 0x2000) { n->ram[a & 0x7FF] = v; return; }
    if (a >= 0x6000 && a < 0x8000 && n->cart.prg_ram_size) {
        n->cart.prg_ram[(a - 0x6000) & (n->cart.prg_ram_size - 1)] = v;
        return;
    }
    if (a >= 0x8000) {
        /* Patch the mapped PRG bank directly - this is how cheats work. */
        uint8_t *bank = (uint8_t *)n->cart.prg_map[(a >> 13) & 3];
        if (bank) bank[a & 0x1FFF] = v;
        return;
    }
    bus_write(n, a, v);
}

/* ----------------------------------------------------------------- audio */

void nes_audio_init(NES *n, double sample_rate)
{
    free(n->apu.out);
    n->apu.out_cap = 65536;
    n->apu.out = (float *)calloc(n->apu.out_cap, sizeof(float));
    n->apu.out_len = 0;
    n->apu.sample_accum = 0.0;
    n->apu.sample_step = sample_rate > 0.0 ? (1789773.0 / sample_rate) : 0.0;
}

uint32_t nes_audio_read(NES *n, float *dst, uint32_t max)
{
    uint32_t count = n->apu.out_len < max ? n->apu.out_len : max;
    memcpy(dst, n->apu.out, count * sizeof(float));
    if (count < n->apu.out_len)
        memmove(n->apu.out, n->apu.out + count, (n->apu.out_len - count) * sizeof(float));
    n->apu.out_len -= count;
    return count;
}
