/* PrismNES - APU (2A03), including DMC DMA request generation */

static const uint8_t length_table[32] = {
    10,254, 20,  2, 40,  4, 80,  6, 160,  8, 60, 10, 14, 12, 26, 14,
    12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30,
};

static const uint8_t duty_table[4][8] = {
    {0,1,0,0,0,0,0,0},
    {0,1,1,0,0,0,0,0},
    {0,1,1,1,1,0,0,0},
    {1,0,0,1,1,1,1,1},
};

static const uint16_t noise_period_ntsc[16] = {
    4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068,
};

static const uint16_t dmc_period_ntsc[16] = {
    428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54,
};

static const uint8_t tri_sequence[32] = {
    15,14,13,12,11,10,9,8,7,6,5,4,3,2,1,0,
    0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
};

/* --------------------------------------------------------------- helpers */

static void apu_update_irq(NES *n)
{
    if (n->apu.frame_irq) n->cpu.irq_lines |= IRQ_APU_FRAME;
    else                  n->cpu.irq_lines &= (uint8_t)~IRQ_APU_FRAME;
    if (n->apu.dmc.irq_flag) n->cpu.irq_lines |= IRQ_APU_DMC;
    else                     n->cpu.irq_lines &= (uint8_t)~IRQ_APU_DMC;
}

static void pulse_sweep_update(Pulse *p)
{
    uint16_t period = p->timer_period;
    uint16_t delta = (uint16_t)(period >> p->sweep_shift);
    uint16_t target;
    if (p->sweep_negate) {
        target = (uint16_t)(period - delta - (p->channel == 0 ? 1 : 0));
        if (delta + (p->channel == 0 ? 1 : 0) > period) target = 0;
    } else {
        target = (uint16_t)(period + delta);
    }
    p->sweep_mute = (period < 8) || (target > 0x7FF);
    p->sweep_target = target;
}

static void clock_envelope_pulse(Pulse *p)
{
    if (p->env_start) {
        p->env_start = false;
        p->env_decay = 15;
        p->env_divider = p->env_volume;
    } else if (p->env_divider == 0) {
        p->env_divider = p->env_volume;
        if (p->env_decay) p->env_decay--;
        else if (p->env_loop) p->env_decay = 15;
    } else {
        p->env_divider--;
    }
}

static void clock_envelope_noise(Noise *p)
{
    if (p->env_start) {
        p->env_start = false;
        p->env_decay = 15;
        p->env_divider = p->env_volume;
    } else if (p->env_divider == 0) {
        p->env_divider = p->env_volume;
        if (p->env_decay) p->env_decay--;
        else if (p->env_loop) p->env_decay = 15;
    } else {
        p->env_divider--;
    }
}

static void apu_quarter_frame(APU *a)
{
    clock_envelope_pulse(&a->pulse[0]);
    clock_envelope_pulse(&a->pulse[1]);
    clock_envelope_noise(&a->noise);
    if (a->tri.linear_reload_flag) a->tri.linear_counter = a->tri.linear_reload;
    else if (a->tri.linear_counter) a->tri.linear_counter--;
    if (!a->tri.halt) a->tri.linear_reload_flag = false;
}

static void apu_half_frame(APU *a)
{
    for (int i = 0; i < 2; i++) {
        Pulse *p = &a->pulse[i];
        if (!p->halt && p->length) p->length--;
        pulse_sweep_update(p);
        if (p->sweep_divider == 0 && p->sweep_enable && p->sweep_shift && !p->sweep_mute) {
            p->timer_period = p->sweep_target;
            pulse_sweep_update(p);
        }
        if (p->sweep_divider == 0 || p->sweep_reload) {
            p->sweep_divider = p->sweep_period;
            p->sweep_reload = false;
        } else {
            p->sweep_divider--;
        }
    }
    if (!a->tri.halt && a->tri.length) a->tri.length--;
    if (!a->noise.halt && a->noise.length) a->noise.length--;
}

/* ------------------------------------------------------------- DMC / DMA */

static void dmc_start_sample(DMC *d)
{
    d->cur_addr = d->sample_addr;
    d->bytes_left = d->sample_len;
}

/* A fetch started by writing $4015 does not halt the CPU straight away: the
 * request is picked up two APU cycles later. A fetch triggered by the sample
 * buffer emptying during playback halts as soon as the next read comes along. */
static void dmc_request_dma(NES *n, uint8_t delay)
{
    if (n->apu.dmc.buffer_full || n->apu.dmc.bytes_left == 0) return;
    if (n->dma.dmc_running || n->dma.dmc_delay) return;
    if (delay) { n->dma.dmc_delay = delay; return; }
    n->dma.dmc_running = true;
    n->dma.need_halt = true;
    n->dma.need_dummy_read = true;
}

