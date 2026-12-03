#ifndef ELF_RUNTIME_ARCH_X86_64_INSN_POLICY_H
#define ELF_RUNTIME_ARCH_X86_64_INSN_POLICY_H

// What a translating engine does with the guest instructions that reveal or depend on the host
// machine: run them as they are, emulate them, or forbid them (the guest gets SIGILL). The
// translator (shadow_emit.c) ends a block at a policed instruction it does not run and leaves it
// to the engine through x86_64_shadow_trap_trampoline; x86_insn_emulate does the rest. Emulation
// is the basis for hiding host features and for reproducible runs (snapshots, replay); forbidding
// is masking. An engine that runs guest code in place cannot enforce a policy.
//
// SYSCALL is not policed: it is always the kernel boundary.

#include "shadow_emit.h"

#include <stddef.h>
#include <stdint.h>

typedef enum {
    X86_INSN_CPUID,
    X86_INSN_RDTSC,
    X86_INSN_RDTSCP,
    X86_INSN_RDRAND,
    X86_INSN_RDSEED,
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

typedef struct {
    uint8_t actions[X86_INSN_CLASS_COUNT]; // X86InsnAction; all-zero runs everything
    X86CpuidOverride cpuid[X86_CPUID_OVERRIDES];
    size_t cpuid_count;
} X86InsnPolicy;

// What emulation needs from the host. Either may be NULL when the policy does not emulate the
// instructions that use it.
typedef struct {
    uint64_t (*read_tsc)(void);              // RDTSC, RDTSCP: a monotonic counter
    int (*random)(void *buffer, size_t size); // RDRAND, RDSEED: 0 on success
} X86InsnHost;

// Parses a comma-separated policy such as
//   cpuid=emulate,rdtsc=emulate,rdrand=forbid,cpuid-clear=1:0:ecx:0x80000000
// Classes: cpuid rdtsc rdtscp rdrand rdseed; actions: run emulate forbid. cpuid-clear and
// cpuid-set take LEAF:SUBLEAF:REG:MASK. Returns NULL, or a message about the first bad item.
const char *x86_insn_policy_parse(const char *text, X86InsnPolicy *policy);
// Nonzero when every class runs as the host does it.
int x86_insn_policy_is_default(const X86InsnPolicy *policy);
// Nonzero when the host provides what emulating this policy needs.
int x86_insn_policy_supported(const X86InsnPolicy *policy, const X86InsnHost *host);

// The class of the instruction the translator decoded, or -1 when it is not policed.
// `modrm` is meaningful only for the opcodes that have one.
int x86_insn_classify(unsigned map, unsigned opcode, int has_modrm, unsigned modrm);

// The operand of a trapped instruction, as the translator packs it for the engine:
//   bits 0..7 class, 8..15 instruction length, 16..19 destination register, 20..21 width
//   (0 32-bit, 1 16-bit, 2 64-bit).
enum { X86_TRAP_WIDTH_32 = 0, X86_TRAP_WIDTH_16 = 1, X86_TRAP_WIDTH_64 = 2 };
static inline uint64_t x86_trap_info(unsigned cls, unsigned length, unsigned reg, unsigned width) {
    return cls | length << 8 | (reg & 15u) << 16 | (width & 3u) << 20;
}
static inline unsigned x86_trap_class(uint64_t info) { return info & 0xffu; }
static inline unsigned x86_trap_length(uint64_t info) { return (info >> 8) & 0xffu; }

// Carries out one trapped instruction on the saved guest registers. Returns 0, or -1 when the
// instruction must raise SIGILL (forbidden, or emulation failed).
int x86_insn_emulate(const X86InsnPolicy *policy, const X86InsnHost *host, uint64_t info,
                     X86ThreadState *state);

#endif
