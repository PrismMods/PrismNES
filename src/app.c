/* PrismNES - windowed application.
 *
 * Menu driven: load a ROM at runtime, import/export cartridge save RAM, take
 * save states, enter Game Genie codes, and inject and run arbitrary 6502 code
 * inside the emulated machine. */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/select.h>
#include <unistd.h>

#include <SDL.h>

#include "nes.h"
#include "menu.h"

typedef struct {
    NES     *nes;
    char     rom_path[1024];
    char     rom_name[256];
    bool     loaded;
    bool     paused;
    bool     step_one_frame;
    bool     muted;
    int      scale;

    SDL_Window   *win;
    SDL_Renderer *ren;
    SDL_Texture  *tex;
    SDL_AudioDeviceID audio;

    uint8_t *state_buf;
} App;

/* ------------------------------------------------------------- utilities */

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) { fclose(f); return NULL; }
    uint8_t *buf = malloc((size_t)n);
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *len = (size_t)n;
    return buf;
}

static bool write_file(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(data, 1, len, f) == len;
    fclose(f);
    return ok;
}

static void derive_path(const char *rom, const char *ext, char *out, size_t n)
{
    snprintf(out, n, "%s", rom);
    char *slash = strrchr(out, '/');
    char *dot = strrchr(out, '.');
    if (dot && (!slash || dot > slash)) *dot = 0;
    strncat(out, ext, n - strlen(out) - 1);
}

static void set_title(App *app)
{
    char buf[320];
    snprintf(buf, sizeof buf, "PrismNES%s%s%s",
             app->loaded ? " - " : "",
             app->loaded ? app->rom_name : "",
             app->paused ? " [paused]" : "");
    if (app->win) SDL_SetWindowTitle(app->win, buf);
}

/* ------------------------------------------------------------ rom loading */

static void battery_save(App *app)
{
    if (!app->loaded || !app->nes->cart.battery) return;
    char path[1024];
    derive_path(app->rom_path, ".sav", path, sizeof path);
    write_file(path, app->nes->cart.prg_ram, app->nes->cart.prg_ram_size);
}

static bool load_rom(App *app, const char *path)
{
    size_t len = 0;
    uint8_t *data = read_file(path, &len);
    if (!data) { prism_message("Cannot open ROM", path); return false; }

    battery_save(app);

    NES *fresh = calloc(1, sizeof(NES));
    const char *err = NULL;
    if (!nes_load_ines(fresh, data, len, &err)) {
        char body[512];
        snprintf(body, sizeof body, "%s\n\n%s", path, err ? err : "unknown error");
        prism_message("Unsupported ROM", body);
        nes_free(fresh);
        free(fresh);
        free(data);
        return false;
    }
    free(data);

    if (app->nes) { nes_free(app->nes); free(app->nes); }
    app->nes = fresh;
    nes_power_on(app->nes);

    snprintf(app->rom_path, sizeof app->rom_path, "%s", path);
    const char *base = strrchr(path, '/');
    snprintf(app->rom_name, sizeof app->rom_name, "%s", base ? base + 1 : path);

    /* Restore battery RAM if the cart has any. */
    if (app->nes->cart.battery) {
        char sav[1024];
        derive_path(path, ".sav", sav, sizeof sav);
        size_t slen = 0;
        uint8_t *sdata = read_file(sav, &slen);
        if (sdata) {
            size_t n = slen < app->nes->cart.prg_ram_size ? slen : app->nes->cart.prg_ram_size;
            memcpy(app->nes->cart.prg_ram, sdata, n);
            free(sdata);
        }
    }

    if (app->audio) nes_audio_init(app->nes, 48000);
    app->loaded = true;
    app->paused = false;
    set_title(app);
    printf("loaded %s (mapper %d, %uK PRG, %uK CHR%s)\n", app->rom_name,
           app->nes->cart.mapper, app->nes->cart.prg_size / 1024,
           app->nes->cart.chr_size / 1024,
           app->nes->cart.battery ? ", battery" : "");
    return true;
}

/* ------------------------------------------------------------ save states */

static void do_save_state(App *app, const char *path)
{
    if (!app->loaded) return;
    if (!nes_save_state(app->nes, app->state_buf, nes_state_size())) return;
    if (write_file(path, app->state_buf, nes_state_size()))
        printf("state saved: %s\n", path);
    else
        prism_message("Save state failed", path);
}

