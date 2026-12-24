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
//   x86-64   CPUID leaves 0's vendor, 1, 7, 0xd and 0x80000001 (guest_cpu_x86_cpuid) and XGETBV
//            (guest_cpu_x86_xcr0), when the engine emulates them (arch/x86_64/insn_policy.h);
//   aarch64  the ID registers MRS reads (guest_cpu_aarch64_id_register), which the translator
//            always emulates, as Linux does (so every aarch64 model has HWCAP_CPUID);
//   both     AT_HWCAP, AT_HWCAP2 and AT_PLATFORM (guest_cpu_auxv) and the feature list of
//            /proc/cpuinfo (guest_cpu_features_text, and its vendor_id: guest_cpu_vendor_name).
//
// A named baseline is also the guest's instruction set: the translators look up what each
// instruction needs (GuestCpuFeature) when they translate it, and one the model lacks raises
// SIGILL, as on a CPU without it, whatever the host has (abi/isa_policy.h, arch/*/insn_isa.c,
// refactor/05-engine.md). The `host` baseline enforces nothing.

#include "../core/guest.h"

#include <stddef.h>
#include <stdint.h>

// Named baselines. The values are recorded in snapshots: never renumber them.
typedef enum {
    GUEST_CPU_HOST = 0,          // the host's CPU as it is (aarch64: what the translator carries of it)
    GUEST_CPU_X86_64_V1 = 1,     // the x86-64 psABI levels
    GUEST_CPU_X86_64_V2 = 2,
    GUEST_CPU_X86_64_V3 = 3,
    GUEST_CPU_X86_64_V4 = 4,
    // A level and AES-NI and PCLMULQDQ, which no level has although every CPU of v3 does (Intel's
    // since 2010, AMD's since 2011): TLS, SSH and disk encryption are several times slower without
    // them. The x86-64 counterpart of armv8-crypto.
    GUEST_CPU_X86_64_V2_CRYPTO = 5,
    GUEST_CPU_X86_64_V3_CRYPTO = 6,
    GUEST_CPU_ARMV8 = 16,            // aarch64: FP and Advanced SIMD
    GUEST_CPU_ARMV8_CRYPTO = 17,     // and AES, PMULL, SHA1, SHA2, CRC32
    GUEST_CPU_ARMV8_CRYPTO_LSE = 18, // and the LSE atomics (emulated where the host lacks them)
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

// One feature of a model: bit `bit` of words[word], numbered word * 64 + bit. The translators'
// instruction tables (arch/x86_64/insn_isa.c, arch/aarch64/insn_isa.c) name what each instruction
// needs in these numbers, so the model's words are the one record of the instruction set too.
typedef uint16_t GuestCpuFeature;
#define GUEST_CPU_FEATURE(word, bit) ((GuestCpuFeature)((word) * 64 + (bit)))
enum {
    GUEST_CPU_FEATURE_COUNT = GUEST_CPU_WORDS * 64,
    // An instruction that needs nothing beyond the architecture's base.
    GUEST_CPU_FEATURE_NONE = 0xffff,
    // A feature the words do not record (CLZERO, AVX-VNNI-INT8, ...): no model has it.
    GUEST_CPU_FEATURE_UNRECORDED = 0xfffe,
};

#define GUEST_X86(word, bit) GUEST_CPU_FEATURE(GUEST_CPU_X86_##word, bit)
// The x86-64 features the instruction tables name, at their CPUID bits.
enum {
    GUEST_X86_CMOV = GUEST_X86(LEAF1, 15),
    GUEST_X86_MMX = GUEST_X86(LEAF1, 23),
    GUEST_X86_SSE2 = GUEST_X86(LEAF1, 26),
    GUEST_X86_SSE3 = GUEST_X86(LEAF1, 32),
    GUEST_X86_PCLMULQDQ = GUEST_X86(LEAF1, 33),
    GUEST_X86_SSSE3 = GUEST_X86(LEAF1, 41),
    GUEST_X86_FMA = GUEST_X86(LEAF1, 44),
    GUEST_X86_CX16 = GUEST_X86(LEAF1, 45),
    GUEST_X86_SSE4_1 = GUEST_X86(LEAF1, 51),
    GUEST_X86_SSE4_2 = GUEST_X86(LEAF1, 52),
    GUEST_X86_MOVBE = GUEST_X86(LEAF1, 54),
    GUEST_X86_POPCNT = GUEST_X86(LEAF1, 55),
    GUEST_X86_AES = GUEST_X86(LEAF1, 57),
    GUEST_X86_XSAVE = GUEST_X86(LEAF1, 58),
    GUEST_X86_AVX = GUEST_X86(LEAF1, 60),
    GUEST_X86_F16C = GUEST_X86(LEAF1, 61),
    GUEST_X86_RDRAND = GUEST_X86(LEAF1, 62),
    GUEST_X86_FSGSBASE = GUEST_X86(LEAF7, 0),
    GUEST_X86_BMI1 = GUEST_X86(LEAF7, 3),
    GUEST_X86_AVX2 = GUEST_X86(LEAF7, 5),
    GUEST_X86_BMI2 = GUEST_X86(LEAF7, 8),
    GUEST_X86_RTM = GUEST_X86(LEAF7, 11),
    GUEST_X86_AVX512F = GUEST_X86(LEAF7, 16),
    GUEST_X86_AVX512DQ = GUEST_X86(LEAF7, 17),
    GUEST_X86_RDSEED = GUEST_X86(LEAF7, 18),
    GUEST_X86_ADX = GUEST_X86(LEAF7, 19),
    GUEST_X86_AVX512IFMA = GUEST_X86(LEAF7, 21),
    GUEST_X86_CLFLUSHOPT = GUEST_X86(LEAF7, 23),
    GUEST_X86_CLWB = GUEST_X86(LEAF7, 24),
    GUEST_X86_AVX512PF = GUEST_X86(LEAF7, 26),
    GUEST_X86_AVX512ER = GUEST_X86(LEAF7, 27),
    GUEST_X86_AVX512CD = GUEST_X86(LEAF7, 28),
    GUEST_X86_SHA = GUEST_X86(LEAF7, 29),
    GUEST_X86_AVX512BW = GUEST_X86(LEAF7, 30),
    GUEST_X86_AVX512VL = GUEST_X86(LEAF7, 31),
    GUEST_X86_AVX512VBMI = GUEST_X86(LEAF7, 33),
    GUEST_X86_PKU = GUEST_X86(LEAF7, 35),
    GUEST_X86_WAITPKG = GUEST_X86(LEAF7, 37),
    GUEST_X86_AVX512VBMI2 = GUEST_X86(LEAF7, 38),
    GUEST_X86_GFNI = GUEST_X86(LEAF7, 40),
    GUEST_X86_VAES = GUEST_X86(LEAF7, 41),
    GUEST_X86_VPCLMULQDQ = GUEST_X86(LEAF7, 42),
    GUEST_X86_AVX512VNNI = GUEST_X86(LEAF7, 43),
    GUEST_X86_AVX512BITALG = GUEST_X86(LEAF7, 44),
    GUEST_X86_AVX512VPOPCNTDQ = GUEST_X86(LEAF7, 46),
    GUEST_X86_RDPID = GUEST_X86(LEAF7, 54),
    GUEST_X86_KEYLOCKER = GUEST_X86(LEAF7, 55),
    GUEST_X86_MOVDIRI = GUEST_X86(LEAF7, 59),
    GUEST_X86_MOVDIR64B = GUEST_X86(LEAF7, 60),
    GUEST_X86_ENQCMD = GUEST_X86(LEAF7, 61),
    GUEST_X86_AVX512_4VNNIW = GUEST_X86(LEAF7_EDX, 2),
    GUEST_X86_AVX512_4FMAPS = GUEST_X86(LEAF7_EDX, 3),
    GUEST_X86_UINTR = GUEST_X86(LEAF7_EDX, 5),
    GUEST_X86_AVX512VP2INTERSECT = GUEST_X86(LEAF7_EDX, 8),
    GUEST_X86_SERIALIZE = GUEST_X86(LEAF7_EDX, 14),
    GUEST_X86_TSXLDTRK = GUEST_X86(LEAF7_EDX, 16),
    GUEST_X86_AMX_BF16 = GUEST_X86(LEAF7_EDX, 22),
    GUEST_X86_AVX512FP16 = GUEST_X86(LEAF7_EDX, 23),
    GUEST_X86_AMX_TILE = GUEST_X86(LEAF7_EDX, 24),
    GUEST_X86_AMX_INT8 = GUEST_X86(LEAF7_EDX, 25),
    GUEST_X86_SHA512 = GUEST_X86(LEAF7_EDX, 32),
    GUEST_X86_SM3 = GUEST_X86(LEAF7_EDX, 33),
    GUEST_X86_SM4 = GUEST_X86(LEAF7_EDX, 34),
    GUEST_X86_RAO_INT = GUEST_X86(LEAF7_EDX, 35),
    GUEST_X86_AVX_VNNI = GUEST_X86(LEAF7_EDX, 36),
    GUEST_X86_AVX512BF16 = GUEST_X86(LEAF7_EDX, 37),
    GUEST_X86_CMPCCXADD = GUEST_X86(LEAF7_EDX, 39),
    GUEST_X86_AMX_FP16 = GUEST_X86(LEAF7_EDX, 53),
    GUEST_X86_AVX_IFMA = GUEST_X86(LEAF7_EDX, 55),
    GUEST_X86_RDTSCP = GUEST_X86(EXT1, 27),
    GUEST_X86_3DNOW = GUEST_X86(EXT1, 31),
    GUEST_X86_LAHF_LM = GUEST_X86(EXT1, 32),
    GUEST_X86_LZCNT = GUEST_X86(EXT1, 37), // "abm"
    GUEST_X86_SSE4A = GUEST_X86(EXT1, 38),
    GUEST_X86_XOP = GUEST_X86(EXT1, 43),
    GUEST_X86_LWP = GUEST_X86(EXT1, 47),
    GUEST_X86_FMA4 = GUEST_X86(EXT1, 48),
    GUEST_X86_TBM = GUEST_X86(EXT1, 53),
    GUEST_X86_MONITORX = GUEST_X86(EXT1, 61),
    GUEST_X86_XSAVEOPT = GUEST_X86(XSAVE, 0),
    GUEST_X86_XSAVEC = GUEST_X86(XSAVE, 1),
    GUEST_X86_XSAVES = GUEST_X86(XSAVE, 3),
};
#undef GUEST_X86

// The aarch64 features, at their Linux AT_HWCAP and AT_HWCAP2 bits (arch/arm64/include/uapi/asm/
// hwcap.h): the vocabulary of aarch64 models and of the instruction table (arch/aarch64/insn_isa.c).
#define GUEST_A64(bit) GUEST_CPU_FEATURE(GUEST_CPU_AARCH64_HWCAP, bit)
#define GUEST_A64_2(bit) GUEST_CPU_FEATURE(GUEST_CPU_AARCH64_HWCAP2, bit)
enum {
    GUEST_A64_FP = GUEST_A64(0),
    GUEST_A64_ASIMD = GUEST_A64(1),
    GUEST_A64_EVTSTRM = GUEST_A64(2),
    GUEST_A64_AES = GUEST_A64(3),
    GUEST_A64_PMULL = GUEST_A64(4),
    GUEST_A64_SHA1 = GUEST_A64(5),
    GUEST_A64_SHA2 = GUEST_A64(6),
    GUEST_A64_CRC32 = GUEST_A64(7),
    GUEST_A64_ATOMICS = GUEST_A64(8),
    GUEST_A64_FPHP = GUEST_A64(9),
    GUEST_A64_ASIMDHP = GUEST_A64(10),
    GUEST_A64_CPUID = GUEST_A64(11),
    GUEST_A64_ASIMDRDM = GUEST_A64(12),
    GUEST_A64_JSCVT = GUEST_A64(13),
    GUEST_A64_FCMA = GUEST_A64(14),
    GUEST_A64_LRCPC = GUEST_A64(15),
    GUEST_A64_DCPOP = GUEST_A64(16),
    GUEST_A64_SHA3 = GUEST_A64(17),
    GUEST_A64_SM3 = GUEST_A64(18),
    GUEST_A64_SM4 = GUEST_A64(19),
    GUEST_A64_ASIMDDP = GUEST_A64(20),
    GUEST_A64_SHA512 = GUEST_A64(21),
    GUEST_A64_SVE = GUEST_A64(22),
    GUEST_A64_ASIMDFHM = GUEST_A64(23),
    GUEST_A64_DIT = GUEST_A64(24),
    GUEST_A64_USCAT = GUEST_A64(25),
    GUEST_A64_ILRCPC = GUEST_A64(26),
    GUEST_A64_FLAGM = GUEST_A64(27),
    GUEST_A64_SSBS = GUEST_A64(28),
    GUEST_A64_SB = GUEST_A64(29),
    GUEST_A64_PACA = GUEST_A64(30),
    GUEST_A64_PACG = GUEST_A64(31),
    GUEST_A64_DCPODP = GUEST_A64_2(0),
    GUEST_A64_SVE2 = GUEST_A64_2(1),
    GUEST_A64_SVEAES = GUEST_A64_2(2),
    GUEST_A64_SVEPMULL = GUEST_A64_2(3),
    GUEST_A64_SVEBITPERM = GUEST_A64_2(4),
    GUEST_A64_SVESHA3 = GUEST_A64_2(5),
    GUEST_A64_SVESM4 = GUEST_A64_2(6),
    GUEST_A64_FLAGM2 = GUEST_A64_2(7),
    GUEST_A64_FRINT = GUEST_A64_2(8),
    GUEST_A64_SVEI8MM = GUEST_A64_2(9),
    GUEST_A64_SVEF32MM = GUEST_A64_2(10),
    GUEST_A64_SVEF64MM = GUEST_A64_2(11),
    GUEST_A64_SVEBF16 = GUEST_A64_2(12),
    GUEST_A64_I8MM = GUEST_A64_2(13),
    GUEST_A64_BF16 = GUEST_A64_2(14),
    GUEST_A64_DGH = GUEST_A64_2(15),
    GUEST_A64_RNG = GUEST_A64_2(16),
    GUEST_A64_BTI = GUEST_A64_2(17),
    GUEST_A64_MTE = GUEST_A64_2(18),
    GUEST_A64_ECV = GUEST_A64_2(19),
    GUEST_A64_AFP = GUEST_A64_2(20),
    GUEST_A64_RPRES = GUEST_A64_2(21),
    GUEST_A64_MTE3 = GUEST_A64_2(22),
    GUEST_A64_SME = GUEST_A64_2(23),
    GUEST_A64_WFXT = GUEST_A64_2(31),
    GUEST_A64_EBF16 = GUEST_A64_2(32),
    GUEST_A64_SVE_EBF16 = GUEST_A64_2(33),
    GUEST_A64_CSSC = GUEST_A64_2(34),
    GUEST_A64_RPRFM = GUEST_A64_2(35),
    GUEST_A64_SVE2P1 = GUEST_A64_2(36),
    GUEST_A64_SME2 = GUEST_A64_2(37),
    GUEST_A64_MOPS = GUEST_A64_2(43),
    GUEST_A64_HBC = GUEST_A64_2(44),
    GUEST_A64_SVE_B16B16 = GUEST_A64_2(45),
    GUEST_A64_LRCPC3 = GUEST_A64_2(46),
    GUEST_A64_LSE128 = GUEST_A64_2(47),
};
#undef GUEST_A64
#undef GUEST_A64_2

// Whether `words` (a model's) have `feature`. GUEST_CPU_FEATURE_NONE is always had,
// GUEST_CPU_FEATURE_UNRECORDED never.
static inline int guest_cpu_words_have(const uint64_t words[GUEST_CPU_WORDS], GuestCpuFeature feature) {
    if (feature == GUEST_CPU_FEATURE_NONE) return 1;
    return feature < GUEST_CPU_FEATURE_COUNT && (words[feature / 64] >> (feature % 64) & 1);
}
// The Linux /proc/cpuinfo name of a feature ("avx2", "aes", ...), or NULL.
const char *guest_cpu_feature_name(GuestMachine machine, GuestCpuFeature feature);

// x86-64: whose CPU the guest's is, where the architecture leaves a result to the vendor and an
// engine computes it rather than the host's CPU (refactor/37-ir.md, 11.6): the x87 pointers in
// FXSAVE's and XSAVE's images and in signal frames (Intel's: always; AMD's: only while FSW.ES is
// set), FOP and FDP after an instruction without an exception, and which NaN DPPS and DPPD return.
// It is the vendor CPUID leaf 0 named when the model was made (guest_cpu_host: the host's; a named
// baseline takes it from the host it starts on, whose leaf 0 the guest is shown), and it stays with
// the guest: a snapshot records it, and a guest moved to another vendor's CPU keeps its own
// (guest_cpu_x86_cpuid shows it in leaf 0). Intel's where no x86-64 CPU was asked (the WebAssembly
// worker, which shows GenuineIntel). The values are recorded in snapshots: never renumber them.
typedef enum {
    GUEST_CPU_VENDOR_INTEL = 0, // GenuineIntel, and every vendor not named below
    GUEST_CPU_VENDOR_AMD = 1,   // AuthenticAMD, HygonGenuine
} GuestCpuVendor;

// What a guest is shown, as it is recorded: fixed-size fields without padding, in the host's byte
// order (little-endian on every host the runtime supports), so a snapshot stores the struct as it
// is. A zeroed model is "not set": the host's CPU, nothing hidden.
typedef struct {
    uint32_t format;   // GUEST_CPU_MODEL_FORMAT
    uint16_t machine;  // GuestMachine
    uint16_t baseline; // GuestCpuBaseline
    uint64_t words[GUEST_CPU_WORDS];
    uint32_t vendor;   // GuestCpuVendor (x86-64; 0 on aarch64)
    // x86-64: CPUID leaf 1's EAX (family, model, stepping) the guest is shown, from the CPU the
    // model was made on (as `vendor`), and kept with the guest as it is: a snapshot records it,
    // and a guest moved to another CPU sees its own (guest_cpu_x86_cpuid). 0: not recorded (an
    // older snapshot, aarch64), the host's.
    uint32_t signature;
} GuestCpuModel;

_Static_assert(sizeof(GuestCpuModel) == 64, "GuestCpuModel is recorded as it is");

// x86-64: the vendor of CPUID leaf 0's EBX, EDX, ECX.
GuestCpuVendor guest_cpu_x86_vendor_of(uint32_t ebx, uint32_t edx, uint32_t ecx);
// The name CPUID leaf 0 shows for `vendor` ("GenuineIntel", "AuthenticAMD"): /proc/cpuinfo's vendor_id.
const char *guest_cpu_vendor_name(GuestCpuVendor vendor);
// The vendor whose results the engines give a guest of `model` (NULL: Intel's).
static inline GuestCpuVendor guest_cpu_vendor(const GuestCpuModel *model) {
    return model && model->vendor == GUEST_CPU_VENDOR_AMD ? GUEST_CPU_VENDOR_AMD : GUEST_CPU_VENDOR_INTEL;
}

// x86-64: whether the guest's CPU fetches the 16th byte of an instruction whose first 15 do not end
// it before it refuses the instruction with #GP(0), so that where that byte cannot be fetched the
// page fault there comes first (the SDM puts code page faults before the length's #GP, and leaves
// which bytes are fetched to the model). Where the vendors' models differ, the model's signature
// (GuestCpuModel.signature, the guest's CPUID leaf 1) decides, so a guest keeps its CPU's rule on
// another host. Measured with tests/linux/insn_fetch.c (refactor/37-ir.md, section 3.2): Intel's
// Ice Lake server (family 6, model 0x6a: a Xeon Platinum 8370C) and Cascade Lake (model 0x55, stepping
// 7; Skylake server and Cooper Lake share the model, and were not measured) fetch it; Emerald Rapids
// (0xcf) and Granite Rapids (0xad), AMD's Zen 3, Zen 4, Zen 4c and Zen 5 do not. A model not
// measured is taken not to (signature 0, an older snapshot's, too): its native run says otherwise.
static inline int guest_cpu_x86_fetches_16th_byte(const GuestCpuModel *model) {
    if (!model || model->machine != GUEST_X86_64 || guest_cpu_vendor(model) != GUEST_CPU_VENDOR_INTEL) return 0;
    uint32_t eax = model->signature, family = eax >> 8 & 0xf, number = eax >> 4 & 0xf;
    if (family == 0xf) family += eax >> 20 & 0xff;
    if (family == 6 || family >= 0xf) number |= (eax >> 16 & 0xf) << 4;
    return family == 6 && (number == 0x55 || number == 0x6a);
}

// The baseline a worker uses unless told otherwise: a named one, so that every guest can be
// snapshotted and restored on another machine (refactor/05-engine.md): the first of x86-64-v3-crypto,
// x86-64-v2-crypto, x86-64-v2 and x86-64-v1 (aarch64: armv8-crypto-lse, armv8-crypto, armv8) that the
// host has whole. GUEST_CPU_HOST shows the host as it is, which only a snapshot that restores on the
// same CPU allows.
GuestCpuBaseline guest_cpu_default_baseline(GuestMachine machine);
// The baseline `name` names for `machine` ("host", "x86-64-v2", "armv8-crypto", ...), or -1.
int guest_cpu_baseline_parse(GuestMachine machine, const char *name);
const char *guest_cpu_baseline_name(GuestCpuBaseline baseline);

// The host's CPU as a model of baseline GUEST_CPU_HOST: every feature it has (guest_host_cpu's
// model). Returns -1 when the host cannot be asked from here: its CPU is not of `machine`.
int guest_cpu_host(GuestMachine machine, GuestCpuModel *out);

// The model of the default baseline on this host, as an engine that runs guest code as it is
// shows it (a translating engine shows what it carries: guest_isa_choose).
const char *guest_cpu_model_default(GuestMachine machine, GuestCpuModel *model);

// The model a guest of `machine` sees with `baseline` on `host` (from guest_cpu_host; NULL when
// it cannot be asked, and a named baseline is then taken on trust). `emulated` (optional) are the
// features the engine makes up for when the host lacks them (x86_isa_emulated): a baseline may
// have those although the host does not. Returns NULL, or a message when the baseline is not for
// `machine` or the host lacks some of its features that are not emulated.
const char *guest_cpu_model_init(GuestCpuModel *model, GuestMachine machine, GuestCpuBaseline baseline,
                                 const GuestCpuModel *host, const uint64_t emulated[GUEST_CPU_WORDS]);

// How a host falls short of a recorded model: the first feature it lacks that nothing makes up
// for, and the first it lacks that the engine emulates (`emulated`, as for guest_cpu_model_init):
// the guest runs, more slowly where it uses it. Either is NULL when there is none.
typedef struct {
    const char *fatal;
    const char *emulated;
} GuestCpuShortfall;

// Whether a guest that was shown `recorded` can go on running on `host` (guest_cpu_host): the
// same architecture, and every feature the guest may be using is there or emulated. Returns NULL,
// or a message; *shortfall (optional) names the missing features either way.
const char *guest_cpu_model_check(const GuestCpuModel *recorded, const GuestCpuModel *host,
                                  const uint64_t emulated[GUEST_CPU_WORDS], GuestCpuShortfall *shortfall);

// AT_HWCAP, AT_HWCAP2 and AT_PLATFORM as Linux gives them on that CPU, and AT_MINSIGSTKSZ for its
// signal frames (abi/signal_layout.h).
void guest_cpu_auxv(const GuestCpuModel *model, GuestCpuAux *out);

// The guest's features by their Linux /proc/cpuinfo names ("fpu vme ... avx2" or
// "fp asimd aes ..."), NUL-terminated and cut to fit `size`. Returns the length.
size_t guest_cpu_features_text(const GuestCpuModel *model, char *out, size_t size);

// x86-64: CPUID as the guest sees it. `regs` (EAX, EBX, ECX, EDX) hold what the host's CPUID
// returned for `leaf` and `subleaf`, and are changed in place. A GUEST_CPU_HOST model changes
// nothing. Leaf 0 of a named model names its vendor (GuestCpuModel.vendor) when the host's names
// the other one: a guest moved to another vendor's CPU keeps the vendor it started with; leaf 1's
// EAX is the model's signature when it has one. What else the host answers (the brand string, the
// caches and the topology, leaf 1's EBX, the highest leaves) follows the host it runs on.
void guest_cpu_x86_cpuid(const GuestCpuModel *model, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]);
// x86-64: XGETBV as the guest sees it, from what the host's returned. Returns -1 when the guest
// may not execute it (its CPU has no XSAVE, or `index` is not one it has).
int guest_cpu_x86_xgetbv(const GuestCpuModel *model, uint32_t index, uint64_t host_value, uint64_t *value);

