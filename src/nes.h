/* PrismNES - cycle-accurate NES emulator core
 *
 * The core has zero external dependencies. It produces a 256x240 ARGB
 * framebuffer and a stream of mono audio samples; a frontend is responsible
 * for presenting them.
 *
 * Timing model (NTSC): one CPU cycle == three PPU dots. Every CPU bus access
 * consumes exactly one CPU cycle, and the PPU/APU are advanced from inside the
 * access so that sub-cycle ordering matches hardware:
 *
 *   read cycle  : tick, tick, <bus read>, tick
 *   write cycle : tick, tick, tick, <bus write>
 *
 * That places the read strobe two dots into the cycle and the write strobe at
 * the end of it, which is what the $2002 / NMI race windows depend on.
 */
#ifndef PRISM_NES_H
#define PRISM_NES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NES_W 256
#define NES_H 240

typedef struct NES NES;

/* ------------------------------------------------------------------ cart */

enum { MIRROR_HORIZONTAL, MIRROR_VERTICAL, MIRROR_SINGLE0, MIRROR_SINGLE1, MIRROR_FOUR };

typedef struct {
    uint8_t *prg;
    uint8_t *chr;
    uint32_t prg_size;
    uint32_t chr_size;
    uint8_t  prg_ram[0x8000];
    uint32_t prg_ram_size;
    bool     chr_is_ram;
    bool     battery;
    int      mirroring;
    int      mapper;

    /* Resolved banking: four 8K PRG windows, eight 1K CHR windows. */
    const uint8_t *prg_map[4];
    uint8_t       *chr_map[8];

    /* MMC1 */
    uint8_t  shift, shift_count, ctrl, chr0, chr1, prgbank;
    uint64_t last_write_cycle;

    /* MMC3 */
    uint8_t  bank_select, banks[8], prg_ram_protect;
    uint8_t  irq_latch, irq_counter;
    bool     irq_reload, irq_enable;
    bool     a12_state;
    uint64_t a12_fall_pclk;
} Cart;

/* ------------------------------------------------------------------- cpu */

enum { FLAG_C = 0x01, FLAG_Z = 0x02, FLAG_I = 0x04, FLAG_D = 0x08,
       FLAG_B = 0x10, FLAG_U = 0x20, FLAG_V = 0x40, FLAG_N = 0x80 };

typedef struct {
    uint8_t  a, x, y, s, p;
    uint16_t pc;

    /* Interrupt lines. `need_nmi` is set on the rising edge of the PPU's NMI
     * output; `prev_*` hold the value sampled at the end of the previous
     * cycle, which is what the instruction boundary check must use. */
    bool     nmi_line;      /* current level of the PPU /NMI output */
    bool     need_nmi;      /* edge latched, awaiting service */
    bool     prev_need_nmi;
    bool     run_irq;
    bool     prev_run_irq;
    bool     irq_sample;    /* IRQ level latched at phi2, before the access lands */
    uint8_t  irq_lines;     /* bit mask of IRQ sources, see IRQ_* */

    bool     jammed;
} CPU;

enum { IRQ_APU_FRAME = 0x01, IRQ_APU_DMC = 0x02, IRQ_EXTERNAL = 0x04 };

/* ------------------------------------------------------------------- ppu */

typedef struct {
    /* Sprite output unit. `x` is the live down-counter; `x_latch` holds the
     * value fetched from secondary OAM, which is only copied into the counter
     * at dot 339 and only while rendering is enabled. */
    uint8_t shift_lo, shift_hi, attr, x, x_latch;
    bool    is_sprite0;
} SpriteUnit;

typedef struct {
    /* Loopy registers */
    uint16_t v, t;
    uint8_t  fine_x;
    bool     w;

    uint8_t  ctrl, mask, status;
    uint8_t  oam_addr;
    uint8_t  read_buffer;

    uint8_t  open_bus;
    uint32_t open_bus_decay[8];   /* per-bit decay timer, in PPU dots */

    uint8_t  oam[256];
    uint8_t  sec_oam[32];
    uint8_t  palette[32];
    uint8_t  vram[2048];

    /* Timing */
    int      scanline;            /* 0..261, 261 == pre-render */
    int      dot;                 /* 0..340 */
    uint64_t frame;
    uint64_t pclk;                /* total dots since power on */
    bool     odd_frame;
    bool     suppress_vbl;        /* $2002 read one dot before the flag set */

    /* Background pipeline */
    uint8_t  nt_latch, at_latch, bg_lo_latch, bg_hi_latch;
    uint16_t bg_shift_lo, bg_shift_hi;
    uint16_t at_shift_lo, at_shift_hi;

    /* Sprite evaluation state machine */
    uint8_t  oam_latch;           /* value read from primary OAM on odd dots */
    uint8_t  eval_addr;           /* running OAM index used by evaluation */
    uint8_t  eval_n, eval_m;      /* sprite index / byte index */
    uint8_t  sec_oam_idx;
    uint8_t  eval_state;
    uint8_t  sprite_count;        /* sprites found for the *next* scanline */
    uint8_t  sprite_count_cur;    /* sprites active on the current scanline */
    bool     sprite0_next, sprite0_cur;
    SpriteUnit sprites[8];

    /* NMI output level (/NMI is asserted when vblank && ctrl bit 7) */
    bool     nmi_out;

    /* Writes to $2000/$2001/$2005/$2006 are ignored until the PPU warms up */
    uint32_t warmup;
    bool     reset_flag;

    /* Turning rendering off mid-scanline seeds an OAM corruption that only
     * lands once rendering resumes, at dot 0 of a rendering scanline. */
    bool     oam_corrupt_pending;
    uint8_t  oam_corrupt_row;

    uint32_t fb[NES_W * NES_H];
    bool     frame_ready;
} PPU;

