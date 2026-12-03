#ifndef ELF_RUNTIME_ARCH_X86_64_INSN_ISA_H
#define ELF_RUNTIME_ARCH_X86_64_INSN_ISA_H

// The guest's instruction set as a contract: which CPU feature each x86-64 instruction needs
// (x86_isa_requirement, the one table of it), and what the translator does with an instruction
// whose feature the guest's CPU model (abi/cpu_model.h) has or lacks (x86_isa_action).
//
// The check runs once per instruction when a block is translated (shadow and AOT alike), never
// when translated code runs, and depends only on the guest's model: an instruction the model
// lacks raises SIGILL (ILL_ILLOPN, at the instruction, with the guest's registers) as on a CPU
// without it, on every host. So a guest started with a named baseline behaves the same on any
// machine it is moved to. The `host` baseline enforces nothing and skips the lookup.
//
// Where the host lacks a feature the guest's model has, the engine can make up for some of them
// (x86_isa_emulated): the translator sends such an instruction to a slow-path helper
// (insn_policy.h, x86_insn_emulate) instead of running it. Today that is POPCNT and LZCNT, each a
// whole CPUID feature on its own. The same table entry would carry wider lowerings: an AVX2
// instruction on a host with SSE only would get an op that the translator expands into two
// 128-bit SSE halves (VEX.256 integer ops on the low and high lanes kept in the thread state),
// and AVX2 would join x86_isa_emulated once every instruction of it has one.

#include "decode.h"
#include "../../abi/cpu_model.h"

#include <stdint.h>

typedef enum {
    X86_ISA_RUN = 0, // as it is: the guest has the feature and the host runs it
    X86_ISA_EMULATE, // the guest has it, the host does not: the engine emulates it (op)
    X86_ISA_LEGACY,  // the guest lacks it, and a CPU without it runs the encoding as an older
                     // instruction: LZCNT as BSR, TZCNT as BSF (the F3 prefix is dropped)
    X86_ISA_FORBID,  // the guest lacks it: SIGILL
} X86IsaAction;

// The engine's emulations of single instructions (insn_policy.h, x86_insn_emulate).
typedef enum {
    X86_ISA_OP_NONE = 0,
    X86_ISA_OP_POPCNT,
    X86_ISA_OP_LZCNT,
} X86IsaOp;

typedef struct {
    // The extension the instruction belongs to, and what its encoding needs on top of that (AVX
    // for VEX, AVX512F for EVEX). GUEST_CPU_FEATURE_NONE: nothing beyond x86-64 itself.
    GuestCpuFeature feature, encoding;
    uint8_t op;     // X86IsaOp: how the engine emulates it, when it can
    uint8_t legacy; // a CPU without `feature` runs it without its F3 prefix (X86_ISA_LEGACY)
} X86IsaRequirement;

// What the translator enforces for a guest, from its CPU model and the host's (x86_isa_policy_init).
typedef struct X86IsaPolicy {
    uint8_t enforced;                    // a named baseline; 0 runs every instruction as it is
    uint64_t native[GUEST_CPU_WORDS];    // the guest's features the host has
    uint64_t emulated[GUEST_CPU_WORDS];  // the guest's features the host lacks and the engine emulates
} X86IsaPolicy;

// The features the engine emulates when the host lacks them: every instruction of each has an op.
void x86_isa_emulated(uint64_t words[GUEST_CPU_WORDS]);

// The policy of a guest shown `guest` on a host with `host` (guest_cpu_host; NULL: the host has
// every feature of the guest). A GUEST_CPU_HOST model enforces nothing.
void x86_isa_policy_init(X86IsaPolicy *policy, const GuestCpuModel *guest, const GuestCpuModel *host);

// What the decoded instruction needs of the CPU.
X86IsaRequirement x86_isa_requirement(const X86Decoded *d);

// What the translator does with an instruction that needs `requirement`.
X86IsaAction x86_isa_action(const X86IsaPolicy *policy, const X86IsaRequirement *requirement);

#endif
