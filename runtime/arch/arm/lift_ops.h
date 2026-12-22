#ifndef ELF_RUNTIME_ARCH_ARM_LIFT_OPS_H
#define ELF_RUNTIME_ARCH_ARM_LIFT_OPS_H

// What the A32 and T32 decoders share (private to arch/arm): each decodes its own encodings and
// says what the instruction does with these, so an operation's semantics are written once.

#include "cpu_state.h"
#include "lift.h"

typedef struct ArmLift {
    IrBlock *b;
    uint32_t at;      // the instruction's address
    int thumb;
    unsigned it;      // ITSTATE of the instruction
    uint64_t next;    // where execution goes on: the next instruction, with its execution state
    uint64_t follow;  // superblock: the branch target to go on lifting at, when `followed`
    int followed, can_follow;
    int ended;        // the block has its terminator
    // The condition of a conditional instruction, or IR_NONE. arm_put and its kin write under it
    // (a SELECT); what may fault, branch or write the state in a helper calls arm_gate first,
    // which leaves the block for `next` when the condition fails.
    IrValue pred;
} ArmLift;

// ---- Values --------------------------------------------------------------------------------------
IrValue arm_const(ArmLift *l, uint32_t v);
IrValue arm_const64(ArmLift *l, uint64_t v);
IrValue arm_zext(ArmLift *l, IrValue v32);  // i32 to i64
IrValue arm_sext(ArmLift *l, IrValue v32);
IrValue arm_low(ArmLift *l, IrValue v64);   // the low half of an i64
IrValue arm_high(ArmLift *l, IrValue v64);
IrValue arm_pair(ArmLift *l, IrValue lo, IrValue hi); // i64 of two i32
IrValue arm_extend(ArmLift *l, IrValue v32, unsigned bits, int is_signed); // its low 8 or 16 bits, to i32
IrValue arm_bin(ArmLift *l, IrOpcode op, IrValue x, IrValue y);
IrValue arm_bini(ArmLift *l, IrOpcode op, IrValue x, uint32_t imm);
IrValue arm_cond(ArmLift *l, unsigned cond); // an i32, 0 or 1
void arm_put_slot(ArmLift *l, uint32_t offset, IrValue v); // under the condition

// A register: r15 reads as the instruction's address plus 8 (A32) or 4 (T32). Writing r15 is a
// branch, which arm_branch_reg does: arm_put is for the others.
IrValue arm_get(ArmLift *l, unsigned r);
IrValue arm_address(ArmLift *l, unsigned r); // the same, as an i64
void arm_put(ArmLift *l, unsigned r, IrValue v);

// ---- Control -------------------------------------------------------------------------------------
void arm_gate(ArmLift *l);
void arm_undefined(ArmLift *l, uint32_t insn);
void arm_unimplemented(ArmLift *l, uint32_t insn);
void arm_branch(ArmLift *l, uint32_t target, int thumb, int link);
// To the address in `v`, whose bit 0 is the state it goes on in when `interwork`.
void arm_branch_reg(ArmLift *l, IrValue v, int interwork, IrJumpHint hint);
uint64_t arm_return_address(const ArmLift *l); // what a BL writes to lr
void arm_syscall(ArmLift *l, uint32_t insn, uint32_t imm);
void arm_breakpoint(ArmLift *l, uint32_t imm);

// ---- Data processing ------------------------------------------------------------------------------
typedef enum {
    ARM_AND, ARM_EOR, ARM_SUB, ARM_RSB, ARM_ADD, ARM_ADC, ARM_SBC, ARM_RSC,
    ARM_TST, ARM_TEQ, ARM_CMP, ARM_CMN, ARM_ORR, ARM_MOV, ARM_BIC, ARM_MVN,
    ARM_ORN, // T32 only; the others are A32's opcodes
} ArmAlu;

typedef struct {
    IrValue v;     // i32
    IrValue carry; // the shifter's carry out, or IR_NONE: C stays as it is
} ArmOperand;

ArmOperand arm_shift_imm(ArmLift *l, IrValue v, unsigned type, unsigned imm5, int want_carry);
ArmOperand arm_shift_reg(ArmLift *l, IrValue v, unsigned type, IrValue amount, int want_carry);
// `rn` is not used by MOV and MVN; rd == 15 branches (A32: with interworking).
void arm_alu(ArmLift *l, ArmAlu op, int set_flags, unsigned rd, IrValue rn, ArmOperand m, uint32_t insn);

