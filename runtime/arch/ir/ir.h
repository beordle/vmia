#ifndef ELF_RUNTIME_ARCH_IR_IR_H
#define ELF_RUNTIME_ARCH_IR_IR_H

// The translators' intermediate representation (refactor/37-ir.md): what a guest architecture's
// front end (arch/x86_64/lift.c) turns a block of guest code into, and what every way of running
// it starts from: the interpreter (ir_interp.h) today; the WebAssembly encoder, the C emitter of
// the offline tier and a host back end later. It knows no guest architecture and no host.
//
// A block is straight-line operations and one terminator. Within it values are SSA: an operation
// defines at most one value, numbered by its index; there is no phi, since there is no control
// flow inside a block but its exits. Guest state is a structure of the front end's (its layout,
// IrGuest) that GET and PUT read and write at fixed offsets.
//
// Precise state. Every operation carries the index of the guest instruction it belongs to. An
// operation that can leave the block early (an exit point: LOAD, STORE, ATOMIC_RMW, CMPXCHG,
// EXIT_IF, LOAD_STATE, STORE_STATE) comes, within its instruction, before every PUT of that
// instruction (and every CALL of a helper that writes the state), and a STORE (STORE_STATE) comes
// after every other exit point of its instruction (ir_check enforces both): so wherever a block
// leaves early, the state is exactly that before the instruction, whose address is
// insn_pc[insn]. Writes to the state's scratch (IrGuest) do not count: nothing outlives an
// instruction there. The one exception is a locked read-modify-write's retry: after its CMPXCHG
// found another value, which wrote nothing, an EXIT_IF goes back to the instruction itself. And an
// EXIT_IF to an address (IR_TRAP_NONE) that is the last operation of its instruction leaves with
// the instruction done, so it may follow the instruction's PUTs (a branch within a superblock).

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum {
    IR_VOID = 0,
    IR_I8,
    IR_I16,
    IR_I32, // also the type of a boolean: 0 or 1
    IR_I64,
    IR_F32, // no value has the floating types: floating point works on the bits, in i32 and i64 (FADD ..)
    IR_F64,
    IR_V128,
    IR_TYPE_COUNT,
} IrType;

// A value: the index of the operation that defines it.
typedef uint32_t IrValue;
#define IR_NONE UINT32_MAX

