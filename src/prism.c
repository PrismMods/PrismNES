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
