#ifndef ELF_RUNTIME_ARCH_X86_64_X87_H
#define ELF_RUNTIME_ARCH_X86_64_X87_H

// What the x87 instructions compute, for every tier of the IR (refactor/37-ir.md, "x87"): the front
// end (lift_x87.c) turns an x87 instruction into a call of x86_x87_helper, which decodes it from its
// FOP (the low three bits of its opcode and its ModRM) as the FPU does, and runs it on the x87 state
// that X86CpuState.fx holds in FXSAVE's layout: control and status words, the abridged tag word,
// FOP, FIP, FDP and ST(0)..ST(7) in stack order. A register there may be a double and its tag
// instead ("Values" below); x86_x87_export makes the image FXSAVE's own. The arithmetic is Berkeley SoftFloat 3e's 80-bit
// extended format (third_party/softfloat3), rounded by the guest's control word, with the x87's
// own rules around it: stack faults, unsupported encodings, denormal operands, condition codes,
// the round-up bit C1, and pending exceptions (ES), which the next waiting x87 instruction turns
// into #MF (IR_TRAP_FLOAT); under an unmasked overflow or underflow a result to a register has its
// exponent adjusted by 24576, as the x87's (softfloat_extF80_wrap). FSIN, FCOS, FSINCOS, FPTAN,
// FPATAN, F2XM1, FYL2X and FYL2XP1 are computed in binary128 and rounded once: correct to about an
// ulp of the 64-bit significand, not bit for bit the hardware's (x87_math.c).
//
// Operands: a memory operand of at most 8 bytes is the helper's third argument as the instruction
// loaded it; a longer one (m80, the environment, FRSTOR's and FXRSTOR's images) is in the state's
// scratch (X86CpuState.scratch), where LOAD_STATE put it. What an instruction stores goes to the
// scratch first: x86_x87_store_helper writes it there and says whether to store it at all (an
// unmasked exception stores nothing), STORE_STATE stores it, and x86_x87_helper then makes the
// instruction's changes to the state. Neither helper reads the host's floating-point environment.

#include "../ir/ir.h"

#include <stdint.h>

// The helpers' first argument: FOP (the low 3 bits of the opcode D8..DF, then ModRM) and flags.
enum {
    X86_X87_FOP = 0x7ff,
    X86_X87_MEM = 1u << 11,    // ModRM names memory (whose address is the second argument)
    X86_X87_REX_W = 1u << 12,  // REX.W: FXSAVE64 and FXRSTOR64
    X86_X87_FXSAVE = 1u << 13, // FXSAVE (ModRM.reg 0) or FXRSTOR (1) of 0F AE, not an x87 opcode
    X86_X87_O16 = 1u << 14,    // an operand-size prefix: the environment's 16-bit layout
};

// x86_x87_helper(state, op, address, value): runs the instruction (op as above, value the memory
// operand or, for FCMOVcc, whether the condition holds, for FCOMI and the like the arithmetic flags
// before it as RFLAGS bits). Returns the arithmetic flags as RFLAGS bits for FCOMI, FCOMIP,
// FUCOMI and FUCOMIP, else 0.
extern const IrHelper x86_x87_helper;
// x86_x87_store_helper(state, op, address, 0): what the instruction stores, into the scratch;
// returns 1 when it stores, 0 when an unmasked exception keeps it from storing.
extern const IrHelper x86_x87_store_helper;

