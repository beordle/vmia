#ifndef ELF_RUNTIME_ABI_ISA_POLICY_H
#define ELF_RUNTIME_ABI_ISA_POLICY_H

// The guest's instruction set as a contract, the same for every guest architecture: a named CPU
// baseline (abi/cpu_model.h) is also the instructions the guest may execute. Each translator looks
// up what an instruction needs (GuestIsaRequirement, from its own table: arch/x86_64/insn_isa.c,
// arch/aarch64/insn_isa.c) once, when it translates it, and does what guest_isa_action says:
//
//   run       the guest's CPU has the feature and the host runs it;
//   emulate   the guest's CPU has it, the host does not, and the engine makes up for it (`op`);
//   legacy    the guest's CPU lacks it, and a CPU without it runs the encoding as an older
//             instruction (x86-64: LZCNT as BSR; aarch64: a hint-space instruction as a NOP);
//   forbid    the guest's CPU lacks it: SIGILL (ILL_ILLOPN) at the instruction, with the guest's
//             registers as they were before it, as Linux reports an undefined instruction.
//
// The decision depends only on the guest's model and on what the host and the engine can do, so a
// guest started with a named baseline behaves the same on every machine it is moved to (snapshots,
// refactor/11-snapshot.md). The `host` baseline enforces nothing: every instruction runs as it is.
//
// What belongs to an architecture is only its table and its engine's abilities (GuestIsaTranslator):
// everything here is shared.

#include "cpu_model.h"
#include "../core/sha256.h"

#include <stdint.h>

typedef enum {
    GUEST_ISA_RUN = 0,
    GUEST_ISA_EMULATE,
    GUEST_ISA_LEGACY,
    GUEST_ISA_FORBID,
} GuestIsaAction;

// What an instruction needs of the CPU.
typedef struct {
    // The extension the instruction belongs to, and what its encoding needs on top of that (x86-64:
    // AVX for VEX, AVX512F for EVEX). GUEST_CPU_FEATURE_NONE: nothing beyond the architecture's base.
    GuestCpuFeature feature, encoding;
    uint8_t op;     // the translator's emulation of it (its own numbering; 0: none)
    uint8_t legacy; // a CPU without `feature` runs the encoding as an older instruction
} GuestIsaRequirement;

// What an architecture's translator can do, besides its table.
typedef struct {
    GuestMachine machine;
    // The features it emulates where the host lacks them: every instruction of each has an op.
    uint64_t emulated[GUEST_CPU_WORDS];
    // The features whose instructions it translates at all. The `host` baseline shows the guest
    // only these of the host's features: one it cannot carry is not offered.
    uint64_t carried[GUEST_CPU_WORDS];
} GuestIsaTranslator;

// What a translator enforces for a guest (guest_isa_policy_init).
typedef struct GuestIsaPolicy {
    uint64_t enforced;                   // a named baseline; 0 runs every instruction as it is
    uint64_t native[GUEST_CPU_WORDS];    // the guest's features the host has
    uint64_t emulated[GUEST_CPU_WORDS];  // the guest's features the host lacks and the engine emulates
} GuestIsaPolicy;

// The policy of a guest shown `guest` on a host with `host` (guest_cpu_host; NULL: one with every
// feature of the guest). A GUEST_CPU_HOST model enforces nothing.
void guest_isa_policy_init(GuestIsaPolicy *policy, const GuestCpuModel *guest, const GuestCpuModel *host,
                           const GuestIsaTranslator *translator);

// What the translator does with an instruction that needs `requirement`. NULL `policy`: run.
GuestIsaAction guest_isa_action(const GuestIsaPolicy *policy, const GuestIsaRequirement *requirement);

// What a worker shows its guest of `baseline` on this host, and holds it to: the model in *cpu
// (with the host's features the translator carries, for GUEST_CPU_HOST), and the policy in *policy.
// When the host can be asked, *host (optional) is its model. Returns NULL, or a message.
const char *guest_isa_choose(const GuestIsaTranslator *translator, GuestCpuBaseline baseline, GuestCpuModel *cpu,
                             GuestIsaPolicy *policy, GuestCpuModel *host);

// A snapshot restores the guest of `recorded`, whose instruction set was `recorded_enforced`, on
// this host (`host`, NULL when it cannot be asked): the host must run every feature of the model,
// or the translator emulate it (guest_cpu_model_check), and the instruction set must be held as it
// was. Sets *policy to the one to translate with. Returns NULL, or a message; *shortfall
// (optional) as guest_cpu_model_check gives it.
const char *guest_isa_restore(const GuestCpuModel *recorded, int recorded_enforced, const GuestCpuModel *host,
                              const GuestIsaTranslator *translator, GuestIsaPolicy *policy,
                              GuestCpuShortfall *shortfall);

// Adds what a translation depends on of the policy to a cache key: a translation made under one
// policy is not reused under another (engine/shadow/x86_64_image.c).
void guest_isa_policy_hash(const GuestIsaPolicy *policy, Sha256 *hash);

#endif
