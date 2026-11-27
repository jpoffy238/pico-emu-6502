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

static void test_ldx_immediate(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xA2, 0x42};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0x42, "X should hold the immediate value");
	CHECK((cpu.p & CPU6502_FLAG_Z) == 0, "Z should be clear for a nonzero value");
}

static void test_ldx_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0010, 0x37);
	uint8_t program[] = {0xA6, 0x10};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0x37, "LDX zero page should read the value at $0010");
}

static void test_ldx_zero_page_y_wraps_within_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x007F, 0x55); /* (0x80 + 0xFF) & 0xFF == 0x7F */
	uint8_t program[] = {0xB6, 0x80};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.y = 0xFF;

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0x55, "Zero Page,Y should wrap within the zero page, using Y not X");
}

static void test_ldx_absolute(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x1234, 0x99);
	uint8_t program[] = {0xAE, 0x34, 0x12};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0x99, "LDX absolute should read the little-endian operand address");
}

static void test_ldx_absolute_y_page_cross(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x2000, 0x22); /* $1FFF + Y(1) crosses into page $20 */
	uint8_t program[] = {0xBE, 0xFF, 0x1F};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.y = 0x01;

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0x22, "Absolute,Y should resolve correctly across a page boundary");
}

static void test_ldy_immediate(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xA0, 0x42};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x42, "Y should hold the immediate value");
	CHECK((cpu.p & CPU6502_FLAG_Z) == 0, "Z should be clear for a nonzero value");
}

static void test_ldy_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0010, 0x37);
	uint8_t program[] = {0xA4, 0x10};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x37, "LDY zero page should read the value at $0010");
}

static void test_ldy_zero_page_x_wraps_within_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x007F, 0x55); /* (0x80 + 0xFF) & 0xFF == 0x7F */
	uint8_t program[] = {0xB4, 0x80};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0xFF;

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x55, "Zero Page,X should wrap within the zero page, using X not Y");
}

static void test_ldy_absolute(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x1234, 0x99);
	uint8_t program[] = {0xAC, 0x34, 0x12};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x99, "LDY absolute should read the little-endian operand address");
}

static void test_ldy_absolute_x_page_cross(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x1300, 0x11); /* $12FF + X(1) crosses into page $13 */
	uint8_t program[] = {0xBC, 0xFF, 0x12};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x01;

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x11, "Absolute,X should resolve correctly across a page boundary");
}

static void test_sta_zero_page_leaves_flags_untouched(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x85, 0x10};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x42; /* nonzero, positive - would clear Z and N if a store wrongly updated them */
	cpu.p = (uint8_t) (CPU6502_FLAG_Z | CPU6502_FLAG_N | CPU6502_FLAG_UNUSED);

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x0010) == 0x42, "STA zero page should write A to memory");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "STA must not clear Z - stores touch no flags");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "STA must not clear N - stores touch no flags");
}

static void test_sta_absolute_x(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x9D, 0x00, 0x30};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x77;
	cpu.x = 0x05;

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x3005) == 0x77, "STA absolute,X should write A at base+X");
}

static void test_sta_indexed_indirect(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0024, 0x00);
	bus_write8(&m.bus, 0x0025, 0x30);
	uint8_t program[] = {0x81, 0x20};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x55;
	cpu.x = 0x04;

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x3000) == 0x55, "STA (Indirect,X) should write A through the pointer");
}

static void test_stx_zero_page_y(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x96, 0x80};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x33;
	cpu.y = 0xFF; /* (0x80 + 0xFF) & 0xFF == 0x7F */

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x007F) == 0x33, "STX zero page,Y should write X, wrapping within the zero page");
}

static void test_stx_absolute(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x8E, 0x34, 0x12};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x44;

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x1234) == 0x44, "STX absolute should write X");
}

static void test_sty_zero_page_x(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x94, 0x80};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.y = 0x66;
	cpu.x = 0xFF; /* (0x80 + 0xFF) & 0xFF == 0x7F */

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x007F) == 0x66, "STY zero page,X should write Y, wrapping within the zero page");
}