// The operations. Operands are a, b, c (values) and imm; "ty" is the result's type, "sty" an
// operand's where it is not the result's. Integers are held zero-extended to their width; every
// operation is defined for every input (ir_ops.h): where the guest's instruction faults instead
// (division by zero), the front end checks first with EXIT_IF.
#define IR_OPCODES(X)                                                                              \
    X(NOP)          /* nothing: what the optimizer leaves before it compacts                    */ \
    X(CONST)        /* ty imm; aux IR_CONST_PC: an address that moves with the block (IrBlock)   */ \
    X(GET)          /* ty, imm = offset in the guest state                                       */ \
    X(PUT)          /* a (of type sty), imm = offset                                             */ \
    X(ADD) X(SUB) X(MUL) X(AND) X(OR) X(XOR)                                                       \
    X(ANDN)         /* ~a & b                                                                    */ \
    X(SHL) X(SHR) X(SAR) /* count b (any integer type) modulo the width                          */ \
    X(ROL) X(ROR)                                                                                  \
    X(NOT) X(NEG)                                                                                  \
    X(CLZ) X(CTZ)   /* the width for 0                                                           */ \
    X(POPCNT) X(BSWAP)                                                                             \
    X(PARITY8)      /* i32: 1 when the low 8 bits of a hold an even number of ones               */ \
    X(UMULH) X(SMULH) /* i64: the high half of the 128-bit product                               */ \
    X(UDIV) X(UREM) X(SDIV) X(SREM) /* 0 for division by 0; SDIV of MIN by -1 is MIN, SREM 0    */ \
    X(UDIV2) X(UREM2) X(SDIV2) X(SREM2) /* i64: (a:b) by c, a the high half; 0 where it faults  */ \
    X(UDIV2_FAULTS) X(SDIV2_FAULTS) /* i32: 1 when (a:b) by c divides by 0 or overflows 64 bits */ \
    X(EQ) X(NE) X(LTU) X(LTS) X(LEU) X(LES) /* i32 of two operands of type sty                   */ \
    X(SELECT)       /* a (i32) ? b : c                                                           */ \
    X(ZEXT) X(SEXT) X(TRUNC) /* a of type sty to ty; ZEXT and TRUNC also between i32/i64 and v128 */ \
    X(LOAD)         /* ty at address a (i64); aux = IR_MEM_* flags                               */ \
    X(STORE)        /* b (of type sty) at address a; aux = IR_MEM_* flags                        */ \
    X(ATOMIC_RMW)   /* ty: the old value at a, which becomes old imm-op b (IrRmw)                */ \
    X(CMPXCHG)      /* ty: the old value at a; a gets c when it was b, else keeps it (a write)   */ \
    X(LOAD_STATE)   /* the bytes at address a into the state's scratch (IrGuest); imm IR_STATE_SPAN */ \
    X(STORE_STATE)  /* the state's bytes at address a, when b (i32, optional) is not 0; imm a span */ \
    X(VADD) X(VSUB) X(VMUL) X(VCMPEQ) X(VMINU) X(VMAXU) /* v128 by lanes of 2^aux bytes           */ \
    X(VCMPGT) X(VMINS) X(VMAXS) /* v128 signed > and signed min/max by lanes of 2^aux bytes        */ \
    X(VADDS) X(VSUBS) X(VADDUS) X(VSUBUS) /* v128 saturating signed/unsigned add/sub (aux 0..1)    */ \
    X(VEXTMUL)      /* v128: widening mul; aux = src_log2(0..2) | (unsigned<<2) | (high<<3)      */ \
    X(VSPLAT)       /* v128: splat scalar a (i32 for aux 0..2, i64 for aux 3) to 2^aux lanes     */ \
    X(VSHLI) X(VSHRI) X(VSARI) /* v128 lanes of 2^aux bytes by count b (i64); past the lane: 0 or sign */ \
    X(VSHLV) X(VSHRV) X(VSARV) /* v128 lanes of 2^aux bytes (aux 2..3) by unsigned count lane of b */ \
    X(VPACKSS) X(VPACKUS) /* v128 narrow signed lanes of 2^aux bytes (aux 1..2) of a, b w/ sat    */ \
    X(VPMADDWD)     /* v128: 4x i32 pairwise sum of signed i16 products of a and b               */ \
    X(VPSADBW)      /* v128: 2x i64 sum of unsigned byte absolute differences of a and b         */ \
    X(VBSHL) X(VBSHR) /* v128 by imm bytes                                                        */ \
    X(VSHUF32)      /* v128: lane i of 4 bytes is lane (imm >> 2i) & 3 of a                      */ \
    X(VUNPCKL) X(VUNPCKH) /* v128: lanes of 2^aux bytes of the low (high) halves interleaved, a first */ \
    X(VSWIZZLE)     /* v128: byte i is a[b[i]] when b[i] < 16, else 0 (Wasm i8x16.swizzle / ARM TBL) */ \
    X(VMOVMSK8)     /* i32: the top bit of each byte of a                                        */ \
    X(CALL)         /* ty: helper imm (const IrHelper *) of a, b, c                               */ \
    X(EXIT_IF)      /* a (i32): leave the block, aux = IrTrapKind (IR_TRAP_NONE: go on at imm), imm the info */ \
    /* Floating point on the bits of IEEE 754 values: i32 a binary32, i64 a binary64. Results are     \
       rounded to nearest, a subnormal is kept as one, a NaN result is the positive quiet one          \
       (ir_ops.h), so they are the same on every host; what a guest's floating point adds (flags,     \
       other roundings, its NaNs) is its front end's (refactor/37-ir.md, "SSE").                  */ \
    X(FADD) X(FSUB) X(FMUL) X(FDIV) /* two floats of the result's type                           */ \
    X(FSQRT)                                                                                       \
    X(FEQ) X(FLT) X(FLE) /* i32 of two floats of type sty: 0 when either is a NaN                 */ \
    X(FTOSI)        /* signed integer ty (i32, i64) of float a (sty): toward zero, saturated, NaN 0 */ \
    X(SITOF)        /* float ty of signed integer a (sty: i32, i64)                              */ \
    X(FCVT)         /* float ty of float a of the other width (sty)                               */ \
    X(CALL_IF)      /* ty: a (i32) ? helper imm of b, c : 0 (an operation only when it calls)    */ \
    X(ADDV) X(SUBV) /* i32: 1 when a + b (a - b) of type sty (i32, i64) overflows as signed integers */

typedef enum {
#define IR_OPCODE_ENUM(name) IR_##name,
    IR_OPCODES(IR_OPCODE_ENUM)
#undef IR_OPCODE_ENUM
    IR_OPCODE_COUNT,
} IrOpcode;

// LOAD and STORE flags.
enum {
    IR_MEM_ALIGNED = 1, // the address must be a multiple of the size, or the access faults (IR_FAULT_GENERAL)
    IR_MEM_STACK = 2,   // the guest's stack (x86's SS): its faults may be of another kind (IrExit.stack)
    IR_MEM_TLS = 4,     // thread-local storage (x86 FS/GS segment): enables cross-function TLS chunk cache
};

// CONST's aux.
enum {
    // An address that depends on where the block runs: imm is its value when the block runs at
    // IrBlock.pc; run at another address it is imm plus the difference (refactor/37-ir.md, section
    // 2, "与地址无关的块"). The front end makes these of its PC-relative addresses (ADR, a call's
    // return address); the optimizer folds them only where the result stays such an address.
    IR_CONST_PC = 1,
};

typedef enum { IR_RMW_XCHG, IR_RMW_ADD, IR_RMW_AND, IR_RMW_OR, IR_RMW_XOR } IrRmw;

// Why a block leaves at a trap (EXIT_IF, IR_TERM_TRAP). The engine of the guest's architecture
// makes a signal of it (arch/x86_64/cpu_state.c for x86-64).
typedef enum {
    IR_TRAP_NONE = 0,      // EXIT_IF only: no trap, the guest goes on at imm
    IR_TRAP_ILLEGAL,       // an instruction the guest's CPU does not have (also its CPU model's: SIGILL)
    IR_TRAP_UNIMPLEMENTED, // one the front end does not translate yet: the guest sees SIGILL, the engine may say which
    IR_TRAP_DIVIDE,        // integer division by zero or overflow
    IR_TRAP_BREAKPOINT,    // a breakpoint or other interrupt instruction; info names it (x86: the vector, 3, 4 or 1;
                           // AArch64, AArch32: the immediate of BRK or BKPT). The trap's pc is what Linux reports:
                           // the next instruction's on x86, the breakpoint's own on ARM
    IR_TRAP_GENERAL,       // a protection fault of the instruction (x86: #GP of HLT, INT n); info is its error code
    IR_TRAP_FETCH,         // the instruction's bytes cannot be read; info is the address
    IR_TRAP_FLOAT,         // a floating-point exception the guest's FPU holds pending (x86's #MF)
    IR_TRAP_COUNT,
} IrTrapKind;

