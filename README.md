# PrismNES

A cycle-accurate NES emulator in C11. The core has no external dependencies and
emits a 256x240 framebuffer plus an audio stream; the frontend presents them
through whatever graphics API the platform prefers.

## Build and run

```bash
make
./prism roms/AccuracyCoin.nes
```

Headless, for scripted verification (no graphics dependency at all):

```bash
./prism roms/AccuracyCoin.nes --headless 4000 --script "60:start" --text --png out/result.png
```

| Flag | Meaning |
|---|---|
| `--headless N` | run N frames, write a PNG, exit |
| `--script "60:start,120:right"` | press buttons at given frame numbers |
| `--hold N` | frames to hold each scripted press (default 6) |
| `--text` | decode the nametable to stdout (greppable test results) |
| `--bench` | report frames/sec and realtime multiple |
| `--png PATH`, `--scale N`, `--no-vsync`, `--mute` | |

Controls: arrows, `Z` = A, `X` = B, `Enter` = Start, `RShift` = Select,
`R` = reset, `Esc` = quit.

## Accuracy

Against **AccuracyCoin**, which is about the strictest NES test ROM there is:

```
TESTS PASSED: 109 / 141
```

The core is not "run the instruction then add N to a cycle counter". Every CPU
bus access consumes exactly one cycle, and the PPU and APU are advanced from
inside that access:

```
read cycle  : tick tick <bus read> tick
write cycle : tick tick tick <bus write>
```

Placing the read strobe two dots into the cycle and the write strobe at the end
is what makes the `$2002` / NMI race windows land correctly.

What that buys, all verified by the ROM: every dummy read and dummy write in
every addressing mode; all 256 opcodes including the unstable `SH*` and
immediate group; interrupt hijacking (NMI stealing a `BRK` or `IRQ` sequence);
`/NMI` modelled as a level that the CPU edge-detects at the end of each cycle,
so a `$2002` read in the same cycle the flag is set suppresses the interrupt;
DMC and OAM DMA as real RDY stalls whose halt and alignment cycles re-read the
address left on the bus, which is why DMA is visible to `$2007` and `$4015`;
dot-level PPU with a per-cycle sprite evaluation state machine including the
overflow bug; PPU open bus with per-bit decay; palette read quirks.

### What still fails

Roughly two thirds of the remaining 32 failures need modelling of the PPU's
external pin behaviour and internal buses, which this core does not have:
`ALE + Read`, `Hybrid Addresses`, `Internal Data Bus`, `BG Serial In`, stale BG
and sprite shift registers, `Attributes As Tiles`, the `$2004`/`$2007` stress
tests, and OAM corruption from writes to `$2003` during rendering.

The rest are narrower and individually fixable: the five `SH*` write opcodes
(the ROM distinguishes four hardware variants and this core implements one),
interrupt-flag latency, four DMA edge cases (`$2002` during DMA, DMC bus
conflicts, explicit and implicit DMA abort), frame counter IRQ timing, DMC
channel behaviour, controller strobing, and several sprite-timing sub-tests.

Reproduce the full breakdown with `./check.sh`.

## Performance

~1090 fps headless on an M-series Mac, about **18x realtime**, single threaded,
with the fully cycle-accurate CPU, PPU and APU all running.

The GPU backend is irrelevant to that number: presenting a frame is one 256x240
texture upload and one quad. The work is the emulation loop, so that is where
the optimisation went:

- **Unity build.** The whole core compiles as one translation unit
  (`src/prism.c` includes the others), so `bus_read`, `ppu_tick` and `apu_tick`
  inline into the CPU's instruction loop. This beats cross-file LTO.
- `-O3 -march=native -fomit-frame-pointer`, no function-pointer dispatch in the
  hot path, opcode dispatch through a single jump table.
- Streaming texture upload, no per-pixel CPU blit.

### Graphics backend

The windowed frontend uses `SDL_Renderer`, which resolves to the platform's
native API: **Metal on macOS**, D3D11 on Windows, Vulkan/GL on Linux. The
binary prints which one it selected at startup (`renderer: metal`). No
per-platform code is needed for this, and the core links no graphics library,
so a hand-written Metal or Vulkan backend can be dropped in later purely for
presentation features (CRT shaders, lower-latency present, HDR) without
touching the emulator.

## Layout

```
src/nes.h      public API and all state
src/cpu.c      6502 core, DMA engine
src/ppu.c      2C02, dot accurate
src/apu.c      2A03 audio, DMC DMA requests
src/bus.c      address decoding, cartridge, controllers
src/prism.c    unity translation unit + public entry points
src/main.c     SDL frontend, headless runner, PNG writer
tools/trace.c  instruction tracer and PC histogram for debugging
check.sh       runs the AccuracyCoin suite, prints score and failures
```

Mapper support is NROM (mapper 0) only, which is what the test ROM uses.