static void test_sty_absolute(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x8C, 0x34, 0x12};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.y = 0x22;

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x1234) == 0x22, "STY absolute should write Y");
}

static void test_tax_and_txa(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xAA, 0x8A}; /* TAX, TXA */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x80; /* negative, to prove TAX updates N */
	cpu.x = 0x00;

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0x80, "TAX should copy A into X");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "TAX should update N from the copied value");
	CHECK(cpu.pc == 0x0201, "TAX is a one-byte IMPLIED instruction");

	cpu.a = 0x00; /* overwrite A so a passing test can't be an accident */
	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x80, "TXA should copy X back into A");
}

static void test_tay_and_tya(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xA8, 0x98}; /* TAY, TYA */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x00; /* zero, to prove TAY updates Z */

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x00, "TAY should copy A into Y");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "TAY should update Z from the copied value");

	cpu.y = 0x37;
	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x37, "TYA should copy Y back into A");
}

static void test_tsx_and_txs_flag_asymmetry(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xBA, 0x9A}; /* TSX, TXS */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED); /* Z and N both clear to start */

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0xFD, "TSX should copy SP (0xFD after reset) into X");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "TSX should update N - 0xFD has bit 7 set");

	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED); /* reset flags again before TXS */
	cpu.x = 0x00;
	cpu6502_step(&cpu);
	CHECK(cpu.sp == 0x00, "TXS should copy X into SP");
	CHECK((cpu.p & CPU6502_FLAG_Z) == 0, "TXS must not touch flags, even though the copied value is zero");
}

static void test_inx_dex_iny_dey(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xE8, 0xCA, 0xC8, 0x88}; /* INX, DEX, INY, DEY */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0xFF; /* INX should wrap to 0x00 and set Z */
	cpu.y = 0x00; /* DEY should wrap to 0xFF and set N */

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0x00, "INX should wrap 0xFF to 0x00");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "INX wrapping to 0 should set Z");

	cpu6502_step(&cpu);
	CHECK(cpu.x == 0xFF, "DEX should wrap 0x00 to 0xFF");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "DEX wrapping to 0xFF should set N");

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x01, "INY should increment");

	cpu6502_step(&cpu);
	CHECK(cpu.y == 0x00, "DEY should decrement back");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "DEY reaching 0 should set Z");
}

static void test_inc_dec_zero_page(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0010, 0xFF);
	uint8_t program[] = {0xE6, 0x10, 0xC6, 0x10}; /* INC $10, DEC $10 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x0010) == 0x00, "INC should wrap 0xFF to 0x00 in memory");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "INC wrapping to 0 should set Z");

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x0010) == 0xFF, "DEC should wrap 0x00 back to 0xFF in memory");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "DEC wrapping to 0xFF should set N");
}

static void test_inc_absolute_x(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x1235, 0x41);
	uint8_t program[] = {0xFE, 0x34, 0x12}; /* INC $1234,X */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x01;

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x1235) == 0x42, "INC absolute,X should increment the indexed byte");
}

static void test_flag_instructions(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	/* CLC, SEC, CLI, SEI, CLD, SED, CLV - one byte each, IMPLIED */
	uint8_t program[] = {0x18, 0x38, 0x58, 0x78, 0xD8, 0xF8, 0xB8};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.p = CPU6502_FLAG_UNUSED;

	cpu6502_step(&cpu); /* CLC on an already-clear C: should stay clear */
	CHECK((cpu.p & CPU6502_FLAG_C) == 0, "CLC should clear C");

	cpu6502_step(&cpu); /* SEC */
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "SEC should set C");

	cpu6502_step(&cpu); /* CLI */
	CHECK((cpu.p & CPU6502_FLAG_I) == 0, "CLI should clear I");

	cpu6502_step(&cpu); /* SEI */
	CHECK((cpu.p & CPU6502_FLAG_I) != 0, "SEI should set I");

	cpu6502_step(&cpu); /* CLD */
	CHECK((cpu.p & CPU6502_FLAG_D) == 0, "CLD should clear D");

	cpu6502_step(&cpu); /* SED */
	CHECK((cpu.p & CPU6502_FLAG_D) != 0, "SED should set D");

	cpu.p |= CPU6502_FLAG_V;
	cpu6502_step(&cpu); /* CLV */
	CHECK((cpu.p & CPU6502_FLAG_V) == 0, "CLV should clear V");
	/* None of these should ever touch N/Z. */
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "flag instructions must not disturb C");
	CHECK((cpu.p & CPU6502_FLAG_I) != 0, "flag instructions must not disturb I");
}