// What a helper (CALL) does besides computing its result. A helper never faults.
enum {
    IR_HELPER_READS_STATE = 1,  // reads the guest state's slots (the optimizer keeps PUTs before it)
    IR_HELPER_WRITES_STATE = 2, // writes them (the optimizer never removes it)
    // Writes only the state's scratch bytes (IrGuest): not one of its instruction's writes for the
    // precise-state order, so it may come before the instruction's exit points (the optimizer never
    // removes it either).
    IR_HELPER_WRITES_SCRATCH = 4,
};

// LOAD_STATE's and STORE_STATE's imm: `bytes` bytes (1 to 4096) of the state at `offset`.
#define IR_STATE_SPAN(offset, bytes) ((uint64_t)(uint32_t)(offset) | (uint64_t)(uint32_t)(bytes) << 32)
static inline uint32_t ir_state_span_offset(uint64_t imm) { return (uint32_t)imm; }
static inline uint32_t ir_state_span_bytes(uint64_t imm) { return (uint32_t)(imm >> 32); }

// A function of the front end's that an operation calls: plain C, the same in every tier. `state`
// is the guest state; absent operands are 0.
struct IrHelperTouch;
typedef struct IrHelper {
    const char *name;
    uint64_t (*fn)(void *state, uint64_t a, uint64_t b, uint64_t c);
    unsigned effects; // IR_HELPER_*
    // Its number in its guest's table (IrGuest.helpers), and the version of what it computes: code
    // made ahead of time calls a helper by number (refactor/39-aot.md, section 5), so a helper
    // keeps its number, and its version changes when its results do.
    uint16_t id, version;
    // Which of the state it may touch, where its front end says: spans (IR_STATE_SPAN), the last
    // one 0. It reads no slot outside `reads` and writes none outside `writes`. NULL: not said,
    // any slot `effects` lets it. What says less than `effects` is for those who look at one slot
    // at a time (recompiler/); the tiers go by `effects`.
    const uint64_t *reads, *writes;
    // What one call touches, where its arguments say more than the lists: `touch` fills *t and
    // returns 1, or returns 0 (then the lists say). It looks at no argument outside `touch_args`
    // (bit n: argument n), so one who knows those of a call as constants may ask before the call
    // runs (ir_call_touch). NULL: the lists. Like them, for those who look at one slot at a time.
    int (*touch)(uint64_t a, uint64_t b, uint64_t c, struct IrHelperTouch *t);
    uint8_t touch_args;
} IrHelper;

// The spans (IR_STATE_SPAN) one call reads and writes, each list ended by 0.
enum { IR_HELPER_TOUCH_SPANS = 7 };
typedef struct IrHelperTouch {
    uint64_t reads[IR_HELPER_TOUCH_SPANS + 1], writes[IR_HELPER_TOUCH_SPANS + 1];
    // More, where the call says so (`exact`; ir_call_touch clears it first): what it reads and writes
    // for its work, apart from what it reads only to leave it as it was (the upper half of ADDSD's
    // destination). Its value and the bytes of `makes` (a span, or 0: none) depend on `needs` alone;
    // the other bytes of the register it writes it leaves as they were. For who follows values
    // (recompiler/); whoever keeps registers elsewhere than in the state goes by `reads` and
    // `writes`, which hold all of it: a byte left as it was must be in the state to be left there.
    // Exception flags (MXCSR's sticky bits) are in none of these but `writes`.
    uint8_t exact;
    uint64_t needs[IR_HELPER_TOUCH_SPANS + 1], makes;
} IrHelperTouch;

static inline int ir_helper_spans_touch(const uint64_t *spans, uint32_t offset, uint32_t bytes) {
    if (!spans) return 1;
    for (; *spans; ++spans)
        if (offset < ir_state_span_offset(*spans) + ir_state_span_bytes(*spans) && ir_state_span_offset(*spans) < offset + bytes) return 1;
    return 0;
}
// Whether the helper may read, and may write, the `bytes` of the state at `offset`.
static inline int ir_helper_reads(const IrHelper *h, uint32_t offset, uint32_t bytes) {
    return !h || ((h->effects & IR_HELPER_READS_STATE) && ir_helper_spans_touch(h->reads, offset, bytes));
}
static inline int ir_helper_writes(const IrHelper *h, uint32_t offset, uint32_t bytes) {
    return !h || ((h->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH)) && ir_helper_spans_touch(h->writes, offset, bytes));
}

typedef struct IrOp {
    uint8_t op;   // IrOpcode
    uint8_t ty;   // IrType of the result (IR_VOID: none)
    uint8_t sty;  // IrType of an operand, where it is not ty (comparisons, conversions, PUT, STORE)
    uint8_t aux;  // memory flags (IR_MEM_*), lane size, IrTrapKind
    uint32_t insn; // the guest instruction (IrBlock.insn_pc) it belongs to
    IrValue a, b, c;
    uint8_t flags; // IR_OP_*: hints of the optimizer, which a tier may ignore
    uint64_t imm;
} IrOp;

