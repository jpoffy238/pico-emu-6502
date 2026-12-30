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

/* READ: resolve an address, read the byte there, hand it to `apply` (a
 * register gets set from memory - LDA/LDX/LDY). STORE: resolve an address,
 * ask `store_value` for a byte (a register's own current value), write it
 * there (STA/STX/STY) - the opposite direction, no read at all. MODIFY:
 * resolve an address, read-modify-write it via `modify` (INC/DEC memory) -
 * `modify` computes the new byte and updates flags itself, same as `apply`
 * does for READ. IMPLIED: no address at all - `apply_implied` just acts
 * directly on registers (the T** transfers, INX/DEX/INY/DEY); `resolve` is
 * NULL on every IMPLIED row and cpu6502_step() never calls it. Real 6502
 * STORE/MODIFY opcodes also never carry a page-cross cycle penalty (they
 * always take the fixed worst-case cycle count) - `page_cross_penalty` is
 * false on every such row for that reason, though nothing consumes it yet
 * either way. Mirrors the Java project's own Operation.Kind switch in
 * TableInstruction.exeute() - all four kinds it uses, now that IMPLIED and
 * MODIFY are both needed too. BRANCH is its own fifth shape, deliberately
 * NOT forced into the others: the Java project hand-wrote branches
 * separately from its own TableInstruction for the same reason (see
 * cpu6502_step()'s own comment on it) - a relative branch's one operand
 * byte is a signed displacement applied to PC itself, not an address to
 * read/write/modify through. CONTROL is a sixth shape for the same reason
 * the Java project hand-wrote JMP/JSR/RTS/RTI/BRK entirely outside its own
 * TableInstruction: each needs genuinely bespoke PC/stack arithmetic (an
 * absolute jump, a push-then-jump, a pull-then-jump-plus-one, a full
 * software-interrupt stack frame) that doesn't fit any addressing-mode
 * shape above. A CONTROL row's function (stored in the same slot IMPLIED
 * uses - the signature is identical) owns `pc` completely, including
 * fetching any operand bytes itself, so cpu6502_step() skips its own
 * trailing operand-byte advance for this kind, same as it already does
 * for BRANCH. MODIFY also gets one extra wrinkle here: when `resolve` is
 * NULL on a MODIFY row, it's an Accumulator-mode shift/rotate (ASL/LSR/
 * ROL/ROR have both a memory form and an Accumulator form) - operates on
 * `cpu->a` directly, no bus access at all, mirroring the Java project's
 * own `mode == ACCUMULATOR` special case inside its MODIFY branch. */
typedef enum {
	OPKIND_READ,
	OPKIND_STORE,
	OPKIND_MODIFY,
	OPKIND_IMPLIED,
	OPKIND_BRANCH,
	OPKIND_CONTROL,
} OpcodeKind;

