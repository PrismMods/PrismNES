CC      ?= cc
WARN     = -Wall -Wextra -Wno-unused-parameter
OPT      = -O3 -march=native -fno-math-errno -fomit-frame-pointer
CFLAGS  += $(WARN) $(OPT) -std=c11 -Isrc
LDFLAGS +=

SDL_CFLAGS := $(shell sdl2-config --cflags 2>/dev/null)
SDL_LIBS   := $(shell sdl2-config --libs 2>/dev/null)

ifeq ($(strip $(SDL_LIBS)),)
  CFLAGS += -DPRISM_NO_SDL
endif

all: prism

# The core is one translation unit so the CPU/PPU/APU hot path inlines fully.
prism: src/prism.c src/main.c src/cpu.c src/ppu.c src/apu.c src/bus.c src/mapper.c src/nes.h
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -o $@ src/prism.c src/main.c $(SDL_LIBS) $(LDFLAGS)

# Portable build (no -march=native), still no external deps for headless.
headless: src/prism.c src/main.c
	$(CC) $(WARN) -O3 -std=c11 -Isrc -DPRISM_NO_SDL -o prism-headless src/prism.c src/main.c

test: prism
	./prism roms/AccuracyCoin.nes --headless 600 --png out/accuracycoin.png --bench

clean:
	rm -f prism prism-headless

.PHONY: all clean test headless