// IrOp.flags.
enum {
    // Cold: what the operation does matters only where the block leaves early (ir_op_exits), never
    // on the way through it. A cold PUT writes bytes that a later PUT of the same bytes (its
    // killer, the first later operation that writes any of them) overwrites before anything reads
    // them, with exit points in between; a cold value is pure (no GET, no memory, no CALL) and only
    // cold operations use it. A tier may run cold operations as any other (that is correct, only
    // slower), or skip them on the way through and, where the block leaves early at operation k,
    // compute the cold values before k and apply each cold PUT before k whose killer is not
    // before k (ir_op_cold_put_applies).
    IR_OP_COLD = 1,
};

typedef enum {
    IR_TERM_NONE = 0,
    IR_TERM_JUMP,     // to pc
    IR_TERM_BRANCH,   // cond (i32) ? pc : pc_false
    IR_TERM_JUMP_IND, // to target (i64); hint IrJumpHint
    IR_TERM_SYSCALL,  // a system call; the guest goes on at pc
    IR_TERM_TRAP,     // trap at insn: the state is the one after it; pc is what the trap reports
} IrTermKind;

typedef enum { IR_HINT_NONE, IR_HINT_CALL, IR_HINT_RETURN } IrJumpHint;

typedef struct IrTerm {
    uint8_t kind;     // IrTermKind
    uint8_t hint;     // IrJumpHint
    uint8_t trap;     // IrTrapKind
    uint8_t no_chain; // 1 when the exit may change execution mode (far jump / IRETQ)
    uint32_t insn;
    IrValue cond, target;
    uint64_t pc, pc_false, info;
    uint64_t ic_target; // optional runtime-profiled monomorphic target for IR_TERM_JUMP_IND
} IrTerm;

// Optional lowering of a constant-argument helper. Comparisons require
// non-NaN, non-subnormal operands. Arithmetic additionally checks rounding,
// exceptions and result magnitudes. On failure execute the original call.
typedef enum {
    IR_SIMD_NONE, IR_SIMD_ADD, IR_SIMD_SUB, IR_SIMD_MUL, IR_SIMD_DIV,
    IR_SIMD_SQRT, IR_SIMD_DOT, IR_SIMD_FROM_INT, IR_SIMD_TO_INT, IR_SIMD_RESIZE,
    IR_SIMD_MIN, IR_SIMD_MAX, IR_SIMD_CMP, IR_SIMD_FLAGS,
    IR_SIMD_SHUFFLE, IR_SIMD_SWIZZLE, IR_SIMD_BLEND, IR_SIMD_MOVEMASK,
    IR_SIMD_FMA, IR_SIMD_AES, IR_SIMD_CLMUL, IR_SIMD_CRC32, IR_SIMD_SHA256,
    IR_SIMD_ROUND, // src rounded to an integral value in the same format (round_mode), inexact never raised
    IR_SIMD_FP16,  // FP16 conversions (F16C) and scalar FP16 compare (f16_kind: IR_F16_*)
} IrSimdOp;

enum {
    IR_F16_SCALAR_TO_F32 = 0, // FCVT Sd, Hn
    IR_F16_SCALAR_TO_F64 = 1, // FCVT Dd, Hn
    IR_F16_VEC_TO_F32_LO = 2, // FCVTL Vd.4S, Vn.4H
    IR_F16_VEC_TO_F32_HI = 3, // FCVTL2 Vd.4S, Vn.8H
    IR_F16_VEC_FROM_F32_LO = 4, // FCVTN Vd.4H, Vn.4S
    IR_F16_VEC_FROM_F32_HI = 5, // FCVTN2 Vd.8H, Vn.4S
    IR_F16_SCALAR_CMP = 6,    // FCMP/FCMPE Hn, Hm|#0 -> NZCV at dst
};

// IR_SIMD_ROUND and a scalar IR_SIMD_TO_INT with zero_rest: where a value that is not integral goes.
enum { IR_ROUND_NEAREST_EVEN, IR_ROUND_DOWN, IR_ROUND_UP, IR_ROUND_ZERO, IR_ROUND_NEAREST_AWAY };

// IR_SIMD_SHA256: one step of SHA-256 on 32-bit lanes, lane 0 in the low bytes, as the Arm ARM
// defines its instructions (no guard: the result is exact). d is the slot `dst` (read and written),
// n is `lhs`, m is `src`.
//   HASH:  four rounds on the state {a,b,c,d} = d, {e,f,g,h} = n (lane 0 = a, e) with the four words
//          W[i] + K[i] of m; the new {a,b,c,d} (SHA256H)
//   HASH2: the same four rounds with {a,b,c,d} = n, {e,f,g,h} = d; the new {e,f,g,h} (SHA256H2)
//   SU0:   d[i] + sigma0({d1,d2,d3,n0}[i])                                       (SHA256SU0)
//   SU1:   the message schedule's next four words from d, n and m                (SHA256SU1)
enum { IR_SHA256_HASH, IR_SHA256_HASH2, IR_SHA256_SU0, IR_SHA256_SU1 };