// ---- Values ----
//
// A register's value, in the state and in the front end's operations, is a payload and a tag, 64
// bits each: the significand of an extended value and its sign and exponent, as FXSAVE has them,
// or a double's bits and TAG_DOUBLE.
//
// What an instruction computes, of operands and a control word it is given: the exact path behind
// the operations the front end makes of the common instructions (lift_x87.c, refactor/37-ir.md,
// section 11.7).
enum {
    X86_X87_TAG_DOUBLE = 0x10000, // a zero, or a double of an exponent in [DOUBLE_MIN, DOUBLE_MAX]
    X86_X87_TAG_SINGLE = 0x10001, // an operand as an instruction loads it from memory: any single,
    X86_X87_TAG_LOADED = 0x10002, // any double (a denormal one raises DE, as the instruction does)
    // The exponents (as the extended format has them) of TAG_DOUBLE: products and quotients of two
    // such doubles neither overflow nor underflow.
    X86_X87_DOUBLE_MIN = 0x3fff - 510, X86_X87_DOUBLE_MAX = 0x3fff + 510,
};
enum {
    X86_X87_ADD = 0, X86_X87_MUL = 1, X86_X87_SUB = 4, X86_X87_SUBR = 5, X86_X87_DIV = 6, X86_X87_DIVR = 7, // D8's
    X86_X87_COMPARE = 2, X86_X87_COMPARE_QUIET = 3, // the payload is RFLAGS' bits (FCOMI), the status C3, C2, C0
    X86_X87_LOAD = 8, X86_X87_LOAD_INTEGER, X86_X87_CONSTANT, // of the second operand: a float, an i64, FLD1's number
    X86_X87_SQRT, X86_X87_ROUND,                          // of the first
    // The first as memory gets it: + 0 single, 1 double, 2 int16, 3 int32, 4 int64; + 8 truncated (FISTTP)
    X86_X87_STORE = 16,
};
// The descriptor: the operation, the control word, the operands' tags, and a bit that is always set.
#define X86_X87_VALUE_FCW_SHIFT 8
#define X86_X87_VALUE_TAG_A_SHIFT 24
#define X86_X87_VALUE_TAG_B_SHIFT 41
#define X86_X87_VALUE_CALL (UINT64_C(1) << 58)
#define X86_X87_VALUE_OP(d) ((unsigned)((d) & 0xff))
#define X86_X87_VALUE_FCW(d) ((uint16_t)((d) >> X86_X87_VALUE_FCW_SHIFT))
#define X86_X87_VALUE_TAG_A(d) ((unsigned)((d) >> X86_X87_VALUE_TAG_A_SHIFT) & 0x1ffff)
#define X86_X87_VALUE_TAG_B(d) ((unsigned)((d) >> X86_X87_VALUE_TAG_B_SHIFT) & 0x1ffff)
// x86_x87_value_helper(state, the first operand's payload, the second's, the descriptor): so a
// CALL_IF of the descriptor or 0. It returns the result's payload; its outcome, an i64 at
// X86_SLOT_X87_OUTCOME of the scratch, is the result's tag, what the instruction leaves in the
// status word (its exceptions, C1 and the condition codes), and STOPS, the sign, when it raised an
// exception that the control word does not mask: the rest is then not the instruction's.
#define X86_X87_OUTCOME_TAG UINT64_C(0x1ffff)
#define X86_X87_OUTCOME_STATUS_SHIFT 32
#define X86_X87_OUTCOME_STOPS (UINT64_C(1) << 63)
extern const IrHelper x86_x87_value_helper;

// The registers of the state's image as FXSAVE has them: no TAG_DOUBLE. For whoever takes the image
// from the state (a signal frame, a snapshot, FXSAVE, the MMX registers).
void x86_x87_export(unsigned char fx[512]);

// The bytes an x87 instruction (FOP and whether ModRM names memory) reads from memory and writes
// to it: 0 for none. `o16`: an operand-size prefix (FLDENV, FNSTENV, FRSTOR and FNSAVE use the
// 16-bit layout then). -1 when the instruction does not exist (#UD).
int x86_x87_memory_bytes(unsigned fop, int mem, int o16, unsigned *load, unsigned *store);

// Whether an x87 instruction is a control instruction (no FIP), and whether it waits (checks for a
// pending exception first, #MF): the FN forms do not.
int x86_x87_is_control(unsigned fop, int mem);
int x86_x87_waits(unsigned fop, int mem);

// The x87 state of a new thread (FNINIT's), into fx: what x86_cpu_state_init and an XSAVE area
// without the x87 component give.
void x86_x87_init(unsigned char fx[512]);
// Puts what FXRSTOR keeps of an FXSAVE image (the reserved bytes of the registers cleared, ES and B
// as the flags and the masks say, the control word's reserved bits as the FPU keeps them) into fx.
void x86_x87_normalize(unsigned char fx[512]);

#endif
