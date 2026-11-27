/* Plain-gcc host unit tests, zero Pico SDK dependency - same style as
 * pico-emu-common's own test_bus.c. Covers LDA across all eight of its real
 * addressing modes, including the zero-page wraparound quirks and a
 * page-crossing case, plus the illegal-opcode stop condition. */
#include <stdio.h>
#include <string.h>

#include "cpu6502.h"
#include "pico_emu/ram_device.h"

static int failures = 0;

#define CHECK(cond, msg) \
	do { \
		if (!(cond)) { \
			printf("FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
			failures++; \
		} \
	} while (0)

typedef struct {
	uint8_t backing[65536];
	RamDevice ram;
	Bus bus;
} TestMachine;

static void machine_init(TestMachine *m) {
	memset(m->backing, 0, sizeof(m->backing));
	ram_device_init(&m->ram, m->backing, sizeof(m->backing));
	bus_init(&m->bus);
	bus_attach(&m->bus, (AddressRange) {0x0000, 0xFFFF}, &m->ram.device);
}

/* Points the reset vector at `start_pc` and resets - every test's program is
 * loaded into RAM first, then this is called to boot the CPU into it. */
static void machine_boot(TestMachine *m, Cpu6502 *cpu, uint16_t start_pc) {
	uint8_t vector[2] = {(uint8_t) (start_pc & 0xFF), (uint8_t) (start_pc >> 8)};
	cpu6502_load(&m->bus, CPU6502_VECTOR_RESET, vector, sizeof(vector));
	cpu6502_reset(cpu, &m->bus);
}

static void test_lda_immediate(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xA9, 0x42};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	CHECK(cpu6502_step(&cpu) == CPU6502_OK, "LDA #$42 should decode");
	CHECK(cpu.a == 0x42, "A should hold the immediate value");
	CHECK(cpu.pc == 0x0202, "PC should advance past opcode + 1 operand byte");
	CHECK((cpu.p & CPU6502_FLAG_Z) == 0, "Z should be clear for a nonzero value");
	CHECK((cpu.p & CPU6502_FLAG_N) == 0, "N should be clear for a positive value");
}

static void test_lda_immediate_zero_and_negative_flags(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xA9, 0x00, 0xA9, 0x80};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x00, "A should be 0");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "Z should be set for a zero value");
	CHECK((cpu.p & CPU6502_FLAG_N) == 0, "N should be clear for 0");

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x80, "A should be 0x80");
	CHECK((cpu.p & CPU6502_FLAG_Z) == 0, "Z should be clear for 0x80");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "N should be set when bit 7 is on");
}

static void test_lda_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0010, 0x37);
	uint8_t program[] = {0xA5, 0x10};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x37, "LDA zero page should read the value at $0010");
}

static void test_lda_zero_page_x_wraps_within_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x007F, 0x55); /* (0x80 + 0xFF) & 0xFF == 0x7F */
	uint8_t program[] = {0xB5, 0x80};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0xFF;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x55, "Zero Page,X should wrap within the zero page, not spill into page 1");
}

static void test_lda_absolute(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x1234, 0x99);
	uint8_t program[] = {0xAD, 0x34, 0x12};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x99, "LDA absolute should read the little-endian operand address");
	CHECK(cpu.pc == 0x0203, "PC should advance past opcode + 2 operand bytes");
}

static void test_lda_absolute_x_page_cross(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x1300, 0x11); /* $12FF + X(1) crosses into page $13 */
	uint8_t program[] = {0xBD, 0xFF, 0x12};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x01;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x11, "Absolute,X should resolve correctly across a page boundary");
}

static void test_lda_absolute_y_page_cross(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x2000, 0x22); /* $1FFF + Y(1) crosses into page $20 */
	uint8_t program[] = {0xB9, 0xFF, 0x1F};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.y = 0x01;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x22, "Absolute,Y should resolve correctly across a page boundary");
}

static void test_lda_indexed_indirect(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0024, 0x00); /* pointer low byte at (0x20+4)&0xFF */
	bus_write8(&m.bus, 0x0025, 0x30); /* pointer high byte -> $3000 */
	bus_write8(&m.bus, 0x3000, 0x66);
	uint8_t program[] = {0xA1, 0x20};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x04;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x66, "(Indirect,X) should follow the zero-page pointer to $3000");
}

static void test_lda_indexed_indirect_pointer_wraps_within_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	/* zp operand 0xFF, X=0 -> pointer at 0xFF; the pointer's OWN high byte
	 * must wrap to $00, not spill into $0100 - the classic 6502 quirk. */
	bus_write8(&m.bus, 0x00FF, 0x78);
	bus_write8(&m.bus, 0x0000, 0x40);
	bus_write8(&m.bus, 0x4078, 0x77);
	uint8_t program[] = {0xA1, 0xFF};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x00;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x77, "(Indirect,X)'s own pointer read must wrap within the zero page");
}

static void test_lda_indirect_indexed_page_cross(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0030, 0xFF); /* pointer low byte -> base $40FF */
	bus_write8(&m.bus, 0x0031, 0x40); /* pointer high byte */
	bus_write8(&m.bus, 0x4100, 0x88); /* $40FF + Y(1) crosses into page $41 */
	uint8_t program[] = {0xB1, 0x30};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.y = 0x01;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x88, "(Indirect),Y should add Y after following the pointer, even across a page");
}

static void test_illegal_opcode_does_not_advance_pc(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xFF}; /* not in the table yet */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	Cpu6502StepResult result = cpu6502_step(&cpu);
	CHECK(result == CPU6502_ILLEGAL_OPCODE, "an unimplemented opcode should be reported, not crash");
	CHECK(cpu.pc == 0x0200, "PC should stay parked on the illegal opcode, not advance past it");
}

int main(void) {
	test_lda_immediate();
	test_lda_immediate_zero_and_negative_flags();
	test_lda_zero_page();
	test_lda_zero_page_x_wraps_within_zero_page();
	test_lda_absolute();
	test_lda_absolute_x_page_cross();
	test_lda_absolute_y_page_cross();
	test_lda_indexed_indirect();
	test_lda_indexed_indirect_pointer_wraps_within_zero_page();
	test_lda_indirect_indexed_page_cross();
	test_illegal_opcode_does_not_advance_pc();

	if (failures == 0) {
		printf("All tests passed.\n");
		return 0;
	}
	printf("%d test(s) failed.\n", failures);
	return 1;
}
