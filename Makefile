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

# ---------------------------------------------------------------- macOS app
APP        = dist/PrismNES.app
APP_BIN    = $(APP)/Contents/MacOS/PrismNES
APP_SRCS   = src/prism.c src/app.c src/macos_menu.m

app: $(APP_BIN)

$(APP_BIN): $(APP_SRCS) src/*.c src/*.h
	mkdir -p $(APP)/Contents/MacOS $(APP)/Contents/Resources
	$(CC) $(CFLAGS) $(SDL_CFLAGS) -o $@ $(APP_SRCS) \
	      $(SDL_LIBS) -framework Cocoa $(LDFLAGS)
	echo "$$PLIST_BODY" > $(APP)/Contents/Info.plist
	@echo "built $(APP)"

define PLIST_BODY
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>PrismNES</string>
<key>CFBundleDisplayName</key><string>PrismNES</string>
<key>CFBundleIdentifier</key><string>local.prismnes</string>
<key>CFBundleVersion</key><string>1.0</string>
<key>CFBundleShortVersionString</key><string>1.0</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleExecutable</key><string>PrismNES</string>
<key>NSHighResolutionCapable</key><true/>
<key>CFBundleDocumentTypes</key><array><dict>
  <key>CFBundleTypeName</key><string>NES ROM</string>
  <key>CFBundleTypeExtensions</key><array><string>nes</string></array>
  <key>CFBundleTypeRole</key><string>Viewer</string>
</dict></array>
</dict></plist>
endef
export PLIST_BODY

.PHONY: app
