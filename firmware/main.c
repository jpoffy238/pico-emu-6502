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
#include "board_time.h"
#include "hardware/gpio.h"
#include "lcd_i2c.h"
#include "temp_sensor.h"
#include "uart_console.h"

#include "cpu6502.h"
#include "pico_emu/bus.h"
#include "pico_emu/console_uart.h"
#include "pico_emu/floppy_uart_device.h"
#include "pico_emu/ram_device.h"
#include "pico_emu/status_display.h"
#include "pico_emu/wallclock.h"

#include "bios_program.h"
#include "bdos_program.h"
#include "monitor_program.h"

#define RAM_SIZE 0x10000
static uint8_t ram_backing[RAM_SIZE];
/* 64KB of the RP2040's spare RAM, a quarter of a disk - see FloppyCache. */
static FloppyCache disk_cache;

/* Matches bios.asm's own CONSOLE_STATUS/CONSOLE_DATA and FD_STATUS/
 * FD_TRACK/FD_SECTOR/FD_DATA/FD_DRIVE EQU values - keep in sync if
 * either side changes. The 6502 has no separate I/O space (no
 * IN/OUT-equivalent instructions), so these are plain memory-mapped
 * ranges, not a port_bus the way pico-emu-z80 needs. */
#define CONSOLE_UART_BASE 0x9000
#define CONSOLE_UART_END 0x9001
#define FLOPPY_BASE 0x9002
#define FLOPPY_END 0x9006

/* A millisecond counter for programs, to time things with: reading the first
 * register latches the count, then all four bytes read low to high. Stays 0 if
 * the TIMER isn't counting. Followed by the disk link's retry count (16 bits,
 * low byte first). rtest.c uses both. */
#define TICKS_BASE 0x9010
#define TICKS_END 0x9015

typedef struct {
	Device device;
	bool running;
	uint32_t latched_ms;
	const FloppyUartDevice *floppy;
} TicksDevice;

static uint8_t ticks_read8(Device *self, uint16_t addr) {
	TicksDevice *ticks = (TicksDevice *) self->ctx;
	if (addr == 0) {
		ticks->latched_ms = ticks->running ? (uint32_t) (board_time_us() / 1000u) : 0;
	}
	if (addr >= 4) {
		return (uint8_t) (ticks->floppy->retries >> (8 * (addr - 4)));
	}
	return (uint8_t) (ticks->latched_ms >> (8 * addr));
}

static void ticks_write8(Device *self, uint16_t addr, uint8_t value) {
	(void) self;
	(void) addr;
	(void) value;
}

/* Plain boot-progress logging straight to the real UART console, same
 * pattern as pico-emu-z80/firmware/main.c's own log_str(). */
static void log_str(UartConsole *console, const char *s) {
	while (*s) {
		uart_console_tx_byte(console, (uint8_t) *s);
		s++;
	}
}

/* ---- 16x2 status LCD: CPU type, die temperature, local time (HH:MM), selected
 * drive and blocks read/written. See pico_emu/status_display.h for the layout
 * and why updates are spread out one character at a time. ---- */
#define STATUS_CPU_TYPE "6502"
#ifndef FW_VERSION
#define FW_VERSION "dev"
#endif
#define BOOT_SCREEN_US (3ull * 1000000ull) /* how long the version stays up */
/* Degrees C added to the die sensor's reading - a per-board calibration, set
 * by TEMP_OFFSET_C in the Makefile. */
#ifndef STATUS_TEMP_OFFSET_C
#define STATUS_TEMP_OFFSET_C 0
#endif
#define STATUS_POLL_MASK 0x3FF /* look at the status UI every 1024 CPU steps */
#define STATUS_REFRESH_US 1000000ull
#define BLOCK_RATE_US (60ull * 1000000ull) /* R/W on the LCD: blocks in the last full minute */
#define TIME_REQUEST_TIMEOUT_US 50000u /* disk_server answers in a few ms when it is up */
#define TIME_RESYNC_US (3600ull * 1000000ull)
#define TIME_RETRY_FIRST_US (60ull * 1000000ull) /* never synced yet: try again soon */
#define TIME_RETRY_LATER_US (600ull * 1000000ull) /* already have a (drifting) time: no hurry */

typedef struct {
	LcdI2c lcd;
	StatusDisplay display;
	WallClock clock;
	bool temp_ok;
	bool tick_ok; /* TIMER is counting; without it nothing below is ever "due" */
	uint64_t next_refresh_us;
	uint64_t next_time_sync_us;
	/* The device's running totals at the start of this minute, and the
	 * counts for the previous one, which is what the LCD shows. */
	uint64_t next_rate_us;
	uint32_t read_mark, written_mark;
	uint32_t read_per_min, written_per_min;
} StatusUi;

/* Called between CPU instructions only - never inside a disk transfer, which
 * runs entirely within one write8() call. An LCD character costs ~8ms and a
 * time request up to 50ms, long enough to overrun the console UART's 32-byte
 * RX FIFO if input is arriving, so nothing here runs while a byte is waiting. */
