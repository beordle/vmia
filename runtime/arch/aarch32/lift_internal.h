#ifndef ELF_RUNTIME_ARCH_AARCH32_LIFT_INTERNAL_H
#define ELF_RUNTIME_ARCH_AARCH32_LIFT_INTERNAL_H

// What the A32 decoder (lift.c) and the T32 decoder (lift_t32.c) share: one instruction's
// context, and the semantics both encodings reach, each emitted once (the Arm ARM's pseudocode
// functions: Shift_C, AddWithCarry, the load/store forms, LoadWritePC ...).
//
// Conditional execution. An A32 condition or an IT block's makes an instruction conditional
// (A32Lift.cond). Instructions that only write registers and flags write select(cond, new, old)
// (wr_reg, wr_flag), so the block goes on through them; the others (memory, branches to a
// register, system) first leave the block to the next instruction when the condition fails
// (skip_unless), which is then not part of the instruction's writes (ir.h's precise state).

#include "lift.h"
#include "../aarch64/cpu_state.h"

#include <stdint.h>

typedef struct A32Lift {
    IrBlock *b;
    uint32_t addr;     // the instruction's address
    unsigned size;     // its bytes: 4, or 2 for a 16-bit T32 instruction
    int thumb;
    unsigned it;       // ITSTATE before it (T32)
    unsigned next_it;  // ITSTATE after it (an IT instruction sets it)
    uint64_t key;      // its key (lift.h)
    uint64_t next_key; // the next instruction's
    IrValue cond;      // the condition, IR_NONE when it always executes
    uint32_t word;     // the encoding (T32 32-bit: first halfword high), for traps
} A32Lift;

// Data processing operations: A32's opcode numbers, then T32's ORN.
enum {
    A32_AND, A32_EOR, A32_SUB, A32_RSB, A32_ADD, A32_ADC, A32_SBC, A32_RSC,
    A32_TST, A32_TEQ, A32_CMP, A32_CMN, A32_ORR, A32_MOV, A32_BIC, A32_MVN,
    A32_ORN,
};

enum { A32_LSL, A32_LSR, A32_ASR, A32_ROR }; // shift types; ROR #0 is RRX

// Results of an instruction's lift: go on with the next, or the block ended.
enum { A32_NEXT = 0, A32_ENDED = 1 };

// ---- Values ----
IrValue a32_c32(A32Lift *L, uint32_t v);
// An address of the code's own, one that depends on where the block runs (IR_CONST_PC): any value
// made from L->addr is made with this, never with a32_c32 (IrBlock.relocatable).
IrValue a32_code_address(A32Lift *L, uint32_t address);
IrValue a32_pc_value(A32Lift *L);  // what reading PC gives: +8 (A32), +4 (T32)
IrValue a32_pc_align(A32Lift *L);  // Align(PC, 4)
IrValue a32_rd(A32Lift *L, unsigned r); // R[r], PC's value for 15
IrValue a32_flag(A32Lift *L, uint32_t slot);
IrValue a32_cond(A32Lift *L, unsigned cc); // ConditionPassed of cc (14, 15: 1)

// ---- Writes ----
void a32_set_cond(A32Lift *L, unsigned cc); // the instruction executes under cc
void a32_skip_unless(A32Lift *L);           // leave the block when it does not
void a32_wr_reg(A32Lift *L, unsigned r, IrValue v); // r < 15
void a32_wr_flag(A32Lift *L, uint32_t slot, IrValue v);
void a32_wr_nz(A32Lift *L, IrValue res);
void a32_q_or(A32Lift *L, IrValue overflow); // Q |= overflow (i32)

// ---- Ends of a block ----
int a32_jump(A32Lift *L, uint64_t key);                     // to a known key
int a32_bx(A32Lift *L, IrValue target, IrJumpHint hint);     // BXWritePC: interworking
int a32_branch_write_pc(A32Lift *L, IrValue target);         // BranchWritePC
int a32_alu_write_pc(A32Lift *L, IrValue target);            // ALUWritePC
int a32_undefined(A32Lift *L);                               // UNDEFINED: SIGILL here
int a32_unimplemented(A32Lift *L);                           // not translated (VFP, NEON): SIGILL here
int a32_svc(A32Lift *L);
int a32_bkpt(A32Lift *L, uint32_t imm);

