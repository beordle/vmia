#ifndef ELF_RUNTIME_ARCH_AARCH64_INSN_ISA_H
#define ELF_RUNTIME_ARCH_AARCH64_INSN_ISA_H

// The guest's instruction set as a contract (abi/isa_policy.h), for aarch64: which CPU feature each
// instruction needs (aarch64_isa_requirement, the one table of it), in the AT_HWCAP and AT_HWCAP2
// vocabulary of the CPU model (GUEST_A64_*). What the translator does with an instruction whose
// feature the guest's model has or lacks is shared (guest_isa_action); shadow_emit.c asks once per
// instruction, when it translates a page, and only for a named baseline.
//
//   forbid    a trap to the worker (FN_TRAP_ILLEGAL), which raises SIGILL (ILL_ILLOPN) at the
//             instruction with the guest's registers as they were (engine/shadow/aarch64.h);
//   legacy    a hint-space instruction (PAC's PACIASP and AUTIASP, BTI, DGH, CLRBHB, XPACLRI) the
//             model lacks: a CPU without the feature executes it as a NOP, and so does the guest;
//   emulate   the LSE atomics (LDADD, LDCLR, LDEOR, LDSET, LD{S,U}{MAX,MIN}, SWP, CAS, CASP, in
//             every size and ordering) on a host without them: the translator writes the
//             load-exclusive/store-exclusive loop a v8.0 compiler would (AARCH64_ISA_OP_LSE).
//
// Why only LSE is emulated: it is the one extension that code uses without asking. Compilers emit
// it inline for -march=armv8.1-a and later, and the v8.0 machines a guest may be moved to (Cortex-
// A53, A57 and A72: Raspberry Pi 3 and 4, the first Graviton, Snapdragon 835) lack it. Each
// instruction has an exact LL/SC equivalent of a few instructions with no extra memory traffic,
// so the guest runs at native speed. FP16, dot product, RDM, SHA512 and the rest are found through
// HWCAP and dispatched to, and an exact emulation would take dozens of instructions per vector op:
// a guest shown none of them uses none of them, so they are forbidden like everything else.
//
// The table also says what the translator carries (aarch64_isa_translator.carried): the `host`
// baseline shows the guest only the host's features whose instructions shadow_emit.c rewrites
// correctly. SVE and SME (whose loads and stores it does not rewrite), MTE, MOPS, LSE128, LRCPC3,
// the non-hint PAC instructions (RETAA, BRAA, LDRAA, ...), BTI's guarded pages and WFET/WFIT are
// left out.

#include "../../abi/isa_policy.h"

#include <stdint.h>

// The translator's emulations (the `op` of a GuestIsaRequirement).
typedef enum {
    AARCH64_ISA_OP_NONE = 0,
    AARCH64_ISA_OP_LSE,   // an LSE atomic as an LL/SC loop (shadow_emit.c)
    AARCH64_ISA_OP_LDAPR, // LDAPR{B,H,} lowered to strictly stronger LDAR{B,H,} on ARMv8.0 hosts
} AArch64IsaOp;

// What the aarch64 translator can do (abi/isa_policy.h).
extern const GuestIsaTranslator aarch64_isa_translator;

// What the instruction `insn` needs of the CPU.
GuestIsaRequirement aarch64_isa_requirement(uint32_t insn);

#endif