static void test_branch_taken_forward(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xF0, 0x05}; /* BEQ +5 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED | CPU6502_FLAG_Z);

	cpu6502_step(&cpu);
	/* fall-through would be $0202; +5 from there is $0207 */
	CHECK(cpu.pc == 0x0207, "BEQ should jump relative to the NEXT instruction, not the opcode");
}

static void test_branch_not_taken_falls_through(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xF0, 0x05, 0xA9, 0x11}; /* BEQ +5, then LDA #$11 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.p = CPU6502_FLAG_UNUSED; /* Z clear - BEQ should not be taken */

	cpu6502_step(&cpu);
	CHECK(cpu.pc == 0x0202, "an untaken branch should just fall through past its operand byte");

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x11, "execution should continue normally into the next real instruction");
}

static void test_branch_taken_backward(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x90, (uint8_t) -4}; /* BCC -4 */
	cpu6502_load(&m.bus, 0x0210, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0210);
	cpu.p = CPU6502_FLAG_UNUSED; /* C clear - BCC taken */

	cpu6502_step(&cpu);
	/* fall-through would be $0212; -4 from there is $020E */
	CHECK(cpu.pc == 0x020E, "BCC should support a negative (backward) displacement");
}

static void test_adc_simple_no_carry(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x69, 0x20}; /* ADC #$20 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x10;
	cpu.p = CPU6502_FLAG_UNUSED; /* C clear */

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x30, "0x10 + 0x20 should be 0x30");
	CHECK((cpu.p & CPU6502_FLAG_C) == 0, "no unsigned carry out");
	CHECK((cpu.p & CPU6502_FLAG_V) == 0, "no signed overflow");
}

static void test_adc_carry_out_no_overflow(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x69, 0x01}; /* ADC #$01 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0xFF; /* -1 signed */
	cpu.p = CPU6502_FLAG_UNUSED;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x00, "0xFF + 0x01 should wrap to 0x00");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "wrapping past 0xFF should set C");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "result 0 should set Z");
	CHECK((cpu.p & CPU6502_FLAG_V) == 0, "-1 + 1 = 0 is not a signed overflow");
}

static void test_adc_signed_overflow_no_carry(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x69, 0x01}; /* ADC #$01 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x7F; /* +127 signed, the classic overflow case */
	cpu.p = CPU6502_FLAG_UNUSED;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x80, "0x7F + 0x01 should be 0x80");
	CHECK((cpu.p & CPU6502_FLAG_C) == 0, "no unsigned carry - sum fits in a byte");
	CHECK((cpu.p & CPU6502_FLAG_V) != 0, "127 + 1 = -128 is a signed overflow");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "0x80 has bit 7 set");
}

static void test_adc_honors_incoming_carry(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x69, 0x01}; /* ADC #$01 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x01;
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED | CPU6502_FLAG_C); /* C set going in */

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x03, "0x01 + 0x01 + incoming carry(1) should be 0x03");
}

static void test_sbc_no_borrow(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xE9, 0x03}; /* SBC #$03 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x05;
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED | CPU6502_FLAG_C); /* C set = no incoming borrow */

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x02, "5 - 3 should be 2");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "C should stay set - no borrow occurred");
}

