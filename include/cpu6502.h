#ifndef PICO_EMU_6502_CPU6502_H
#define PICO_EMU_6502_CPU6502_H

#include <stddef.h>
#include <stdint.h>

#include "pico_emu/bus.h"

/* Standard 6502 status byte bit layout: N V - B D I Z C. Bit 5 is always 1
 * on real hardware and is simply never touched here. */
#define CPU6502_FLAG_C 0x01
#define CPU6502_FLAG_Z 0x02
#define CPU6502_FLAG_I 0x04
#define CPU6502_FLAG_D 0x08
#define CPU6502_FLAG_B 0x10
#define CPU6502_FLAG_UNUSED 0x20
#define CPU6502_FLAG_V 0x40
#define CPU6502_FLAG_N 0x80

#define CPU6502_VECTOR_NMI 0xFFFA
#define CPU6502_VECTOR_RESET 0xFFFC
#define CPU6502_VECTOR_IRQ 0xFFFE

typedef struct {
	uint8_t a, x, y, sp, p;
	uint16_t pc;
	Bus *bus;
} Cpu6502;

typedef enum {
	CPU6502_OK,
	CPU6502_ILLEGAL_OPCODE,
} Cpu6502StepResult;

/* Clears registers, sets SP/flags to their real power-on-reset values, and
 * loads PC from the reset vector at $FFFC/$FFFD - mirrors CPU.reset() in
 * the Java project's cpu001.CPU. */
void cpu6502_reset(Cpu6502 *cpu, Bus *bus);

/* Fetches, decodes and executes exactly one instruction. Returns
 * CPU6502_ILLEGAL_OPCODE (and does not advance pc past the opcode byte) if
 * the opcode isn't in the table yet - a clean, reportable stop condition
 * rather than undefined behavior, matching illegalOpCodeException's role in
 * the Java version. */
Cpu6502StepResult cpu6502_step(Cpu6502 *cpu);

/* Sets N from bit 7 of value and Z from value == 0 - every load-type
 * instruction (LDA today; LDX/LDY and others later) uses exactly this. */
void cpu6502_update_nz(Cpu6502 *cpu, uint8_t value);

/* Writes `data[0..len)` onto `bus` starting at `addr`, through bus_write8
 * (real device dispatch, not a direct memory poke) - the "a way to load
 * code into memory" every test needs. */
void cpu6502_load(Bus *bus, uint16_t addr, const uint8_t *data, size_t len);

#endif