typedef struct IrSimdCall {
    IrSimdOp op;
    uint32_t dst, src; // byte offsets in guest state
    uint32_t control, mask, expected;
    uint8_t scalar, lane64; // floating lane width, destination width for RESIZE
    uint8_t int64, truncate; // integer width (scalar conversions only), round toward zero
    uint8_t products, outputs; // DOT input and output lane masks
    // Mask comparisons in predicate order EQ, LT, LE, false, NE, GE, GT, true.
    // FLAGS returns the guest's less/equal bits, or zero for greater.
    uint8_t predicate, less, equal;
    // Byte shuffle of dst || src followed by clearing selected bytes.
    uint8_t lanes[16];
    uint16_t clear;
    uint8_t index_mask; // SWIZZLE: mask each source byte before indexing dst
    // Variable blend selects src on a set sign bit in the mask register; FMA stages VEX.vvvv here.
    uint32_t mask_reg;
    uint8_t blend_shift; // log2 of mask lane width in bytes (or CRC32 data size log2: 0..3)
    uint8_t fma_order, fma_kind; // FMA: 0=132, 1=213, 2=231; kind: 0=madd,1=msub,2=nmadd,3=nmsub,4=maddsub,5=msubadd
    uint8_t aes_kind, clmul_imm; // AES: 0=enc,1=enclast,2=dec,3=declast,4=imc,5=aese,6=aesd,7=aesmc; CLMUL: imm8
    uint8_t sha_kind; // SHA256: IR_SHA256_*; FP16: IR_F16_*
    // Three-operand forms (AArch64's Vd = Vn op Vm): the first operand's slot. A two-operand front end
    // (x86: dst op= src) sets it to dst.
    uint32_t lhs;
    // The second operand is +0.0 in every lane (AArch64's comparisons with zero), not src.
    uint8_t rhs_zero;
    // Only the low 8 bytes are operated on (AArch64's 2S); the destination's high 8 are zeroed.
    uint8_t half;
    // A second guard word: (state[control2] & mask2) == expected2 as well (none when mask2 is 0).
    // AArch64 keeps its control (FPCR) and its sticky flags (FPSR) in two registers.
    uint32_t control2, mask2, expected2;
    // The second operand is lane src_lane - 1 of src in every lane, when src_lane is not 0 (AArch64's
    // forms "by element": FMUL, FMLA, FMLS Vd, Vn, Vm.S[i]).
    uint8_t src_lane;
    // FROM_INT, TO_INT: fixed point with fbits fraction bits (the float is the integer / 2^fbits),
    // and the integer unsigned (AArch64's UCVTF, FCVTZU and their fixed-point forms).
    uint8_t fbits, int_unsigned;
    // MIN, MAX: -0 is below +0, whichever operand is first (AArch64's FMIN, FMAX; IEEE 754-2019's
    // minimum and maximum of numbers). Without it equal operands give src (x86's MINPS, MAXPS).
    uint8_t signed_zero;
    // With scalar: the destination's other lanes are zeroed (AArch64's scalar forms: Sd or Dd is
    // lane 0 of Vd), not kept (x86's ADDSS). The operands are then lhs and src, the addend of an FMA
    // of order 2 is lhs (dst = mask_reg * src + lhs: AArch64's FMADD has four registers), and the
    // integer of a conversion is a 64-bit slot of a general register: TO_INT writes all of it (the
    // result zero-extended from the width int64 says), FROM_INT reads that width of it.
    uint8_t zero_rest;
    // The result's sign is inverted (AArch64's FNMUL).
    uint8_t negate;
    // IR_SIMD_ROUND, and TO_INT with zero_rest: IR_ROUND_* (TO_INT's truncate is then not read).
    uint8_t round_mode;
    // The second guard word is the guest's sticky inexact flag, already set: a back end may also run
    // the operation itself when it is clear, if it can tell that the result is exact.
    uint8_t exact_ok;
} IrSimdCall;

// Whether a lowering uses a field above that a back end which predates it does not read
// (lhs other than dst, rhs_zero, half, control2, src_lane, fbits, int_unsigned, signed_zero,
// zero_rest, negate, exact_ok): such a back end calls the helper instead. IR_SIMD_SHA256 always reads lhs
// and IR_SIMD_ROUND is always of the zero_rest kind so far: a back end that does not know the op
// calls the helper.
static inline int ir_simd_call_extended(const IrSimdCall *c) {
    return c->lhs != c->dst || c->rhs_zero || c->half || c->mask2 || c->src_lane || c->fbits || c->int_unsigned ||
           c->signed_zero || c->zero_rest || c->negate || c->exact_ok || c->op == IR_SIMD_SHA256 ||
           c->op == IR_SIMD_ROUND || c->op == IR_SIMD_FP16 || (c->op == IR_SIMD_AES && c->aes_kind >= 5u);
}