static void do_load_state(App *app, const char *path)
{
    if (!app->loaded) return;
    size_t len = 0;
    uint8_t *data = read_file(path, &len);
    if (!data) { prism_message("No state file", path); return; }
    if (!nes_load_state(app->nes, data, len))
        prism_message("Incompatible state", path);
    else
        printf("state loaded: %s\n", path);
    free(data);
}

/* ------------------------------------------------------------ game genie */

/* Game Genie codes are a 6-bit alphabet encoding an address, a value and, for
 * eight character codes, a compare value. */
static int gg_digit(char c)
{
    static const char *alphabet = "APZLGITYEOXUKSVN";
    const char *p = strchr(alphabet, (char)toupper((unsigned char)c));
    return p ? (int)(p - alphabet) : -1;
}

static bool gg_decode(const char *code, uint16_t *addr, uint8_t *value,
                      uint8_t *compare, bool *has_compare)
{
    int n[8], len = 0;
    for (const char *c = code; *c && len < 8; c++) {
        if (isspace((unsigned char)*c)) continue;
        int d = gg_digit(*c);
        if (d < 0) return false;
        n[len++] = d;
    }
    if (len != 6 && len != 8) return false;

    *addr = (uint16_t)(0x8000
          | ((n[3] & 7) << 12)
          | ((n[5] & 7) << 8) | ((n[4] & 8) << 8)
          | ((n[2] & 7) << 4) | ((n[1] & 8) << 4)
          |  (n[4] & 7)       |  (n[3] & 8));

    if (len == 6) {
        *value = (uint8_t)(((n[1] & 7) << 4) | ((n[0] & 8) << 4)
                         |  (n[0] & 7)       |  (n[5] & 8));
        *has_compare = false;
    } else {
        *value = (uint8_t)(((n[1] & 7) << 4) | ((n[0] & 8) << 4)
                         |  (n[0] & 7)       |  (n[7] & 8));
        *compare = (uint8_t)(((n[7] & 7) << 4) | ((n[6] & 8) << 4)
                           |  (n[6] & 7)       |  (n[5] & 8));
        *has_compare = true;
    }
    return true;
}

static void apply_game_genie(App *app, const char *code)
{
    uint16_t addr = 0;
    uint8_t value = 0, compare = 0;
    bool has_compare = false;
    if (!gg_decode(code, &addr, &value, &compare, &has_compare)) {
        prism_message("Bad Game Genie code",
                      "Codes are 6 or 8 characters from A P Z L G I T Y E O X U K S V N.");
        return;
    }
    char body[256];
    if (has_compare && nes_peek(app->nes, addr) != compare) {
        snprintf(body, sizeof body,
                 "%s -> $%04X = $%02X if $%02X\nCurrent value is $%02X, so the code did "
                 "not apply to the bank that is mapped right now.",
                 code, addr, value, compare, nes_peek(app->nes, addr));
        prism_message("Code not applied", body);
        return;
    }
    nes_poke(app->nes, addr, value);
    snprintf(body, sizeof body, "%s\n$%04X = $%02X", code, addr, value);
    prism_message("Game Genie code applied", body);
    printf("game genie %s -> $%04X = $%02X\n", code, addr, value);
}

/* --------------------------------------------------- arbitrary 6502 code */

/* Assembles nothing - the user supplies machine code as hex. The bytes are
 * written into RAM and then "called" by pushing a return address and pointing
 * the PC at them, so an RTS at the end hands control back to the game. */
static void exec_6502(App *app, const char *hex)
{
    if (!app->loaded) return;

    uint8_t code[256];
    int len = 0;
    const char *p = hex;
    while (*p && len < (int)sizeof code) {
        while (*p && !isxdigit((unsigned char)*p)) p++;
        if (!*p) break;
        char buf[3] = {0, 0, 0};
        buf[0] = *p++;
        if (isxdigit((unsigned char)*p)) buf[1] = *p++;
        code[len++] = (uint8_t)strtol(buf, NULL, 16);
    }
    if (len == 0) {
        prism_message("Nothing to run", "Enter machine code as hex, e.g. A9 FF 8D 00 03 60");
        return;
    }

    /* $0700 is stack- and zero-page-safe scratch on almost every game. */
    const uint16_t scratch = 0x0700;
    for (int i = 0; i < len; i++) nes_poke(app->nes, (uint16_t)(scratch + i), code[i]);
    if (code[len - 1] != 0x60) nes_poke(app->nes, (uint16_t)(scratch + len), 0x60);

    /* RTS pops the address and adds one, so push the resume point minus one. */
    uint16_t resume = (uint16_t)(app->nes->cpu.pc - 1);
    app->nes->ram[0x100 | app->nes->cpu.s] = (uint8_t)(resume >> 8);
    app->nes->cpu.s--;
    app->nes->ram[0x100 | app->nes->cpu.s] = (uint8_t)(resume & 0xFF);
    app->nes->cpu.s--;
    app->nes->cpu.pc = scratch;

    char body[256];
    snprintf(body, sizeof body, "%d byte%s written to $%04X and called.\nReturns to $%04X.",
             len, len == 1 ? "" : "s", scratch, (uint16_t)(resume + 1));
    prism_message("Running injected code", body);
    printf("injected %d bytes at $%04X, resume $%04X\n", len, scratch, (uint16_t)(resume + 1));
}