static void dmc_delay_tick(NES *n)
{
    if (n->dma.dmc_delay && --n->dma.dmc_delay == 0) {
        if (n->apu.dmc.bytes_left && !n->apu.dmc.buffer_full) {
            n->dma.dmc_running = true;
            n->dma.need_halt = true;
            n->dma.need_dummy_read = true;
        }
    }
}

/* Called by the DMA engine once the fetched byte is on the bus. */
static void dmc_fill_buffer(NES *n, uint8_t v)
{
    DMC *d = &n->apu.dmc;
    d->buffer = v;
    d->buffer_full = true;
    d->cur_addr = (uint16_t)(d->cur_addr == 0xFFFF ? 0x8000 : d->cur_addr + 1);
    if (--d->bytes_left == 0) {
        if (d->loop) dmc_start_sample(d);
        else if (d->irq_enable) { d->irq_flag = true; apu_update_irq(n); }
    }
}

static void dmc_clock(NES *n)
{
    DMC *d = &n->apu.dmc;
    if (d->bits_left == 0) {
        d->bits_left = 8;
        if (d->buffer_full) {
            d->silence = false;
            d->shift = d->buffer;
            d->buffer_full = false;
            dmc_request_dma(n, 0);
        } else {
            d->silence = true;
        }
    }
    if (!d->silence) {
        if (d->shift & 1) { if (d->output <= 125) d->output += 2; }
        else              { if (d->output >= 2)   d->output -= 2; }
    }
    d->shift >>= 1;
    d->bits_left--;
}

/* ---------------------------------------------------------------- output */

static float apu_mix(APU *a)
{
    uint8_t p0 = 0, p1 = 0, tri = 0, noi = 0;

    if (a->pulse[0].length && !a->pulse[0].sweep_mute && a->pulse[0].timer_period >= 8)
        if (duty_table[a->pulse[0].duty][a->pulse[0].duty_pos])
            p0 = a->pulse[0].env_const ? a->pulse[0].env_volume : a->pulse[0].env_decay;
    if (a->pulse[1].length && !a->pulse[1].sweep_mute && a->pulse[1].timer_period >= 8)
        if (duty_table[a->pulse[1].duty][a->pulse[1].duty_pos])
            p1 = a->pulse[1].env_const ? a->pulse[1].env_volume : a->pulse[1].env_decay;
    if (a->tri.length && a->tri.linear_counter)
        tri = tri_sequence[a->tri.seq_pos];
    if (a->noise.length && !(a->noise.shift & 1))
        noi = a->noise.env_const ? a->noise.env_volume : a->noise.env_decay;

    float pulse_out = 0.0f;
    if (p0 + p1) pulse_out = 95.88f / (8128.0f / (float)(p0 + p1) + 100.0f);
    float tnd = 0.0f;
    float denom = (float)tri / 8227.0f + (float)noi / 12241.0f + (float)a->dmc.output / 22638.0f;
    if (denom > 0.0f) tnd = 159.79f / (1.0f / denom + 100.0f);
    return pulse_out + tnd;
}

static void apu_sample(NES *n)
{
    APU *a = &n->apu;
    if (!a->out || a->sample_step <= 0.0) return;
    a->sample_accum += 1.0;
    if (a->sample_accum < a->sample_step) return;
    a->sample_accum -= a->sample_step;

    float s = apu_mix(a);
    /* two high-pass poles + one low-pass, matching the NES analog path */
    float hp = s - a->hp1;
    a->hp1 += 0.000487f * hp;
    float hp2 = hp - a->hp2;
    a->hp2 += 0.0000218f * hp2;
    a->lp += 0.815686f * (hp2 - a->lp);

    if (a->out_len < a->out_cap) a->out[a->out_len++] = a->lp * 2.0f;
}

/* ------------------------------------------------------------------ tick */

static void apu_frame_counter_tick(NES *n)
{
    APU *a = &n->apu;

    if (a->frame_reset_delay > 0) {
        if (--a->frame_reset_delay == 0) {
            a->frame_counter = 0;
            if (a->frame_mode) { apu_quarter_frame(a); apu_half_frame(a); }
        }
    }

    a->frame_counter++;
    uint32_t c = a->frame_counter;

    if (a->frame_mode == 0) {
        switch (c) {
        case 7457:  apu_quarter_frame(a); break;
        case 14913: apu_quarter_frame(a); apu_half_frame(a); break;
        case 22371: apu_quarter_frame(a); break;
        case 29828: if (!a->frame_irq_inhibit) { a->frame_irq = true; apu_update_irq(n); } break;
        case 29829: apu_quarter_frame(a); apu_half_frame(a);
                    if (!a->frame_irq_inhibit) { a->frame_irq = true; apu_update_irq(n); }
                    break;
        case 29830: if (!a->frame_irq_inhibit) { a->frame_irq = true; apu_update_irq(n); }
                    a->frame_counter = 0;
                    break;
        default: break;
        }
    } else {
        switch (c) {
        case 7457:  apu_quarter_frame(a); break;
        case 14913: apu_quarter_frame(a); apu_half_frame(a); break;
        case 22371: apu_quarter_frame(a); break;
        case 37281: apu_quarter_frame(a); apu_half_frame(a); break;
        case 37282: a->frame_counter = 0; break;
        default: break;
        }
    }
}