typedef struct {
	uint8_t opcode;
	AddrResolver resolve; /* NULL for OPKIND_IMPLIED/OPKIND_BRANCH */
	uint8_t operand_bytes;
	bool page_cross_penalty; /* tracked, not consumed yet - no cycle timing goal here */
	OpcodeKind kind;
	void (*apply)(Cpu6502 *cpu, uint8_t value); /* OPKIND_READ only */
	uint8_t (*store_value)(Cpu6502 *cpu); /* OPKIND_STORE only */
	uint8_t (*modify)(Cpu6502 *cpu, uint8_t value); /* OPKIND_MODIFY only */
	void (*apply_implied)(Cpu6502 *cpu); /* OPKIND_IMPLIED and OPKIND_CONTROL - same signature, reused */
	bool (*condition)(Cpu6502 *cpu); /* OPKIND_BRANCH only - true means take the branch */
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

/* The stack always lives in page 1 ($0100-$01FF); SP is just an 8-bit
 * offset into it. Push writes at the current SP then decrements; pull
 * increments SP then reads - mirrors the Java project's own CPU.push()/
 * pull() exactly. Used by PHA/PHP/PLA/PLP and by the CONTROL-kind
 * JSR/RTS/BRK/RTI below. */
/* JMP (Indirect)'s own famous NMOS bug, reproduced deliberately: if the
 * pointer address's low byte is $FF, the high byte is fetched from the
 * SAME page's $00 (wrapping), not the next page's $00 as a naive
 * read16_abs would. Fixed on 65C02, but this project targets real NMOS
 * behavior - only JMP ($6C) ever reads a pointer this way. */
static uint16_t read16_abs_page_wrap_bug(Cpu6502 *cpu, uint16_t at) {
	uint8_t lo = bus_read8(cpu->bus, at);
	uint16_t hi_addr = (uint16_t) ((at & 0xFF00) | ((at + 1) & 0x00FF));
	uint8_t hi = bus_read8(cpu->bus, hi_addr);
	return (uint16_t) ((hi << 8) | lo);
}

static void push8(Cpu6502 *cpu, uint8_t value) {
	bus_write8(cpu->bus, (uint16_t) (0x0100 | cpu->sp), value);
	cpu->sp = (uint8_t) (cpu->sp - 1);
}

static uint8_t pull8(Cpu6502 *cpu) {
	cpu->sp = (uint8_t) (cpu->sp + 1);
	return bus_read8(cpu->bus, (uint16_t) (0x0100 | cpu->sp));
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

static uint16_t resolve_zero_page_y(Cpu6502 *cpu) {
	uint8_t zp = bus_read8(cpu->bus, cpu->pc);
	return (uint8_t) (zp + cpu->y);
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

static void apply_ldx(Cpu6502 *cpu, uint8_t value) {
	cpu->x = value;
	cpu6502_update_nz(cpu, value);
}

static void apply_ldy(Cpu6502 *cpu, uint8_t value) {
	cpu->y = value;
	cpu6502_update_nz(cpu, value);
}

static uint8_t store_a(Cpu6502 *cpu) {
	return cpu->a;
}

static uint8_t store_x(Cpu6502 *cpu) {
	return cpu->x;
}

static uint8_t store_y(Cpu6502 *cpu) {
	return cpu->y;
}

static void transfer_ax(Cpu6502 *cpu) { /* TAX */
	cpu->x = cpu->a;
	cpu6502_update_nz(cpu, cpu->x);
}

static void transfer_xa(Cpu6502 *cpu) { /* TXA */
	cpu->a = cpu->x;
	cpu6502_update_nz(cpu, cpu->a);
}

static void transfer_ay(Cpu6502 *cpu) { /* TAY */
	cpu->y = cpu->a;
	cpu6502_update_nz(cpu, cpu->y);
}

static void transfer_ya(Cpu6502 *cpu) { /* TYA */
	cpu->a = cpu->y;
	cpu6502_update_nz(cpu, cpu->a);
}

static void transfer_sx(Cpu6502 *cpu) { /* TSX */
	cpu->x = cpu->sp;
	cpu6502_update_nz(cpu, cpu->x);
}

static void transfer_xs(Cpu6502 *cpu) { /* TXS - the one transfer that touches no flags at all */
	cpu->sp = cpu->x;
}

static void increment_x(Cpu6502 *cpu) { /* INX */
	cpu->x = (uint8_t) (cpu->x + 1);
	cpu6502_update_nz(cpu, cpu->x);
}

static void decrement_x(Cpu6502 *cpu) { /* DEX */
	cpu->x = (uint8_t) (cpu->x - 1);
	cpu6502_update_nz(cpu, cpu->x);
}

static void increment_y(Cpu6502 *cpu) { /* INY */
	cpu->y = (uint8_t) (cpu->y + 1);
	cpu6502_update_nz(cpu, cpu->y);
}

static void decrement_y(Cpu6502 *cpu) { /* DEY */
	cpu->y = (uint8_t) (cpu->y - 1);
	cpu6502_update_nz(cpu, cpu->y);
}

static uint8_t modify_inc(Cpu6502 *cpu, uint8_t value) {
	uint8_t result = (uint8_t) (value + 1);
	cpu6502_update_nz(cpu, result);
	return result;
}

static uint8_t modify_dec(Cpu6502 *cpu, uint8_t value) {
	uint8_t result = (uint8_t) (value - 1);
	cpu6502_update_nz(cpu, result);
	return result;
}

/* Flag instructions touch exactly the one named bit and nothing else -
 * never N/Z, unlike nearly everything above. There is deliberately no SEV:
 * real 6502 can only clear V directly (CLV); it's otherwise only ever set
 * as an ALU side effect. */
static void clear_carry(Cpu6502 *cpu) { /* CLC */
	cpu->p &= (uint8_t) ~CPU6502_FLAG_C;
}

static void set_carry(Cpu6502 *cpu) { /* SEC */
	cpu->p |= CPU6502_FLAG_C;
}

static void clear_interrupt_disable(Cpu6502 *cpu) { /* CLI */
	cpu->p &= (uint8_t) ~CPU6502_FLAG_I;
}

static void set_interrupt_disable(Cpu6502 *cpu) { /* SEI */
	cpu->p |= CPU6502_FLAG_I;
}

static void clear_decimal(Cpu6502 *cpu) { /* CLD */
	cpu->p &= (uint8_t) ~CPU6502_FLAG_D;
}

static void set_decimal(Cpu6502 *cpu) { /* SED */
	cpu->p |= CPU6502_FLAG_D;
}

static void clear_overflow(Cpu6502 *cpu) { /* CLV */
	cpu->p &= (uint8_t) ~CPU6502_FLAG_V;
}

/* Shared ADC/SBC core. Real 6502 hardware computes SBC as an ADC against
 * the ONE'S-COMPLEMENT of the operand through the exact same adder/carry
 * logic - apply_sbc below just calls this with `~value`, rather than
 * duplicating the carry/overflow math with subtraction instead of
 * addition. The well-known overflow formula, `~(a^m) & (a^result) & 0x80`:
 * overflow only when A and the (possibly-inverted) operand share a sign
 * and the result's sign differs from both.
 * NOTE: binary mode only - decimal mode (BCD, when the D flag is set) is
 * NOT implemented yet. D can be set/cleared (CLD/SED) but ADC/SBC always
 * do plain binary math regardless of D's state - a known, explicitly
 * deferred gap, not a silent bug. */
static void add_with_carry(Cpu6502 *cpu, uint8_t value) {
	uint8_t carry_in = (cpu->p & CPU6502_FLAG_C) ? 1 : 0;
	uint16_t sum = (uint16_t) (cpu->a + value + carry_in);
	uint8_t result = (uint8_t) sum;
	bool overflow = ((uint8_t) (~(cpu->a ^ value) & (cpu->a ^ result)) & 0x80) != 0;

	if (sum > 0xFF) {
		cpu->p |= CPU6502_FLAG_C;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_C;
	}
	if (overflow) {
		cpu->p |= CPU6502_FLAG_V;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_V;
	}
	cpu->a = result;
	cpu6502_update_nz(cpu, result);
}

static void apply_adc(Cpu6502 *cpu, uint8_t value) {
	add_with_carry(cpu, value);
}

static void apply_sbc(Cpu6502 *cpu, uint8_t value) {
	add_with_carry(cpu, (uint8_t) ~value);
}

static void apply_and(Cpu6502 *cpu, uint8_t value) {
	cpu->a = (uint8_t) (cpu->a & value);
	cpu6502_update_nz(cpu, cpu->a);
}

static void apply_ora(Cpu6502 *cpu, uint8_t value) {
	cpu->a = (uint8_t) (cpu->a | value);
	cpu6502_update_nz(cpu, cpu->a);
}

static void apply_eor(Cpu6502 *cpu, uint8_t value) {
	cpu->a = (uint8_t) (cpu->a ^ value);
	cpu6502_update_nz(cpu, cpu->a);
}

/* Shared CMP/CPX/CPY core: an unsigned compare that sets C/Z/N exactly as
 * if `reg - value` had been computed, but never writes the result back
 * and never touches V (unlike ADC/SBC - CMP-family instructions affect no
 * other flag). */
static void compare(Cpu6502 *cpu, uint8_t reg, uint8_t value) {
	uint8_t result = (uint8_t) (reg - value);
	if (reg >= value) {
		cpu->p |= CPU6502_FLAG_C;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_C;
	}
	cpu6502_update_nz(cpu, result);
}

static void apply_cmp(Cpu6502 *cpu, uint8_t value) {
	compare(cpu, cpu->a, value);
}

static void apply_cpx(Cpu6502 *cpu, uint8_t value) {
	compare(cpu, cpu->x, value);
}

static void apply_cpy(Cpu6502 *cpu, uint8_t value) {
	compare(cpu, cpu->y, value);
}

/* BIT is a real, easy-to-get-backward quirk: N and V come directly from
 * bits 7 and 6 of the MEMORY operand itself, not from the A&value result -
 * only Z is computed from the AND. A is never modified. */
static void apply_bit(Cpu6502 *cpu, uint8_t value) {
	uint8_t masked = (uint8_t) (cpu->a & value);
	if (masked == 0) {
		cpu->p |= CPU6502_FLAG_Z;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_Z;
	}
	if (value & 0x80) {
		cpu->p |= CPU6502_FLAG_N;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_N;
	}
	if (value & 0x40) {
		cpu->p |= CPU6502_FLAG_V;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_V;
	}
}

/* Shift/rotate family - each sets C from the bit that gets shifted OUT,
 * and N/Z from the result, same as every other MODIFY. ROL/ROR also pull
 * the INCOMING bit from the current C (a rotate, not a plain shift) -
 * that's the one real difference from ASL/LSR. */
static uint8_t modify_asl(Cpu6502 *cpu, uint8_t value) {
	bool carry_out = (value & 0x80) != 0;
	uint8_t result = (uint8_t) (value << 1);
	if (carry_out) {
		cpu->p |= CPU6502_FLAG_C;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_C;
	}
	cpu6502_update_nz(cpu, result);
	return result;
}

static uint8_t modify_lsr(Cpu6502 *cpu, uint8_t value) {
	bool carry_out = (value & 0x01) != 0;
	uint8_t result = (uint8_t) (value >> 1);
	if (carry_out) {
		cpu->p |= CPU6502_FLAG_C;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_C;
	}
	cpu6502_update_nz(cpu, result);
	return result;
}

static uint8_t modify_rol(Cpu6502 *cpu, uint8_t value) {
	uint8_t carry_in = (cpu->p & CPU6502_FLAG_C) ? 1 : 0;
	bool carry_out = (value & 0x80) != 0;
	uint8_t result = (uint8_t) ((value << 1) | carry_in);
	if (carry_out) {
		cpu->p |= CPU6502_FLAG_C;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_C;
	}
	cpu6502_update_nz(cpu, result);
	return result;
}

static uint8_t modify_ror(Cpu6502 *cpu, uint8_t value) {
	uint8_t carry_in = (uint8_t) ((cpu->p & CPU6502_FLAG_C) ? 0x80 : 0);
	bool carry_out = (value & 0x01) != 0;
	uint8_t result = (uint8_t) ((value >> 1) | carry_in);
	if (carry_out) {
		cpu->p |= CPU6502_FLAG_C;
	} else {
		cpu->p &= (uint8_t) ~CPU6502_FLAG_C;
	}
	cpu6502_update_nz(cpu, result);
	return result;
}

static void do_nothing(Cpu6502 *cpu) { /* NOP */
	(void) cpu;
}

/* PHA/PLA affect A the same way a load would (PLA updates N/Z); PHP/PLP
 * never touch N/Z themselves - they move the WHOLE status byte. Both
 * pushes force bits 4 (B) and 5 (unused) to 1 - on real hardware, bit 5 is
 * hardwired and B is only ever 0 when a genuine NMI/IRQ (not software)
 * pushed the status, which can't happen via PHP. PLP forces bit 5 back to
 * 1 regardless of what was pulled, for the same hardwired reason. */
static void push_a(Cpu6502 *cpu) { /* PHA */
	push8(cpu, cpu->a);
}

static void push_status(Cpu6502 *cpu) { /* PHP */
	push8(cpu, (uint8_t) (cpu->p | CPU6502_FLAG_B | CPU6502_FLAG_UNUSED));
}

static void pull_a(Cpu6502 *cpu) { /* PLA */
	cpu->a = pull8(cpu);
	cpu6502_update_nz(cpu, cpu->a);
}

static void pull_status(Cpu6502 *cpu) { /* PLP */
	cpu->p = (uint8_t) (pull8(cpu) | CPU6502_FLAG_UNUSED);
}

/* CONTROL-kind functions - each owns `pc` (and the stack, where relevant)
 * completely; see OpcodeKind's own comment for why these can't fit any
 * other shape. `cpu->pc` is already past the opcode byte when each of
 * these runs (cpu6502_step()'s common prologue), pointing at the first
 * operand byte, same starting point every AddrResolver gets. */
static void control_jmp_absolute(Cpu6502 *cpu) { /* JMP $4C */
	cpu->pc = read16_abs(cpu, cpu->pc);
}

static void control_jmp_indirect(Cpu6502 *cpu) { /* JMP $6C */
	uint16_t pointer = read16_abs(cpu, cpu->pc);
	cpu->pc = read16_abs_page_wrap_bug(cpu, pointer);
}

static void control_jsr(Cpu6502 *cpu) { /* JSR $20 */
	uint16_t target = read16_abs(cpu, cpu->pc);
	/* JSR pushes the address of its OWN last byte, not the address of the
	 * next instruction - `cpu->pc` currently points at the low operand
	 * byte, so the high operand byte (the instruction's last byte) is at
	 * `cpu->pc + 1`. RTS undoes this with its own matching +1. */
	uint16_t return_address = (uint16_t) (cpu->pc + 1);
	push8(cpu, (uint8_t) (return_address >> 8));
	push8(cpu, (uint8_t) (return_address & 0xFF));
	cpu->pc = target;
}

static void control_rts(Cpu6502 *cpu) { /* RTS $60 */
	uint8_t lo = pull8(cpu);
	uint8_t hi = pull8(cpu);
	uint16_t return_address = (uint16_t) ((hi << 8) | lo);
	cpu->pc = (uint16_t) (return_address + 1);
}

static void control_brk(Cpu6502 *cpu) { /* BRK $00 */
	/* Real hardware increments PC one extra time here, skipping a padding/
	 * signature byte after the opcode - BRK is conventionally treated as
	 * a 2-byte instruction for exactly this reason, even though nothing
	 * about its own behavior reads that second byte. */
	cpu->pc = (uint16_t) (cpu->pc + 1);
	push8(cpu, (uint8_t) (cpu->pc >> 8));
	push8(cpu, (uint8_t) (cpu->pc & 0xFF));
	push8(cpu, (uint8_t) (cpu->p | CPU6502_FLAG_B | CPU6502_FLAG_UNUSED));
	cpu->p |= CPU6502_FLAG_I;
	cpu->pc = read16_abs(cpu, CPU6502_VECTOR_IRQ);
}

static void control_rti(Cpu6502 *cpu) { /* RTI $40 */
	cpu->p = (uint8_t) (pull8(cpu) | CPU6502_FLAG_UNUSED);
	uint8_t lo = pull8(cpu);
	uint8_t hi = pull8(cpu);
	/* Unlike RTS, no +1 here - BRK/a real hardware interrupt already
	 * pushed the exact address execution should resume at. */
	cpu->pc = (uint16_t) ((hi << 8) | lo);
}

/* Branch conditions - each pair tests the opposite sense of the same bit. */
static bool cond_pl(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_N) == 0; } /* BPL */
static bool cond_mi(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_N) != 0; } /* BMI */
static bool cond_vc(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_V) == 0; } /* BVC */
static bool cond_vs(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_V) != 0; } /* BVS */
static bool cond_cc(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_C) == 0; } /* BCC */
static bool cond_cs(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_C) != 0; } /* BCS */
static bool cond_ne(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_Z) == 0; } /* BNE */
static bool cond_eq(Cpu6502 *cpu) { return (cpu->p & CPU6502_FLAG_Z) != 0; } /* BEQ */