// x86-64: the XSAVE area of a CPU in its standard (non-compacted) format, as CPUID 0xd describes
// it: which components XCR0 enables, and where each one is. The user components are 0 to 18 (x87,
// SSE, AVX, MPX, AVX-512, PKRU, AMX); 0 and 1 are the 512-byte legacy area, a 64-byte header
// follows it, and the rest are at their own offsets.
enum {
    GUEST_X86_XSTATE_COMPONENTS = 19,
    GUEST_X86_XSTATE_LEGACY = 512,  // the x87 and SSE state, FXSAVE's layout
    GUEST_X86_XSTATE_HEADER = 64,   // XSTATE_BV, XCOMP_BV and reserved bytes, after the legacy area
    GUEST_X86_XTILEDATA = 18,       // AMX's tile data, which Linux enables per process (a dynamic feature)
};
typedef struct {
    uint64_t features; // XCR0: the components the area has; 0 for a CPU without XSAVE
    uint32_t size;     // the area's bytes with all of them (FXSAVE's 512 without XSAVE)
    uint32_t offset[GUEST_X86_XSTATE_COMPONENTS], bytes[GUEST_X86_XSTATE_COMPONENTS]; // components 2 and up
} GuestX86Xstate;

// The XSAVE area a guest of `model` has, which CPUID 0xd shows it (guest_cpu_x86_cpuid) and its
// signal frames hold (abi/signal_layout.h). A named baseline's components are where every CPU of
// its level has them (the offsets Intel defined, which most CPUs keep), whatever the host does,
// so the guest's view does not change when it moves; the `host` baseline's are the host's.
void guest_cpu_x86_xstate(const GuestCpuModel *model, GuestX86Xstate *out);
// The host's own XSAVE area, where XSAVE puts what the engines keep of the guest's registers.
// Returns -1 on a host that is not x86-64 (*out then has the named baselines' layout).
int guest_cpu_x86_host_xstate(GuestX86Xstate *out);