static void apu_tick(NES *n)
{
    APU *a = &n->apu;
    a->cycle++;
    a->even_cycle = !a->even_cycle;

    if (a->frame_irq_clear_pending && (n->cycle & 1) != 0) {
        a->frame_irq_clear_pending = false;
        a->frame_irq = false;
        apu_update_irq(n);
    }

    dmc_delay_tick(n);
    apu_frame_counter_tick(n);

    /* Triangle clocks at the CPU rate. */
    if (a->tri.timer == 0) {
        a->tri.timer = a->tri.timer_period;
        if (a->tri.length && a->tri.linear_counter && a->tri.timer_period >= 2)
            a->tri.seq_pos = (uint8_t)((a->tri.seq_pos + 1) & 31);
    } else {
        a->tri.timer--;
    }

    /* Pulses and noise clock every other CPU cycle. */
    if (a->even_cycle) {
        for (int i = 0; i < 2; i++) {
            Pulse *p = &a->pulse[i];
            if (p->timer == 0) {
                p->timer = p->timer_period;
                p->duty_pos = (uint8_t)((p->duty_pos + 1) & 7);
            } else {
                p->timer--;
            }
        }
        Noise *nz = &a->noise;
        if (nz->timer == 0) {
            nz->timer = nz->timer_period;
            uint16_t fb = (uint16_t)((nz->shift & 1) ^ ((nz->shift >> (nz->mode ? 6 : 1)) & 1));
            nz->shift = (uint16_t)((nz->shift >> 1) | (fb << 14));
        } else {
            nz->timer--;
        }
    }

    /* DMC timer runs at the CPU rate. */
    if (a->dmc.timer == 0) {
        a->dmc.timer = a->dmc.timer_period;
        dmc_clock(n);
    } else {
        a->dmc.timer--;
    }

    apu_sample(n);
}

/* ------------------------------------------------------------- registers */

static uint8_t apu_read_status(NES *n)
{
    APU *a = &n->apu;
    uint8_t r = 0;
    if (a->pulse[0].length) r |= 0x01;
    if (a->pulse[1].length) r |= 0x02;
    if (a->tri.length)      r |= 0x04;
    if (a->noise.length)    r |= 0x08;
    if (a->dmc.bytes_left)  r |= 0x10;
    if (a->frame_irq)       r |= 0x40;
    if (a->dmc.irq_flag)    r |= 0x80;
    /* The flag is not cleared by the read itself - the clear lands on the
     * next get cycle, so a double read can still see it set. */
    a->frame_irq_clear_pending = true;
    return r;
}

