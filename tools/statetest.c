/* Verifies a save state restores bit-identical emulation. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/prism.c"

int main(int argc, char **argv)
{
    if (argc < 2) return 1;
    FILE *f = fopen(argv[1], "rb");
    if (!f) return 1;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *rom = malloc((size_t)len);
    if (fread(rom, 1, (size_t)len, f) != (size_t)len) return 1;
    fclose(f);

    NES *n = calloc(1, sizeof(NES));
    const char *err;
    if (!nes_load_ines(n, rom, (size_t)len, &err)) { printf("load: %s\n", err); return 1; }
    nes_power_on(n);

    for (int i = 0; i < 120; i++) nes_run_frame(n);

    uint8_t *st = malloc(nes_state_size());
    nes_save_state(n, st, nes_state_size());

    static uint32_t expect[NES_W * NES_H];
    for (int i = 0; i < 40; i++) nes_run_frame(n);
    memcpy(expect, n->ppu.fb, sizeof expect);
    uint64_t expect_cycle = n->cycle;

    /* Run somewhere else entirely, then rewind. */
    for (int i = 0; i < 77; i++) nes_run_frame(n);
    nes_load_state(n, st, nes_state_size());
    for (int i = 0; i < 40; i++) nes_run_frame(n);

    bool fb_ok = memcmp(expect, n->ppu.fb, sizeof expect) == 0;
    bool cyc_ok = expect_cycle == n->cycle;
    printf("framebuffer %s, cycle count %s (%llu vs %llu)\n",
           fb_ok ? "identical" : "DIFFERS", cyc_ok ? "identical" : "DIFFERS",
           (unsigned long long)expect_cycle, (unsigned long long)n->cycle);
    return (fb_ok && cyc_ok) ? 0 : 1;
}
