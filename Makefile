CC := gcc
CFLAGS := -std=c11 -Wall -Wextra -Wpedantic -Iinclude -Icommon/include

COMMON_DIR := common

# CPU-independent bus/device code comes from the pico-emu-common submodule;
# only cpu6502.c and this repo's own tests are specific to this CPU.
COMMON_SRC := common/src/bus.c common/src/ram_device.c
SRC := src/cpu6502.c
TEST_SRC := test/test_cpu6502.c
BUILD_DIR := build
TEST_BIN := $(BUILD_DIR)/test_cpu6502

.PHONY: test clean

BDOS_TEST_BIN := $(BUILD_DIR)/test_bdos

test: $(TEST_BIN) $(BDOS_TEST_BIN)
	./$(TEST_BIN)
	./$(BDOS_TEST_BIN)

# firmware/bdos.c is #included by the test, which supplies the BIOS calls.
$(BDOS_TEST_BIN): test/test_bdos.c firmware/bdos.c firmware/bios.h
	@mkdir -p $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Ifirmware -o $@ $<

$(TEST_BIN): $(COMMON_SRC) $(SRC) $(TEST_SRC)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $^

clean:
	rm -rf $(BUILD_DIR)

# --- Real hardware firmware build ------------------------------------------
# Cross-compiled with arm-none-eabi-gcc, not the host $(CC) above - this is
# entirely separate from `make test`, which stays plain-host and needs none
# of this. Pulls in the pico-emu-board submodule (boot2/linker/crt0/clock
# init/vendored hardware_*/uart_console) for everything hardware-specific -
# the exact same submodule pico-emu-z80 uses, since none of it is CPU-
# specific. See that repo's own Makefile for the pattern this mirrors.
CROSS_CC := arm-none-eabi-gcc
CROSS_OBJCOPY := arm-none-eabi-objcopy
CRASM := crasm

# BDOS (below) is cl65-compiled from the real bdos.c, not hand-assembled -
# a different toolchain from crasm/the ARM cross-compiler above, needing
# its own CC65_HOME (lib/include/cfg data cl65 looks up relative to it).
CC65_HOME ?= $(HOME)/git/cc65
CL65 := CC65_HOME=$(CC65_HOME) $(CC65_HOME)/bin/cl65

BOARD_DIR := board
FW_BUILD_DIR := build/firmware

# Added to the Pico's die temperature on the status LCD. The internal sensor is
# uncalibrated; this board read about 10C low at 18.5C ambient (an estimate).
TEMP_OFFSET_C := 10

# Shown on the LCD and console at boot. At most 6 characters fit the LCD line.
FW_VERSION := 1.1

# -O2 matters a great deal here: the CPU core is an interpreter, so every
# emulated instruction pays for unoptimized code. The -fno-tree-... flag stops
# GCC turning the loops inside our own memset()/memcpy() (there is no libc)
# into calls to memset()/memcpy().
#CROSS_OPT := -O2 -fno-tree-loop-distribute-patterns
CROSS_OPT := -O2 -fno-tree-loop-distribute-patterns
# Disk link speed. disk_server.py on the Pi must be started with the same
# number (see disk_server.service); the boot message says if they disagree.
DISK_BAUD := 460800

CROSS_CFLAGS := -mcpu=cortex-m0plus -mthumb -std=c11 -Wall -Wextra -Wpedantic \
	$(CROSS_OPT) -ffreestanding -ffunction-sections -fdata-sections -DNDEBUG -DSTATUS_TEMP_OFFSET_C=$(TEMP_OFFSET_C) -DFW_VERSION=\"$(FW_VERSION)\" -DDISK_UART_BAUD_RATE=$(DISK_BAUD) \
	-DPICO_RP2040=1 -DPICO_CONFIG_HEADER=pico/our_config.h \
	-Iinclude -I$(FW_BUILD_DIR) -I$(BOARD_DIR)/include -I$(BOARD_DIR)/vendor/include -I$(COMMON_DIR)/include

FW_SRC := firmware/main.c \
	$(BOARD_DIR)/src/clock_init.c $(BOARD_DIR)/src/delay.c \
	$(BOARD_DIR)/src/uart_console.c $(BOARD_DIR)/src/timer_stub.c \
	$(BOARD_DIR)/src/assert_stub.c $(BOARD_DIR)/src/memset.c \
	$(BOARD_DIR)/src/lcd_i2c.c $(BOARD_DIR)/src/temp_sensor.c $(BOARD_DIR)/src/board_time.c \
	$(BOARD_DIR)/vendor/hardware_xosc/xosc.c $(BOARD_DIR)/vendor/hardware_pll/pll.c \
	$(BOARD_DIR)/vendor/hardware_gpio/gpio.c $(BOARD_DIR)/vendor/hardware_clocks/clocks.c \
	$(BOARD_DIR)/vendor/hardware_uart/uart.c $(BOARD_DIR)/vendor/hardware_i2c/i2c.c \
	$(COMMON_DIR)/src/bus.c $(COMMON_DIR)/src/ram_device.c $(COMMON_DIR)/src/console_uart.c \
	$(COMMON_DIR)/src/floppy_uart_device.c $(COMMON_DIR)/src/wallclock.c $(COMMON_DIR)/src/status_display.c \
	$(SRC)