static void show_cpu_state(App *app)
{
    if (!app->loaded) { prism_message("No ROM", "Open a ROM first."); return; }
    CPU *c = &app->nes->cpu;
    char body[512];
    snprintf(body, sizeof body,
             "PC $%04X   A $%02X  X $%02X  Y $%02X\n"
             "SP $%02X    P $%02X  [%c%c%c%c%c%c]\n"
             "cycle %llu\n"
             "PPU scanline %d dot %d  frame %llu\n"
             "opcode at PC: %02X %02X %02X",
             c->pc, c->a, c->x, c->y, c->s, c->p,
             (c->p & FLAG_N) ? 'N' : '-', (c->p & FLAG_V) ? 'V' : '-',
             (c->p & FLAG_D) ? 'D' : '-', (c->p & FLAG_I) ? 'I' : '-',
             (c->p & FLAG_Z) ? 'Z' : '-', (c->p & FLAG_C) ? 'C' : '-',
             (unsigned long long)app->nes->cycle,
             app->nes->ppu.scanline, app->nes->ppu.dot,
             (unsigned long long)app->nes->ppu.frame,
             nes_peek(app->nes, c->pc), nes_peek(app->nes, (uint16_t)(c->pc + 1)),
             nes_peek(app->nes, (uint16_t)(c->pc + 2)));
    prism_message("CPU state", body);
}

/* --------------------------------------------------------- debug console */

/* Reads a line from the terminal that launched the app, if one is waiting.
 * Never blocks, so the emulator keeps running while you type. */
static bool console_line(char *out, size_t n)
{
    fd_set fds;
    struct timeval tv = {0, 0};
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    if (select(STDIN_FILENO + 1, &fds, NULL, NULL, &tv) <= 0) return false;
    if (!fgets(out, (int)n, stdin)) return false;
    out[strcspn(out, "\r\n")] = 0;
    return true;
}

static void console_exec(App *app, char *line, bool *running)
{
    char *cmd = strtok(line, " \t");
    if (!cmd) return;

    if (!strcmp(cmd, "q")) { *running = false; return; }
    if (!strcmp(cmd, "p")) {
        app->paused = !app->paused;
        set_title(app);
        printf("%s\n", app->paused ? "paused" : "running");
        return;
    }
    if (!app->loaded) { printf("no ROM loaded\n"); return; }

    if (!strcmp(cmd, "cpu")) {
        CPU *c = &app->nes->cpu;
        printf("PC:%04X A:%02X X:%02X Y:%02X SP:%02X P:%02X  cyc:%llu  ppu:%d,%d\n",
               c->pc, c->a, c->x, c->y, c->s, c->p,
               (unsigned long long)app->nes->cycle,
               app->nes->ppu.scanline, app->nes->ppu.dot);
        return;
    }
    if (!strcmp(cmd, "r")) {
        char *as = strtok(NULL, " \t"), *ls = strtok(NULL, " \t");
        if (!as) { printf("usage: r ADDR [LEN]\n"); return; }
        unsigned addr = (unsigned)strtol(as, NULL, 16);
        unsigned len = ls ? (unsigned)strtol(ls, NULL, 0) : 16;
        for (unsigned i = 0; i < len; i++) {
            if ((i & 15) == 0) printf("\n%04X:", (addr + i) & 0xFFFF);
            printf(" %02X", nes_peek(app->nes, (uint16_t)(addr + i)));
        }
        printf("\n");
        return;
    }
    if (!strcmp(cmd, "w")) {
        char *as = strtok(NULL, " \t");
        if (!as) { printf("usage: w ADDR BYTE [BYTE..]\n"); return; }
        unsigned addr = (unsigned)strtol(as, NULL, 16);
        int count = 0;
        for (char *t = strtok(NULL, " \t"); t; t = strtok(NULL, " \t")) {
            nes_poke(app->nes, (uint16_t)(addr + count), (uint8_t)strtol(t, NULL, 16));
            count++;
        }
        printf("wrote %d byte%s at $%04X\n", count, count == 1 ? "" : "s", addr);
        return;
    }
    if (!strcmp(cmd, "x")) {
        char *rest = strtok(NULL, "");
        if (rest) exec_6502(app, rest);
        return;
    }
    if (!strcmp(cmd, "gg")) {
        char *code = strtok(NULL, " \t");
        if (code) apply_game_genie(app, code);
        return;
    }
    printf("commands: r ADDR [LEN] | w ADDR B.. | x HEX | gg CODE | cpu | p | q\n");
}

