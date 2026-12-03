#ifndef ELF_RUNTIME_ARCH_X86_64_INSN_POLICY_H
#define ELF_RUNTIME_ARCH_X86_64_INSN_POLICY_H

// What a translating engine does with the guest instructions that reveal or depend on the host
// machine: run them as they are, emulate them, or forbid them (the guest gets SIGILL). The
// translator (shadow_emit.c) ends a block at a policed instruction it does not run and leaves it
// to the engine through x86_64_shadow_trap_trampoline; x86_insn_emulate does the rest. Emulation
// is the basis for hiding host features and for reproducible runs (snapshots, replay); forbidding
// is masking. An engine that runs guest code in place cannot enforce a policy.
//
// What emulated CPUID and XGETBV report is the guest's CPU model (abi/cpu_model.h): a policy
// with a named baseline emulates both (x86_insn_policy_set_cpu), and holds the guest to the
// model's instruction set (insn_isa.h): the translator forbids, or emulates, every other
// instruction the model lacks, through the same trap.
//
// SYSCALL is not policed: it is always the kernel boundary.

#include "shadow_emit.h"
#include "insn_isa.h"
#include "../../abi/cpu_model.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    X86_INSN_CPUID,
    X86_INSN_RDTSC,
    X86_INSN_RDTSCP,
    X86_INSN_RDRAND,
    X86_INSN_RDSEED,
    X86_INSN_XGETBV,
    X86_INSN_CLASS_COUNT,
} X86InsnClass;

typedef enum {
    X86_INSN_RUN = 0, // as the host CPU does it
    X86_INSN_EMULATE, // x86_insn_emulate
    X86_INSN_FORBID,  // SIGILL
} X86InsnAction;

enum { X86_CPUID_OVERRIDES = 16 };

// One change to what emulated CPUID reports: bits cleared, then bits set, in one output register
// (0 EAX, 1 EBX, 2 ECX, 3 EDX) of one leaf and subleaf.
typedef struct {
    uint32_t leaf, subleaf;
    uint8_t reg;
    uint32_t clear, set;
} X86CpuidOverride;

typedef struct X86InsnPolicy {
    uint8_t actions[X86_INSN_CLASS_COUNT]; // X86InsnAction; all-zero runs everything
    X86CpuidOverride cpuid[X86_CPUID_OVERRIDES];
    size_t cpuid_count;
    // The CPU the guest is shown, which the overrides then change. All-zero is the host's.
    GuestCpuModel cpu;
    // The instruction set the translator holds the guest to (from `cpu`); all-zero enforces none.
    X86IsaPolicy isa;
} X86InsnPolicy;

// What emulation needs from the host. Either may be NULL when the policy does not emulate the
// instructions that use it.
typedef struct {
    uint64_t (*read_tsc)(void);              // RDTSC, RDTSCP: a monotonic counter
    int (*random)(void *buffer, size_t size); // RDRAND, RDSEED: 0 on success
} X86InsnHost;

// Parses a comma-separated policy such as
//   cpuid=emulate,rdtsc=emulate,rdrand=forbid,cpuid-clear=1:0:ecx:0x80000000
// Classes: cpuid rdtsc rdtscp rdrand rdseed xgetbv; actions: run emulate forbid. cpuid-clear and
// cpuid-set take LEAF:SUBLEAF:REG:MASK. Returns NULL, or a message about the first bad item.
const char *x86_insn_policy_parse(const char *text, X86InsnPolicy *policy);
// Shows the guest `cpu`, on a host with `host` (guest_cpu_host; NULL: one with every feature of
// `cpu`). Unless it is the host's, CPUID and XGETBV are emulated (or stay forbidden), since running
// them would show the host, and the guest is held to its instruction set (insn_isa.h).
void x86_insn_policy_set_cpu(X86InsnPolicy *policy, const GuestCpuModel *cpu, const GuestCpuModel *host);
// What an x86-64 worker shows its guest of baseline `baseline` on this host: the model in *cpu,
// emulating what of the baseline the host lacks where it can (x86_isa_emulated), and `policy`
// set to show and enforce it (x86_insn_policy_set_cpu). Returns NULL, or a message.
const char *x86_insn_policy_choose_cpu(X86InsnPolicy *policy, GuestCpuBaseline baseline, GuestCpuModel *cpu);
// What an x86-64 guest may be shown on this host: its CPU (guest_cpu_host) and the features the
// engines emulate where it lacks them (x86_isa_emulated), which a restore checks a snapshot's
// model against (core/snapshot.h, KernelSnapshotRestore.host_cpu and host_emulated). NULL, or a
// message.
const char *x86_insn_host_cpu(GuestCpuModel *host, uint64_t emulated[GUEST_CPU_WORDS]);
// A restored guest's CPU: shows it `cpu`, the model its snapshot recorded, on this host
// (x86_insn_policy_set_cpu), and checks that the engine holds it to its instruction set exactly
// when the snapshot's engine did (`enforced`). NULL, or why it cannot go on here.
const char *x86_insn_policy_restore_cpu(X86InsnPolicy *policy, const GuestCpuModel *cpu, int enforced);
// Nonzero when every class runs as the host does it.
int x86_insn_policy_is_default(const X86InsnPolicy *policy);
// Nonzero when the host provides what emulating this policy needs.
int x86_insn_policy_supported(const X86InsnPolicy *policy, const X86InsnHost *host);

// The class of the instruction the translator decoded, or -1 when it is not policed.
// `modrm` is meaningful only for the opcodes that have one.
int x86_insn_classify(unsigned map, unsigned opcode, int has_modrm, unsigned modrm);

// The operand of a trapped instruction, as the translator packs it for the engine:
//   bits 0..7 class, 8..15 instruction length, 16..19 destination register, 20..21 width
//   (0 32-bit, 1 16-bit, 2 64-bit), 24..31 X86IsaOp.
// Besides the X86InsnClass values, the class is one of the instruction set's (insn_isa.h): an
// instruction the guest's CPU lacks (SIGILL), or one the engine emulates for a host that lacks
// it. The translator has already loaded such an instruction's source operand into its destination
// register (a `mov` with the same operand), so the emulation works on that register alone.
enum { X86_TRAP_WIDTH_32 = 0, X86_TRAP_WIDTH_16 = 1, X86_TRAP_WIDTH_64 = 2 };
enum { X86_TRAP_ISA_MISSING = 0x80, X86_TRAP_ISA_EMULATE = 0x81 };
static inline uint64_t x86_trap_info(unsigned cls, unsigned length, unsigned reg, unsigned width) {
    return cls | length << 8 | (reg & 15u) << 16 | (width & 3u) << 20;
}
static inline uint64_t x86_trap_info_op(unsigned length, unsigned reg, unsigned width, X86IsaOp op) {
    return x86_trap_info(X86_TRAP_ISA_EMULATE, length, reg, width) | (uint64_t)(op & 0xffu) << 24;
}
static inline unsigned x86_trap_class(uint64_t info) { return info & 0xffu; }
static inline unsigned x86_trap_length(uint64_t info) { return (info >> 8) & 0xffu; }

// Carries out one trapped instruction on the saved guest registers. Returns 0, or -1 when the
// instruction must raise SIGILL (forbidden, or emulation failed).
int x86_insn_emulate(const X86InsnPolicy *policy, const X86InsnHost *host, uint64_t info,
                     X86ThreadState *state);

#endif