FW_OBJ := $(patsubst %,$(FW_BUILD_DIR)/%.o,$(notdir $(FW_SRC)))

.PHONY: firmware

# Three separately assembled/compiled ROMs, same "distinct ROM chips"
# shape the Java project's own BIOS.asm/MONITOR.asm/bdos.c already use.
# bios.asm/monitor.asm are hand-assembled with crasm (Intel HEX only,
# never a flat binary, unlike z80-asm - needs hex_to_c.py to embed). bdos
# is the real bdos.c, cl65-compiled (same command line as the Java
# project's own modules/cpu/6502/src/main/c/Makefile) against bdos.cfg -
# verbatim from that project (its ZEROPAGE/ROM/WORKRAM layout is a frozen
# ABI monitor.asm's own DI_BOOT already hardcodes addresses against, not
# this port's to redesign - see bios_glue.s's own header for what IS
# ported/trimmed) - which produces a flat binary directly, needing
# bin_to_c.py (a different converter, raw bytes not Intel HEX) instead.
$(FW_BUILD_DIR)/bios_program.h: firmware/bios.asm firmware/hex_to_c.py
	@mkdir -p $(FW_BUILD_DIR)
	$(CRASM) firmware/bios.asm -o $(FW_BUILD_DIR)/bios.hex -s -x
	python3 firmware/hex_to_c.py $(FW_BUILD_DIR)/bios.hex bios_program $@

$(FW_BUILD_DIR)/bdos_program.h: firmware/bdos.c firmware/bios.h firmware/bdos_jumptable.s firmware/bios_glue.s firmware/bdos.cfg firmware/bin_to_c.py
	@mkdir -p $(FW_BUILD_DIR)
	$(CL65) -O -t none -I firmware -C firmware/bdos.cfg -m $(FW_BUILD_DIR)/bdos.map \
	    -o $(FW_BUILD_DIR)/bdos.bin firmware/bdos.c firmware/bdos_jumptable.s firmware/bios_glue.s
	python3 firmware/bin_to_c.py $(FW_BUILD_DIR)/bdos.bin 0xA000 bdos_program $@

$(FW_BUILD_DIR)/monitor_program.h: firmware/monitor.asm firmware/hex_to_c.py
	@mkdir -p $(FW_BUILD_DIR)
	$(CRASM) firmware/monitor.asm -o $(FW_BUILD_DIR)/monitor.hex -s -x
	python3 firmware/hex_to_c.py $(FW_BUILD_DIR)/monitor.hex monitor_program $@

# boot2: a tiny, separately-linked 256-byte image (see
# board/linker/pico_board.ld's comment on the real RP2040 boot sequence).
$(FW_BUILD_DIR)/boot2_w25q080.o: $(BOARD_DIR)/boot2/boot2_w25q080.S
	@mkdir -p $(FW_BUILD_DIR)
	$(CROSS_CC) -mcpu=cortex-m0plus -mthumb -I$(BOARD_DIR)/boot2 -I$(BOARD_DIR)/vendor/include -DPICO_RP2040=1 \
	    -DPICO_CONFIG_HEADER=pico/our_config.h -DPICO_FLASH_SPI_CLKDIV=2 -c -o $@ $<

$(FW_BUILD_DIR)/boot2.elf: $(FW_BUILD_DIR)/boot2_w25q080.o
	$(CROSS_CC) -mcpu=cortex-m0plus -mthumb -nostdlib -T$(BOARD_DIR)/boot2/boot_stage2.ld -o $@ $<

$(FW_BUILD_DIR)/boot2.bin: $(FW_BUILD_DIR)/boot2.elf
	$(CROSS_OBJCOPY) -O binary $< $@

$(FW_BUILD_DIR)/boot2_checksummed.S: $(FW_BUILD_DIR)/boot2.bin
	python3 $(BOARD_DIR)/boot2/pad_checksum -s 0xffffffff $< $@

$(FW_BUILD_DIR)/boot2_checksummed.o: $(FW_BUILD_DIR)/boot2_checksummed.S
	$(CROSS_CC) -mcpu=cortex-m0plus -mthumb -c -o $@ $<