// The guest state's layout, as its front end defines it.
typedef struct IrGuest {
    const char *name;
    uint32_t state_size;
    uint32_t pc_offset; // the guest's program counter (i64): written whenever a block leaves
    // Scratch: bytes of the state that hold nothing between guest instructions (no instruction reads
    // them before it writes them), so that writing them is not one of an instruction's writes for
    // the precise-state order: what a front end passes to its helpers, and what LOAD_STATE fills
    // and STORE_STATE stores from for memory operands of more than 8 bytes.
    uint32_t scratch_offset, scratch_size;
    // Wasm spin-loop detection ignores writes to arithmetic flags when looking for counters.
    uint32_t flags_offset, flags_size;
    // 1 when each flag is an i32 slot that holds 0 or 1 and nothing else, whoever writes it (the
    // front end's PUTs, its helpers, the code that loads the state): a back end may then read and
    // write the slot's low byte alone (the state is little-endian on every host there is).
    uint8_t flags_bool;
    // A name for the slot at `offset` (for ir_print), or NULL.
    const char *(*slot_name)(uint32_t offset);
    // Every helper its front end calls, helpers[h->id] == h (NULL where no helper has the number).
    const IrHelper *const *helpers;
    uint32_t helper_count;
    int (*simd_call)(uint16_t id, uint64_t a, uint64_t b, uint64_t c, IrSimdCall *out);
    // Optional 8-byte-aligned hot GPR offsets kept in callee-saved host registers across chained JIT blocks.
    uint16_t pinned_offsets[4];
    uint8_t pinned_count;
    // Optional 16-byte-aligned hot V128 offsets kept in host vector registers across chained JIT blocks.
    uint16_t vpinned_offsets[8];
    uint8_t vpinned_count;
    // Optional guest stack/frame pointer offsets (e.g. RSP/RBP or SP/X29) routed to the stack superpage lane.
    uint16_t stack_offsets[2];
    uint8_t stack_offset_count;
    // The registers of the guest's system call, for whoever reads the code (no engine does: the
    // kernel reads the state itself): the offsets of the i64 that hold its number, its arguments in
    // order and its result. syscall_argument_count 0: not said. A front end with a second way into
    // the kernel that ends a block the same (x86-64: INT 0x80, with the 32-bit registers) says the
    // usual one's here. Saying them also says that the kernel leaves every other register as it
    // was (what the instruction itself writes, x86-64's rcx and r11, the front end writes before
    // the block ends): true of Linux but for the few calls that are there to change them (a return
    // from a signal handler, a new thread's stack, the thread pointer), which a reader is told
    // nothing of.
    uint16_t syscall_number_offset, syscall_result_offset;
    uint16_t syscall_argument_offsets[6];
    uint8_t syscall_argument_count;
    // Where the guest must say which code it changed before that code runs (AArch64: IC IVAU, with
    // CTR_EL0.DIC clear), the offset of two i64 in its state that name it since it was last taken:
    // the bitwise NOT of the lowest address, then the end (0, 0: nothing named). A front end widens
    // them and leaves its block (EXIT_IF to the next instruction) at the barrier that completes
    // them; ir_jit takes them there (IrCacheHost.code_sync). 0: the guest's code is coherent with its
    // stores (x86), and code that can be written is compared before every run.
    uint32_t code_sync_offset;
} IrGuest;

enum { IR_BLOCK_RANGES = 8, IR_DIRECT_BITS = 39 /* IrBlock.direct */ };

enum { IR_BULK_NONE = 0, IR_BULK_FILL = 1, IR_BULK_COPY = 2 };

enum {
    IR_NATIVE_NONE = 0,
    IR_NATIVE_MEMCPY = 1,
    IR_NATIVE_MEMSET = 2,
    IR_NATIVE_MEMMOVE = 3,
    IR_NATIVE_MEMCMP = 4,
    IR_NATIVE_STRLEN = 5,
    IR_NATIVE_WCSLEN = 6,
    IR_NATIVE_MEMCHR = 7,
    IR_NATIVE_STRCMP = 8,
    IR_NATIVE_MUSL = 9, // JIT/AOT SysV entry, resolved by its guest PC
    IR_NATIVE_ABI_SYSV64 = 0 << 4,
    IR_NATIVE_ABI_CDECL32 = 1 << 4,
    IR_NATIVE_ABI_WIN64 = 2 << 4,
};

// Optional bulk-memory fast-path hint for self-looping string blocks (e.g. REP STOS/MOVS).
typedef struct IrBulkRep {
    uint8_t kind;       // IR_BULK_*
    uint8_t size;       // element size in bytes (1, 2, 4, 8)
    uint16_t df_off;    // i32 direction flag offset in guest state (0 = forward)
    uint16_t count_off; // i64 iteration count offset in guest state
    uint16_t dst_off;   // i64 destination address offset in guest state
    uint16_t src_off;   // i64 source address (COPY) or fill value (FILL) offset in guest state
} IrBulkRep;

typedef struct IrBlock {
    const IrGuest *guest;
    uint64_t pc;      // the guest address of the first instruction
    uint32_t len;     // the guest bytes the block covers, from pc: ranges[0].len
    // The runs of guest code it was made from, in the order it lifted them, the first at pc: one
    // but for a block that goes on at another address (a front end's superblock).
    struct {
        uint64_t pc;
        uint32_t len;
    } ranges[IR_BLOCK_RANGES];
    uint32_t nranges;
    uint32_t ninsns;  // guest instructions
    uint64_t *insn_pc; // their addresses
    IrOp *ops;
    uint32_t nops;
    IrTerm term;
    IrBulkRep bulk;
    uint32_t op_cap, insn_cap;
    uint8_t compat;    // 1 when guest addresses are 32-bit (< 4 GiB)
    uint8_t native_fn; // IR_NATIVE_* | IR_NATIVE_ABI_* for libc/msvcrt intrinsic fast path
    uint8_t spin_hint; // 1 when the block contains an explicit spin-wait hint (PAUSE / YIELD / WFE)
    // 1 when the block runs alike at any address whose distance from pc is a multiple of 4 KiB: every
    // address it holds that depends on where it runs is relative to pc (term pcs, EXIT_IF targets,
    // insn_pc, ranges: each one moves with it) or an IR_CONST_PC constant; no other value is one.
    // The front end sets it (the AArch64 one does); ir_optimize keeps it true. A tier that runs a
    // block only at pc may ignore it (refactor/37-ir.md, section 2).
    uint8_t relocatable;
    // 1 when the guest's address space is the host's own below IR_DIRECT_BITS bits: guest memory at
    // address a, less its top byte, which the guest ignores, is host memory at a, with the
    // permissions the guest gave it, and the host has nothing of its own there. Code may then load
    // and store at the guest's address itself, provided that whoever runs it sends a host fault
    // there to the access's slow path (ir_x64_direct_fault). Whoever has the code made sets it; a
    // back end may ignore it (refactor/56-host-emit.md, section 7).
    uint8_t direct;
    // The first of the link slots the block's code uses on a host whose code links blocks through
    // data (arch/ir/ir_jit_fast.h, IrJitLink); whoever has the code made sets it.
    uint32_t link_base;
    int oom; // an allocation failed: the block is not usable
} IrBlock;

