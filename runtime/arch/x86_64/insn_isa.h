#ifndef ELF_RUNTIME_ARCH_X86_64_INSN_ISA_H
#define ELF_RUNTIME_ARCH_X86_64_INSN_ISA_H

// The guest's instruction set as a contract (abi/isa_policy.h), for x86-64: which CPU feature each
// instruction needs (x86_isa_requirement, the one table of it). What the translator does with an
// instruction whose feature the guest's CPU model (abi/cpu_model.h) has or lacks is shared
// (guest_isa_action).
//
// The check runs once per instruction when a block is translated (shadow and AOT alike), never
// when translated code runs, and depends only on the guest's model: an instruction the model
// lacks raises SIGILL (ILL_ILLOPN, at the instruction, with the guest's registers) as on a CPU
// without it, on every host. So a guest started with a named baseline behaves the same on any
// machine it is moved to. The `host` baseline enforces nothing and skips the lookup.
//
// Where the host lacks a feature the guest's model has, the engine can make up for some of them
// (x86_isa_translator.emulated): the translator sends such an instruction to a slow-path helper
// (insn_policy.h, x86_insn_emulate) instead of running it. Today that is POPCNT and LZCNT, each a
// whole CPUID feature on its own. The same table entry would carry wider lowerings: an AVX2
// instruction on a host with SSE only would get an op that the translator expands into two
// 128-bit SSE halves (VEX.256 integer ops on the low and high lanes kept in the thread state),
// and AVX2 would join x86_isa_translator.emulated once every instruction of it has one.

#include "decode.h"
#include "../../abi/isa_policy.h"

#include <stdint.h>

// The engine's emulations of single instructions (insn_policy.h, x86_insn_emulate): the `op` of a
// GuestIsaRequirement.
typedef enum {
    X86_ISA_OP_NONE = 0,
    X86_ISA_OP_POPCNT,
    X86_ISA_OP_LZCNT,
} X86IsaOp;

// What the x86-64 translator can do (abi/isa_policy.h): it emulates POPCNT and LZCNT, and carries
// every instruction.
extern const GuestIsaTranslator x86_isa_translator;

// What the decoded instruction needs of the CPU.
GuestIsaRequirement x86_isa_requirement(const X86Decoded *d);

#endif