static void test_sbc_with_borrow(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xE9, 0x05}; /* SBC #$05 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x03;
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED | CPU6502_FLAG_C); /* no incoming borrow */

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0xFE, "3 - 5 should wrap to 0xFE");
	CHECK((cpu.p & CPU6502_FLAG_C) == 0, "C should clear - a borrow occurred, real 6502's inverted-borrow convention");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "0xFE has bit 7 set");
}

static void test_and_or_eor(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x29, 0xAA, 0x09, 0xAA, 0x49, 0xAA}; /* AND/ORA/EOR #$AA */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0xCC;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x88, "0xCC AND 0xAA should be 0x88");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "0x88 has bit 7 set");

	cpu.a = 0xCC;
	cpu6502_step(&cpu);
	CHECK(cpu.a == 0xEE, "0xCC ORA 0xAA should be 0xEE");

	cpu.a = 0xCC;
	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x66, "0xCC EOR 0xAA should be 0x66");
}

static void test_and_zero_result_sets_z(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x29, 0x00}; /* AND #$00 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0xFF;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x00, "anything AND 0 should be 0");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "zero result should set Z");
}

static void test_cmp_equal_and_less_than(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xC9, 0x10, 0xC9, 0x10}; /* CMP #$10 twice */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x10;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x10, "CMP must not modify A");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "equal operands should set Z");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "A >= value should set C");

	cpu.a = 0x05;
	cpu6502_step(&cpu);
	CHECK((cpu.p & CPU6502_FLAG_C) == 0, "A < value should clear C");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "0x05 - 0x10 wraps negative, setting N");
}

static void test_cpx_and_cpy(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xE0, 0x20, 0xC0, 0x10}; /* CPX #$20, CPY #$10 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.x = 0x20;
	cpu.y = 0x05;

	cpu6502_step(&cpu);
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "CPX should compare X, not A");

	cpu6502_step(&cpu);
	CHECK((cpu.p & CPU6502_FLAG_C) == 0, "CPY should compare Y, not A");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "0x05 - 0x10 wraps negative, setting N");
}

static void test_bit_flags_come_from_memory_not_the_and_result(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0010, 0xC0); /* bits 7 and 6 set, rest clear */
	uint8_t program[] = {0x24, 0x10}; /* BIT $10 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x0F; /* A & $C0 == 0 - the AND result itself is zero */

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x0F, "BIT must not modify A");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "the AND result is 0, so Z should be set");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "N must come from bit 7 of the memory byte, not the AND result");
	CHECK((cpu.p & CPU6502_FLAG_V) != 0, "V must come from bit 6 of the memory byte, not the AND result");
}

static void test_asl_accumulator_and_memory(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	bus_write8(&m.bus, 0x0010, 0x40);
	uint8_t program[] = {0x0A, 0x06, 0x10}; /* ASL A, ASL $10 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x81; /* bit 7 set */

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x02, "0x81 << 1 should be 0x02");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "the shifted-out bit 7 should set C");

	cpu6502_step(&cpu);
	CHECK(bus_read8(&m.bus, 0x0010) == 0x80, "ASL on memory should shift the byte in place");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "0x80 has bit 7 set");
	CHECK((cpu.p & CPU6502_FLAG_C) == 0, "0x40's bit 7 was clear, so C should clear this time");
}

static void test_lsr_sets_carry_from_bit0(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x4A}; /* LSR A */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x01;

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x00, "0x01 >> 1 should be 0");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "the shifted-out bit 0 should set C");
	CHECK((cpu.p & CPU6502_FLAG_Z) != 0, "result 0 should set Z");
}

static void test_rol_and_ror_use_incoming_carry(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x2A, 0x6A}; /* ROL A, ROR A */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x80;
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED | CPU6502_FLAG_C); /* C set going in */

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x01, "ROL should bring the incoming carry into bit 0");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "the outgoing bit 7 (was set) should set C again");

	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x80, "ROR should bring the incoming carry into bit 7");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "the outgoing bit 0 (was set) should set C again");
}