// ---- Semantics ----
// Shift_C by an immediate (type, imm5 as encoded: LSR/ASR #0 are #32, ROR #0 is RRX); *carry is
// the carry out, IR_NONE when C stays.
IrValue a32_shift_imm(A32Lift *L, unsigned type, unsigned imm5, IrValue v, IrValue *carry);
// Shift_C by the bottom byte of a register.
IrValue a32_shift_reg(A32Lift *L, unsigned type, IrValue amount, IrValue v, IrValue *carry);
// The rotated immediate's carry: IR_NONE when the rotation is 0.
IrValue a32_imm_carry(A32Lift *L, uint32_t value, unsigned rotation);
// A data processing operation; S sets the flags (carry: the shifter's, IR_NONE to keep C).
int a32_dp(A32Lift *L, unsigned op, int s, unsigned rd, IrValue a, IrValue b, IrValue carry);

// Multiplies. kinds of a32_mul: MUL, MLA, MLS; a32_mul_long: UMULL, UMLAL, SMULL, SMLAL, UMAAL.
enum { A32_MUL, A32_MLA, A32_MLS };
int a32_mul(A32Lift *L, unsigned kind, int s, unsigned rd, unsigned rn, unsigned rm, unsigned ra);
enum { A32_UMULL, A32_UMLAL, A32_SMULL, A32_SMLAL, A32_UMAAL };
int a32_mul_long(A32Lift *L, unsigned kind, int s, unsigned rdlo, unsigned rdhi, unsigned rn, unsigned rm);
// SMLA<x><y>, SMUL<x><y> (ra 15 for none when mul_only), SMLAW<y>/SMULW<y>, SMLAL<x><y>.
int a32_smla_xy(A32Lift *L, int accumulate, unsigned rd, unsigned rn, unsigned rm, unsigned ra, unsigned x, unsigned y);
int a32_smlaw(A32Lift *L, int accumulate, unsigned rd, unsigned rn, unsigned rm, unsigned ra, unsigned y);
int a32_smlal_xy(A32Lift *L, unsigned rdlo, unsigned rdhi, unsigned rn, unsigned rm, unsigned x, unsigned y);
// SMLAD/SMLSD/SMUAD/SMUSD (accumulate: ra), SMLALD/SMLSLD.
int a32_smlad(A32Lift *L, int sub, int swap, int accumulate, unsigned rd, unsigned rn, unsigned rm, unsigned ra);
int a32_smlald(A32Lift *L, int sub, int swap, unsigned rdlo, unsigned rdhi, unsigned rn, unsigned rm);
// SMMUL/SMMLA/SMMLS (kind 0, 1, 2), R rounds.
int a32_smmul(A32Lift *L, unsigned kind, int round, unsigned rd, unsigned rn, unsigned rm, unsigned ra);
int a32_div(A32Lift *L, int is_signed, unsigned rd, unsigned rn, unsigned rm);

// The DSP helper (lift.h's A32_DSP_*): writes rd, and GE or Q where the operation sets them.
int a32_dsp(A32Lift *L, unsigned op, unsigned rd, IrValue a, IrValue b, unsigned field);
int a32_usada8(A32Lift *L, unsigned rd, unsigned rn, unsigned rm, unsigned ra);

// Extend and add: SXTB/H, UXTB/H, SXTB16, UXTB16, and their A forms (rn 15: none).
enum { A32_SXTB16, A32_SXTB, A32_SXTH, A32_UXTB16, A32_UXTB, A32_UXTH };
int a32_extend(A32Lift *L, unsigned kind, unsigned rd, unsigned rn, unsigned rm, unsigned rotate);
int a32_bitfield_extract(A32Lift *L, int is_signed, unsigned rd, unsigned rn, unsigned lsb, unsigned widthm1);
int a32_bfi(A32Lift *L, unsigned rd, unsigned rn, unsigned lsb, unsigned msb); // rn 15: BFC
enum { A32_REV, A32_REV16, A32_REVSH, A32_RBIT, A32_CLZ };
int a32_bitop(A32Lift *L, unsigned kind, unsigned rd, unsigned rm);
int a32_pkh(A32Lift *L, int tb, unsigned rd, unsigned rn, unsigned rm, unsigned imm5);
// SSAT/USAT with the operand's shift (sh: 0 LSL, 1 ASR), SSAT16/USAT16.
int a32_sat(A32Lift *L, int is_unsigned, unsigned rd, unsigned rn, unsigned sat_field, unsigned sh, unsigned imm5);
int a32_sat16(A32Lift *L, int is_unsigned, unsigned rd, unsigned rn, unsigned sat_field);
// MOVW / MOVT.
int a32_movw(A32Lift *L, int top, unsigned rd, uint32_t imm16);
// MRS Rd, APSR; MSR APSR_<nzcvq?><g?>, value.
int a32_mrs(A32Lift *L, unsigned rd);
int a32_msr(A32Lift *L, int nzcvq, int g, IrValue value);

