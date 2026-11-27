#include <stdbool.h>
#include <stddef.h>

#include "cpu6502.h"

/* An addressing-mode resolver: computes the effective address of the
 * operand. For every mode, including Immediate, the operand is read from
 * the bus at the returned address - uniform with how the Java project's
 * own AddrMode.Resolver/TableInstruction.exeute() READ case works, rather
 * than special-casing Immediate as "the value, not an address". `cpu->pc`
 * is already pointing at the first operand byte (the opcode byte itself
 * was consumed by the fetch in cpu6502_step) and is NOT advanced here -
 * that happens once, centrally, after the resolver and apply function both
 * run, from the row's own operand_bytes count. */
typedef uint16_t (*AddrResolver)(Cpu6502 *cpu);

typedef struct {
	uint8_t opcode;
	AddrResolver resolve;
	uint8_t operand_bytes;
	bool page_cross_penalty; /* tracked, not consumed yet - no cycle timing goal here */
	void (*apply)(Cpu6502 *cpu, uint8_t value);
} OpcodeRow;

static uint16_t read16_abs(Cpu6502 *cpu, uint16_t at) {
	uint8_t lo = bus_read8(cpu->bus, at);
	uint8_t hi = bus_read8(cpu->bus, (uint16_t) (at + 1));
	return (uint16_t) ((hi << 8) | lo);
}

/* A zero-page pointer read wraps WITHIN the zero page - a real, well-known
 * 6502 quirk: if the low byte is read from $FF, the high byte comes from
 * $00, not $100. Only (Indirect,X)/(Indirect,Y) ever read a pointer this
 * way; a plain Absolute operand (read16_abs) never wraps like this. */
static uint16_t read16_zp(Cpu6502 *cpu, uint8_t zp) {
	uint8_t lo = bus_read8(cpu->bus, zp);
	uint8_t hi = bus_read8(cpu->bus, (uint8_t) (zp + 1));
	return (uint16_t) ((hi << 8) | lo);
}

static uint16_t resolve_immediate(Cpu6502 *cpu) {
	return cpu->pc;
}

static uint16_t resolve_zero_page(Cpu6502 *cpu) {
	return bus_read8(cpu->bus, cpu->pc);
}

static uint16_t resolve_zero_page_x(Cpu6502 *cpu) {
	uint8_t zp = bus_read8(cpu->bus, cpu->pc);
	return (uint8_t) (zp + cpu->x);
}

static uint16_t resolve_absolute(Cpu6502 *cpu) {
	return read16_abs(cpu, cpu->pc);
}

static uint16_t resolve_absolute_x(Cpu6502 *cpu) {
	return (uint16_t) (read16_abs(cpu, cpu->pc) + cpu->x);
}

static uint16_t resolve_absolute_y(Cpu6502 *cpu) {
	return (uint16_t) (read16_abs(cpu, cpu->pc) + cpu->y);
}

static uint16_t resolve_indexed_indirect(Cpu6502 *cpu) {
	uint8_t zp = bus_read8(cpu->bus, cpu->pc);
	uint8_t pointer = (uint8_t) (zp + cpu->x);
	return read16_zp(cpu, pointer);
}

static uint16_t resolve_indirect_indexed(Cpu6502 *cpu) {
	uint8_t zp = bus_read8(cpu->bus, cpu->pc);
	uint16_t base = read16_zp(cpu, zp);
	return (uint16_t) (base + cpu->y);
}

static void apply_lda(Cpu6502 *cpu, uint8_t value) {
	cpu->a = value;
	cpu6502_update_nz(cpu, value);
}

static const OpcodeRow OPCODE_TABLE[] = {
    {0xA9, resolve_immediate, 1, false, apply_lda},
    {0xA5, resolve_zero_page, 1, false, apply_lda},
    {0xB5, resolve_zero_page_x, 1, false, apply_lda},
    {0xAD, resolve_absolute, 2, false, apply_lda},
    {0xBD, resolve_absolute_x, 2, true, apply_lda},
    {0xB9, resolve_absolute_y, 2, true, apply_lda},
    {0xA1, resolve_indexed_indirect, 1, false, apply_lda},
    {0xB1, resolve_indirect_indexed, 1, true, apply_lda},
};
#define OPCODE_TABLE_COUNT (sizeof(OPCODE_TABLE) / sizeof(OPCODE_TABLE[0]))

static const OpcodeRow *find_row(uint8_t opcode) {
	for (size_t i = 0; i < OPCODE_TABLE_COUNT; i++) {
		if (OPCODE_TABLE[i].opcode == opcode) {
			return &OPCODE_TABLE[i];
		}
	}
	return NULL;
}

void cpu6502_update_nz(Cpu6502 *cpu, uint8_t value) {
	if (value == 0) {
		cpu->p |= CPU6502_FLAG_Z;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_Z;
	}
	if (value & 0x80) {
		cpu->p |= CPU6502_FLAG_N;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_N;
	}
}

void cpu6502_reset(Cpu6502 *cpu, Bus *bus) {
	cpu->a = 0;
	cpu->x = 0;
	cpu->y = 0;
	cpu->sp = 0xFD;
	cpu->p = CPU6502_FLAG_UNUSED | CPU6502_FLAG_I;
	cpu->bus = bus;
	cpu->pc = read16_abs(cpu, CPU6502_VECTOR_RESET);
}

Cpu6502StepResult cpu6502_step(Cpu6502 *cpu) {
	uint8_t opcode = bus_read8(cpu->bus, cpu->pc);
	const OpcodeRow *row = find_row(opcode);
	if (row == NULL) {
		return CPU6502_ILLEGAL_OPCODE;
	}
	cpu->pc = (uint16_t) (cpu->pc + 1);

	uint16_t address = row->resolve(cpu);
	uint8_t value = bus_read8(cpu->bus, address);
	row->apply(cpu, value);

	cpu->pc = (uint16_t) (cpu->pc + row->operand_bytes);
	return CPU6502_OK;
}

void cpu6502_load(Bus *bus, uint16_t addr, const uint8_t *data, size_t len) {
	for (size_t i = 0; i < len; i++) {
		bus_write8(bus, (uint16_t) (addr + i), data[i]);
	}
}
