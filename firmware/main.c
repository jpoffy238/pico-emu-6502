/* Real-hardware smoke test: boot on an actual Pico, bring up clk_sys/
 * UART0, then run the real 6502 core (cpu6502.c) against the Java
 * project's own MONITOR.asm (copied verbatim - see that file's own
 * header) running on this port's bios.asm (real console I/O via
 * ConsoleUart; disk/video BIOS primitives safely stubbed, since neither
 * exists on this port yet) and bdos_stub.asm (BDOS_FIND_FILE always
 * "not found", so the B boot command fails the same graceful way it
 * already does for a genuinely missing file). Nothing here is host-
 * testable - that's the whole reason pico-emu-board/pico-emu-common's
 * own logic is split out into pieces that ARE, with this file being the
 * one place that wires real hardware to them. */
#include "board.h"
#include "hardware/gpio.h"
#include "uart_console.h"

#include "cpu6502.h"
#include "pico_emu/bus.h"
#include "pico_emu/console_uart.h"
#include "pico_emu/ram_device.h"

#include "bios_program.h"
#include "bdos_stub_program.h"
#include "monitor_program.h"

#define RAM_SIZE 0x10000
static uint8_t ram_backing[RAM_SIZE];

/* Matches bios.asm's own CONSOLE_STATUS/CONSOLE_DATA EQU values - keep
 * in sync if either side changes. The 6502 has no separate I/O space
 * (no IN/OUT-equivalent instructions), so this is a plain memory-mapped
 * range, not a port_bus the way pico-emu-z80 needs. */
#define CONSOLE_UART_BASE 0x9000
#define CONSOLE_UART_END 0x9001

/* Plain boot-progress logging straight to the real UART console, same
 * pattern as pico-emu-z80/firmware/main.c's own log_str(). */
static void log_str(UartConsole *console, const char *s) {
	while (*s) {
		uart_console_tx_byte(console, (uint8_t) *s);
		s++;
	}
}

/* Temporary diagnostic: print a label followed by a 16-bit value as 4
 * hex digits - this is the 6502 core's first time ever running on real
 * hardware (previously only host-tested), so when nothing shows up on
 * the console, this is how to see where execution actually goes.
 * Remove once the real prompt shows up. */
static void log_hex16(UartConsole *console, const char *label, uint16_t value) {
	static const char hex_digits[] = "0123456789ABCDEF";
	log_str(console, label);
	for (int shift = 12; shift >= 0; shift -= 4) {
		uart_console_tx_byte(console, (uint8_t) hex_digits[(value >> shift) & 0xF]);
	}
	log_str(console, "\r\n");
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

	RamDevice ram;
	ram_device_init(&ram, ram_backing, RAM_SIZE);

	/* ConsoleUart's narrow range must be attached before RAM's - bus_attach
	 * is "first match wins" (see pico_emu/bus.h), and RAM's own range
	 * covers the entire address space including $9000-$9001. Attached in
	 * the other order, every read/write to the console silently hits
	 * plain RAM instead: confirmed on real hardware - PUTCH's writes
	 * never reached the real UART (no "> " prompt ever appeared) and
	 * GETCH's status read always saw RAM's zero-initialized byte, so it
	 * polled forever (PC parked at bios.asm's own BEQ DO_GETCH). */
	Bus bus;
	bus_init(&bus);
	bus_attach(&bus, (AddressRange) {CONSOLE_UART_BASE, CONSOLE_UART_END}, &console_uart.device);
	bus_attach(&bus, (AddressRange) {0x0000, 0xFFFF}, &ram.device);

	cpu6502_load(&bus, BIOS_PROGRAM_LOAD_ADDR, bios_program, BIOS_PROGRAM_LEN);
	cpu6502_load(&bus, BDOS_STUB_PROGRAM_LOAD_ADDR, bdos_stub_program, BDOS_STUB_PROGRAM_LEN);
	cpu6502_load(&bus, MONITOR_PROGRAM_LOAD_ADDR, monitor_program, MONITOR_PROGRAM_LEN);

	Cpu6502 cpu;
	cpu6502_reset(&cpu, &bus);
	log_str(&uart_console, "pico-emu-6502: 6502 core running monitor.asm - type away\r\n");

	/* Temporary diagnostic: PC should be 0xF800 (RESET_INIT, read from
	 * the real $FFFC vector monitor.asm embeds) if cpu6502_reset()
	 * worked correctly on real hardware. Remove once the real prompt
	 * shows up. */
	log_hex16(&uart_console, "pico-emu-6502: PC after reset = 0x", cpu.pc);

	/* Temporary diagnostic: run a generously bounded number of steps
	 * (RESET_INIT + PROMPT is only ~20 instructions) watching for an
	 * illegal opcode, which would otherwise manifest as total silence -
	 * PC never advances past it, so the real loop below would just spin
	 * forever re-attempting the same bad fetch. Remove once the real
	 * prompt shows up. */
	unsigned steps;
	Cpu6502StepResult result = CPU6502_OK;
	for (steps = 0; steps < 2000; steps++) {
		result = cpu6502_step(&cpu);
		if (result == CPU6502_ILLEGAL_OPCODE) {
			break;
		}
	}
	log_str(&uart_console, result == CPU6502_ILLEGAL_OPCODE
	    ? "pico-emu-6502: hit CPU6502_ILLEGAL_OPCODE\r\n"
	    : "pico-emu-6502: completed 2000 steps with no illegal opcode\r\n");
	log_hex16(&uart_console, "pico-emu-6502: PC after that = 0x", cpu.pc);
	log_hex16(&uart_console, "pico-emu-6502: steps taken   = 0x", (uint16_t) steps);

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
