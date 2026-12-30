#ifndef ELF_RUNTIME_ARCH_X86_64_LIFT_INTERNAL_H
#define ELF_RUNTIME_ARCH_X86_64_LIFT_INTERNAL_H

// What the parts of the x86-64 front end share (lift.c: the block, operands, the flags and the
// integer instructions; lift_sse.c: SSE to SSE4.2, through the helper of sse.c; lift_x87.c: the
// x87, through the helpers of x87.c).

#include "cpu_state.h"
#include "lift.h"

#include <stdint.h>

enum { LIFT_PENDING = 40, LIFT_KNOWN = 96 };

// What a block needs of the x87's registers as it is entered, which lifting it once finds out and a
// second lift assumes (X86LiftOptions.versions). Bit i is ST(i).
typedef struct LiftX87Needs {
    uint8_t known;   // the rest is so: the block has x87 instructions whose registers it can assume
    uint8_t valid, empty;
    uint8_t doubles; // of the valid ones, those that must be doubles (X86_X87_TAG_DOUBLE)
} LiftX87Needs;

// The x87 as the block has it (lift_x87_inline.c). A register's `place` is its number in the stack
// as the block found it; `turned` pops, less pushes, later, ST(i) is the one at place i + turned.
typedef struct {
    uint8_t on;           // the rest is so
    uint8_t none_pending; // no unmasked exception can be pending
    uint8_t assumes;      // the block looked at its LiftX87Needs and at the control word: rounding to
                          // nearest, to 24 or 53 digits, PE masked and set, every register read a double
    uint8_t learns;       // Lift.needs is being found out: nothing touched the x87 since the block's start
    uint8_t unfit;        // learns: an instruction that is not worth two versions, or whose result is no double
    uint8_t moved;        // a push or pop: every register that is not empty has another number for a while
    unsigned turned;
    unsigned valid, empty; // the places known to be valid, or empty
    unsigned changed;      // the places whose tag is not what the block found
    IrValue fcw, flags, cc, c1, top, ftw; // i32: the control word; the status word's exceptions, SF, ES and B, its
                                          // condition codes but C1, C1, and TOP as the block found it; the tag word then
    IrValue status;                   // the last exact path's condition codes
    IrValue all_operands, fop, fdp;   // X86CpuState.x87_operands, FOP and FDP
    IrValue valid_bits, exact_control, pc24, pc53; // computed once: IR_NONE until then
    IrValue least, count;                          // likewise: the exponents results may have (assumes)
    struct {
        IrValue payload, tag;
        uint8_t is_double;
        uint8_t from;     // the place it was in as the block found it, and 1; 0: the block made it
        uint8_t is_short; // no more than 24 digits, where the precision is 24
    } reg[8]; // by place
} LiftX87;

typedef struct Lift {
    IrBlock *b;
    const GuestIsaPolicy *policy;
    const unsigned char *code; // the instruction's bytes
    X86Decoded d;
    uint64_t pc, next;
    unsigned osz;  // the operand size of a "v" operand, in bytes: 2, 4 or 8
    unsigned asz;  // the address size: 4 or 8
    uint8_t lock;  // an F0 prefix
    uint8_t rep;   // the last of the F2 and F3 prefixes (0xf2, 0xf3), or 0
    uint8_t ended; // the instruction set the block's terminator
    uint8_t direct; // the terminator is a direct jump or conditional branch (jump, branch): a superblock may go on
    uint8_t legacy; // guest_isa_action said GUEST_ISA_LEGACY (LZCNT and TZCNT run as BSR and BSF)
    uint8_t inline_float; // X86LiftOptions.inline_float
    uint8_t inline_x87;   // and may_retry
    uint8_t mmx; // the block's last x87 or MMX instruction was one that entered MMX state (lift_sse.c)
    uint8_t compat; // 32-bit compatibility mode (CS 0x23)
    // What the current instruction writes to the state, put when it ends (the precise-state
    // order, ir.h), and what the block's earlier ones left in a slot: reads of a slot see both.
    // Each slot is always accessed with one type (a register i64, a flag i32, an XMM register v128).
    struct {
        uint32_t slot;
        IrValue v;
    } pending[LIFT_PENDING], known[LIFT_KNOWN];
    unsigned npending, nknown;
    // The block's last subtraction whose flags are of p - q (or of p, with q 0), and the values it
    // left in FLAG_R, FLAG_A, FLAG_B and CF: while those are still the slots', a condition of them
    // is a comparison of p and q (lift_condition). `cf` is IR_NONE when CF is not the subtraction's.
    struct {
        IrValue p, q, r, a, b, cf;
        uint8_t set;
    } compared;
    LiftX87 x87;
    uint8_t synced; // lift_sync since the block's start
    LiftX87Needs *needs; // NULL, or what the full version of a block finds out (lift_x87_learnt)
} Lift;

// An operand of ModRM's r/m: memory at `addr`, or register `reg` (0..15, or for a byte register
// 16..19 for AH, CH, DH, BH).
typedef struct {
    int mem;
    unsigned reg;
    IrValue addr;
    unsigned size; // bytes
    unsigned flags; // memory: IR_MEM_STACK when the segment is SS (the base is RSP or RBP)
} LiftOperand;

