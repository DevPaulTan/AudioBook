# Build inside WSL Ubuntu-22.04 (glibc matches the RG35XX stock firmware).
#   bash tools/build_ffmpeg.sh   (once: tiny static audio-only FFmpeg)
#   make pc / rg / dist          (dist/APPS -> SD card Roms/APPS)
SRC := src/main.c src/abs.c src/local.c src/dl.c src/player.c src/media.c src/sonic.c \
       src/net.c src/tls.c src/json.c src/img.c src/ui.c src/subs.c
HDR := $(wildcard src/*.h)
CFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-missing-field-initializers -std=gnu11 -D_REENTRANT
FF_LIBS := -lavformat -lavcodec -lswresample -lavutil
LIBS := -lSDL2 -lm -lpthread -ldl
RG_CC := aarch64-linux-gnu-gcc

.PHONY: all pc rg dist clean
all: pc rg
pc: build/pc/audiobooks
rg: build/rg/audiobooks

build/pc/audiobooks: $(SRC) $(HDR)
	@mkdir -p $(dir $@)
	gcc $(CFLAGS) -I/usr/include/SDL2 -Ithird_party/ffmpeg/pc/include -o $@ $(SRC) \
	    -Lthird_party/ffmpeg/pc/lib $(FF_LIBS) $(LIBS)

build/rg/audiobooks: $(SRC) $(HDR)
	@mkdir -p $(dir $@)
	$(RG_CC) $(CFLAGS) -DRG35XX -mcpu=cortex-a53 -I/usr/include/aarch64-linux-gnu -I/usr/include/SDL2 \
	    -Ithird_party/ffmpeg/rg/include -o $@ $(SRC) \
	    -Lthird_party/ffmpeg/rg/lib $(FF_LIBS) -L/usr/lib/aarch64-linux-gnu -Wl,-rpath-link,/usr/lib/aarch64-linux-gnu $(LIBS)
	aarch64-linux-gnu-strip $@

dist: rg
	@mkdir -p dist/APPS/Audiobooks
	cp build/rg/audiobooks dist/APPS/Audiobooks/
	cp package/Audiobooks.sh dist/APPS/
	cp package/README.txt dist/APPS/Audiobooks/
	cp -r package/licenses dist/APPS/Audiobooks/
	@echo "dist/APPS is ready to copy into the SD card's Roms/APPS folder"

clean:
	rm -rf build dist