/* ------------------------------------------------------------------- apu */

typedef struct {
    bool     enabled;
    uint8_t  length;
    bool     halt;

    /* envelope */
    bool     env_start, env_loop, env_const;
    uint8_t  env_divider, env_decay, env_volume;

    /* timer */
    uint16_t timer_period, timer;
    uint8_t  duty, duty_pos;

    /* sweep (pulse only) */
    bool     sweep_enable, sweep_negate, sweep_reload;
    uint8_t  sweep_period, sweep_divider, sweep_shift;
    uint16_t sweep_target;
    bool     sweep_mute;
    int      channel;             /* 0 = pulse1, 1 = pulse2 */
} Pulse;

typedef struct {
    bool     enabled;
    uint8_t  length;
    bool     halt;
    uint16_t timer_period, timer;
    uint8_t  linear_counter, linear_reload;
    bool     linear_reload_flag;
    uint8_t  seq_pos;
} Triangle;

typedef struct {
    bool     enabled;
    uint8_t  length;
    bool     halt;
    bool     env_start, env_loop, env_const;
    uint8_t  env_divider, env_decay, env_volume;
    uint16_t timer_period, timer;
    uint16_t shift;
    bool     mode;
} Noise;

typedef struct {
    bool     enabled;
    bool     irq_enable, irq_flag;
    bool     loop;
    uint16_t timer_period, timer;
    uint16_t sample_addr, sample_len;
    uint16_t cur_addr;
    uint16_t bytes_left;
    uint8_t  shift, bits_left;
    uint8_t  output;
    bool     buffer_full;
    uint8_t  buffer;
    bool     silence;
} DMC;

typedef struct {
    Pulse    pulse[2];
    Triangle tri;
    Noise    noise;
    DMC      dmc;

    uint32_t frame_counter;       /* in APU (half CPU) steps, tracked in CPU cycles */
    uint8_t  frame_mode;          /* 0 = 4-step, 1 = 5-step */
    bool     frame_irq_inhibit;
    bool     frame_irq;
    bool     frame_irq_clear_pending;
    int32_t  frame_reset_delay;
    uint8_t  frame_reset_value;

    uint64_t cycle;               /* CPU cycles since reset */
    bool     even_cycle;

    /* audio out */
    float   *out;
    uint32_t out_len, out_cap;
    double   sample_accum, sample_step;
    float    hp1, hp2, lp;
} APU;

/* ------------------------------------------------------------------- dma */

typedef struct {
    bool     need_halt;           /* CPU must stop on next read cycle */
    bool     need_dummy_read;     /* DMC alignment dummy read pending */
    bool     dmc_running;
    bool     oam_running;
    uint8_t  oam_page;
    bool     ran;                 /* a DMA stole the cycle just performed */
    uint8_t  dmc_delay;           /* CPU cycles until a requested DMC fetch halts */
    bool     dmc_abort;           /* fetch cancelled, but its bus cycles still run */
} DMA;

/* ------------------------------------------------------------------- nes */

struct NES {
    CPU  cpu;
    PPU  ppu;
    APU  apu;
    DMA  dma;
    Cart cart;

    uint8_t  ram[2048];
    uint8_t  open_bus;            /* last value driven on the CPU data bus */
    uint64_t cycle;               /* CPU cycles since power on */

    /* controllers */
    uint8_t  ctrl_state[2];       /* live button state, bit0 = A .. bit7 = Right */
    uint8_t  ctrl_shift[2];
    bool     ctrl_strobe;

    bool     open_bus_writes_ram; /* debug */
};

/* --------------------------------------------------------------- public */

bool nes_load_ines(NES *n, const uint8_t *data, size_t len, const char **err);
void nes_free(NES *n);
void nes_power_on(NES *n);
void nes_reset(NES *n);

/* Run until the PPU completes a frame. Returns the framebuffer. */
const uint32_t *nes_run_frame(NES *n);

void nes_set_buttons(NES *n, int pad, uint8_t state);

/* Save states. The blob is self contained apart from the ROM itself. */
size_t nes_state_size(void);
bool   nes_save_state(const NES *n, void *buf, size_t len);
bool   nes_load_state(NES *n, const void *buf, size_t len);

/* Debug access that does not disturb emulation timing. */
uint8_t nes_peek(NES *n, uint16_t addr);
void    nes_poke(NES *n, uint16_t addr, uint8_t value);

/* Audio: the core appends float samples at `rate` Hz into an internal ring. */
void  nes_audio_init(NES *n, double sample_rate);
uint32_t nes_audio_read(NES *n, float *dst, uint32_t max);

extern const uint32_t nes_palette_argb[64];

#endif /* PRISM_NES_H */
