/* Real-hardware smoke test: boot on an actual Pico, bring up clk_sys/
 * UART0/UART1, then run the real 6502 core (cpu6502.c) against the Java
 * project's own MONITOR.asm (copied verbatim - see that file's own
 * header) running on this port's bios.asm (real console I/O via
 * ConsoleUart; real disk I/O via a register-mapped FloppyUartDevice
 * wired to UART1, talking to disk_server.py on the Raspberry Pi;
 * VIDEO_INIT/GOTOXY are real too, via VT100 escapes out the same UART -
 * see bios.asm's own header, no video hardware exists on this port)
 * and the real bdos.c (cl65-compiled, see the firmware Makefile - real
 * CP/M directory scan/file read, so B actually finds and loads CCP.COM
 * now). Nothing here is host-testable - that's the whole reason
 * pico-emu-board/pico-emu-common's own logic is split out into pieces
 * that ARE, with this file being the one place that wires real hardware
 * to them. */
#include "board.h"
#include "hardware/gpio.h"
#include "uart_console.h"

#include "cpu6502.h"
#include "pico_emu/bus.h"
#include "pico_emu/console_uart.h"
#include "pico_emu/floppy_uart_device.h"
#include "pico_emu/ram_device.h"

#include "bios_program.h"
#include "bdos_program.h"
#include "monitor_program.h"

#define RAM_SIZE 0x10000
static uint8_t ram_backing[RAM_SIZE];

/* Matches bios.asm's own CONSOLE_STATUS/CONSOLE_DATA and FD_STATUS/
 * FD_TRACK/FD_SECTOR/FD_DATA/FD_DRIVE EQU values - keep in sync if
 * either side changes. The 6502 has no separate I/O space (no
 * IN/OUT-equivalent instructions), so these are plain memory-mapped
 * ranges, not a port_bus the way pico-emu-z80 needs. */
#define CONSOLE_UART_BASE 0x9000
#define CONSOLE_UART_END 0x9001
#define FLOPPY_BASE 0x9002
#define FLOPPY_END 0x9006

/* Plain boot-progress logging straight to the real UART console, same
 * pattern as pico-emu-z80/firmware/main.c's own log_str(). */
static void log_str(UartConsole *console, const char *s) {
	while (*s) {
		uart_console_tx_byte(console, (uint8_t) *s);
		s++;
	}
}

int main(void) {
	clock_init();

	UartConsole uart_console;
	uart_console_init(&uart_console, uart0, CONSOLE_UART_TX_GPIO, CONSOLE_UART_RX_GPIO, CONSOLE_UART_BAUD_RATE);
	log_str(&uart_console, "pico-emu-6502: clock_init done\r\n");

	/* Timing sanity check, independent of the UART path - see
	 * pico-emu-z80/firmware/main.c's own identical comment on this. */
	gpio_init(LED_GPIO);
	gpio_set_dir(LED_GPIO, true);
	for (int i = 0; i < 10; i++) {
		gpio_put(LED_GPIO, true);
		delay_ms(250);
		gpio_put(LED_GPIO, false);
		delay_ms(250);
	}

	log_str(&uart_console, "pico-emu-6502: LED timing check done\r\n");

	ConsoleUart console_uart;
	console_uart_init(&console_uart, (UartBackend) {
	    .tx_byte = uart_console_tx_byte,
	    .rx_ready = uart_console_rx_ready,
	    .rx_byte = uart_console_rx_byte,
	    .ctx = &uart_console,
	});

	/* A second, independent UART wired to UART1/GP4/GP5 carries the real
	 * disk link - FloppyUartDevice exposes it to the 6502 core as plain
	 * memory-mapped Status/Track/Sector/Data/Drive registers (see that
	 * device's own header for why, and disk_server.py's header for the
	 * wire protocol it speaks on the Pi end - bios.asm itself never sees
	 * any of that, just the registers). */
	UartConsole disk_uart;
	uart_console_init(&disk_uart, uart1, DISK_UART_TX_GPIO, DISK_UART_RX_GPIO, DISK_UART_BAUD_RATE);
	FloppyUartDevice floppy;
	floppy_uart_device_init(&floppy, (UartBackend) {
	    .tx_byte = uart_console_tx_byte,
	    .rx_ready = uart_console_rx_ready,
	    .rx_byte = uart_console_rx_byte,
	    .ctx = &disk_uart,
	});

	RamDevice ram;
	ram_device_init(&ram, ram_backing, RAM_SIZE);

	/* Both UART devices' narrow ranges must be attached before RAM's -
	 * bus_attach is "first match wins" (see pico_emu/bus.h), and RAM's
	 * own range covers the entire address space. Attached in the other
	 * order, every read/write to a device would silently hit plain RAM
	 * instead - confirmed on real hardware for the console UART already
	 * (see the project memory on this), the exact same mistake just
	 * waiting to happen again here if the order were ever flipped. */
	Bus bus;
	bus_init(&bus);
	bus_attach(&bus, (AddressRange) {CONSOLE_UART_BASE, CONSOLE_UART_END}, &console_uart.device);
	bus_attach(&bus, (AddressRange) {FLOPPY_BASE, FLOPPY_END}, &floppy.device);
	bus_attach(&bus, (AddressRange) {0x0000, 0xFFFF}, &ram.device);

	cpu6502_load(&bus, BIOS_PROGRAM_LOAD_ADDR, bios_program, BIOS_PROGRAM_LEN);
	cpu6502_load(&bus, BDOS_PROGRAM_LOAD_ADDR, bdos_program, BDOS_PROGRAM_LEN);
	cpu6502_load(&bus, MONITOR_PROGRAM_LOAD_ADDR, monitor_program, MONITOR_PROGRAM_LEN);

	Cpu6502 cpu;
	cpu6502_reset(&cpu, &bus);
	log_str(&uart_console, "pico-emu-6502: 6502 core running monitor.asm - type away\r\n");

	/* monitor.asm's own GETCH is a software polling loop (bios.asm's
	 * DO_GETCH), not interrupt-driven - the same staged approach
	 * pico-emu-z80 took for its own keyboard input (polling first,
	 * interrupts as a deliberate later step), and out of scope for
	 * this one. No HALT-equivalent concept to handle either - the
	 * 6502 has no such instruction; monitor.asm's LOOP is just an
	 * ordinary infinite loop in software. */
	for (;;) {
		cpu6502_step(&cpu);
	}
}