// Loads and stores. size 1, 2, 4; sign extends; index: the offset applies before the access (P);
// wback writes the base back. offset is an i32.
int a32_ls(A32Lift *L, int load, unsigned size, int sign, unsigned rt, unsigned rn, IrValue offset, int add, int index,
           int wback);
int a32_ls_dual(A32Lift *L, int load, unsigned rt, unsigned rt2, unsigned rn, IrValue offset, int add, int index,
                int wback);
// LDM/STM: increment after (IA), decrement before (DB), and the others (before, increment).
int a32_ldm_stm(A32Lift *L, int load, unsigned rn, uint32_t list, int increment, int before, int wback);
// LDREX{B,H,D}/STREX{B,H,D} and the acquire/release ones (the same here): size 1, 2, 4, 8, at
// R[rn] + offset (T32's LDREX/STREX have an offset).
int a32_ldrex(A32Lift *L, unsigned size, unsigned rt, unsigned rt2, unsigned rn, uint32_t offset);
int a32_strex(A32Lift *L, unsigned size, unsigned rd, unsigned rt, unsigned rt2, unsigned rn, uint32_t offset);
int a32_clrex(A32Lift *L);
// DMB (nothing to do), DSB/ISB (the code-sync protocol of IrGuest.code_sync_offset).
int a32_barrier(A32Lift *L, int sync);
// MRC/MCR p15: the thread ID registers and the CP15 barriers; the rest is UNDEFINED.
int a32_mrrc(A32Lift *L, unsigned opc1, unsigned crm, unsigned rt, unsigned rt2); // MRRC p15
int a32_cp15(A32Lift *L, int read, unsigned rt, unsigned opc1, unsigned crn, unsigned crm, unsigned opc2);
// What an access with base register rn uses: R[rn], or Align(PC, 4) for 15; its IR_MEM_* flags.
IrValue a32_base(A32Lift *L, unsigned rn);
unsigned a32_mem_flags(unsigned rn);
// Leaves the block with an alignment fault (IR_TRAP_GENERAL: SIGBUS, BUS_ADRALN) when the i64
// address has any bit of `mask` set.
void a32_check_aligned(A32Lift *L, IrValue address, uint32_t mask);

// CRC32 (c 0), CRC32C (c 1) of the low 8 << sz bits of R[rm] onto R[rn] (AArch64's helper).
int a32_crc32(A32Lift *L, unsigned sz, unsigned c, unsigned rd, unsigned rn, unsigned rm);

// ---- VFP and Advanced SIMD (vfp.c, neon.c; refactor/58-aarch32.md section 3.5) ----
// The extension registers are AArch64's: D(2n) and D(2n+1) are the low and high halves of V(n),
// S(2n) and S(2n+1) the words of D(n), Q(n) is V(n). V16..V31 hold nothing of AArch32's: they are
// where AArch64's instructions, which compute what AArch32's do, find operands that are not where
// AArch64 has them (a D or S register), and leave such results.
static inline uint32_t a32_slot_s(unsigned s) { return AARCH64_SLOT_VREG(s >> 2) + 4u * (s & 3u); }
static inline uint32_t a32_slot_d(unsigned d) { return AARCH64_SLOT_VREG(d >> 1) + 8u * (d & 1u); }
enum { A32_V_D = 16, A32_V_N, A32_V_M, A32_V_T, A32_V_T2 };
// The words AArch64's floating-point instructions take for the scratch registers above, executed as
// VFP executes (FPSCR's controls are FPCR's): 0, or A32_ENDED if the word is not one AArch64 executes.
int a32_fp_word(A32Lift *L, uint32_t word);

// Coprocessor 10 and 11: VFP, the moves between core and extension registers, their loads and
// stores; a word in the A32 form (T32's 32-bit encodings are the same word, with 1110 or 1111 at
// the top). The condition is L's.
int a32_lift_vfp(A32Lift *L, uint32_t insn);
// Advanced SIMD data processing (A32's 1111 001U; T32's 111U 1111 is the same with U moved), and
// element and structure loads and stores (A32's 1111 0100; T32's 1111 1001).
int a32_lift_neon(A32Lift *L, uint32_t insn);
int a32_lift_neon_ls(A32Lift *L, uint32_t insn);

// The decoders: one instruction at L (A32Lift filled in but cond).
int a32_lift_arm(A32Lift *L, uint32_t insn);
int a32_lift_thumb16(A32Lift *L, uint32_t hw);
int a32_lift_thumb32(A32Lift *L, uint32_t hw1, uint32_t hw2);

#endif
