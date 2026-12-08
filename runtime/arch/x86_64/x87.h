#ifndef ELF_RUNTIME_ARCH_X86_64_X87_H
#define ELF_RUNTIME_ARCH_X86_64_X87_H

// What the x87 instructions compute, for every tier of the IR (refactor/37-ir.md, "x87"): the front
// end (lift_x87.c) turns an x87 instruction into a call of x86_x87_helper, which decodes it from its
// FOP (the low three bits of its opcode and its ModRM) as the FPU does, and runs it on the x87 state
// that X86CpuState.fx holds in FXSAVE's layout: control and status words, the abridged tag word,
// FOP, FIP, FDP and ST(0)..ST(7) in stack order. The arithmetic is Berkeley SoftFloat 3e's 80-bit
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