void ir_block_init(IrBlock *b, const IrGuest *guest);
void ir_block_destroy(IrBlock *b);
// Empties the block for a new one at `pc`, keeping its memory.
void ir_block_reset(IrBlock *b, uint64_t pc);
// Gives back the room the block's operations and instructions do not fill (what lifting grew by
// doubling): for a block that is kept rather than lifted into again.
void ir_block_fit(IrBlock *b);
// The memory the block holds besides its own structure: its arrays, as large as they have room.
size_t ir_block_bytes(const IrBlock *b);

const char *ir_type_name(IrType ty);
const char *ir_opcode_name(IrOpcode op);
unsigned ir_type_bytes(IrType ty);
static inline IrType ir_value_type(const IrBlock *b, IrValue v) { return v < b->nops ? (IrType)b->ops[v].ty : IR_VOID; }

// ---- The builder -------------------------------------------------------------------------------
// Every operation goes to the current guest instruction, the last ir_begin_insn's.

uint32_t ir_begin_insn(IrBlock *b, uint64_t pc);
IrValue ir_emit(IrBlock *b, const IrOp *op);

IrValue ir_const(IrBlock *b, IrType ty, uint64_t imm);
// An address (i64, or i32 in a compat block) of the block's own code or data, computed from where
// the block runs (IR_CONST_PC).
IrValue ir_const_pc(IrBlock *b, IrType ty, uint64_t address);
static inline int ir_is_const_pc(const IrOp *op) { return op->op == IR_CONST && (op->aux & IR_CONST_PC); }

// What the CALL or CALL_IF `op` of block `b` touches of the state: 1 and *t where its helper says
// so of this call (the arguments it goes by are constants that are no address of the code), 0
// where only the helper's lists say (ir_helper_reads, ir_helper_writes).
static inline int ir_call_touch(const IrBlock *b, const IrOp *op, IrHelperTouch *t) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    t->exact = 0;
    if (!h || !h->touch) return 0;
    // CALL_IF's first operand is its condition: the helper's arguments are the other two.
    IrValue from[3] = {op->op == IR_CALL_IF ? op->b : op->a, op->op == IR_CALL_IF ? op->c : op->b, op->op == IR_CALL_IF ? IR_NONE : op->c};
    uint64_t arg[3] = {0, 0, 0};
    for (unsigned n = 0; n < 3; ++n) {
        if (!(h->touch_args >> n & 1)) continue;
        if (from[n] == IR_NONE) continue;
        const IrOp *def = &b->ops[from[n]];
        if (def->op != IR_CONST || ir_is_const_pc(def)) return 0;
        arg[n] = def->imm;
    }
    return h->touch(arg[0], arg[1], arg[2], t);
}
// Whether that call may read, and may write, the `bytes` of the state at `offset`.
static inline int ir_call_reads(const IrBlock *b, const IrOp *op, uint32_t offset, uint32_t bytes) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    IrHelperTouch t;
    if (!h || !(h->effects & IR_HELPER_READS_STATE)) return !h;
    return ir_call_touch(b, op, &t) ? ir_helper_spans_touch(t.reads, offset, bytes) : ir_helper_spans_touch(h->reads, offset, bytes);
}
static inline int ir_call_writes(const IrBlock *b, const IrOp *op, uint32_t offset, uint32_t bytes) {
    const IrHelper *h = (const IrHelper *)(uintptr_t)op->imm;
    IrHelperTouch t;
    if (!h || !(h->effects & (IR_HELPER_WRITES_STATE | IR_HELPER_WRITES_SCRATCH))) return !h;
    return ir_call_touch(b, op, &t) ? ir_helper_spans_touch(t.writes, offset, bytes) : ir_helper_spans_touch(h->writes, offset, bytes);
}
// A constant whose value does not depend on where the block runs.
static inline int ir_is_plain_const(const IrOp *op) { return op->op == IR_CONST && !(op->aux & IR_CONST_PC); }
// Whether a relocatable block can be generated to run at any address: every address it holds is
// within 2 GiB of its pc, so an IR_CONST_PC constant is pc plus a 32-bit distance, and its traps
// report no absolute address. Where a compat block goes on may differ from its pc above bit 32 as
// well (AArch32's keys: arch/aarch32/lift.h), by a distance that is the same wherever it runs. What
// a back end that makes code of one shape for every address checks.
int ir_block_movable(const IrBlock *b);
IrValue ir_get(IrBlock *b, IrType ty, uint32_t offset);
void ir_put(IrBlock *b, uint32_t offset, IrValue v);
// Two operands of one type, a result of it: ADD .. ROR, UMULH .. SREM, ANDN, and the vector ones
// (with ir_vec for the lane size).
IrValue ir_bin(IrBlock *b, IrOpcode op, IrValue x, IrValue y);
IrValue ir_un(IrBlock *b, IrOpcode op, IrValue x);
IrValue ir_cmp(IrBlock *b, IrOpcode op, IrValue x, IrValue y);
IrValue ir_select(IrBlock *b, IrValue cond, IrValue x, IrValue y);
IrValue ir_conv(IrBlock *b, IrOpcode op, IrType to, IrValue x);
IrValue ir_div2(IrBlock *b, IrOpcode op, IrValue hi, IrValue lo, IrValue divisor);
IrValue ir_load(IrBlock *b, IrType ty, IrValue addr, unsigned flags);
void ir_store(IrBlock *b, IrValue addr, IrValue v, unsigned flags);
IrValue ir_rmw(IrBlock *b, IrRmw rmw, IrValue addr, IrValue v, unsigned flags);
IrValue ir_cmpxchg(IrBlock *b, IrValue addr, IrValue expected, IrValue replacement, unsigned flags);
// `bytes` bytes at addr into the state's scratch at `offset`; the state's bytes at `offset` to addr,
// when `cond` (an i32, or IR_NONE for always) is not 0. Each is one access: it faults or happens
// whole, as LOAD and STORE do.
void ir_load_state(IrBlock *b, IrValue addr, uint32_t offset, uint32_t bytes, unsigned flags);
void ir_store_state(IrBlock *b, IrValue addr, uint32_t offset, uint32_t bytes, IrValue cond, unsigned flags);
// A vector operation by lanes of 2^lane_log2 bytes (VADD .. VMAXU, VSHLI .. VSARI, VUNPCKL/H),
// or with an immediate (VBSHL, VBSHR, VSHUF32).
IrValue ir_vec(IrBlock *b, IrOpcode op, unsigned lane_log2, IrValue x, IrValue y);
IrValue ir_vec_imm(IrBlock *b, IrOpcode op, IrValue x, uint64_t imm);
IrValue ir_call(IrBlock *b, const IrHelper *helper, IrType ty, IrValue x, IrValue y, IrValue z);
// helper(y, z) when cond (an i32) is not 0, else 0 and no call. It is a CALL of the helper for
// everything that orders or keeps operations (ir_check, ir_optimize), as if it always called.
IrValue ir_call_if(IrBlock *b, IrValue cond, const IrHelper *helper, IrType ty, IrValue y, IrValue z);
void ir_exit_if(IrBlock *b, IrValue cond, IrTrapKind trap, uint64_t info);