/* ------------------------------------------------------------ menu events */

static void handle_menu(App *app, int cmd, bool *running)
{
    char path[1024], text[256];

    switch (cmd) {
    case MENU_QUIT: *running = false; break;

    case MENU_ABOUT:
        prism_message("PrismNES",
                      "A cycle-accurate NES emulator.\n\n"
                      "126/141 on AccuracyCoin; blargg official_only, all_instrs "
                      "and ppu_vbl_nmi fully passing.");
        break;

    case MENU_OPEN_ROM:
        if (prism_open_panel("Open NES ROM", "nes", path, sizeof path)) load_rom(app, path);
        break;

    case MENU_IMPORT_SAVE:
        if (!app->loaded) break;
        if (prism_open_panel("Import save RAM", "sav", path, sizeof path)) {
            size_t len = 0;
            uint8_t *data = read_file(path, &len);
            if (!data) { prism_message("Cannot read file", path); break; }
            size_t n = len < app->nes->cart.prg_ram_size ? len : app->nes->cart.prg_ram_size;
            memcpy(app->nes->cart.prg_ram, data, n);
            free(data);
            prism_message("Save RAM imported", path);
        }
        break;

    case MENU_EXPORT_SAVE:
        if (!app->loaded) break;
        snprintf(text, sizeof text, "%s.sav", app->rom_name);
        if (prism_save_panel("Export save RAM", text, path, sizeof path)) {
            if (write_file(path, app->nes->cart.prg_ram, app->nes->cart.prg_ram_size))
                prism_message("Save RAM exported", path);
            else
                prism_message("Export failed", path);
        }
        break;

    case MENU_SAVE_STATE:
        if (!app->loaded) break;
        derive_path(app->rom_path, ".state", path, sizeof path);
        do_save_state(app, path);
        break;

    case MENU_LOAD_STATE:
        if (!app->loaded) break;
        derive_path(app->rom_path, ".state", path, sizeof path);
        do_load_state(app, path);
        break;

    case MENU_SAVE_STATE_AS:
        if (!app->loaded) break;
        snprintf(text, sizeof text, "%s.state", app->rom_name);
        if (prism_save_panel("Save state as", text, path, sizeof path))
            do_save_state(app, path);
        break;

    case MENU_LOAD_STATE_FROM:
        if (!app->loaded) break;
        if (prism_open_panel("Load state from", "state", path, sizeof path))
            do_load_state(app, path);
        break;

    case MENU_PAUSE: app->paused = !app->paused; set_title(app); break;
    case MENU_FRAME_ADVANCE: app->paused = true; app->step_one_frame = true; set_title(app); break;
    case MENU_RESET: if (app->loaded) nes_reset(app->nes); break;
    case MENU_POWER: if (app->loaded) nes_power_on(app->nes); break;

    case MENU_MUTE:
        app->muted = !app->muted;
        if (app->audio) SDL_PauseAudioDevice(app->audio, app->muted);
        break;

    case MENU_CPU_STATE: show_cpu_state(app); break;

    case MENU_CONSOLE_HELP:
        prism_message("Console commands",
                      "Type in the terminal that launched PrismNES:\n\n"
                      "  r ADDR [LEN]      read memory\n"
                      "  w ADDR B [B..]    write bytes\n"
                      "  x HEXBYTES        inject and run 6502 code\n"
                      "  gg CODE           apply a Game Genie code\n"
                      "  cpu               show CPU state\n"
                      "  p                 pause / resume");
        break;

    case MENU_GAME_GENIE:
        if (!app->loaded) break;
        if (prism_text_prompt("Game Genie", "Enter a 6 or 8 character code:", text, sizeof text))
            apply_game_genie(app, text);
        break;

    case MENU_EXEC_CODE:
        if (!app->loaded) break;
        if (prism_text_prompt("Run 6502 code",
                              "Machine code as hex. It is written to $0700 and called;\n"
                              "end with RTS ($60) to return to the game.\n"
                              "Example: A9 30 8D 00 20 60",
                              text, sizeof text))
            exec_6502(app, text);
        break;

    case MENU_SCALE_1: case MENU_SCALE_2: case MENU_SCALE_3: case MENU_SCALE_4:
        app->scale = cmd - MENU_SCALE_1 + 1;
        SDL_SetWindowSize(app->win, NES_W * app->scale, NES_H * app->scale);
        break;

    default: break;
    }
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
    App app;
    memset(&app, 0, sizeof app);
    app.scale = 3;
    app.state_buf = malloc(nes_state_size());

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }

    app.win = SDL_CreateWindow("PrismNES", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                               NES_W * app.scale, NES_H * app.scale,
                               SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_RESIZABLE);
    app.ren = SDL_CreateRenderer(app.win, -1,
                                 SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    SDL_RendererInfo info;
    SDL_GetRendererInfo(app.ren, &info);
    printf("renderer: %s\n", info.name);
    SDL_RenderSetLogicalSize(app.ren, NES_W, NES_H);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
    app.tex = SDL_CreateTexture(app.ren, SDL_PIXELFORMAT_ARGB8888,
                                SDL_TEXTUREACCESS_STREAMING, NES_W, NES_H);

    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = 48000;
    want.format = AUDIO_F32SYS;
    want.channels = 1;
    want.samples = 1024;
    app.audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);

    Uint32 menu_event = SDL_RegisterEvents(1);
    prism_menu_init(menu_event);

    if (argc > 1) load_rom(&app, argv[1]);
    if (app.audio) SDL_PauseAudioDevice(app.audio, 0);

    static const SDL_Scancode keymap[8] = {
        SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_RSHIFT, SDL_SCANCODE_RETURN,
        SDL_SCANCODE_UP, SDL_SCANCODE_DOWN, SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT,
    };

    bool running = true;
    float audio_buf[8192];
    uint32_t blank[NES_W * NES_H];
    for (int i = 0; i < NES_W * NES_H; i++) blank[i] = 0xFF101010u;

    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = false;
            else if (e.type == menu_event) handle_menu(&app, (int)e.user.code, &running);
            else if (e.type == SDL_DROPFILE) { load_rom(&app, e.drop.file); SDL_free(e.drop.file); }
        }

        char line[512];
        if (console_line(line, sizeof line)) console_exec(&app, line, &running);

        const uint32_t *fb = blank;
        if (app.loaded && (!app.paused || app.step_one_frame)) {
            const Uint8 *ks = SDL_GetKeyboardState(NULL);
            uint8_t pad = 0;
            for (int i = 0; i < 8; i++) if (ks[keymap[i]]) pad |= (uint8_t)(1u << i);
            nes_set_buttons(app.nes, 0, pad);
            fb = nes_run_frame(app.nes);
            app.step_one_frame = false;

            if (app.audio && !app.muted) {
                uint32_t got = nes_audio_read(app.nes, audio_buf, 8192);
                if (SDL_GetQueuedAudioSize(app.audio) < 48000 * sizeof(float) / 4)
                    SDL_QueueAudio(app.audio, audio_buf, got * (uint32_t)sizeof(float));
            }
        } else if (app.loaded) {
            fb = app.nes->ppu.fb;
        }

        SDL_UpdateTexture(app.tex, NULL, fb, NES_W * (int)sizeof(uint32_t));
        SDL_RenderClear(app.ren);
        SDL_RenderCopy(app.ren, app.tex, NULL, NULL);
        SDL_RenderPresent(app.ren);
        if (app.paused && !app.step_one_frame) SDL_Delay(8);
    }

    battery_save(&app);
    if (app.audio) SDL_CloseAudioDevice(app.audio);
    SDL_DestroyTexture(app.tex);
    SDL_DestroyRenderer(app.ren);
    SDL_DestroyWindow(app.win);
    SDL_Quit();
    if (app.nes) { nes_free(app.nes); free(app.nes); }
    free(app.state_buf);
    return 0;
}