// ---- The host's CPU, read once -------------------------------------------------------------------
//
// Everything the runtime reads of the host's CPU, read once per instance. CPUID is slow in a
// virtual machine, where the cloud runs (a VM exit each: about 7 us measured, against 0.1 us on
// bare metal), and an instance's start would otherwise read the same leaves again in each process
// and for each signal layout. The instance's first process reads it (guest_host_cpu_probe) into
// the memory every process of the instance maps (core/instance/instance.h), and each process takes it from
// there (guest_host_cpu_adopt): a Windows fork child, a new process, reads no CPUID at all. A
// process without an instance reads it at its first use. Only the guest's own CPUID instructions
// still reach the host's (arch/x86_64/insn_policy.h): they ask for leaves this does not keep.
//
// Fixed-size and without pointers, in the host's byte order: it lives in shared memory.
enum { GUEST_HOST_CPU_FORMAT = 3 }; // 2: GuestCpuModel.vendor; 3: xsave_emulated
typedef struct {
    uint32_t format;        // GUEST_HOST_CPU_FORMAT once read
    int32_t model_known;    // 1 when the host could be asked (an x86-64 or aarch64 host)
    GuestCpuModel model;    // the host baseline: x86-64 asks CPUID; aarch64, whose ID registers
                            // user code cannot read everywhere, asks the host system (Linux's
                            // AT_HWCAP, macOS's hw.optional sysctls, Windows' processor features)
    // x86-64 hosts: the host's XSAVE area (CPUID 0xd) for the components its XCR0 enables, where
    // each is in the standard form, and which of them are 64-byte aligned in the compacted form.
    GuestX86Xstate xstate;
    uint32_t xstate_aligned;
    uint32_t tsc_invariant; // x86-64 hosts: CPUID 0x80000007 EDX bit 8
    // x86-64 hosts that run no XSAVE family (Rosetta 2: macOS 15 faults on XGETBV and XSAVE, macOS 26
    // on XSAVEOPT and XSAVEC): the record then has XSAVE, OSXSAVE, XSAVEOPT and XCR0 x87, SSE and
    // AVX in the standard layout all the same, as what the engine gives the guest: it saves the
    // guest's registers with FXSAVE and vector moves, and emulates the guest's XSAVE family
    // (engine/shadow/x86_64.h, X86ShadowSpace.emulate_xsave; refactor/06-hosts.md section 6.4.7).
    uint32_t xsave_emulated;
} GuestHostCpu;