static const OpcodeRow OPCODE_TABLE[] = {
    {0xA9, resolve_immediate, 1, false, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    {0xA5, resolve_zero_page, 1, false, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    {0xB5, resolve_zero_page_x, 1, false, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    {0xAD, resolve_absolute, 2, false, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    {0xBD, resolve_absolute_x, 2, true, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    {0xB9, resolve_absolute_y, 2, true, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    {0xA1, resolve_indexed_indirect, 1, false, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    {0xB1, resolve_indirect_indexed, 1, true, OPKIND_READ, apply_lda, NULL, NULL, NULL, NULL},
    /* LDX has no Zero Page,X (X can't index itself) and none of LDA's
     * (Indirect,X)/(Indirect,Y) forms - those two are accumulator-only
     * addressing modes. Zero Page,Y and Absolute,Y use Y instead, for the
     * same reason. */
    {0xA2, resolve_immediate, 1, false, OPKIND_READ, apply_ldx, NULL, NULL, NULL, NULL},
    {0xA6, resolve_zero_page, 1, false, OPKIND_READ, apply_ldx, NULL, NULL, NULL, NULL},
    {0xB6, resolve_zero_page_y, 1, false, OPKIND_READ, apply_ldx, NULL, NULL, NULL, NULL},
    {0xAE, resolve_absolute, 2, false, OPKIND_READ, apply_ldx, NULL, NULL, NULL, NULL},
    {0xBE, resolve_absolute_y, 2, true, OPKIND_READ, apply_ldx, NULL, NULL, NULL, NULL},
    /* LDY mirrors LDX with X/Y swapped: no Zero Page,Y/Absolute,Y (Y can't
     * index itself) and no indirect forms - uses the same Zero Page,X and
     * Absolute,X resolvers LDA already needed, no new resolver required. */
    {0xA0, resolve_immediate, 1, false, OPKIND_READ, apply_ldy, NULL, NULL, NULL, NULL},
    {0xA4, resolve_zero_page, 1, false, OPKIND_READ, apply_ldy, NULL, NULL, NULL, NULL},
    {0xB4, resolve_zero_page_x, 1, false, OPKIND_READ, apply_ldy, NULL, NULL, NULL, NULL},
    {0xAC, resolve_absolute, 2, false, OPKIND_READ, apply_ldy, NULL, NULL, NULL, NULL},
    {0xBC, resolve_absolute_x, 2, true, OPKIND_READ, apply_ldy, NULL, NULL, NULL, NULL},
    /* STA: every LDA addressing mode except Immediate (storing "to an
     * immediate operand" is meaningless) - real 6502 STORE opcodes never
     * carry a page-cross penalty, unlike their READ counterparts. */
    {0x85, resolve_zero_page, 1, false, OPKIND_STORE, NULL, store_a, NULL, NULL, NULL},
    {0x95, resolve_zero_page_x, 1, false, OPKIND_STORE, NULL, store_a, NULL, NULL, NULL},
    {0x8D, resolve_absolute, 2, false, OPKIND_STORE, NULL, store_a, NULL, NULL, NULL},
    {0x9D, resolve_absolute_x, 2, false, OPKIND_STORE, NULL, store_a, NULL, NULL, NULL},
    {0x99, resolve_absolute_y, 2, false, OPKIND_STORE, NULL, store_a, NULL, NULL, NULL},
    {0x81, resolve_indexed_indirect, 1, false, OPKIND_STORE, NULL, store_a, NULL, NULL, NULL},
    {0x91, resolve_indirect_indexed, 1, false, OPKIND_STORE, NULL, store_a, NULL, NULL, NULL},
    /* STX: real 6502 has only Zero Page/Zero Page,Y/Absolute - no indexed
     * Absolute form at all, store or otherwise. */
    {0x86, resolve_zero_page, 1, false, OPKIND_STORE, NULL, store_x, NULL, NULL, NULL},
    {0x96, resolve_zero_page_y, 1, false, OPKIND_STORE, NULL, store_x, NULL, NULL, NULL},
    {0x8E, resolve_absolute, 2, false, OPKIND_STORE, NULL, store_x, NULL, NULL, NULL},
    /* STY: mirrors STX with X/Y swapped - Zero Page/Zero Page,X/Absolute. */
    {0x84, resolve_zero_page, 1, false, OPKIND_STORE, NULL, store_y, NULL, NULL, NULL},
    {0x94, resolve_zero_page_x, 1, false, OPKIND_STORE, NULL, store_y, NULL, NULL, NULL},
    {0x8C, resolve_absolute, 2, false, OPKIND_STORE, NULL, store_y, NULL, NULL, NULL},
    /* Register transfers - all IMPLIED, no resolver/operand bytes at all.
     * TXS is the one real-hardware exception that touches no flags. */
    {0xAA, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, transfer_ax, NULL}, /* TAX */
    {0x8A, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, transfer_xa, NULL}, /* TXA */
    {0xA8, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, transfer_ay, NULL}, /* TAY */
    {0x98, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, transfer_ya, NULL}, /* TYA */
    {0xBA, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, transfer_sx, NULL}, /* TSX */
    {0x9A, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, transfer_xs, NULL}, /* TXS */
    /* X/Y increment/decrement - also IMPLIED, register-only. */
    {0xE8, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, increment_x, NULL}, /* INX */
    {0xCA, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, decrement_x, NULL}, /* DEX */
    {0xC8, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, increment_y, NULL}, /* INY */
    {0x88, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, decrement_y, NULL}, /* DEY */
    /* Memory INC/DEC - MODIFY, real 6502 has no accumulator form (that's a
     * 65C02 addition) so only the four memory addressing modes exist. */
    {0xE6, resolve_zero_page, 1, false, OPKIND_MODIFY, NULL, NULL, modify_inc, NULL, NULL},
    {0xF6, resolve_zero_page_x, 1, false, OPKIND_MODIFY, NULL, NULL, modify_inc, NULL, NULL},
    {0xEE, resolve_absolute, 2, false, OPKIND_MODIFY, NULL, NULL, modify_inc, NULL, NULL},
    {0xFE, resolve_absolute_x, 2, false, OPKIND_MODIFY, NULL, NULL, modify_inc, NULL, NULL},
    {0xC6, resolve_zero_page, 1, false, OPKIND_MODIFY, NULL, NULL, modify_dec, NULL, NULL},
    {0xD6, resolve_zero_page_x, 1, false, OPKIND_MODIFY, NULL, NULL, modify_dec, NULL, NULL},
    {0xCE, resolve_absolute, 2, false, OPKIND_MODIFY, NULL, NULL, modify_dec, NULL, NULL},
    {0xDE, resolve_absolute_x, 2, false, OPKIND_MODIFY, NULL, NULL, modify_dec, NULL, NULL},
    /* Flag instructions - IMPLIED, touch only their one named bit. No SEV
     * (see clear_overflow's own comment). */
    {0x18, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, clear_carry, NULL}, /* CLC */
    {0x38, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, set_carry, NULL}, /* SEC */
    {0x58, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, clear_interrupt_disable, NULL}, /* CLI */
    {0x78, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, set_interrupt_disable, NULL}, /* SEI */
    {0xD8, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, clear_decimal, NULL}, /* CLD */
    {0xF8, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, set_decimal, NULL}, /* SED */
    {0xB8, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, clear_overflow, NULL}, /* CLV */
    /* Relative branches - one signed displacement byte, see cpu6502_step()
     * for how it's applied. */
    {0x10, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_pl}, /* BPL */
    {0x30, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_mi}, /* BMI */
    {0x50, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_vc}, /* BVC */
    {0x70, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_vs}, /* BVS */
    {0x90, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_cc}, /* BCC */
    {0xB0, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_cs}, /* BCS */
    {0xD0, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_ne}, /* BNE */
    {0xF0, NULL, 1, false, OPKIND_BRANCH, NULL, NULL, NULL, NULL, cond_eq}, /* BEQ */
    /* ALU family - ADC/SBC/AND/ORA/EOR/CMP all share LDA's own full
     * 8-mode set. Decimal mode is NOT implemented for ADC/SBC yet - see
     * add_with_carry's own comment. */
    {0x69, resolve_immediate, 1, false, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0x65, resolve_zero_page, 1, false, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0x75, resolve_zero_page_x, 1, false, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0x6D, resolve_absolute, 2, false, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0x7D, resolve_absolute_x, 2, true, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0x79, resolve_absolute_y, 2, true, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0x61, resolve_indexed_indirect, 1, false, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0x71, resolve_indirect_indexed, 1, true, OPKIND_READ, apply_adc, NULL, NULL, NULL, NULL},
    {0xE9, resolve_immediate, 1, false, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0xE5, resolve_zero_page, 1, false, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0xF5, resolve_zero_page_x, 1, false, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0xED, resolve_absolute, 2, false, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0xFD, resolve_absolute_x, 2, true, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0xF9, resolve_absolute_y, 2, true, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0xE1, resolve_indexed_indirect, 1, false, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0xF1, resolve_indirect_indexed, 1, true, OPKIND_READ, apply_sbc, NULL, NULL, NULL, NULL},
    {0x29, resolve_immediate, 1, false, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x25, resolve_zero_page, 1, false, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x35, resolve_zero_page_x, 1, false, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x2D, resolve_absolute, 2, false, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x3D, resolve_absolute_x, 2, true, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x39, resolve_absolute_y, 2, true, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x21, resolve_indexed_indirect, 1, false, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x31, resolve_indirect_indexed, 1, true, OPKIND_READ, apply_and, NULL, NULL, NULL, NULL},
    {0x09, resolve_immediate, 1, false, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x05, resolve_zero_page, 1, false, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x15, resolve_zero_page_x, 1, false, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x0D, resolve_absolute, 2, false, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x1D, resolve_absolute_x, 2, true, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x19, resolve_absolute_y, 2, true, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x01, resolve_indexed_indirect, 1, false, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x11, resolve_indirect_indexed, 1, true, OPKIND_READ, apply_ora, NULL, NULL, NULL, NULL},
    {0x49, resolve_immediate, 1, false, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0x45, resolve_zero_page, 1, false, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0x55, resolve_zero_page_x, 1, false, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0x4D, resolve_absolute, 2, false, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0x5D, resolve_absolute_x, 2, true, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0x59, resolve_absolute_y, 2, true, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0x41, resolve_indexed_indirect, 1, false, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0x51, resolve_indirect_indexed, 1, true, OPKIND_READ, apply_eor, NULL, NULL, NULL, NULL},
    {0xC9, resolve_immediate, 1, false, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    {0xC5, resolve_zero_page, 1, false, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    {0xD5, resolve_zero_page_x, 1, false, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    {0xCD, resolve_absolute, 2, false, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    {0xDD, resolve_absolute_x, 2, true, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    {0xD9, resolve_absolute_y, 2, true, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    {0xC1, resolve_indexed_indirect, 1, false, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    {0xD1, resolve_indirect_indexed, 1, true, OPKIND_READ, apply_cmp, NULL, NULL, NULL, NULL},
    /* CPX/CPY: real 6502 restricts these to Immediate/Zero Page/Absolute -
     * no indexed or indirect forms at all (X/Y can't index themselves,
     * same reasoning as LDX/LDY/STX/STY's own gaps). */
    {0xE0, resolve_immediate, 1, false, OPKIND_READ, apply_cpx, NULL, NULL, NULL, NULL},
    {0xE4, resolve_zero_page, 1, false, OPKIND_READ, apply_cpx, NULL, NULL, NULL, NULL},
    {0xEC, resolve_absolute, 2, false, OPKIND_READ, apply_cpx, NULL, NULL, NULL, NULL},
    {0xC0, resolve_immediate, 1, false, OPKIND_READ, apply_cpy, NULL, NULL, NULL, NULL},
    {0xC4, resolve_zero_page, 1, false, OPKIND_READ, apply_cpy, NULL, NULL, NULL, NULL},
    {0xCC, resolve_absolute, 2, false, OPKIND_READ, apply_cpy, NULL, NULL, NULL, NULL},
    /* BIT: only Zero Page/Absolute on NMOS 6502 - the Immediate form
     * ($89) is a 65C02-only addition. */
    {0x24, resolve_zero_page, 1, false, OPKIND_READ, apply_bit, NULL, NULL, NULL, NULL},
    {0x2C, resolve_absolute, 2, false, OPKIND_READ, apply_bit, NULL, NULL, NULL, NULL},
    /* Shift/rotate - Accumulator form has resolve==NULL (operates on A
     * directly, see OpcodeKind's own comment); memory forms reuse the
     * same resolvers INC/DEC already needed. No 65C02-only Indirect form. */
    {0x0A, NULL, 0, false, OPKIND_MODIFY, NULL, NULL, modify_asl, NULL, NULL}, /* ASL A */
    {0x06, resolve_zero_page, 1, false, OPKIND_MODIFY, NULL, NULL, modify_asl, NULL, NULL},
    {0x16, resolve_zero_page_x, 1, false, OPKIND_MODIFY, NULL, NULL, modify_asl, NULL, NULL},
    {0x0E, resolve_absolute, 2, false, OPKIND_MODIFY, NULL, NULL, modify_asl, NULL, NULL},
    {0x1E, resolve_absolute_x, 2, false, OPKIND_MODIFY, NULL, NULL, modify_asl, NULL, NULL},
    {0x4A, NULL, 0, false, OPKIND_MODIFY, NULL, NULL, modify_lsr, NULL, NULL}, /* LSR A */
    {0x46, resolve_zero_page, 1, false, OPKIND_MODIFY, NULL, NULL, modify_lsr, NULL, NULL},
    {0x56, resolve_zero_page_x, 1, false, OPKIND_MODIFY, NULL, NULL, modify_lsr, NULL, NULL},
    {0x4E, resolve_absolute, 2, false, OPKIND_MODIFY, NULL, NULL, modify_lsr, NULL, NULL},
    {0x5E, resolve_absolute_x, 2, false, OPKIND_MODIFY, NULL, NULL, modify_lsr, NULL, NULL},
    {0x2A, NULL, 0, false, OPKIND_MODIFY, NULL, NULL, modify_rol, NULL, NULL}, /* ROL A */
    {0x26, resolve_zero_page, 1, false, OPKIND_MODIFY, NULL, NULL, modify_rol, NULL, NULL},
    {0x36, resolve_zero_page_x, 1, false, OPKIND_MODIFY, NULL, NULL, modify_rol, NULL, NULL},
    {0x2E, resolve_absolute, 2, false, OPKIND_MODIFY, NULL, NULL, modify_rol, NULL, NULL},
    {0x3E, resolve_absolute_x, 2, false, OPKIND_MODIFY, NULL, NULL, modify_rol, NULL, NULL},
    {0x6A, NULL, 0, false, OPKIND_MODIFY, NULL, NULL, modify_ror, NULL, NULL}, /* ROR A */
    {0x66, resolve_zero_page, 1, false, OPKIND_MODIFY, NULL, NULL, modify_ror, NULL, NULL},
    {0x76, resolve_zero_page_x, 1, false, OPKIND_MODIFY, NULL, NULL, modify_ror, NULL, NULL},
    {0x6E, resolve_absolute, 2, false, OPKIND_MODIFY, NULL, NULL, modify_ror, NULL, NULL},
    {0x7E, resolve_absolute_x, 2, false, OPKIND_MODIFY, NULL, NULL, modify_ror, NULL, NULL},
    /* NOP and the stack ops - all IMPLIED. */
    {0xEA, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, do_nothing, NULL}, /* NOP */
    {0x48, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, push_a, NULL}, /* PHA */
    {0x08, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, push_status, NULL}, /* PHP */
    {0x68, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, pull_a, NULL}, /* PLA */
    {0x28, NULL, 0, false, OPKIND_IMPLIED, NULL, NULL, NULL, pull_status, NULL}, /* PLP */
    /* Control flow - CONTROL kind, each owns pc (and the stack, where
     * relevant) completely; see control_jsr's own comment for the real
     * off-by-one JSR/RTS share, and control_jmp_indirect's for the NMOS
     * page-wrap bug JMP (Indirect) reproduces on purpose. */
    {0x4C, NULL, 0, false, OPKIND_CONTROL, NULL, NULL, NULL, control_jmp_absolute, NULL},
    {0x6C, NULL, 0, false, OPKIND_CONTROL, NULL, NULL, NULL, control_jmp_indirect, NULL},
    {0x20, NULL, 0, false, OPKIND_CONTROL, NULL, NULL, NULL, control_jsr, NULL},
    {0x60, NULL, 0, false, OPKIND_CONTROL, NULL, NULL, NULL, control_rts, NULL},
    {0x00, NULL, 0, false, OPKIND_CONTROL, NULL, NULL, NULL, control_brk, NULL},
    {0x40, NULL, 0, false, OPKIND_CONTROL, NULL, NULL, NULL, control_rti, NULL},
};
#define OPCODE_TABLE_COUNT (sizeof(OPCODE_TABLE) / sizeof(OPCODE_TABLE[0]))

/* OPCODE_TABLE indexed by opcode, filled on first use. Searching the table
 * for every instruction was most of the time each instruction took. */
static const OpcodeRow *rows_by_opcode[256];
static bool rows_indexed;

static const OpcodeRow *find_row(uint8_t opcode) {
	if (!rows_indexed) {
		for (size_t i = 0; i < OPCODE_TABLE_COUNT; i++) {
			rows_by_opcode[OPCODE_TABLE[i].opcode] = &OPCODE_TABLE[i];
		}
		rows_indexed = true;
	}
	return rows_by_opcode[opcode];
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

	if (row->kind == OPKIND_IMPLIED) {
		row->apply_implied(cpu);
	} else if (row->kind == OPKIND_CONTROL) {
		/* Reuses the apply_implied slot (identical signature) - the
		 * function owns pc completely, including any operand bytes, so
		 * skip the generic trailing advance entirely, same as BRANCH. */
		row->apply_implied(cpu);
		return CPU6502_OK;
	} else if (row->kind == OPKIND_MODIFY && row->resolve == NULL) {
		/* Accumulator-mode shift/rotate - see OpcodeKind's own comment. */
		cpu->a = row->modify(cpu, cpu->a);
	} else if (row->kind == OPKIND_BRANCH) {
		/* The displacement byte must be read from `pc` BEFORE it advances
		 * past it (same as every other operand byte), but the signed
		 * offset itself is added to `pc` AFTER that advance - real 6502
		 * branches are relative to the address of the NEXT instruction,
		 * not the branch opcode itself. That's why this can't reuse the
		 * generic resolve-an-address shape every other kind uses: there is
		 * no memory operand to read/write here at all, just PC arithmetic. */
		int8_t delta = (int8_t) bus_read8(cpu->bus, cpu->pc);
		cpu->pc = (uint16_t) (cpu->pc + row->operand_bytes);
		if (row->condition(cpu)) {
			cpu->pc = (uint16_t) (cpu->pc + delta);
		}
		return CPU6502_OK;
	} else {
		uint16_t address = row->resolve(cpu);
		switch (row->kind) {
		case OPKIND_READ: {
			uint8_t value = bus_read8(cpu->bus, address);
			row->apply(cpu, value);
			break;
		}
		case OPKIND_STORE:
			bus_write8(cpu->bus, address, row->store_value(cpu));
			break;
		case OPKIND_MODIFY: {
			uint8_t value = bus_read8(cpu->bus, address);
			uint8_t result = row->modify(cpu, value);
			bus_write8(cpu->bus, address, result);
			break;
		}
		case OPKIND_IMPLIED:
		case OPKIND_BRANCH:
		case OPKIND_CONTROL:
			break; /* unreachable - all handled above */
		}
	}

	cpu->pc = (uint16_t) (cpu->pc + row->operand_bytes);
	return CPU6502_OK;
}

void cpu6502_load(Bus *bus, uint16_t addr, const uint8_t *data, size_t len) {
	for (size_t i = 0; i < len; i++) {
		bus_write8(bus, (uint16_t) (addr + i), data[i]);
	}
}
