/* PrismNES - frontend.
 *
 *   prism <rom.nes> [--scale N] [--no-vsync] [--mute]
 *   prism <rom.nes> --headless FRAMES [--png out.png] [--bench]
 *
 * The windowed path uses SDL_Renderer, which selects the platform's native
 * graphics API (Metal on macOS, D3D11 on Windows, Vulkan/GL on Linux). The
 * headless path has no graphics dependency at all and runs flat out.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nes.h"

#ifndef PRISM_NO_SDL
#include <SDL.h>
#endif

/* ------------------------------------------------------------- PNG output */

static uint32_t crc_table[256];
static void crc_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[i] = c;
    }
}
static uint32_t crc_update(uint32_t crc, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++) crc = crc_table[(crc ^ buf[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}
static void put_be32(FILE *f, uint32_t v)
{
    fputc((int)(v >> 24) & 0xFF, f); fputc((int)(v >> 16) & 0xFF, f);
    fputc((int)(v >> 8) & 0xFF, f);  fputc((int)v & 0xFF, f);
}
static void png_chunk(FILE *f, const char *type, const uint8_t *data, size_t len)
{
    put_be32(f, (uint32_t)len);
    uint32_t crc = crc_update(0xFFFFFFFFu, (const uint8_t *)type, 4);
    crc = crc_update(crc, data, len);
    fwrite(type, 1, 4, f);
    fwrite(data, 1, len, f);
    put_be32(f, crc ^ 0xFFFFFFFFu);
}

/* Writes a PNG using stored (uncompressed) deflate blocks - no zlib needed. */
static bool write_png(const char *path, const uint32_t *fb, int w, int h)
{
    crc_init();
    FILE *f = fopen(path, "wb");
    if (!f) return false;

    static const uint8_t sig[8] = {137,'P','N','G','\r','\n',26,'\n'};
    fwrite(sig, 1, 8, f);

    uint8_t ihdr[13];
    ihdr[0] = (uint8_t)(w >> 24); ihdr[1] = (uint8_t)(w >> 16);
    ihdr[2] = (uint8_t)(w >> 8);  ihdr[3] = (uint8_t)w;
    ihdr[4] = (uint8_t)(h >> 24); ihdr[5] = (uint8_t)(h >> 16);
    ihdr[6] = (uint8_t)(h >> 8);  ihdr[7] = (uint8_t)h;
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    png_chunk(f, "IHDR", ihdr, sizeof ihdr);

    size_t raw_len = (size_t)h * (1 + (size_t)w * 3);
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    size_t o = 0;
    for (int y = 0; y < h; y++) {
        raw[o++] = 0;
        for (int x = 0; x < w; x++) {
            uint32_t p = fb[y * w + x];
            raw[o++] = (uint8_t)(p >> 16);
            raw[o++] = (uint8_t)(p >> 8);
            raw[o++] = (uint8_t)p;
        }
    }

    size_t max_blocks = raw_len / 65535 + 2;
    uint8_t *z = (uint8_t *)malloc(raw_len + max_blocks * 5 + 6);
    size_t zo = 0;
    z[zo++] = 0x78; z[zo++] = 0x01;
    size_t pos = 0;
    while (pos < raw_len) {
        size_t block = raw_len - pos > 65535 ? 65535 : raw_len - pos;
        z[zo++] = (pos + block >= raw_len) ? 1 : 0;
        z[zo++] = (uint8_t)(block & 0xFF);
        z[zo++] = (uint8_t)(block >> 8);
        z[zo++] = (uint8_t)(~block & 0xFF);
        z[zo++] = (uint8_t)((~block >> 8) & 0xFF);
        memcpy(z + zo, raw + pos, block);
        zo += block;
        pos += block;
    }
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw_len; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
    uint32_t adler = (b << 16) | a;
    z[zo++] = (uint8_t)(adler >> 24); z[zo++] = (uint8_t)(adler >> 16);
    z[zo++] = (uint8_t)(adler >> 8);  z[zo++] = (uint8_t)adler;

    png_chunk(f, "IDAT", z, zo);
    png_chunk(f, "IEND", NULL, 0);

    free(raw); free(z); fclose(f);
    return true;
}

/* --------------------------------------------------------------- helpers */

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

/* Headless input script: "60:start,90:a,120:right" - the named button is held
 * for `hold` frames starting at that frame number. */
typedef struct { int frame; uint8_t mask; } ScriptEvent;

static uint8_t button_mask(const char *name)
{
    static const struct { const char *n; uint8_t m; } tbl[] = {
        {"a",0x01},{"b",0x02},{"select",0x04},{"start",0x08},
        {"up",0x10},{"down",0x20},{"left",0x40},{"right",0x80},{NULL,0}
    };
    for (int i = 0; tbl[i].n; i++) if (!strcmp(tbl[i].n, name)) return tbl[i].m;
    return 0;
}

static int parse_script(char *spec, ScriptEvent *ev, int max)
{
    int count = 0;
    for (char *tok = strtok(spec, ","); tok && count < max; tok = strtok(NULL, ",")) {
        char *colon = strchr(tok, ':');
        if (!colon) continue;
        *colon = 0;
        ev[count].frame = atoi(tok);
        ev[count].mask = button_mask(colon + 1);
        if (ev[count].mask) count++;
    }
    return count;
}

/* The test ROM's font is the alphabet "0-9 A-Z" starting at tile 0, so text can
 * be recovered from the nametable instead of screenshotting it. */
static char font_char(uint8_t t)
{
    if (t >= 0x80 && t <= 0xBF) t -= 0x80;      /* highlighted copy of the font */
    if (t <= 0x09) return (char)('0' + t);
    if (t <= 0x23) return (char)('A' + t - 0x0A);
    switch (t) {
    case 0x24: return ' ';
    case 0x28: return ':';
    case 0x29: return ',';
    case 0x33: return '/';
    case 0x35: return '$';
    case 0xFE: case 0xFF: return '#';
    default:   return '~';
    }
}

static void dump_nametable(const NES *n)
{
    for (int row = 0; row < 30; row++) {
        char line[33];
        for (int col = 0; col < 32; col++) line[col] = font_char(n->ppu.vram[row * 32 + col]);
        line[32] = 0;
        int e = 31;
        while (e >= 0 && line[e] == ' ') line[e--] = 0;
        if (line[0]) printf("%s\n", line);
    }
}

/* Prints every distinct screen the ROM draws, so transient diagnostics that
 * only appear for a few frames are still captured. */
static uint64_t nt_hash(const NES *n)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 960; i++) { h ^= n->ppu.vram[i]; h *= 1099511628211ull; }
    return h;
}