static inline IrType lift_type(unsigned size) {
    return size == 1 ? IR_I8 : size == 2 ? IR_I16 : size == 4 ? IR_I32 : size == 8 ? IR_I64 : IR_V128;
}

IrValue lift_const(Lift *l, IrType ty, uint64_t v);
IrValue lift_get(Lift *l, IrType ty, uint32_t slot);
void lift_put(Lift *l, uint32_t slot, IrValue v);
// Puts what the instruction has pending and forgets what the block knows of the state: before a
// helper that reads or writes the state (it must come after the instruction's last exit point).
void lift_sync(Lift *l);
// Puts what the instruction has pending and keeps what the block knows: before a helper that reads
// the state and writes only slots the caller then forgets (lift_forget), so that later reads GET them.
void lift_flush(Lift *l);
void lift_forget(Lift *l, uint32_t slot);
IrValue lift_zext(Lift *l, IrValue v, IrType to); // zero-extends or truncates
IrValue lift_sext(Lift *l, IrValue v, IrType to); // sign-extends or truncates

unsigned lift_modrm_reg(const Lift *l);
LiftOperand lift_rm(Lift *l, unsigned size);
// The memory flags of ModRM's (or VSIB's) memory operand: IR_MEM_STACK when its segment is SS (the
// base is RSP or RBP; a non-canonical address there is #SS, SIGBUS), IR_MEM_TLS with FS or GS.
unsigned lift_stack_segment(const Lift *l);
IrValue lift_read(Lift *l, const LiftOperand *o);
void lift_write(Lift *l, const LiftOperand *o, IrValue v);
IrValue lift_read_reg(Lift *l, unsigned reg, unsigned size);
void lift_write_reg(Lift *l, unsigned reg, unsigned size, IrValue v);
IrValue lift_load(Lift *l, IrType ty, IrValue addr, unsigned flags);
void lift_store(Lift *l, IrValue addr, IrValue v);
// The arithmetic flags (cpu_state.h says how they are kept): condition `cc` as Jcc numbers them, an
// i32 0 or 1; the six as RFLAGS' bits in an i64; and what sets ZF, SF and PF by r, CF to cf (an i32
// 0 or 1) and clears OF, with AF left undefined.
IrValue lift_condition(Lift *l, unsigned cc);
IrValue lift_flags_bits(Lift *l);
void lift_flags_logic(Lift *l, IrValue r, IrValue cf);
void lift_flag_z(Lift *l, IrValue zf); // ZF alone, from an i32 0 or 1
void lift_set_flags_bits(Lift *l, IrValue packed); // CF, PF, AF, ZF, SF, OF from RFLAGS' bits in an i64
void lift_unimplemented(Lift *l);
void lift_illegal(Lift *l);
void lift_general(Lift *l);

// lift_sse.c: 0 when it lifted the instruction (or ended the block with a trap), -1 when it is not
// one of its.
int lift_sse(Lift *l);

// The VEX forms of lift_sse's instructions (with VPERMILPS, VPBLENDD, the variable shifts and
// VCVTPH2PS, which only VEX has): as lift_sse. lift_sse_vex_test: VPTEST, VTESTPS and VTESTPD.
int lift_sse_vex(Lift *l);
int lift_sse_vex_test(Lift *l, int wide);
// One 128-bit lane of a VEX operation (lift_sse.c): XMM-numbered register dst = op of first source v
// (nds: it has one) and s, at `src` in the state or (IR_NONE) to be put at `tmp` first.
void lift_vex_lane(Lift *l, unsigned op, unsigned dst, unsigned v, int nds, IrValue s, uint32_t src, uint32_t tmp,
                   unsigned extra, unsigned imm);
void lift_load256(Lift *l, const LiftOperand *m, int aligned, IrValue *lo, IrValue *hi);

// lift_avx.c: every VEX instruction (the AVX-only ones there, the rest through lift_sse_vex); the
// x86-64-v3 instructions without VEX: MOVBE, the XSAVE family (0F AE /4, /5, /6) and XGETBV.
void lift_vex(Lift *l);
void lift_movbe(Lift *l);
// MASKMOVDQU and VMASKMOVDQU: the bytes of reg where rm's top bits are set, to [rDI].
void lift_maskmovdqu(Lift *l);
void lift_xsave(Lift *l, unsigned reg);
void lift_xgetbv(Lift *l);

// lift_x87.c: the x87 (D8..DF) and FWAIT, as lift_sse; FXSAVE (reg 0) and FXRSTOR (1) of 0F AE.
int lift_x87(Lift *l);
// #MF before a waiting instruction, an MMX one among them: an exception the control word does not mask.
void lift_x87_pending(Lift *l);
// lift_x87_inline.c, of a block in two versions (X86LiftOptions.versions). At the start of the one that
// assumes: whether what it assumes holds.
void lift_x87_assume(Lift *l, const LiftX87Needs *needs);
// In the full one, before the x87 state is anyone's to change and after the block: what its
// instructions up to there needed (Lift.needs).
void lift_x87_learnt(Lift *l);
int lift_fxsave(Lift *l, unsigned reg);
// lift_x87_inline.c: x87 instruction D8 + op with `modrm` as IR operations (`condition`: FCMOVcc's);
// `waits`: after a check for a pending exception. -1: not done, but for that check.
int lift_x87_inline(Lift *l, unsigned op, unsigned modrm, int waits, IrValue condition);

#endif