// Reads the host's CPU into `out`.
void guest_host_cpu_probe(GuestHostCpu *out);
// A host whose CPUID does not say what its CPU runs refines each probe's result, at its end: under
// Rosetta 2 (macOS's x86-64 vmia on Apple Silicon) CPUID hides features Rosetta executes, and the
// record is what the host found executing (host/darwin/rosetta_cpu.c). Set once, before the first
// probe; NULL leaves CPUID's answer.
typedef void GuestHostCpuRefine(GuestHostCpu *cpu);
void guest_host_cpu_set_refine(GuestHostCpuRefine *refine);
// The host's CPUID answer `regs` for (leaf, subleaf) with the feature words `cpu` records in place
// of the CPU's (leaves 1, 7, 0xd subleaf 1, 0x80000001): what a guest's emulated CPUID starts from.
// The same answer where the record is CPUID's own; under Rosetta, what Rosetta runs.
void guest_host_cpu_x86_cpuid(const GuestHostCpu *cpu, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]);
// Takes `cpu` (read by guest_host_cpu_probe, in this process or another of the instance) as this
// process's, before any thread asks: it must stay mapped for as long as the process runs.
void guest_host_cpu_adopt(const GuestHostCpu *cpu);
// The host's CPU: the one adopted, else read on the first call (once per process; any thread).
const GuestHostCpu *guest_host_cpu(void);

// aarch64: what an MRS of a CPU ID register (S3_0_C0_C0..7_*, which Linux lets user code read and
// emulates with sanitised values) reads: the fields of the model's features, as Linux shows them
// (Documentation/arch/arm64/cpu-feature-registers.rst: ID_AA64ISAR0..2, PFR0..1, ZFR0, MMFR0..2,
// DFR0; MIDR_EL1 a fixed Cortex-A53, MPIDR_EL1 as Linux's safe value, every other one 0), and
// nothing of the host's: HWCAP and the ID registers always agree. `mrs` is the instruction with
// its Rt field cleared. NULL `model`: the armv8 baseline. Returns -1 for an instruction that reads
// no such register.
int guest_cpu_aarch64_id_register(const GuestCpuModel *model, uint32_t mrs, uint64_t *value);

#endif