/* Battery-backed carts keep their work RAM in a .sav next to the ROM. */
static void sav_path_for(const char *rom, char *out, size_t n)
{
    snprintf(out, n, "%s", rom);
    char *dot = strrchr(out, '.');
    if (dot && !strchr(dot, '/')) *dot = 0;
    strncat(out, ".sav", n - strlen(out) - 1);
}

static void battery_load(NES *nes, const char *rom)
{
    if (!nes->cart.battery) return;
    char path[1024];
    sav_path_for(rom, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    size_t got = fread(nes->cart.prg_ram, 1, nes->cart.prg_ram_size, f);
    fclose(f);
    fprintf(stderr, "loaded %zu bytes of save RAM from %s\n", got, path);
}

static void battery_save(NES *nes, const char *rom)
{
    if (!nes->cart.battery) return;
    char path[1024];
    sav_path_for(rom, path, sizeof path);
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "cannot write %s\n", path); return; }
    fwrite(nes->cart.prg_ram, 1, nes->cart.prg_ram_size, f);
    fclose(f);
}

static double now_seconds(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    const char *rom_path = NULL, *png_path = "frame.png";
    int headless_frames = 0, scale = 3, hold = 6;
    bool vsync = true, mute = false, bench = false, dump_text = false;
    bool watch = false, raw_nt = false;
    const char *ram_spec = NULL;
    bool blargg = false;
    ScriptEvent script[64];
    int script_len = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--headless") && i + 1 < argc) headless_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--script") && i + 1 < argc)
            script_len = parse_script(argv[++i], script, 64);
        else if (!strcmp(argv[i], "--hold") && i + 1 < argc) hold = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--png") && i + 1 < argc)  png_path = argv[++i];
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) scale = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--no-vsync")) vsync = false;
        else if (!strcmp(argv[i], "--mute")) mute = true;
        else if (!strcmp(argv[i], "--bench")) bench = true;
        else if (!strcmp(argv[i], "--text")) dump_text = true;
        else if (!strcmp(argv[i], "--watch")) watch = true;
        else if (!strcmp(argv[i], "--raw")) raw_nt = true;
        else if (!strcmp(argv[i], "--ram") && i + 1 < argc) ram_spec = argv[++i];
        else if (!strcmp(argv[i], "--blargg")) blargg = true;
        else rom_path = argv[i];
    }
    if (!rom_path) {
        fprintf(stderr, "usage: prism <rom.nes> [--scale N] [--no-vsync] [--mute]\n"
                        "       prism <rom.nes> --headless FRAMES [--png out.png] [--bench]\n");
        return 1;
    }

    size_t len = 0;
    uint8_t *data = read_file(rom_path, &len);
    if (!data) { fprintf(stderr, "cannot read %s\n", rom_path); return 1; }

    NES *nes = (NES *)calloc(1, sizeof(NES));
    const char *err = NULL;
    if (!nes_load_ines(nes, data, len, &err)) {
        fprintf(stderr, "load failed: %s\n", err ? err : "unknown");
        return 1;
    }
    free(data);
    nes_power_on(nes);
    battery_load(nes, rom_path);

    if (headless_frames > 0) {
        if (blargg) {
            /* blargg's test ROMs report through cartridge RAM: $6000 holds the
             * status ($80 while running) and $6004 a zero terminated message. */
            const uint8_t *ram = nes->cart.prg_ram;
            int frame = 0;
            for (; frame < headless_frames; frame++) {
                nes_run_frame(nes);
                if (frame > 30 && ram[1] == 0xDE && ram[2] == 0xB0 && ram[3] == 0x61
                    && ram[0] != 0x80)
                    break;
            }
            printf("status $%02X after %d frames\n", ram[0], frame);
            printf("---\n");
            for (int k = 4; k < 0x2000 && ram[k]; k++) putchar(ram[k] ? ram[k] : ' ');
            printf("\n---\n");
            nes_free(nes);
            free(nes);
            return ram[0] == 0 ? 0 : 1;
        }

        double t0 = now_seconds();
        for (int i = 0; i < headless_frames; i++) {
            uint8_t pad = 0;
            for (int s = 0; s < script_len; s++)
                if (i >= script[s].frame && i < script[s].frame + hold) pad |= script[s].mask;
            nes_set_buttons(nes, 0, pad);
            nes_run_frame(nes);
            if (watch) {
                static uint64_t prev;
                uint64_t h = nt_hash(nes);
                if (h != prev) {
                    prev = h;
                    printf("===== frame %d =====\n", i);
                    dump_nametable(nes);
                }
            }
        }
        double dt = now_seconds() - t0;
        if (bench)
            printf("%d frames in %.3f s  =  %.1f fps  (%.1fx realtime)\n",
                   headless_frames, dt, headless_frames / dt, headless_frames / dt / 60.0988);
        if (ram_spec) {
            unsigned start = 0, count = 16;
            sscanf(ram_spec, "%x:%u", &start, &count);
            for (unsigned k = 0; k < count; k++) {
                if ((k & 15) == 0) printf("\n%04X:", start + k);
                printf(" %02X", nes->ram[(start + k) & 0x7FF]);
            }
            printf("\n");
        }
        if (dump_text) dump_nametable(nes);
        if (raw_nt) {
            for (int row = 0; row < 30; row++) {
                for (int col = 0; col < 32; col++) printf("%02X ", nes->ppu.vram[row * 32 + col]);
                printf("\n");
            }
        }
        if (!write_png(png_path, nes->ppu.fb, NES_W, NES_H)) {
            fprintf(stderr, "cannot write %s\n", png_path);
            return 1;
        }
        fprintf(stderr, "wrote %s after %d frames\n", png_path, headless_frames);
        nes_free(nes);
        free(nes);
        return 0;
    }

