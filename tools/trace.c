/* PrismNES debug tracer.
 *
 *   trace <rom> <frames-before-trace> <instructions> [script]
 *
 * Includes the core directly so it can reach the static internals. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/prism.c"

static uint8_t peek(NES *n, uint16_t a)
{
    /* Non-intrusive read for disassembly: only RAM and PRG. */
    if (a < 0x2000) return n->ram[a & 0x7FF];
    if (a >= 0x8000) {
        uint32_t off = (uint32_t)(a - 0x8000);
        if (n->cart.prg_size == 0x4000) off &= 0x3FFF;
        else if (n->cart.prg_size) off %= n->cart.prg_size;
        return n->cart.prg[off];
    }
    if (a >= 0x6000) return n->cart.prg_ram[a - 0x6000];
    if (getenv("PRISM_NT")) {
        for (int row = 0; row < 30; row++) {
            for (int col = 0; col < 32; col++)
                printf("%02X ", n->ppu.vram[row * 32 + col]);
            printf("\n");
        }
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: trace <rom> <frames> <instrs> [script]\n"); return 1; }
    const char *path = argv[1];
    int frames = atoi(argv[2]);
    long instrs = atol(argv[3]);

    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc((size_t)len);
    if (fread(buf, 1, (size_t)len, f) != (size_t)len) return 1;
    fclose(f);

    NES *n = calloc(1, sizeof(NES));
    const char *err;
    if (!nes_load_ines(n, buf, (size_t)len, &err)) { fprintf(stderr, "%s\n", err); return 1; }
    nes_power_on(n);

    int start_frame = (argc > 4) ? atoi(argv[4]) : 60;
    for (int i = 0; i < frames; i++) {
        nes_set_buttons(n, 0, (i >= start_frame && i < start_frame + 6) ? 0x08 : 0x00);
        nes_run_frame(n);
    }

    /* Optional: stop at a PC and dump the instructions that led there. */
    int stop_pc = (argc > 5) ? (int)strtol(argv[5], NULL, 16) : -1;
    enum { RING = 400 };
    static char ring[RING][128];
    long ring_n = 0;

    static uint32_t hits[65536];
    long printed = 0;
    for (long i = 0; i < instrs; i++) {
        hits[n->cpu.pc]++;
        char line[128];
        snprintf(line, sizeof line,
                 "%04X  %02X %02X %02X   A:%02X X:%02X Y:%02X P:%02X SP:%02X  "
                 "CYC:%llu  PPU:%3d,%3d",
                 n->cpu.pc, peek(n, n->cpu.pc), peek(n, (uint16_t)(n->cpu.pc + 1)),
                 peek(n, (uint16_t)(n->cpu.pc + 2)),
                 n->cpu.a, n->cpu.x, n->cpu.y, n->cpu.p, n->cpu.s,
                 (unsigned long long)n->cycle, n->ppu.scanline, n->ppu.dot);
        if (stop_pc >= 0) {
            memcpy(ring[ring_n % RING], line, sizeof line);
            ring_n++;
            if (n->cpu.pc == stop_pc) {
                long start = ring_n > RING ? ring_n - RING : 0;
                for (long k = start; k < ring_n; k++) puts(ring[k % RING]);
                printf("--- reached %04X ---\n", stop_pc);
                return 0;
            }
        } else if (printed < 40 && (n->cpu.pc == 0x0600 || n->cpu.pc == 0x0700)) {
            uint8_t s = n->cpu.s;
            printf("%s  vector-entry: pushedP=%02X retPC=%02X%02X  [0600]=%02X %02X %02X"
                   "  [0700]=%02X %02X %02X\n", line,
                   n->ram[0x100 + (uint8_t)(s + 1)],
                   n->ram[0x100 + (uint8_t)(s + 3)], n->ram[0x100 + (uint8_t)(s + 2)],
                   n->ram[0x600], n->ram[0x601], n->ram[0x602],
                   n->ram[0x700], n->ram[0x701], n->ram[0x702]);
            printed++;
        }
        cpu_step(n);
    }

    printf("\n--- hottest PCs ---\n");
    for (int pass = 0; pass < 16; pass++) {
        uint32_t best = 0; int bestpc = -1;
        for (int a = 0; a < 65536; a++) if (hits[a] > best) { best = hits[a]; bestpc = a; }
        if (bestpc < 0 || best == 0) break;
        printf("%04X  %8u   %02X %02X %02X\n", bestpc, best,
               peek(n, (uint16_t)bestpc), peek(n, (uint16_t)(bestpc + 1)),
               peek(n, (uint16_t)(bestpc + 2)));
        hits[bestpc] = 0;
    }

    if (getenv("PRISM_NT")) {
        for (int row = 0; row < 30; row++) {
            for (int col = 0; col < 32; col++)
                printf("%02X ", n->ppu.vram[row * 32 + col]);
            printf("\n");
        }
    }
    return 0;
}
