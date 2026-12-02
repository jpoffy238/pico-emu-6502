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

test: $(TEST_BIN)
	./$(TEST_BIN)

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

BOARD_DIR := board
FW_BUILD_DIR := build/firmware

CROSS_CFLAGS := -mcpu=cortex-m0plus -mthumb -std=c11 -Wall -Wextra -Wpedantic \
	-ffreestanding -ffunction-sections -fdata-sections -DNDEBUG \
	-DPICO_RP2040=1 -DPICO_CONFIG_HEADER=pico/our_config.h \
	-Iinclude -I$(FW_BUILD_DIR) -I$(BOARD_DIR)/include -I$(BOARD_DIR)/vendor/include -I$(COMMON_DIR)/include

FW_SRC := firmware/main.c \
	$(BOARD_DIR)/src/clock_init.c $(BOARD_DIR)/src/delay.c \
	$(BOARD_DIR)/src/uart_console.c $(BOARD_DIR)/src/timer_stub.c \
	$(BOARD_DIR)/src/assert_stub.c $(BOARD_DIR)/src/memset.c \
	$(BOARD_DIR)/vendor/hardware_xosc/xosc.c $(BOARD_DIR)/vendor/hardware_pll/pll.c \
	$(BOARD_DIR)/vendor/hardware_gpio/gpio.c $(BOARD_DIR)/vendor/hardware_clocks/clocks.c \
	$(BOARD_DIR)/vendor/hardware_uart/uart.c \
	$(COMMON_DIR)/src/bus.c $(COMMON_DIR)/src/ram_device.c $(COMMON_DIR)/src/console_uart.c \
	$(COMMON_DIR)/src/floppy_uart_device.c \
	$(SRC)
FW_OBJ := $(patsubst %,$(FW_BUILD_DIR)/%.o,$(notdir $(FW_SRC)))

.PHONY: firmware

# Three separately assembled ROMs, same "distinct ROM chips" shape the Java
# project's own BIOS.asm/MONITOR.asm/bdos.c already use - crasm only emits
# Intel HEX (never a flat binary, unlike z80-asm), so each needs converting
# via hex_to_c.py (see that script's own comment) before it can be embedded.
$(FW_BUILD_DIR)/bios_program.h: firmware/bios.asm firmware/hex_to_c.py
	@mkdir -p $(FW_BUILD_DIR)
	$(CRASM) firmware/bios.asm -o $(FW_BUILD_DIR)/bios.hex -s -x
	python3 firmware/hex_to_c.py $(FW_BUILD_DIR)/bios.hex bios_program $@

$(FW_BUILD_DIR)/bdos_stub_program.h: firmware/bdos_stub.asm firmware/hex_to_c.py
	@mkdir -p $(FW_BUILD_DIR)
	$(CRASM) firmware/bdos_stub.asm -o $(FW_BUILD_DIR)/bdos_stub.hex -s -x
	python3 firmware/hex_to_c.py $(FW_BUILD_DIR)/bdos_stub.hex bdos_stub_program $@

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
	$(BOARD_DIR)/vendor/hardware_uart $(COMMON_DIR)/src src

$(FW_BUILD_DIR)/main.c.o: main.c $(FW_BUILD_DIR)/bios_program.h $(FW_BUILD_DIR)/bdos_stub_program.h $(FW_BUILD_DIR)/monitor_program.h
	$(CROSS_CC) $(CROSS_CFLAGS) -c -o $@ $<

$(FW_BUILD_DIR)/%.c.o: %.c
	@mkdir -p $(FW_BUILD_DIR)
	$(CROSS_CC) $(CROSS_CFLAGS) -c -o $@ $<

firmware: $(FW_BUILD_DIR)/firmware.uf2

$(FW_BUILD_DIR)/firmware.elf: $(FW_OBJ) $(FW_BUILD_DIR)/crt0.o $(FW_BUILD_DIR)/boot2_checksummed.o
	$(CROSS_CC) -mcpu=cortex-m0plus -mthumb -nostdlib -Wl,--gc-sections \
	    -T$(BOARD_DIR)/linker/pico_board.ld -o $@ $^ -lgcc

$(FW_BUILD_DIR)/firmware.bin: $(FW_BUILD_DIR)/firmware.elf
	$(CROSS_OBJCOPY) -O binary $< $@

$(FW_BUILD_DIR)/firmware.uf2: $(FW_BUILD_DIR)/firmware.bin
	python3 $(BOARD_DIR)/tools/bin2uf2.py $< $@
