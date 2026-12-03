#ifndef ELF_RUNTIME_ABI_CPU_MODEL_H
#define ELF_RUNTIME_ABI_CPU_MODEL_H

// The CPU a guest is shown: the one owner of every guest-visible CPU feature, per guest
// architecture.
//
// A guest asks about its CPU once and remembers: glibc picks memcpy and friends (ifunc) and writes
// them into the GOT, libraries keep CPUID results in globals. A guest that was shown AVX2 cannot
// later be moved to a CPU without it: it would die of SIGILL. So the CPU a guest sees is chosen
// when it starts, as a named baseline, and kept with it: a snapshot records the model and checks
// it against the host it is restored on (guest_cpu_model_check).
//
// Everything a guest learns about its CPU comes from here:
//   x86-64   CPUID leaves 1, 7, 0xd and 0x80000001 (guest_cpu_x86_cpuid) and XGETBV
//            (guest_cpu_x86_xcr0), when the engine emulates them (arch/x86_64/insn_policy.h);
//   aarch64  the ID registers MRS reads (guest_cpu_aarch64_id_register), which the translator
//            always emulates;
//   both     AT_HWCAP, AT_HWCAP2 and AT_PLATFORM (guest_cpu_auxv) and the feature list of
//            /proc/cpuinfo (guest_cpu_features_text).
//
// A model hides features from the guest; it does not take them away. Code that executes an
// instruction without asking first still runs it, on the host's CPU (refactor/05-engine.md).

#include "../core/guest.h"

#include <stddef.h>
#include <stdint.h>

// Named baselines. The values are recorded in snapshots: never renumber them.
typedef enum {
    GUEST_CPU_HOST = 0,          // x86-64: the host's CPU as it is; nothing is hidden
    GUEST_CPU_X86_64_V1 = 1,     // the x86-64 psABI levels
    GUEST_CPU_X86_64_V2 = 2,
    GUEST_CPU_X86_64_V3 = 3,
    GUEST_CPU_X86_64_V4 = 4,
    GUEST_CPU_ARMV8 = 16,        // aarch64: FP and Advanced SIMD
    GUEST_CPU_ARMV8_CRYPTO = 17, // and AES, PMULL, SHA1, SHA2, CRC32
} GuestCpuBaseline;

// The feature words of a model. x86-64 keeps CPUID registers as they read, two to a word;
// aarch64 keeps AT_HWCAP and AT_HWCAP2.
enum {
    GUEST_CPU_X86_LEAF1 = 0,       // CPUID 1: EDX, ECX << 32
    GUEST_CPU_X86_LEAF7 = 1,       // CPUID 7.0: EBX, ECX << 32
    GUEST_CPU_X86_LEAF7_EDX = 2,   // CPUID 7.0 EDX, 7.1 EAX << 32
    GUEST_CPU_X86_EXT1 = 3,        // CPUID 0x80000001: EDX, ECX << 32
    GUEST_CPU_X86_XCR0 = 4,        // the XSAVE components XCR0 enables (CPUID 0xd.0 EDX:EAX)
    GUEST_CPU_X86_XSAVE = 5,       // CPUID 0xd.1 EAX: XSAVEOPT, XSAVEC, XGETBV1, XSAVES
    GUEST_CPU_AARCH64_HWCAP = 0,
    GUEST_CPU_AARCH64_HWCAP2 = 1,
    GUEST_CPU_WORDS = 6,
};

enum { GUEST_CPU_MODEL_FORMAT = 1 };

// What a guest is shown, as it is recorded: fixed-size fields without padding, in the host's byte
// order (little-endian on every host the runtime supports), so a snapshot stores the struct as it
// is. A zeroed model is "not set": the host's CPU, nothing hidden.
typedef struct {
    uint32_t format;   // GUEST_CPU_MODEL_FORMAT
    uint16_t machine;  // GuestMachine
    uint16_t baseline; // GuestCpuBaseline
    uint64_t words[GUEST_CPU_WORDS];
} GuestCpuModel;

_Static_assert(sizeof(GuestCpuModel) == 56, "GuestCpuModel is recorded as it is");

// The baseline a worker uses unless told otherwise: GUEST_CPU_HOST on x86-64 (see
// refactor/05-engine.md for why), GUEST_CPU_ARMV8_CRYPTO on aarch64.
GuestCpuBaseline guest_cpu_default_baseline(GuestMachine machine);
// The baseline `name` names for `machine` ("host", "x86-64-v2", "armv8-crypto", ...), or -1.
int guest_cpu_baseline_parse(GuestMachine machine, const char *name);
const char *guest_cpu_baseline_name(GuestCpuBaseline baseline);

// The host's CPU as a model of baseline GUEST_CPU_HOST: every feature it has. Returns -1 when
// the host cannot be asked from here: it is not an x86-64 CPU, or `machine` is aarch64, whose
// ID registers user code cannot read everywhere.
int guest_cpu_host(GuestMachine machine, GuestCpuModel *out);

// The model of the default baseline on this host: what a worker without a choice shows.
const char *guest_cpu_model_default(GuestMachine machine, GuestCpuModel *model);

// The model a guest of `machine` sees with `baseline` on `host` (from guest_cpu_host; NULL when
// it cannot be asked, and a named baseline is then taken on trust). Returns NULL, or a message
// when the baseline is not for `machine` or the host lacks some of its features.
const char *guest_cpu_model_init(GuestCpuModel *model, GuestMachine machine, GuestCpuBaseline baseline,
                                 const GuestCpuModel *host);

// Whether a guest that was shown `recorded` can go on running on `host` (guest_cpu_host): the
// same architecture, and every feature the guest may be using is there. Returns NULL, or a
// message; *missing (optional) is then the name of the first missing feature, or NULL.
const char *guest_cpu_model_check(const GuestCpuModel *recorded, const GuestCpuModel *host, const char **missing);

// AT_HWCAP, AT_HWCAP2 and AT_PLATFORM as Linux gives them on that CPU.
void guest_cpu_auxv(const GuestCpuModel *model, GuestCpuAux *out);

// The guest's features by their Linux /proc/cpuinfo names ("fpu vme ... avx2" or
// "fp asimd aes ..."), NUL-terminated and cut to fit `size`. Returns the length.
size_t guest_cpu_features_text(const GuestCpuModel *model, char *out, size_t size);

// x86-64: CPUID as the guest sees it. `regs` (EAX, EBX, ECX, EDX) hold what the host's CPUID
// returned for `leaf` and `subleaf`, and are changed in place. A GUEST_CPU_HOST model changes
// nothing.
void guest_cpu_x86_cpuid(const GuestCpuModel *model, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]);
// x86-64: XGETBV as the guest sees it, from what the host's returned. Returns -1 when the guest
// may not execute it (its CPU has no XSAVE, or `index` is not one it has).
int guest_cpu_x86_xgetbv(const GuestCpuModel *model, uint32_t index, uint64_t host_value, uint64_t *value);

// aarch64: what an MRS of a CPU ID register (S3_0_C0_C0..7_*, which Linux lets user code read)
// reads. `mrs` is the instruction with its Rt field cleared. NULL `model` is the default
// baseline's. Returns -1 for an instruction that reads no such register.
int guest_cpu_aarch64_id_register(const GuestCpuModel *model, uint32_t mrs, uint64_t *value);

#endif