static void apu_write(NES *n, uint16_t addr, uint8_t v)
{
    APU *a = &n->apu;
    switch (addr) {
    case 0x4000: case 0x4004: {
        Pulse *p = &a->pulse[(addr >> 2) & 1];
        p->duty = (uint8_t)(v >> 6);
        p->halt = p->env_loop = (v & 0x20) != 0;
        p->env_const = (v & 0x10) != 0;
        p->env_volume = (uint8_t)(v & 0x0F);
        break;
    }
    case 0x4001: case 0x4005: {
        Pulse *p = &a->pulse[(addr >> 2) & 1];
        p->sweep_enable = (v & 0x80) != 0;
        p->sweep_period = (uint8_t)((v >> 4) & 7);
        p->sweep_negate = (v & 0x08) != 0;
        p->sweep_shift = (uint8_t)(v & 7);
        p->sweep_reload = true;
        pulse_sweep_update(p);
        break;
    }
    case 0x4002: case 0x4006: {
        Pulse *p = &a->pulse[(addr >> 2) & 1];
        p->timer_period = (uint16_t)((p->timer_period & 0x700) | v);
        pulse_sweep_update(p);
        break;
    }
    case 0x4003: case 0x4007: {
        Pulse *p = &a->pulse[(addr >> 2) & 1];
        p->timer_period = (uint16_t)((p->timer_period & 0x0FF) | ((v & 7) << 8));
        if (p->enabled) p->length = length_table[v >> 3];
        p->duty_pos = 0;
        p->env_start = true;
        pulse_sweep_update(p);
        break;
    }
    case 0x4008:
        a->tri.halt = (v & 0x80) != 0;
        a->tri.linear_reload = (uint8_t)(v & 0x7F);
        break;
    case 0x400A:
        a->tri.timer_period = (uint16_t)((a->tri.timer_period & 0x700) | v);
        break;
    case 0x400B:
        a->tri.timer_period = (uint16_t)((a->tri.timer_period & 0x0FF) | ((v & 7) << 8));
        if (a->tri.enabled) a->tri.length = length_table[v >> 3];
        a->tri.linear_reload_flag = true;
        break;
    case 0x400C:
        a->noise.halt = a->noise.env_loop = (v & 0x20) != 0;
        a->noise.env_const = (v & 0x10) != 0;
        a->noise.env_volume = (uint8_t)(v & 0x0F);
        break;
    case 0x400E:
        a->noise.mode = (v & 0x80) != 0;
        a->noise.timer_period = (uint16_t)(noise_period_ntsc[v & 0x0F] - 1);
        break;
    case 0x400F:
        if (a->noise.enabled) a->noise.length = length_table[v >> 3];
        a->noise.env_start = true;
        break;
    case 0x4010:
        a->dmc.irq_enable = (v & 0x80) != 0;
        a->dmc.loop = (v & 0x40) != 0;
        a->dmc.timer_period = (uint16_t)(dmc_period_ntsc[v & 0x0F] - 1);
        if (!a->dmc.irq_enable) { a->dmc.irq_flag = false; apu_update_irq(n); }
        break;
    case 0x4011:
        a->dmc.output = (uint8_t)(v & 0x7F);
        break;
    case 0x4012:
        a->dmc.sample_addr = (uint16_t)(0xC000 + v * 64);
        break;
    case 0x4013:
        a->dmc.sample_len = (uint16_t)(v * 16 + 1);
        break;
    case 0x4015: {
        a->pulse[0].enabled = (v & 0x01) != 0; if (!a->pulse[0].enabled) a->pulse[0].length = 0;
        a->pulse[1].enabled = (v & 0x02) != 0; if (!a->pulse[1].enabled) a->pulse[1].length = 0;
        a->tri.enabled      = (v & 0x04) != 0; if (!a->tri.enabled)      a->tri.length = 0;
        a->noise.enabled    = (v & 0x08) != 0; if (!a->noise.enabled)    a->noise.length = 0;

        a->dmc.irq_flag = false;
        if (v & 0x10) {
            if (a->dmc.bytes_left == 0) {
                dmc_start_sample(&a->dmc);
                dmc_request_dma(n, 3);
            }
        } else {
            a->dmc.bytes_left = 0;
            /* Clearing the enable bit while a fetch is queued aborts it. */
            /* Aborting a fetch behaves differently depending on how far the
             * request had got. Still waiting on the load delay: nothing
             * happens at all. Already holding RDY low: the CPU still loses the
             * halt cycle even though no byte is fetched. */
            if (n->dma.dmc_delay > 2) {
                /* The request had not reached the bus yet: nothing happens. */
                n->dma.dmc_delay = 0;
            } else if (n->dma.dmc_delay >= 1) {
                /* RDY is about to go low - the CPU still loses the halt cycle. */
                n->dma.dmc_delay = 0;
                n->dma.dmc_running = false;
                n->dma.need_dummy_read = false;
                n->dma.need_halt = true;
            } else if (n->dma.dmc_running) {
                /* Already halted: every cycle but the fetch itself still runs. */
                n->dma.dmc_abort = true;
            }
        }
        a->dmc.enabled = (v & 0x10) != 0;
        apu_update_irq(n);
        break;
    }
    case 0x4017:
        a->frame_mode = (uint8_t)((v >> 7) & 1);
        a->frame_irq_inhibit = (v & 0x40) != 0;
        if (a->frame_irq_inhibit) { a->frame_irq = false; apu_update_irq(n); }
        /* The reset takes effect 3 or 4 CPU cycles later depending on phase. */
        a->frame_reset_delay = a->even_cycle ? 3 : 4;
        break;
    default:
        break;
    }
}

static void apu_power_on(NES *n)
{
    APU *a = &n->apu;
    float *out = a->out; uint32_t cap = a->out_cap; double step = a->sample_step;
    for (size_t i = 0; i < sizeof *a; i++) ((uint8_t *)a)[i] = 0;
    a->out = out; a->out_cap = cap; a->sample_step = step;
    a->pulse[0].channel = 0;
    a->pulse[1].channel = 1;
    a->noise.shift = 1;
    a->noise.timer_period = (uint16_t)(noise_period_ntsc[0] - 1);
    a->dmc.timer_period = (uint16_t)(dmc_period_ntsc[0] - 1);
    a->dmc.sample_addr = 0xC000;
    a->dmc.sample_len = 1;
    a->frame_irq_inhibit = false;
}