$(FW_BUILD_DIR)/crt0.o: $(BOARD_DIR)/crt0.S
	@mkdir -p $(FW_BUILD_DIR)
	$(CROSS_CC) -mcpu=cortex-m0plus -mthumb -c -o $@ $<

# Every FW_SRC .c file, by basename, into FW_BUILD_DIR - mirrors how the
# host test build above keeps things flat, just cross-compiled.
vpath %.c firmware $(BOARD_DIR)/src $(BOARD_DIR)/vendor/hardware_xosc \
	$(BOARD_DIR)/vendor/hardware_pll $(BOARD_DIR)/vendor/hardware_gpio $(BOARD_DIR)/vendor/hardware_clocks \
	$(BOARD_DIR)/vendor/hardware_uart $(BOARD_DIR)/vendor/hardware_i2c $(COMMON_DIR)/src src

$(FW_BUILD_DIR)/main.c.o: main.c $(FW_BUILD_DIR)/bios_program.h $(FW_BUILD_DIR)/bdos_program.h $(FW_BUILD_DIR)/monitor_program.h Makefile
	$(CROSS_CC) $(CROSS_CFLAGS) -c -o $@ $<

$(FW_BUILD_DIR)/%.c.o: %.c Makefile
	@mkdir -p $(FW_BUILD_DIR)
	$(CROSS_CC) $(CROSS_CFLAGS) -c -o $@ $<

firmware: $(FW_BUILD_DIR)/firmware.uf2

# The emulator's inner loop runs from RAM (see pico_board.ld).
RAM_OBJ := $(FW_BUILD_DIR)/cpu6502.c.o $(FW_BUILD_DIR)/bus.c.o
$(RAM_OBJ): CROSS_CFLAGS += -fno-jump-tables

$(FW_BUILD_DIR)/%.ram.o: $(FW_BUILD_DIR)/%.c.o
	$(CROSS_OBJCOPY) --prefix-alloc-sections=.time_critical $< $@

FW_LINK_OBJ := $(filter-out $(RAM_OBJ),$(FW_OBJ)) $(RAM_OBJ:.c.o=.ram.o)

$(FW_BUILD_DIR)/firmware.elf: $(FW_LINK_OBJ) $(FW_BUILD_DIR)/crt0.o $(FW_BUILD_DIR)/boot2_checksummed.o
	$(CROSS_CC) -mcpu=cortex-m0plus -mthumb -nostdlib -Wl,--gc-sections \
	    -T$(BOARD_DIR)/linker/pico_board.ld -o $@ $^ -lgcc

$(FW_BUILD_DIR)/firmware.bin: $(FW_BUILD_DIR)/firmware.elf
	$(CROSS_OBJCOPY) -O binary $< $@

$(FW_BUILD_DIR)/firmware.uf2: $(FW_BUILD_DIR)/firmware.bin
	python3 $(BOARD_DIR)/tools/bin2uf2.py $< $@

# --- Deploy CP/M apps to the Raspberry Pi's disk image ---------------------
# `make deploy-apps` builds the apps (CCP.COM etc.) with cl65 from the Java
# project's 6502 Makefile, then runs deploy/deploy-apps.sh, which - only if
# an app's binary changed since the last deploy - pulls the Pi's live image,
# applies the changes with the Java CpmDiskTool, and uploads the result to
# the Pi's drop box (scp only). disk_server.py --incoming verifies it and
# swaps it in at the next SELECT. See deploy/deploy-apps.sh for config
# (copy deploy/deploy.conf.example to deploy/deploy.conf). Needs mvn/java and
# cl65. `make deploy-apps FORCE=1` redeploys everything.
SIMPLECPU_DIR ?= $(HOME)/git/simpleCPU
APP_C_DIR := $(SIMPLECPU_DIR)/modules/cpu/6502/src/main/c
# app binary basename:CP/M name
APP_LIST := ccp:CCP.COM edit:EDIT.COM hello:HELLO.COM graphics:GRAPHICS.COM rtest:RTEST.COM
FORCE ?= 0

.PHONY: apps deploy-apps

apps:
	$(MAKE) -C $(APP_C_DIR) CC65='CC65_HOME=$(CC65_HOME) $(CC65_HOME)/bin/cl65' \
	    $(foreach a,$(APP_LIST),$(word 1,$(subst :, ,$(a))).bin)

deploy-apps: apps
	SIMPLECPU_DIR=$(SIMPLECPU_DIR) deploy/deploy-apps.sh $(if $(filter 1,$(FORCE)),--force) \
	    $(foreach a,$(APP_LIST),$(word 2,$(subst :, ,$(a)))=$(APP_C_DIR)/$(word 1,$(subst :, ,$(a))).bin)