void ir_term_jump(IrBlock *b, uint64_t pc);
void ir_term_branch(IrBlock *b, IrValue cond, uint64_t pc, uint64_t pc_false);
void ir_term_jump_ind(IrBlock *b, IrValue target, IrJumpHint hint);
void ir_term_syscall(IrBlock *b, uint64_t next_pc);
void ir_term_trap(IrBlock *b, IrTrapKind trap, uint64_t pc, uint64_t info);

// Whether an operation can leave the block early.
static inline int ir_op_exits(const IrOp *op) {
    return op->op == IR_LOAD || op->op == IR_STORE || op->op == IR_ATOMIC_RMW || op->op == IR_CMPXCHG ||
           op->op == IR_EXIT_IF || op->op == IR_LOAD_STATE || op->op == IR_STORE_STATE;
}

// The index of the block at `pc` among `count` blocks, or -1; `order` sorts them by pc.
int64_t ir_find_block(const IrBlock *const *blocks, const uint32_t *order, size_t count, uint64_t pc);

// Addresses, sorted, of instructions that blocks end before, so that each only ever starts one
// (ir_region.h makes them); a front end that is given some takes no block across one.
typedef struct IrCuts {
    uint64_t *pc;
    size_t count;
} IrCuts;

// Whether `cuts` (NULL: none) has `pc`.
int ir_cut_at(const IrCuts *cuts, uint64_t pc);

// ---- Checks, printing, optimization ------------------------------------------------------------

// 0 when the block is well formed (SSA, types, the precise-state order above, a terminator), else
// -1 with what is wrong in `why`.
int ir_check(const IrBlock *b, char *why, size_t why_size);

// The block as text, one operation a line.
void ir_print(const IrBlock *b, FILE *out);

// Whether cold PUT `put` (IR_OP_COLD) is part of the state where the block leaves early at
// operation `at` (> put): its killer is not before `at`.
int ir_op_cold_put_applies(const IrBlock *b, uint32_t put, uint32_t at);

// Folds the integer operations of constants and has the uses of an operation that equals one of
// its operands (x + 0, x & x, ...) use the operand; removes PUTs that a later PUT of the same bytes
// overwrites before anything can see them (a GET of
// them, an exit point, a helper that reads the state, the block's end), then operations whose value
// nothing uses, and compacts the block; then marks the cold operations (IR_OP_COLD). Returns how
// many operations it removed.
uint32_t ir_optimize(IrBlock *b);

// Puts the block's operations in an order that depends on what they compute, not on the order the
// front end made them in (in which a C compiler's order of evaluating a call's arguments shows):
// each instruction's operations with an effect (and its calls) stay in their order, each after what
// it uses, depth first; a GET stays between the writers of the state it was between; what an
// instruction computes for a later one comes at its end, by what it computes. Operations without
// effect that compute the same (GETs of the same bytes between the same writers) become one, and
// what nothing uses goes. The block does what it did. 0, or -1 (left as it was) without memory or
// for a block that is not well formed.
int ir_canonical_order(IrBlock *b);

#endif