static void test_nop_just_advances_pc(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0xEA};
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.a = 0x42;
	cpu.p = CPU6502_FLAG_UNUSED;

	cpu6502_step(&cpu);
	CHECK(cpu.pc == 0x0201, "NOP should just advance past its own opcode byte");
	CHECK(cpu.a == 0x42, "NOP should not touch any register");
	CHECK(cpu.p == CPU6502_FLAG_UNUSED, "NOP should not touch any flag");
}

static void test_pha_pla_round_trip(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x48, 0x68}; /* PHA, PLA */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	uint8_t sp_before = cpu.sp;
	cpu.a = 0x77;

	cpu6502_step(&cpu);
	CHECK(cpu.sp == (uint8_t) (sp_before - 1), "PHA should decrement SP by one");
	CHECK(bus_read8(&m.bus, (uint16_t) (0x0100 | sp_before)) == 0x77, "PHA should write A to the stack");

	cpu.a = 0x00;
	cpu6502_step(&cpu);
	CHECK(cpu.a == 0x77, "PLA should restore A from the stack");
	CHECK(cpu.sp == sp_before, "PLA should bring SP back to where it started");
	CHECK((cpu.p & CPU6502_FLAG_Z) == 0, "PLA should update Z/N like a load - 0x77 is nonzero");
}

static void test_php_plp_round_trip_forces_bit5(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x08, 0x28}; /* PHP, PLP */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED | CPU6502_FLAG_C | CPU6502_FLAG_N);

	cpu6502_step(&cpu); /* PHP */
	cpu.p = CPU6502_FLAG_UNUSED; /* clobber flags directly (not via another stack op) before restoring */
	cpu6502_step(&cpu); /* PLP */
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "PLP should restore C");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "PLP should restore N");
	CHECK((cpu.p & CPU6502_FLAG_UNUSED) != 0, "bit 5 is hardwired to 1, forced regardless of what was pulled");
}

static void test_jmp_absolute(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t program[] = {0x4C, 0x00, 0x03}; /* JMP $0300 */
	cpu6502_load(&m.bus, 0x0200, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0200);

	cpu6502_step(&cpu);
	CHECK(cpu.pc == 0x0300, "JMP absolute should jump straight to the operand address");
}

static void test_jmp_indirect_page_wrap_bug(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	/* Pointer sits at $02FF - the low byte of the FETCHED pointer, not the
	 * low byte of the target. Real NMOS bug: the high byte of the pointer
	 * wraps to $0200, not $0300. */
	bus_write8(&m.bus, 0x02FF, 0x34);
	bus_write8(&m.bus, 0x0200, 0x12); /* wrong page on purpose - the bug */
	bus_write8(&m.bus, 0x0300, 0x99); /* what a non-buggy read would have used instead */
	uint8_t program[] = {0x6C, 0xFF, 0x02}; /* JMP ($02FF) */
	cpu6502_load(&m.bus, 0x0400, program, sizeof(program));
	machine_boot(&m, &cpu, 0x0400);

	cpu6502_step(&cpu);
	CHECK(cpu.pc == 0x1234, "JMP (Indirect) must reproduce the NMOS page-wrap bug, not read $0300");
}

static void test_jsr_rts_round_trip(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t caller[] = {0x20, 0x00, 0x03}; /* JSR $0300 */
	uint8_t callee[] = {0x60}; /* RTS */
	cpu6502_load(&m.bus, 0x0200, caller, sizeof(caller));
	cpu6502_load(&m.bus, 0x0300, callee, sizeof(callee));
	machine_boot(&m, &cpu, 0x0200);
	uint8_t sp_before = cpu.sp;

	cpu6502_step(&cpu); /* JSR */
	CHECK(cpu.pc == 0x0300, "JSR should jump to the subroutine");
	CHECK(cpu.sp == (uint8_t) (sp_before - 2), "JSR should push a 2-byte return address");

	cpu6502_step(&cpu); /* RTS */
	CHECK(cpu.pc == 0x0203, "RTS should return to the instruction right after the 3-byte JSR");
	CHECK(cpu.sp == sp_before, "RTS should bring SP back to where it started");
}