#ifdef PRISM_NO_SDL
    fprintf(stderr, "built without SDL; use --headless\n");
    return 1;
#else
    if (SDL_Init(SDL_INIT_VIDEO | (mute ? 0 : SDL_INIT_AUDIO)) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *win = SDL_CreateWindow("PrismNES",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        NES_W * scale, NES_H * scale, SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE);
    Uint32 rflags = SDL_RENDERER_ACCELERATED | (vsync ? SDL_RENDERER_PRESENTVSYNC : 0);
    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, rflags);
    SDL_RendererInfo info;
    SDL_GetRendererInfo(ren, &info);
    fprintf(stderr, "renderer: %s\n", info.name);

    SDL_RenderSetLogicalSize(ren, NES_W, NES_H);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                         SDL_TEXTUREACCESS_STREAMING, NES_W, NES_H);

    SDL_AudioDeviceID audio = 0;
    if (!mute) {
        SDL_AudioSpec want, have;
        SDL_zero(want);
        want.freq = 48000;
        want.format = AUDIO_F32SYS;
        want.channels = 1;
        want.samples = 1024;
        audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (audio) {
            nes_audio_init(nes, have.freq);
            SDL_PauseAudioDevice(audio, 0);
        }
    }

    static const SDL_Scancode keymap[8] = {
        SDL_SCANCODE_Z,      /* A      */
        SDL_SCANCODE_X,      /* B      */
        SDL_SCANCODE_RSHIFT, /* Select */
        SDL_SCANCODE_RETURN, /* Start  */
        SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
    };

    bool running = true;
    float audio_buf[8192];
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = false;
            if (e.type == SDL_KEYDOWN && !e.key.repeat) {
                if (e.key.keysym.scancode == SDL_SCANCODE_ESCAPE) running = false;
                if (e.key.keysym.scancode == SDL_SCANCODE_R) nes_reset(nes);
            }
        }
        const Uint8 *ks = SDL_GetKeyboardState(NULL);
        uint8_t pad = 0;
        for (int i = 0; i < 8; i++) if (ks[keymap[i]]) pad |= (uint8_t)(1u << i);
        nes_set_buttons(nes, 0, pad);

        const uint32_t *fb = nes_run_frame(nes);

        if (audio) {
            uint32_t got = nes_audio_read(nes, audio_buf, 8192);
            /* Drop audio if the device is falling behind rather than lag. */
            if (SDL_GetQueuedAudioSize(audio) < 48000 * sizeof(float) / 4)
                SDL_QueueAudio(audio, audio_buf, got * (uint32_t)sizeof(float));
        }

        SDL_UpdateTexture(tex, NULL, fb, NES_W * (int)sizeof(uint32_t));
        SDL_RenderClear(ren);
        SDL_RenderCopy(ren, tex, NULL, NULL);
        SDL_RenderPresent(ren);
    }

    battery_save(nes, rom_path);
    if (audio) SDL_CloseAudioDevice(audio);
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    nes_free(nes);
    free(nes);
    return 0;
#endif
}