typedef enum {
    ARM_MUL, ARM_MLA, ARM_MLS, ARM_UMAAL, ARM_UMULL, ARM_UMLAL, ARM_SMULL, ARM_SMLAL,
} ArmMul;
// lo is Rd of the 32-bit ones; ra the accumulator.
void arm_multiply(ArmLift *l, ArmMul op, int set_flags, unsigned lo, unsigned hi, unsigned rn, unsigned rm, unsigned ra);
// The signed halfword and dual multiplies: SMLAxy (ra 15: SMULxy), SMLAWy, SMLALxy, SMLAD, SMLSD ...
void arm_smlaxy(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int x, int y);
void arm_smlawy(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int y);
void arm_smlalxy(ArmLift *l, unsigned lo, unsigned hi, unsigned rn, unsigned rm, int x, int y);
void arm_smlad(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int swap, int subtract);
void arm_smlald(ArmLift *l, unsigned lo, unsigned hi, unsigned rn, unsigned rm, int swap, int subtract);
void arm_smmla(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra, int round, int subtract);
void arm_divide(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, int is_signed);
void arm_saturate(ArmLift *l, unsigned rd, IrValue a, IrValue b, unsigned kind, unsigned width);
// kind: 1 S, 2 Q, 3 SH, 5 U, 6 UQ, 7 UH; op: 0 ADD16, 1 ASX, 2 SAX, 3 SUB16, 4 ADD8, 7 SUB8 (A32's fields)
int arm_parallel(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned kind, unsigned op);
void arm_select_bytes(ArmLift *l, unsigned rd, unsigned rn, unsigned rm);
void arm_usad8(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned ra);
void arm_extend_add(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned rotate, unsigned kind); // A32's bits 22:20
void arm_reverse(ArmLift *l, unsigned rd, unsigned rm, unsigned kind); // 0 REV, 1 REV16, 2 RBIT, 3 REVSH
void arm_clz(ArmLift *l, unsigned rd, unsigned rm);
void arm_bitfield_extract(ArmLift *l, unsigned rd, unsigned rn, unsigned lsb, unsigned width, int is_signed);
void arm_bitfield_insert(ArmLift *l, unsigned rd, unsigned rn, unsigned lsb, unsigned msb); // rn 15: BFC
void arm_pack(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned imm5, int tb);
void arm_crc32(ArmLift *l, unsigned rd, unsigned rn, unsigned rm, unsigned size, int castagnoli);
void arm_movt(ArmLift *l, unsigned rd, uint32_t imm16);
void arm_mrs(ArmLift *l, unsigned rd);
void arm_msr(ArmLift *l, IrValue v, unsigned mask);

// ---- Memory --------------------------------------------------------------------------------------
// An address: base + offset (or - offset), written back to rn before or after the access.
typedef struct {
    IrValue addr;  // i64, what the access uses
    IrValue back;  // i32 to write to rn, or IR_NONE
    unsigned rn;
    unsigned flags; // IR_MEM_*
} ArmAddress;
ArmAddress arm_offset(ArmLift *l, unsigned rn, IrValue offset, int add, int index, int writeback);
void arm_load(ArmLift *l, unsigned rt, unsigned bytes, int is_signed, ArmAddress a);
void arm_store(ArmLift *l, unsigned rt, unsigned bytes, ArmAddress a);
void arm_load_dual(ArmLift *l, unsigned rt, unsigned rt2, ArmAddress a);
void arm_store_dual(ArmLift *l, unsigned rt, unsigned rt2, ArmAddress a);
void arm_load_multiple(ArmLift *l, unsigned rn, unsigned list, int writeback, int increment, int before);
void arm_store_multiple(ArmLift *l, unsigned rn, unsigned list, int writeback, int increment, int before);
void arm_load_exclusive(ArmLift *l, unsigned rt, unsigned rt2, unsigned rn, unsigned bytes, uint32_t offset);
void arm_store_exclusive(ArmLift *l, unsigned rd, unsigned rt, unsigned rt2, unsigned rn, unsigned bytes, uint32_t offset);
void arm_clrex(ArmLift *l);

// ---- The coprocessor space, VFP and NEON (lift_vfp.c) -----------------------------------------------
// In the A32 encoding; T32's is the same but for the bits its decoder moves. The condition is l's.
void arm_coprocessor(ArmLift *l, uint32_t insn);
void arm_coprocessor_uncond(ArmLift *l, uint32_t insn); // cond 1111: VSEL, VMAXNM, VRINT ..
void arm_neon(ArmLift *l, uint32_t insn);        // 1111 001U ...
void arm_neon_memory(ArmLift *l, uint32_t insn); // 1111 0100 ...

void arm_lift_thumb16(ArmLift *l, uint32_t insn);
void arm_lift_thumb32(ArmLift *l, uint32_t hw1, uint32_t hw2);

#endif