static void test_brk_rti_round_trip(void) {
	static TestMachine m;
	Cpu6502 cpu;
	machine_init(&m);
	uint8_t vector[2] = {0x00, 0x04}; /* IRQ vector -> $0400 */
	cpu6502_load(&m.bus, CPU6502_VECTOR_IRQ, vector, sizeof(vector));
	uint8_t at_0200[] = {0x00, 0x00}; /* BRK + its conventional padding byte */
	uint8_t handler[] = {0x40}; /* RTI */
	cpu6502_load(&m.bus, 0x0200, at_0200, sizeof(at_0200));
	cpu6502_load(&m.bus, 0x0400, handler, sizeof(handler));
	machine_boot(&m, &cpu, 0x0200);
	cpu.p = (uint8_t) (CPU6502_FLAG_UNUSED | CPU6502_FLAG_C | CPU6502_FLAG_N); /* I clear going in */
	uint8_t sp_before = cpu.sp;

	cpu6502_step(&cpu); /* BRK */
	CHECK(cpu.pc == 0x0400, "BRK should jump through the IRQ vector");
	CHECK((cpu.p & CPU6502_FLAG_I) != 0, "BRK should set I");
	CHECK(cpu.sp == (uint8_t) (sp_before - 3), "BRK should push a 2-byte return address plus status");

	cpu6502_step(&cpu); /* RTI */
	CHECK(cpu.pc == 0x0202, "RTI should resume 2 bytes past the original BRK, skipping its padding byte");
	CHECK(cpu.sp == sp_before, "RTI should bring SP back to where it started");
	CHECK((cpu.p & CPU6502_FLAG_C) != 0, "RTI should restore C");
	CHECK((cpu.p & CPU6502_FLAG_N) != 0, "RTI should restore N");
	CHECK((cpu.p & CPU6502_FLAG_I) == 0, "RTI should restore I to its pre-BRK (clear) state");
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
	test_ldx_immediate();
	test_ldx_zero_page();
	test_ldx_zero_page_y_wraps_within_zero_page();
	test_ldx_absolute();
	test_ldx_absolute_y_page_cross();
	test_ldy_immediate();
	test_ldy_zero_page();
	test_ldy_zero_page_x_wraps_within_zero_page();
	test_ldy_absolute();
	test_ldy_absolute_x_page_cross();
	test_sta_zero_page_leaves_flags_untouched();
	test_sta_absolute_x();
	test_sta_indexed_indirect();
	test_stx_zero_page_y();
	test_stx_absolute();
	test_sty_zero_page_x();
	test_sty_absolute();
	test_tax_and_txa();
	test_tay_and_tya();
	test_tsx_and_txs_flag_asymmetry();
	test_inx_dex_iny_dey();
	test_inc_dec_zero_page();
	test_inc_absolute_x();
	test_flag_instructions();
	test_branch_taken_forward();
	test_branch_not_taken_falls_through();
	test_branch_taken_backward();
	test_adc_simple_no_carry();
	test_adc_carry_out_no_overflow();
	test_adc_signed_overflow_no_carry();
	test_adc_honors_incoming_carry();
	test_sbc_no_borrow();
	test_sbc_with_borrow();
	test_and_or_eor();
	test_and_zero_result_sets_z();
	test_cmp_equal_and_less_than();
	test_cpx_and_cpy();
	test_bit_flags_come_from_memory_not_the_and_result();
	test_asl_accumulator_and_memory();
	test_lsr_sets_carry_from_bit0();
	test_rol_and_ror_use_incoming_carry();
	test_nop_just_advances_pc();
	test_pha_pla_round_trip();
	test_php_plp_round_trip_forces_bit5();
	test_jmp_absolute();
	test_jmp_indirect_page_wrap_bug();
	test_jsr_rts_round_trip();
	test_brk_rti_round_trip();
	test_illegal_opcode_does_not_advance_pc();

	if (failures == 0) {
		printf("All tests passed.\n");
		return 0;
	}
	printf("%d test(s) failed.\n", failures);
	return 1;
}
