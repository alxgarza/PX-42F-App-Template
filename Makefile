# A PX-42F app or game. Change these two for your own:
NAME := HELLO# the file: build/HELLO.bin, shown in the menu as HELLO
KIND := APPS# GAMES or APPS: the folder it goes in, /BIN/GAMES or /BIN/APPS

# The simulator's key script (sim/sim.c): keys, waits in ms, shot:NAME.
SIM_SCRIPT := shot:start R0C0 500 shot:moved R2C0 300 shot:enter ON

PICO_TOOLCHAIN ?= $(HOME)/.pico-sdk/toolchain/15_2_Rel1
DRIVE ?= /Volumes/PX-42F

CC := $(PICO_TOOLCHAIN)/bin/arm-none-eabi-gcc
OBJCOPY := $(PICO_TOOLCHAIN)/bin/arm-none-eabi-objcopy
NM := $(PICO_TOOLCHAIN)/bin/arm-none-eabi-nm
SIZE := $(PICO_TOOLCHAIN)/bin/arm-none-eabi-size

SRC := $(wildcard src/*.c)
# Its icon in the menu: icon.txt, 32 lines of 32, '#' black (px42f/pxicon.py).
# Without one the menu draws the name's first letter in a frame.
ICON_C := $(if $(wildcard icon.txt),build/icon.c)
HEADERS := $(wildcard src/*.h) $(wildcard px42f/*.h)

# The firmware's: Cortex-M33, Thumb, floats in integer registers (softfp).
ARCH := -mcpu=cortex-m33 -mthumb -march=armv8-m.main+fp+dsp -mfloat-abi=softfp
CFLAGS := $(ARCH) -std=c11 -Os -Wall -Wextra -ffunction-sections -fdata-sections \
          -fno-unwind-tables -fno-asynchronous-unwind-tables -Ipx42f -Isrc
LDFLAGS := $(ARCH) -T px42f/app.ld -nostartfiles --specs=nano.specs --specs=nosys.specs \
           -Wl,--gc-sections -Wl,--orphan-handling=error -Wl,--no-warn-rwx-segments -Wl,-Map=build/$(NAME).map

.PHONY: all sim live install clean

all: build/$(NAME).bin

build/$(NAME).elf: $(SRC) $(ICON_C) px42f/runtime.c px42f/app.ld $(HEADERS) | build
	$(CC) $(CFLAGS) $(LDFLAGS) $(SRC) $(ICON_C) px42f/runtime.c -o $@
	$(SIZE) $@

build/$(NAME).bin: build/$(NAME).elf px42f/pxbin.py
	$(OBJCOPY) -O binary -j .image $< build/$(NAME).img
	$(NM) $< > build/$(NAME).sym
	python3 px42f/pxbin.py build/$(NAME).img build/$(NAME).sym $@

build/icon.c: icon.txt px42f/pxicon.py | build
	python3 px42f/pxicon.py $< $@

# The simulator: the same app code on the Mac. Screenshots in build/sim-out;
# the drive is a copy of sim/drive, in build/sim-drive.
build/sim: $(SRC) $(HEADERS) $(wildcard sim/*.c sim/*.h sim/fonts/*) | build
	cc -std=c11 -g -Wall -Wextra -fsanitize=address,undefined -Ipx42f -Isrc -Isim \
	   -DSIM_APP_DIR='"/BIN/$(KIND)/$(NAME)"' \
	   $(SRC) sim/*.c sim/fonts/*.c -o $@

sim: build/sim
	rm -rf build/sim-out build/sim-drive
	mkdir -p build/sim-drive && cp -R sim/drive/. build/sim-drive/
	build/sim build/sim-out build/sim-drive $(SIM_SCRIPT)

# The live simulator: the same build, in a web page with keys you can press.
# Its Restart button rebuilds the app and starts it again.
live: build/sim
	python3 sim/live.py build/sim sim/drive build/sim-drive "$(MAKE) build/sim"

# `make web`: the simulator in a web page (px42f/web.mk).
include px42f/web.mk

# Onto the calculator's drive: Settings -> USB Drive -> Connect to Computer.
install: build/$(NAME).bin
	@test -d "$(DRIVE)/BIN/$(KIND)" || { echo "$(DRIVE)/BIN/$(KIND) not found: connect the PX-42F as a USB drive"; exit 1; }
	cp build/$(NAME).bin "$(DRIVE)/BIN/$(KIND)/"
	@echo "Copied. Eject the drive: its icon is on the settings menu's home screen."

build:
	mkdir -p build

clean:
	rm -rf build