static void status_poll(StatusUi *ui, FloppyUartDevice *floppy, UartConsole *console) {
	if (!ui->lcd.ok || uart_console_rx_ready(console)) {
		return;
	}

	uint64_t now = ui->tick_ok ? board_time_us() : 0;
	if (ui->tick_ok && now >= ui->next_refresh_us) {
		ui->next_refresh_us = now + STATUS_REFRESH_US;

		if (now >= ui->next_time_sync_us) {
			uint8_t h, m, s;
			if (floppy_uart_device_get_time(floppy, board_time_us, TIME_REQUEST_TIMEOUT_US, &h, &m, &s)) {
				now = board_time_us();
				wallclock_set(&ui->clock, h, m, s, now);
				ui->next_time_sync_us = now + TIME_RESYNC_US;
			} else {
				now = board_time_us();
				ui->next_time_sync_us = now + (ui->clock.valid ? TIME_RETRY_LATER_US : TIME_RETRY_FIRST_US);
			}
		}

		if (now >= ui->next_rate_us) {
			ui->next_rate_us = now + BLOCK_RATE_US;
			ui->read_per_min = floppy->blocks_read - ui->read_mark;
			ui->written_per_min = floppy->blocks_written - ui->written_mark;
			ui->read_mark = floppy->blocks_read;
			ui->written_mark = floppy->blocks_written;
		}

		StatusInfo info = {.cpu_type = STATUS_CPU_TYPE};
		uint16_t raw;
		if (ui->temp_ok && temp_sensor_read_raw(&raw)) {
			info.temp_valid = true;
			info.temp_c = (int16_t) (status_temp_c_from_adc(raw) + STATUS_TEMP_OFFSET_C);
		}
		info.time_valid = wallclock_get(&ui->clock, now, &info.hour, &info.minute);
		info.drive = floppy->selected_drive;
		info.blocks_read = ui->read_per_min;
		info.blocks_written = ui->written_per_min;
		status_display_set(&ui->display, &info);
	}

	status_display_step(&ui->display, (LcdBackend) {.write_char = lcd_i2c_write_char, .ctx = &ui->lcd});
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
	floppy_uart_device_set_cache(&floppy, &disk_cache);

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
	static TicksDevice ticks;
	ticks.floppy = &floppy;
	ticks.device = (Device) {.read8 = ticks_read8, .write8 = ticks_write8, .ctx = &ticks};
	bus_attach(&bus, (AddressRange) {TICKS_BASE, TICKS_END}, &ticks.device);
	bus_attach(&bus, (AddressRange) {0x0000, 0xFFFF}, &ram.device);
	bus_set_direct_ram(&bus, &ram.device, ram_backing);

	cpu6502_load(&bus, BIOS_PROGRAM_LOAD_ADDR, bios_program, BIOS_PROGRAM_LEN);
	cpu6502_load(&bus, BDOS_PROGRAM_LOAD_ADDR, bdos_program, BDOS_PROGRAM_LEN);
	cpu6502_load(&bus, MONITOR_PROGRAM_LOAD_ADDR, monitor_program, MONITOR_PROGRAM_LEN);

	/* Status LCD (GP2/GP3, I2C1). Brought up after everything the CPU needs, so
	 * a missing or broken LCD can only ever cost its own init time. */
	static StatusUi ui;
	lcd_i2c_init(&ui.lcd, i2c1, LCD_I2C_ADDR, LCD_I2C_SDA_GPIO, LCD_I2C_SCL_GPIO);
	ui.temp_ok = temp_sensor_init();
	ui.tick_ok = board_time_init();
	ticks.running = ui.tick_ok;
	if (ui.tick_ok) {
		/* lets the disk link retry a reply that never arrives */
		floppy_uart_device_set_clock(&floppy, board_time_us);
	}
	wallclock_init(&ui.clock);
	status_display_init(&ui.display);
	log_str(&uart_console, "pico-emu-6502: firmware v" FW_VERSION "\r\n");
	/* Boot screen. Drawn all at once, before the CPU starts, so nothing is
	 * waiting on us yet; it then stays up while the CPU runs, until the first
	 * status refresh replaces it. Without a ticking TIMER there is no refresh,
	 * and it simply stays. */
	if (ui.lcd.ok) {
		status_display_set_text(&ui.display, "pico-emu " STATUS_CPU_TYPE, "Firmware v" FW_VERSION);
		while (status_display_step(&ui.display, (LcdBackend) {.write_char = lcd_i2c_write_char, .ctx = &ui.lcd})) {
		}
	}
	if (ui.tick_ok) {
		ui.next_refresh_us = board_time_us() + BOOT_SCREEN_US;
		ui.next_rate_us = board_time_us() + BLOCK_RATE_US;
	}
	log_str(&uart_console, ui.lcd.ok ? "pico-emu-6502: status LCD up\r\n" : "pico-emu-6502: no status LCD (no I2C ACK)\r\n");
	if (!ui.temp_ok) {
		log_str(&uart_console, "pico-emu-6502: temperature sensor not ready\r\n");
	}
	if (!ui.tick_ok) {
		log_str(&uart_console, "pico-emu-6502: TIMER not counting - status LCD will not refresh\r\n");
	}

	/* Link check. The monitor's first act is a drive select, which waits
	 * forever for the server, so say up front whether anything is answering.
	 * TIME is the one request that gives up after a timeout. */
	if (ui.tick_ok) {
		uint8_t h, m, sec;
		log_str(&uart_console, floppy_uart_device_get_time(&floppy, board_time_us, 1000000u, &h, &m, &sec)
		    ? "pico-emu-6502: disk server answered\r\n"
		    : "pico-emu-6502: NO ANSWER from disk server - check it is running and up to date, and GP4/GP5 wiring\r\n");
	}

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
	unsigned polls = 0;
	for (;;) {
		cpu6502_step(&cpu);
		if ((++polls & STATUS_POLL_MASK) == 0) {
			status_poll(&ui, &floppy, &uart_console);
		}
	}
}
