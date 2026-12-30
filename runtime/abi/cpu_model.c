// The CPU a guest is shown (cpu_model.h): the named baselines, and every view of a model the
// guest gets.

#include "cpu_model.h"
#include "signal_layout.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <cpuid.h>
#define HOST_X86_64 1
#elif defined(__aarch64__) || defined(_M_ARM64)
#define HOST_AARCH64 1
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(_WIN32)
#include <windows.h>
#endif
#endif

#define BIT(n) (UINT64_C(1) << (n))
#define HIGH(n) BIT(32 + (n)) // a bit of the register a word keeps in its upper half

// x86-64 bits the baselines and the code below name.
enum {
    X86_XSAVE_BIT = 26,   // CPUID 1 ECX
    X86_OSXSAVE_BIT = 27, // CPUID 1 ECX
    X86_XGETBV1_BIT = 2,  // CPUID 0xd.1 EAX
    // The end of the standard-format XSAVE area through PKRU (component 9), which covers every
    // component the guest can have, AVX-512 included. Hardware XSAVE writes what the host's XCR0
    // enables, whatever CPUID told the guest: glibc's lazy-binding trampoline saves with a fixed
    // mask (AVX-512 included) into a buffer sized by CPUID 0xd. So a guest is never told of an area
    // smaller than this, and its buffers stay big enough on any host it moves to.
    X86_XSAVE_PORTABLE_BYTES = 2696,
};

// The x86-64 psABI levels, each with the ones below it. Only features user code can use and every
// CPU of the level has; informational bits (hypervisor, HTT, APIC, ...) are left out so that a
// record restores on any CPU of the level.
static const uint64_t X86_V1_LEAF1 = BIT(0) | BIT(4) | BIT(8) | BIT(15) | BIT(19) | BIT(23) | BIT(24) | BIT(25) |
                                     BIT(26); // fpu tsc cx8 cmov clflush mmx fxsr sse sse2
static const uint64_t X86_V1_EXT1 = BIT(11) | BIT(20) | BIT(29); // syscall nx lm
static const uint64_t X86_V2_LEAF1 = HIGH(0) | HIGH(9) | HIGH(13) | HIGH(19) | HIGH(20) |
                                     HIGH(23); // pni ssse3 cx16 sse4_1 sse4_2 popcnt
static const uint64_t X86_V2_EXT1 = HIGH(0);   // lahf_lm
static const uint64_t X86_V3_LEAF1 = HIGH(12) | HIGH(22) | HIGH(X86_XSAVE_BIT) | HIGH(X86_OSXSAVE_BIT) | HIGH(28) |
                                     HIGH(29); // fma movbe xsave osxsave avx f16c
static const uint64_t X86_V3_LEAF7 = BIT(3) | BIT(5) | BIT(8); // bmi1 avx2 bmi2
static const uint64_t X86_V3_EXT1 = HIGH(5);                   // abm (lzcnt)
static const uint64_t X86_V3_XCR0 = 0x7;                       // x87, SSE, AVX
// XSAVEOPT only: the engine needs it anyway, and XSAVEC (which glibc prefers once it sees it)
// is missing from CPUs of every level.
static const uint64_t X86_V3_XSAVE = BIT(0);
static const uint64_t X86_CRYPTO_LEAF1 = HIGH(1) | HIGH(25); // pclmulqdq aes
// FSGSBASE, which no level has: the bases of FS and GS are the guest's own on every engine, which
// executes the four instructions itself, whatever the host's CPU has (shortfall). A program that
// changes a base often (Wine's, twice for each call from Windows code into Unix code) does it without
// a system call where AT_HWCAP2 says it may.
static const uint64_t X86_ENGINE_LEAF7 = BIT(0);
static const uint64_t X86_V4_LEAF7 = BIT(16) | BIT(17) | BIT(28) | BIT(30) | BIT(31); // avx512 f dq cd bw vl
static const uint64_t X86_V4_XCR0 = 0xe0; // opmask, ZMM_Hi256, Hi16_ZMM

// An aarch64 feature's bit in its word (the baselines below all live in AT_HWCAP). Every aarch64
// model has HWCAP_CPUID: the translator emulates MRS of the ID registers, as Linux does.
#define A64(feature) BIT((feature) % 64)
#define A64_ARMV8 (A64(GUEST_A64_FP) | A64(GUEST_A64_ASIMD) | A64(GUEST_A64_CPUID))
#define A64_CRYPTO                                                                                                    \
    (A64(GUEST_A64_AES) | A64(GUEST_A64_PMULL) | A64(GUEST_A64_SHA1) | A64(GUEST_A64_SHA2) | A64(GUEST_A64_CRC32))

typedef struct {
    GuestCpuBaseline baseline;
    GuestMachine machine;
    const char *name;
    uint64_t words[GUEST_CPU_WORDS]; // what the guest sees, all of which the host must have (but X86_ENGINE_LEAF7)
} Baseline;

static const Baseline baselines[] = {
    {GUEST_CPU_HOST, GUEST_X86_64, "host", {0}},
    {GUEST_CPU_X86_64_V1, GUEST_X86_64, "x86-64-v1", {X86_V1_LEAF1, X86_ENGINE_LEAF7, 0, X86_V1_EXT1, 0, 0}},
    {GUEST_CPU_X86_64_V2, GUEST_X86_64, "x86-64-v2",
     {X86_V1_LEAF1 | X86_V2_LEAF1, X86_ENGINE_LEAF7, 0, X86_V1_EXT1 | X86_V2_EXT1, 0, 0}},
    {GUEST_CPU_X86_64_V3, GUEST_X86_64, "x86-64-v3",
     {X86_V1_LEAF1 | X86_V2_LEAF1 | X86_V3_LEAF1, X86_ENGINE_LEAF7 | X86_V3_LEAF7, 0, X86_V1_EXT1 | X86_V2_EXT1 | X86_V3_EXT1,
      X86_V3_XCR0, X86_V3_XSAVE}},
    {GUEST_CPU_X86_64_V2_CRYPTO, GUEST_X86_64, "x86-64-v2-crypto",
     {X86_V1_LEAF1 | X86_V2_LEAF1 | X86_CRYPTO_LEAF1, X86_ENGINE_LEAF7, 0, X86_V1_EXT1 | X86_V2_EXT1, 0, 0}},
    {GUEST_CPU_X86_64_V3_CRYPTO, GUEST_X86_64, "x86-64-v3-crypto",
     {X86_V1_LEAF1 | X86_V2_LEAF1 | X86_V3_LEAF1 | X86_CRYPTO_LEAF1, X86_ENGINE_LEAF7 | X86_V3_LEAF7, 0,
      X86_V1_EXT1 | X86_V2_EXT1 | X86_V3_EXT1, X86_V3_XCR0, X86_V3_XSAVE}},
    {GUEST_CPU_X86_64_V4, GUEST_X86_64, "x86-64-v4",
     {X86_V1_LEAF1 | X86_V2_LEAF1 | X86_V3_LEAF1, X86_ENGINE_LEAF7 | X86_V3_LEAF7 | X86_V4_LEAF7, 0,
      X86_V1_EXT1 | X86_V2_EXT1 | X86_V3_EXT1, X86_V3_XCR0 | X86_V4_XCR0, X86_V3_XSAVE}},
    {GUEST_CPU_HOST, GUEST_AARCH64, "host", {0}},
    {GUEST_CPU_ARMV8, GUEST_AARCH64, "armv8", {A64_ARMV8}},
    {GUEST_CPU_ARMV8_CRYPTO, GUEST_AARCH64, "armv8-crypto", {A64_ARMV8 | A64_CRYPTO}},
    // Code built for ARMv8.1 and later uses LSE atomics without asking; nothing else of v8.1 is
    // that common. The translator emulates them on a v8.0 host (arch/aarch64/insn_isa.h).
    {GUEST_CPU_ARMV8_CRYPTO_LSE, GUEST_AARCH64, "armv8-crypto-lse", {A64_ARMV8 | A64_CRYPTO | A64(GUEST_A64_ATOMICS)}},
};

static const Baseline *find_baseline(GuestMachine machine, GuestCpuBaseline baseline) {
    for (size_t i = 0; i < sizeof(baselines) / sizeof(baselines[0]); ++i)
        if (baselines[i].machine == machine && baselines[i].baseline == baseline) return &baselines[i];
    return NULL;
}

// A feature by its Linux /proc/cpuinfo name. `hidden` ones are not listed there (Linux does not
// show them) but still name what a restore misses.
typedef struct {
    uint8_t word, bit, hidden;
    const char *name;
} Feature;

#define X(word, bit, name) {GUEST_CPU_X86_##word, bit, 0, name}
#define XH(word, bit, name) {GUEST_CPU_X86_##word, bit, 1, name}
static const Feature x86_features[] = {
    X(LEAF1, 0, "fpu"), X(LEAF1, 1, "vme"), X(LEAF1, 2, "de"), X(LEAF1, 3, "pse"), X(LEAF1, 4, "tsc"),
    X(LEAF1, 5, "msr"), X(LEAF1, 6, "pae"), X(LEAF1, 7, "mce"), X(LEAF1, 8, "cx8"), X(LEAF1, 9, "apic"),
    X(LEAF1, 11, "sep"), X(LEAF1, 12, "mtrr"), X(LEAF1, 13, "pge"), X(LEAF1, 14, "mca"), X(LEAF1, 15, "cmov"),
    X(LEAF1, 16, "pat"), X(LEAF1, 17, "pse36"), X(LEAF1, 18, "pn"), X(LEAF1, 19, "clflush"), X(LEAF1, 21, "dts"),
    X(LEAF1, 22, "acpi"), X(LEAF1, 23, "mmx"), X(LEAF1, 24, "fxsr"), X(LEAF1, 25, "sse"), X(LEAF1, 26, "sse2"),
    X(LEAF1, 27, "ss"), X(LEAF1, 28, "ht"), X(LEAF1, 29, "tm"), X(LEAF1, 30, "ia64"), X(LEAF1, 31, "pbe"),
    X(EXT1, 11, "syscall"), X(EXT1, 20, "nx"), X(EXT1, 22, "mmxext"), X(EXT1, 25, "fxsr_opt"),
    X(EXT1, 26, "pdpe1gb"), X(EXT1, 27, "rdtscp"), X(EXT1, 29, "lm"), X(EXT1, 30, "3dnowext"),
    X(EXT1, 31, "3dnow"),
    X(LEAF1, 32, "pni"), X(LEAF1, 33, "pclmulqdq"), X(LEAF1, 34, "dtes64"), X(LEAF1, 35, "monitor"),
    X(LEAF1, 36, "ds_cpl"), X(LEAF1, 37, "vmx"), X(LEAF1, 38, "smx"), X(LEAF1, 39, "est"), X(LEAF1, 40, "tm2"),
    X(LEAF1, 41, "ssse3"), X(LEAF1, 42, "cid"), X(LEAF1, 43, "sdbg"), X(LEAF1, 44, "fma"), X(LEAF1, 45, "cx16"),
    X(LEAF1, 46, "xtpr"), X(LEAF1, 47, "pdcm"), X(LEAF1, 49, "pcid"), X(LEAF1, 50, "dca"), X(LEAF1, 51, "sse4_1"),
    X(LEAF1, 52, "sse4_2"), X(LEAF1, 53, "x2apic"), X(LEAF1, 54, "movbe"), X(LEAF1, 55, "popcnt"),
    X(LEAF1, 56, "tsc_deadline_timer"), X(LEAF1, 57, "aes"), X(LEAF1, 58, "xsave"), XH(LEAF1, 59, "osxsave"),
    X(LEAF1, 60, "avx"), X(LEAF1, 61, "f16c"), X(LEAF1, 62, "rdrand"), X(LEAF1, 63, "hypervisor"),
    X(EXT1, 32, "lahf_lm"), X(EXT1, 33, "cmp_legacy"), X(EXT1, 34, "svm"), X(EXT1, 35, "extapic"),
    X(EXT1, 36, "cr8_legacy"), X(EXT1, 37, "abm"), X(EXT1, 38, "sse4a"), X(EXT1, 39, "misalignsse"),
    X(EXT1, 40, "3dnowprefetch"), X(EXT1, 41, "osvw"), X(EXT1, 42, "ibs"), X(EXT1, 43, "xop"),
    X(EXT1, 44, "skinit"), X(EXT1, 45, "wdt"), X(EXT1, 47, "lwp"), X(EXT1, 48, "fma4"), X(EXT1, 49, "tce"),
    X(EXT1, 51, "nodeid_msr"), X(EXT1, 53, "tbm"), X(EXT1, 54, "topoext"), X(EXT1, 55, "perfctr_core"),
    X(EXT1, 56, "perfctr_nb"), X(EXT1, 58, "bpext"), X(EXT1, 59, "ptsc"), X(EXT1, 60, "perfctr_llc"),
    X(EXT1, 61, "mwaitx"),
    X(LEAF7, 0, "fsgsbase"), X(LEAF7, 1, "tsc_adjust"), X(LEAF7, 2, "sgx"), X(LEAF7, 3, "bmi1"), X(LEAF7, 4, "hle"),
    X(LEAF7, 5, "avx2"), X(LEAF7, 7, "smep"), X(LEAF7, 8, "bmi2"), X(LEAF7, 9, "erms"), X(LEAF7, 10, "invpcid"),
    X(LEAF7, 11, "rtm"), X(LEAF7, 14, "mpx"), X(LEAF7, 16, "avx512f"), X(LEAF7, 17, "avx512dq"),
    X(LEAF7, 18, "rdseed"), X(LEAF7, 19, "adx"), X(LEAF7, 20, "smap"), X(LEAF7, 21, "avx512ifma"),
    X(LEAF7, 23, "clflushopt"), X(LEAF7, 24, "clwb"), X(LEAF7, 25, "intel_pt"), X(LEAF7, 26, "avx512pf"),
    X(LEAF7, 27, "avx512er"), X(LEAF7, 28, "avx512cd"), X(LEAF7, 29, "sha_ni"), X(LEAF7, 30, "avx512bw"),
    X(LEAF7, 31, "avx512vl"),
    X(XSAVE, 0, "xsaveopt"), X(XSAVE, 1, "xsavec"), X(XSAVE, 2, "xgetbv1"), X(XSAVE, 3, "xsaves"),
    X(LEAF7_EDX, 36, "avx_vnni"), X(LEAF7_EDX, 37, "avx512_bf16"), X(LEAF7_EDX, 39, "cmpccxadd"),
    X(LEAF7_EDX, 42, "fzrm"), X(LEAF7_EDX, 43, "fsrs"), X(LEAF7_EDX, 44, "fsrc"), X(LEAF7_EDX, 53, "amx_fp16"),
    X(LEAF7_EDX, 55, "avx_ifma"),
    X(LEAF7, 33, "avx512vbmi"), X(LEAF7, 34, "umip"), X(LEAF7, 35, "pku"), X(LEAF7, 36, "ospke"),
    X(LEAF7, 37, "waitpkg"), X(LEAF7, 38, "avx512_vbmi2"), X(LEAF7, 39, "shstk"), X(LEAF7, 40, "gfni"),
    X(LEAF7, 41, "vaes"), X(LEAF7, 42, "vpclmulqdq"), X(LEAF7, 43, "avx512_vnni"), X(LEAF7, 44, "avx512_bitalg"),
    X(LEAF7, 45, "tme"), X(LEAF7, 46, "avx512_vpopcntdq"), X(LEAF7, 48, "la57"), X(LEAF7, 54, "rdpid"),
    X(LEAF7, 56, "bus_lock_detect"), X(LEAF7, 57, "cldemote"), X(LEAF7, 59, "movdiri"),
    X(LEAF7, 60, "movdir64b"), X(LEAF7, 61, "enqcmd"), X(LEAF7, 62, "sgx_lc"),
    X(LEAF7_EDX, 2, "avx512_4vnniw"), X(LEAF7_EDX, 3, "avx512_4fmaps"), X(LEAF7_EDX, 4, "fsrm"),
    X(LEAF7_EDX, 8, "avx512_vp2intersect"), X(LEAF7_EDX, 10, "md_clear"), X(LEAF7_EDX, 14, "serialize"),
    X(LEAF7_EDX, 16, "tsxldtrk"), X(LEAF7_EDX, 18, "pconfig"), X(LEAF7_EDX, 19, "arch_lbr"),
    X(LEAF7_EDX, 20, "ibt"), X(LEAF7_EDX, 22, "amx_bf16"), X(LEAF7_EDX, 23, "avx512_fp16"),
    X(LEAF7_EDX, 24, "amx_tile"), X(LEAF7_EDX, 25, "amx_int8"), X(LEAF7_EDX, 28, "flush_l1d"),
    X(LEAF7_EDX, 29, "arch_capabilities"),
    XH(XCR0, 0, "xstate-x87"), XH(XCR0, 1, "xstate-sse"), XH(XCR0, 2, "xstate-avx"), XH(XCR0, 3, "xstate-bndregs"),
    XH(XCR0, 4, "xstate-bndcsr"), XH(XCR0, 5, "xstate-opmask"), XH(XCR0, 6, "xstate-zmm_hi256"),
    XH(XCR0, 7, "xstate-hi16_zmm"), XH(XCR0, 9, "xstate-pkru"), XH(XCR0, 17, "xstate-xtilecfg"),
    XH(XCR0, 18, "xstate-xtiledata"),
};
#undef X
#undef XH

#define A(bit, name) {GUEST_CPU_AARCH64_HWCAP, bit, 0, name}
#define A2(bit, name) {GUEST_CPU_AARCH64_HWCAP2, bit, 0, name}
static const Feature aarch64_features[] = {
    A(0, "fp"), A(1, "asimd"), A(2, "evtstrm"), A(3, "aes"), A(4, "pmull"), A(5, "sha1"), A(6, "sha2"),
    A(7, "crc32"), A(8, "atomics"), A(9, "fphp"), A(10, "asimdhp"), A(11, "cpuid"), A(12, "asimdrdm"),
    A(13, "jscvt"), A(14, "fcma"), A(15, "lrcpc"), A(16, "dcpop"), A(17, "sha3"), A(18, "sm3"), A(19, "sm4"),
    A(20, "asimddp"), A(21, "sha512"), A(22, "sve"), A(23, "asimdfhm"), A(24, "dit"), A(25, "uscat"),
    A(26, "ilrcpc"), A(27, "flagm"), A(28, "ssbs"), A(29, "sb"), A(30, "paca"), A(31, "pacg"),
    A2(0, "dcpodp"), A2(1, "sve2"), A2(2, "sveaes"), A2(3, "svepmull"), A2(4, "svebitperm"), A2(5, "svesha3"),
    A2(6, "svesm4"), A2(7, "flagm2"), A2(8, "frint"), A2(9, "svei8mm"), A2(10, "svef32mm"), A2(11, "svef64mm"),
    A2(12, "svebf16"), A2(13, "i8mm"), A2(14, "bf16"), A2(15, "dgh"), A2(16, "rng"), A2(17, "bti"), A2(18, "mte"),
    A2(19, "ecv"), A2(20, "afp"), A2(21, "rpres"), A2(22, "mte3"), A2(23, "sme"), A2(24, "smei16i64"),
    A2(25, "smef64f64"), A2(26, "smei8i32"), A2(27, "smef16f32"), A2(28, "smeb16f32"), A2(29, "smef32f32"),
    A2(30, "smefa64"), A2(31, "wfxt"), A2(32, "ebf16"), A2(33, "sveebf16"), A2(34, "cssc"), A2(35, "rprfm"),
    A2(36, "sve2p1"), A2(37, "sme2"), A2(38, "sme2p1"), A2(39, "smei16i32"), A2(40, "smebi32i32"),
    A2(41, "smeb16b16"), A2(42, "smef16f16"), A2(43, "mops"), A2(44, "hbc"), A2(45, "sveb16b16"),
    A2(46, "lrcpc3"), A2(47, "lse128"),
};
#undef A
#undef A2

static const Feature *features_of(GuestMachine machine, size_t *count) {
    if (machine == GUEST_AARCH64) {
        *count = sizeof(aarch64_features) / sizeof(aarch64_features[0]);
        return aarch64_features;
    }
    *count = sizeof(x86_features) / sizeof(x86_features[0]);
    return x86_features;
}

// The name of a feature bit, or NULL when the tables do not name it.
static const char *feature_name(GuestMachine machine, unsigned word, unsigned bit) {
    size_t count;
    const Feature *features = features_of(machine, &count);
    for (size_t i = 0; i < count; ++i)
        if (features[i].word == word && features[i].bit == bit) return features[i].name;
    return NULL;
}

static int shortfall(GuestMachine machine, const uint64_t want[GUEST_CPU_WORDS], const uint64_t have[GUEST_CPU_WORDS],
                     const uint64_t emulated[GUEST_CPU_WORDS], GuestCpuShortfall *out);

GuestCpuBaseline guest_cpu_default_baseline(GuestMachine machine) {
    // Best first: a guest sees the most the host has of what most machines have, so that it keeps
    // its fast code (AVX2 string functions, AES-NI, LSE atomics) and moves to most machines.
    static const GuestCpuBaseline x86_64[] = {GUEST_CPU_X86_64_V3_CRYPTO, GUEST_CPU_X86_64_V2_CRYPTO,
                                              GUEST_CPU_X86_64_V2, GUEST_CPU_X86_64_V1};
    static const GuestCpuBaseline aarch64[] = {GUEST_CPU_ARMV8_CRYPTO_LSE, GUEST_CPU_ARMV8_CRYPTO, GUEST_CPU_ARMV8};
    const GuestCpuBaseline *order = machine == GUEST_AARCH64 ? aarch64 : x86_64;
    size_t count = machine == GUEST_AARCH64 ? sizeof(aarch64) / sizeof(aarch64[0]) : sizeof(x86_64) / sizeof(x86_64[0]);
    GuestCpuModel host;
    // A host that cannot be asked: what nearly every machine of the architecture has.
    if (guest_cpu_host(machine, &host)) return machine == GUEST_AARCH64 ? GUEST_CPU_ARMV8_CRYPTO : GUEST_CPU_X86_64_V2;
    for (size_t i = 0; i < count; ++i) {
        const Baseline *b = find_baseline(machine, order[i]);
        if (b && !shortfall(machine, b->words, host.words, NULL, NULL)) return order[i];
    }
    return order[count - 1];
}

int guest_cpu_baseline_parse(GuestMachine machine, const char *name) {
    if (!name) return -1;
    if (machine == GUEST_X86_64 && !strcmp(name, "x86-64")) return GUEST_CPU_X86_64_V1;
    for (size_t i = 0; i < sizeof(baselines) / sizeof(baselines[0]); ++i)
        if (baselines[i].machine == machine && !strcmp(baselines[i].name, name)) return (int)baselines[i].baseline;
    return -1;
}

const char *guest_cpu_baseline_name(GuestCpuBaseline baseline) {
    for (size_t i = 0; i < sizeof(baselines) / sizeof(baselines[0]); ++i)
        if (baselines[i].baseline == baseline) return baselines[i].name;
    return "unknown";
}

#if HOST_X86_64
static uint64_t host_xgetbv0(void) {
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return (uint64_t)high << 32 | low;
}
#endif

#if HOST_AARCH64
// The host's aarch64 features as AT_HWCAP and AT_HWCAP2 words, from what its system tells user code.
static void host_aarch64_words(uint64_t words[GUEST_CPU_WORDS]) {
#define SET(feature) (words[(feature) / 64] |= BIT((feature) % 64))
#if defined(__linux__)
    words[GUEST_CPU_AARCH64_HWCAP] = getauxval(AT_HWCAP);
    words[GUEST_CPU_AARCH64_HWCAP2] = getauxval(AT_HWCAP2);
#elif defined(__APPLE__)
    // hw.optional.arm.FEAT_* (macOS 12 and later); a feature may name several sysctls.
    static const struct {
        const char *name;
        GuestCpuFeature feature, also;
    } sysctls[] = {
        {"hw.optional.arm.FEAT_AES", GUEST_A64_AES, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_PMULL", GUEST_A64_PMULL, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SHA1", GUEST_A64_SHA1, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SHA256", GUEST_A64_SHA2, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SHA512", GUEST_A64_SHA512, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SHA3", GUEST_A64_SHA3, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.armv8_crc32", GUEST_A64_CRC32, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_LSE", GUEST_A64_ATOMICS, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_LSE2", GUEST_A64_USCAT, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_FP16", GUEST_A64_FPHP, GUEST_A64_ASIMDHP},
        {"hw.optional.arm.FEAT_RDM", GUEST_A64_ASIMDRDM, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_JSCVT", GUEST_A64_JSCVT, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_FCMA", GUEST_A64_FCMA, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_LRCPC", GUEST_A64_LRCPC, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_LRCPC2", GUEST_A64_ILRCPC, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_DotProd", GUEST_A64_ASIMDDP, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_FHM", GUEST_A64_ASIMDFHM, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_DIT", GUEST_A64_DIT, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_FlagM", GUEST_A64_FLAGM, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_FlagM2", GUEST_A64_FLAGM2, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SSBS", GUEST_A64_SSBS, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SB", GUEST_A64_SB, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_PAuth", GUEST_A64_PACA, GUEST_A64_PACG},
        {"hw.optional.arm.FEAT_DPB", GUEST_A64_DCPOP, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_DPB2", GUEST_A64_DCPODP, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_FRINTTS", GUEST_A64_FRINT, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_I8MM", GUEST_A64_I8MM, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_BF16", GUEST_A64_BF16, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_EBF16", GUEST_A64_EBF16, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_BTI", GUEST_A64_BTI, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_ECV", GUEST_A64_ECV, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_AFP", GUEST_A64_AFP, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_RPRES", GUEST_A64_RPRES, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_CSSC", GUEST_A64_CSSC, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_HBC", GUEST_A64_HBC, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_WFxT", GUEST_A64_WFXT, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SME", GUEST_A64_SME, GUEST_CPU_FEATURE_NONE},
        {"hw.optional.arm.FEAT_SME2", GUEST_A64_SME2, GUEST_CPU_FEATURE_NONE},
    };
    SET(GUEST_A64_FP);
    SET(GUEST_A64_ASIMD);
    for (size_t i = 0; i < sizeof(sysctls) / sizeof(sysctls[0]); ++i) {
        int value = 0;
        size_t size = sizeof(value);
        if (sysctlbyname(sysctls[i].name, &value, &size, NULL, 0) || !value) continue;
        SET(sysctls[i].feature);
        if (sysctls[i].also != GUEST_CPU_FEATURE_NONE) SET(sysctls[i].also);
    }
#elif defined(_WIN32)
    // Windows names few features (PF_ARM_*, by number for older SDKs); the rest stay hidden.
    static const struct {
        DWORD processor_feature;
        GuestCpuFeature features[4];
    } present[] = {
        {30, {GUEST_A64_AES, GUEST_A64_PMULL, GUEST_A64_SHA1, GUEST_A64_SHA2}}, // V8_CRYPTO
        {31, {GUEST_A64_CRC32, GUEST_CPU_FEATURE_NONE}},                       // V8_CRC32
        {34, {GUEST_A64_ATOMICS, GUEST_CPU_FEATURE_NONE}},                     // V81_ATOMIC
        {43, {GUEST_A64_ASIMDDP, GUEST_CPU_FEATURE_NONE}},                     // V82_DP
        {44, {GUEST_A64_JSCVT, GUEST_CPU_FEATURE_NONE}},                       // V83_JSCVT
        {45, {GUEST_A64_LRCPC, GUEST_CPU_FEATURE_NONE}},                       // V83_LRCPC
    };
    SET(GUEST_A64_FP);
    SET(GUEST_A64_ASIMD);
    for (size_t i = 0; i < sizeof(present) / sizeof(present[0]); ++i) {
        if (!IsProcessorFeaturePresent(present[i].processor_feature)) continue;
        for (size_t j = 0; j < 4 && present[i].features[j] != GUEST_CPU_FEATURE_NONE; ++j)
            SET(present[i].features[j]);
    }
#else
    SET(GUEST_A64_FP);
    SET(GUEST_A64_ASIMD);
#endif
    SET(GUEST_A64_CPUID); // the engine's kernel emulates the ID registers on every host
#undef SET
}
#endif

int guest_cpu_host(GuestMachine machine, GuestCpuModel *out) {
    const GuestHostCpu *host = guest_host_cpu();
    if (!host->model_known || host->model.machine != machine) return -1;
    *out = host->model;
    return 0;
}

const char *guest_cpu_feature_name(GuestMachine machine, GuestCpuFeature feature) {
    if (feature >= GUEST_CPU_FEATURE_COUNT) return NULL;
    return feature_name(machine, feature / 64, feature % 64);
}

// Which bits of `want` `have` lacks, split by whether `emulated` (optional) makes up for them:
// the first of each by name. Returns whether any is not made up for. What the engines execute
// themselves on every host (X86_ENGINE_LEAF7) no host lacks.
static int shortfall(GuestMachine machine, const uint64_t want[GUEST_CPU_WORDS], const uint64_t have[GUEST_CPU_WORDS],
                     const uint64_t emulated[GUEST_CPU_WORDS], GuestCpuShortfall *out) {
    GuestCpuShortfall found = {0};
    int fatal = 0;
    for (unsigned word = 0; word < GUEST_CPU_WORDS; ++word) {
        uint64_t lacking = want[word] & ~have[word];
        if (machine == GUEST_X86_64 && word == GUEST_CPU_X86_LEAF7) lacking &= ~X86_ENGINE_LEAF7;
        uint64_t made_up = emulated ? lacking & emulated[word] : 0;
        lacking &= ~made_up;
        if (lacking && !fatal) {
            fatal = 1;
            found.fatal = feature_name(machine, word, (unsigned)__builtin_ctzll(lacking));
            if (!found.fatal) found.fatal = "an unnamed feature";
        }
        if (made_up && !found.emulated) found.emulated = feature_name(machine, word, (unsigned)__builtin_ctzll(made_up));
    }
    if (out) *out = found;
    return fatal;
}

const char *guest_cpu_model_init(GuestCpuModel *model, GuestMachine machine, GuestCpuBaseline baseline,
                                 const GuestCpuModel *host, const uint64_t emulated[GUEST_CPU_WORDS]) {
    const Baseline *b = find_baseline(machine, baseline);
    if (!b) return "the CPU baseline is not one for the guest's architecture";
    if (host && host->machine != machine) return "the host CPU model is for another architecture";
    *model = (GuestCpuModel){.format = GUEST_CPU_MODEL_FORMAT, .machine = (uint16_t)machine,
                             .baseline = (uint16_t)baseline, .vendor = host ? host->vendor : GUEST_CPU_VENDOR_INTEL,
                             .signature = host ? host->signature : 0};
    if (baseline == GUEST_CPU_HOST) {
        if (!host) return "the host CPU cannot be asked for its features";
        memcpy(model->words, host->words, sizeof(model->words));
        return NULL;
    }
    if (host && shortfall(machine, b->words, host->words, emulated, NULL))
        return "the host CPU lacks a feature of the CPU baseline";
    memcpy(model->words, b->words, sizeof(model->words));
    return NULL;
}

const char *guest_cpu_model_default(GuestMachine machine, GuestCpuModel *model) {
    GuestCpuModel host;
    int known = !guest_cpu_host(machine, &host);
    return guest_cpu_model_init(model, machine, guest_cpu_default_baseline(machine), known ? &host : NULL, NULL);
}

const char *guest_cpu_model_check(const GuestCpuModel *recorded, const GuestCpuModel *host,
                                  const uint64_t emulated[GUEST_CPU_WORDS], GuestCpuShortfall *out) {
    if (out) *out = (GuestCpuShortfall){0};
    if (recorded->format != GUEST_CPU_MODEL_FORMAT) return "the CPU model was recorded in an unknown format";
    if (host->machine != recorded->machine) return "the host CPU is of another architecture";
    // The host baseline's translations run every instruction as the host has it: nothing is
    // emulated for it.
    if (recorded->baseline == GUEST_CPU_HOST) emulated = NULL;
    if (shortfall((GuestMachine)recorded->machine, recorded->words, host->words, emulated, out))
        return "the host CPU lacks a feature the guest's CPU has";
    return NULL;
}

void guest_cpu_auxv(const GuestCpuModel *model, GuestCpuAux *out) {
    GuestSignalLayout frame;
    guest_signal_layout(model, &frame);
    if (model->machine == GUEST_AARCH64) {
        *out = (GuestCpuAux){.hwcap = model->words[GUEST_CPU_AARCH64_HWCAP],
                             .hwcap2 = model->words[GUEST_CPU_AARCH64_HWCAP2], .platform = "aarch64"};
        // What arm64's compat layer shows an AArch32 program, whatever the model: what the front end
        // executes (arch/aarch32). HALF, THUMB, FAST_MULT, EDSP, TLS, IDIVA, IDIVT and LPAE are
        // COMPAT_ELF_HWCAP_DEFAULT, VFP, VFPv3, VFPv4, NEON and VFPD32 what arm64 adds for a core with
        // floating point and Advanced SIMD.
        enum { HALF = 1 << 1, THUMB = 1 << 2, FAST_MULT = 1 << 4, VFP = 1 << 6, EDSP = 1 << 7, NEON = 1 << 12,
               VFPv3 = 1 << 13, TLS = 1 << 15, VFPv4 = 1 << 16, IDIVA = 1 << 17, IDIVT = 1 << 18,
               VFPD32 = 1 << 19, LPAE = 1 << 20 };
        // The Cryptographic Extension (AES, VMULL.P64, SHA1, SHA256) and CRC32.
        enum { AES = 1 << 0, PMULL = 1 << 1, SHA1 = 1 << 2, SHA2 = 1 << 3, CRC32 = 1 << 4 };
        out->compat32.hwcap = HALF | THUMB | FAST_MULT | VFP | EDSP | NEON | VFPv3 | TLS | VFPv4 | IDIVA | IDIVT |
                              VFPD32 | LPAE;
        out->compat32.hwcap2 = AES | PMULL | SHA1 | SHA2 | CRC32;
        out->compat32.platform = "v8l";
    } else {
        // Linux's x86 AT_HWCAP is CPUID 1 EDX; its AT_HWCAP2 says that user code may use ring-3 MWAIT
        // (never here) and FSGSBASE.
        enum { HWCAP2_FSGSBASE = 1 << 1 };
        *out = (GuestCpuAux){.hwcap = (uint32_t)model->words[GUEST_CPU_X86_LEAF1],
                             .hwcap2 = model->words[GUEST_CPU_X86_LEAF7] & X86_ENGINE_LEAF7 ? HWCAP2_FSGSBASE : 0,
                             .platform = "x86_64"};
        out->compat32.hwcap = out->hwcap;
        out->compat32.hwcap2 = out->hwcap2;
        out->compat32.platform = "i686";
    }
    out->minsigstksz = frame.min_stack;
}

size_t guest_cpu_features_text(const GuestCpuModel *model, char *out, size_t size) {
    size_t count, length = 0;
    const Feature *features = features_of((GuestMachine)model->machine, &count);
    if (size) out[0] = 0;
    for (size_t i = 0; i < count; ++i) {
        const Feature *f = &features[i];
        if (f->hidden || !(model->words[f->word] >> f->bit & 1)) continue;
        size_t need = strlen(f->name) + (length ? 1 : 0);
        if (length + need >= size) break;
        length += (size_t)snprintf(out + length, size - length, "%s%s", length ? " " : "", f->name);
    }
    return length;
}

// "GenuineIntel" and "AuthenticAMD" as CPUID leaf 0 has them in EBX, EDX, ECX.
static const uint32_t vendor_intel[3] = {0x756e6547u, 0x49656e69u, 0x6c65746eu};
static const uint32_t vendor_amd[3] = {0x68747541u, 0x69746e65u, 0x444d4163u};

GuestCpuVendor guest_cpu_x86_vendor_of(uint32_t ebx, uint32_t edx, uint32_t ecx) {
    if (ebx == vendor_amd[0] && edx == vendor_amd[1] && ecx == vendor_amd[2]) return GUEST_CPU_VENDOR_AMD;
    if (ebx == 0x6f677948u && edx == 0x6e65476eu && ecx == 0x656e6975u) return GUEST_CPU_VENDOR_AMD; // HygonGenuine
    return GUEST_CPU_VENDOR_INTEL;
}

const char *guest_cpu_vendor_name(GuestCpuVendor vendor) {
    return vendor == GUEST_CPU_VENDOR_AMD ? "AuthenticAMD" : "GenuineIntel";
}

static int is_x86_named(const GuestCpuModel *model) {
    return model->machine == GUEST_X86_64 && model->baseline != GUEST_CPU_HOST;
}

// The standard-format XSAVE area's user components where Intel defined them (CPUID 0xd), which
// AMD's CPUs share up to AVX: offset and size. The supervisor ones (8, 10 to 16) are not here.
static const struct {
    uint16_t offset, bytes;
} x86_standard_xstate[GUEST_X86_XSTATE_COMPONENTS] = {
    [2] = {576, 256},   [3] = {960, 64},     [4] = {1024, 64}, [5] = {1088, 64},    [6] = {1152, 512},
    [7] = {1664, 1024}, [9] = {2688, 8},     [17] = {2752, 64}, [18] = {2816, 8192},
};

// The area of `features` with each component where the table puts it, or where `where` has it
// (the host's, read from CPUID 0xd). Components neither knows are left out.
static void xstate_layout(GuestX86Xstate *out, uint64_t features, const GuestX86Xstate *where) {
    memset(out, 0, sizeof(*out));
    out->size = GUEST_X86_XSTATE_LEGACY;
    if (!features) return;
    out->features = features & 3;
    out->size = GUEST_X86_XSTATE_LEGACY + GUEST_X86_XSTATE_HEADER;
    for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c) {
        if (!(features >> c & 1)) continue;
        uint32_t offset = where ? where->offset[c] : x86_standard_xstate[c].offset;
        uint32_t bytes = where ? where->bytes[c] : x86_standard_xstate[c].bytes;
        if (!bytes || offset < GUEST_X86_XSTATE_LEGACY + GUEST_X86_XSTATE_HEADER) continue;
        out->features |= UINT64_C(1) << c;
        out->offset[c] = offset;
        out->bytes[c] = bytes;
        if (offset + bytes > out->size) out->size = offset + bytes;
    }
}

void guest_cpu_x86_xstate(const GuestCpuModel *model, GuestX86Xstate *out) {
    int xsave = model->machine == GUEST_X86_64 && (model->words[GUEST_CPU_X86_LEAF1] & HIGH(X86_OSXSAVE_BIT));
#if HOST_X86_64
    const GuestX86Xstate *where = model->baseline == GUEST_CPU_HOST ? &guest_host_cpu()->xstate : NULL;
#else
    const GuestX86Xstate *where = NULL;
#endif
    xstate_layout(out, xsave ? model->words[GUEST_CPU_X86_XCR0] : 0, where);
}

int guest_cpu_x86_host_xstate(GuestX86Xstate *out) {
#if HOST_X86_64
    *out = guest_host_cpu()->xstate;
    return 0;
#else
    xstate_layout(out, 0xe7, NULL); // x87, SSE, AVX and AVX-512, where the table puts them
    return -1;
#endif
}

// ---- The host's CPU, read once (cpu_model.h) ----------------------------------------------------

static GuestHostCpuRefine *refine_probe;

void guest_host_cpu_set_refine(GuestHostCpuRefine *refine) { refine_probe = refine; }

void guest_host_cpu_probe(GuestHostCpu *out) {
    *out = (GuestHostCpu){.format = GUEST_HOST_CPU_FORMAT};
    GuestCpuModel *model = &out->model;
#if HOST_X86_64
    *model = (GuestCpuModel){.format = GUEST_CPU_MODEL_FORMAT, .machine = GUEST_X86_64, .baseline = GUEST_CPU_HOST};
    out->model_known = 1;
    unsigned a, b, c, d, max = __get_cpuid_max(0, NULL);
    __cpuid(0, a, b, c, d);
    model->vendor = guest_cpu_x86_vendor_of(b, d, c);
    if (max >= 1) {
        __cpuid(1, a, b, c, d);
        model->signature = a;
        model->words[GUEST_CPU_X86_LEAF1] = d | (uint64_t)c << 32;
        if (c & 1u << X86_OSXSAVE_BIT) model->words[GUEST_CPU_X86_XCR0] = host_xgetbv0();
    }
    if (max >= 7) {
        __cpuid_count(7, 0, a, b, c, d);
        model->words[GUEST_CPU_X86_LEAF7] = b | (uint64_t)c << 32;
        uint64_t edx = d;
        if (a >= 1) __cpuid_count(7, 1, a, b, c, d);
        else a = 0;
        model->words[GUEST_CPU_X86_LEAF7_EDX] = edx | (uint64_t)a << 32;
    }
    // Where each user component of XCR0 is: CPUID 0xd, one subleaf each.
    GuestX86Xstate where = {0};
    uint64_t xcr0 = model->words[GUEST_CPU_X86_XCR0];
    if (max >= 0xd) {
        __cpuid_count(0xd, 1, a, b, c, d);
        model->words[GUEST_CPU_X86_XSAVE] = a;
        for (unsigned component = 2; component < GUEST_X86_XSTATE_COMPONENTS; ++component) {
            if (!(xcr0 >> component & 1)) continue;
            __cpuid_count(0xd, component, a, b, c, d);
            if (c & 1) continue; // a supervisor component, which no user area has
            where.offset[component] = b, where.bytes[component] = a;
            if (c & 2) out->xstate_aligned |= 1u << component;
        }
    }
    xstate_layout(&out->xstate, xcr0, &where);
    unsigned extended = __get_cpuid_max(0x80000000u, NULL);
    if (extended >= 0x80000001u) {
        __cpuid(0x80000001u, a, b, c, d);
        model->words[GUEST_CPU_X86_EXT1] = d | (uint64_t)c << 32;
    }
    if (extended >= 0x80000007u) {
        __cpuid(0x80000007u, a, b, c, d);
        out->tsc_invariant = d >> 8 & 1;
    }
#elif HOST_AARCH64
    *model = (GuestCpuModel){.format = GUEST_CPU_MODEL_FORMAT, .machine = GUEST_AARCH64, .baseline = GUEST_CPU_HOST};
    out->model_known = 1;
    host_aarch64_words(model->words);
#else
    (void)model;
#endif
    if (refine_probe) refine_probe(out);
}

void guest_host_cpu_x86_cpuid(const GuestHostCpu *cpu, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    if (!cpu->model_known || cpu->model.machine != GUEST_X86_64) return;
    const uint64_t *w = cpu->model.words;
    switch (leaf) {
    case 1: regs[2] = (uint32_t)(w[GUEST_CPU_X86_LEAF1] >> 32), regs[3] = (uint32_t)w[GUEST_CPU_X86_LEAF1]; break;
    case 7:
        if (subleaf == 0) {
            regs[1] = (uint32_t)w[GUEST_CPU_X86_LEAF7], regs[2] = (uint32_t)(w[GUEST_CPU_X86_LEAF7] >> 32);
            regs[3] = (uint32_t)w[GUEST_CPU_X86_LEAF7_EDX];
        } else if (subleaf == 1) {
            regs[0] = (uint32_t)(w[GUEST_CPU_X86_LEAF7_EDX] >> 32);
        }
        break;
    case 0xd:
        if (subleaf == 1) regs[0] = (uint32_t)w[GUEST_CPU_X86_XSAVE];
        if (cpu->xsave_emulated && subleaf == 1) regs[1] = regs[2] = regs[3] = 0;
        if (cpu->xsave_emulated && subleaf == 0) { // the record's area, not the host's
            uint64_t xcr0 = w[GUEST_CPU_X86_XCR0];
            regs[0] = (uint32_t)xcr0, regs[3] = (uint32_t)(xcr0 >> 32);
            regs[1] = regs[2] = cpu->xstate.size;
        }
        if (cpu->xsave_emulated && subleaf >= 2) {
            int known = subleaf < GUEST_X86_XSTATE_COMPONENTS && cpu->xstate.bytes[subleaf];
            regs[0] = known ? cpu->xstate.bytes[subleaf] : 0;
            regs[1] = known ? cpu->xstate.offset[subleaf] : 0;
            regs[2] = regs[3] = 0;
        }
        break;
    case 0x80000001u:
        regs[2] = (uint32_t)(w[GUEST_CPU_X86_EXT1] >> 32), regs[3] = (uint32_t)w[GUEST_CPU_X86_EXT1];
        break;
    default: break;
    }
}

// The host's CPU of this process: the one adopted, or `probed` once a first caller read it.
static const GuestHostCpu *_Atomic host_cpu;
static GuestHostCpu probed;
static GuestHostCpu adopted;

void guest_host_cpu_adopt(const GuestHostCpu *cpu) {
    if (!cpu || cpu->format != GUEST_HOST_CPU_FORMAT) return;
    // A worker running under Rosetta (x86-64) must not adopt an arm64 supervisor's CPU record.
#if HOST_X86_64
    if (cpu->model_known && cpu->model.machine != GUEST_X86_64) return;
#elif HOST_AARCH64
    if (cpu->model_known && cpu->model.machine != GUEST_AARCH64) return;
#endif
    adopted = *cpu;
    atomic_store_explicit(&host_cpu, &adopted, memory_order_release);
}

const GuestHostCpu *guest_host_cpu(void) {
    const GuestHostCpu *cpu = atomic_load_explicit(&host_cpu, memory_order_acquire);
    if (cpu) return cpu;
    // The first caller reads it; one that comes meanwhile waits for it (0: not yet, 1: being read).
    static _Atomic int reading;
    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(&reading, &expected, 1, memory_order_acq_rel, memory_order_acquire)) {
        guest_host_cpu_probe(&probed);
        const GuestHostCpu *none = NULL;
        atomic_compare_exchange_strong_explicit(&host_cpu, &none, &probed, memory_order_acq_rel, memory_order_acquire);
    }
    while (!(cpu = atomic_load_explicit(&host_cpu, memory_order_acquire))) {}
    return cpu;
}

// CPUID 0xd, the XSAVE leaf: only the components the guest's XCR0 has, where its area has them
// (guest_cpu_x86_xstate).
static void x86_xsave_leaf(const GuestCpuModel *model, uint32_t subleaf, uint32_t regs[4]) {
    GuestX86Xstate area;
    guest_cpu_x86_xstate(model, &area);
    uint64_t xcr0 = area.features;
    if (!(model->words[GUEST_CPU_X86_LEAF1] & HIGH(X86_XSAVE_BIT))) {
        memset(regs, 0, 4 * sizeof(regs[0]));
    } else if (subleaf == 0) {
        regs[0] = (uint32_t)xcr0;
        regs[3] = (uint32_t)(xcr0 >> 32);
        // What XSAVE writes here (the host's) and what the guest's area takes, whichever is bigger.
        for (int i = 1; i <= 2; ++i) {
            if (regs[i] < area.size) regs[i] = area.size;
            if (regs[i] < X86_XSAVE_PORTABLE_BYTES) regs[i] = X86_XSAVE_PORTABLE_BYTES;
        }
    } else if (subleaf == 1) {
        // The model's, whatever the host says: a named model's host has all of it, and an engine
        // with no host behind it (the IR's on WebAssembly) shows the same.
        regs[0] = (uint32_t)model->words[GUEST_CPU_X86_XSAVE];
        regs[1] = regs[2] = regs[3] = 0; // no XSAVES, so no supervisor components
    } else if (subleaf >= GUEST_X86_XSTATE_COMPONENTS || !(xcr0 >> subleaf & 1)) {
        memset(regs, 0, 4 * sizeof(regs[0]));
    } else {
        regs[0] = area.bytes[subleaf];
        regs[1] = area.offset[subleaf];
        regs[2] = regs[3] = 0; // a user component, not aligned in a compacted area
    }
}

void guest_cpu_x86_cpuid(const GuestCpuModel *model, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    if (!is_x86_named(model)) return;
    const uint64_t *w = model->words;
    switch (leaf) {
    case 0: {
        // Only between the two the model tells apart: a host that answers nothing (no host behind
        // the engine) or another vendor stays as it is.
        int intel = regs[1] == vendor_intel[0] && regs[3] == vendor_intel[1] && regs[2] == vendor_intel[2];
        int amd = guest_cpu_x86_vendor_of(regs[1], regs[3], regs[2]) == GUEST_CPU_VENDOR_AMD;
        const uint32_t *own = guest_cpu_vendor(model) == GUEST_CPU_VENDOR_AMD ? (intel ? vendor_amd : NULL)
                                                                                : (amd ? vendor_intel : NULL);
        if (own) regs[1] = own[0], regs[3] = own[1], regs[2] = own[2];
        break;
    }
    case 1:
        if (model->signature) regs[0] = model->signature; // the CPU it was made on, wherever it runs now
        regs[2] &= (uint32_t)(w[GUEST_CPU_X86_LEAF1] >> 32);
        regs[3] &= (uint32_t)w[GUEST_CPU_X86_LEAF1];
        break;
    case 7:
        if (subleaf == 0) {
            regs[0] = w[GUEST_CPU_X86_LEAF7_EDX] >> 32 ? 1 : 0; // the last subleaf
            regs[1] &= (uint32_t)w[GUEST_CPU_X86_LEAF7];
            regs[2] &= (uint32_t)(w[GUEST_CPU_X86_LEAF7] >> 32);
            regs[3] &= (uint32_t)w[GUEST_CPU_X86_LEAF7_EDX];
        } else {
            regs[0] = subleaf == 1 ? regs[0] & (uint32_t)(w[GUEST_CPU_X86_LEAF7_EDX] >> 32) : 0;
            regs[1] = regs[2] = regs[3] = 0;
        }
        break;
    case 0xd: x86_xsave_leaf(model, subleaf, regs); break;
    case 0x80000001u:
        regs[2] &= (uint32_t)(w[GUEST_CPU_X86_EXT1] >> 32);
        regs[3] &= (uint32_t)w[GUEST_CPU_X86_EXT1];
        break;
    case 0x80000008u:
        // Guest virtual address space is always 4-level (48-bit linear address); clamp bits 15:8
        // so 5-level paging hosts (la57 -> 57) do not advertise a wider linear address space.
        regs[0] = (regs[0] & ~0xff00u) | (48u << 8);
        break;
    default:
        // A hypervisor's leaves describe the host's machine.
        if (leaf >= 0x40000000u && leaf < 0x40000100u) memset(regs, 0, 4 * sizeof(regs[0]));
        break;
    }
}

int guest_cpu_x86_xgetbv(const GuestCpuModel *model, uint32_t index, uint64_t host_value, uint64_t *value) {
    if (!is_x86_named(model)) {
        *value = host_value;
        return 0;
    }
    const uint64_t *w = model->words;
    if (!(w[GUEST_CPU_X86_LEAF1] & HIGH(X86_OSXSAVE_BIT))) return -1;
    if (index == 1 && !(w[GUEST_CPU_X86_XSAVE] & BIT(X86_XGETBV1_BIT))) return -1;
    if (index > 1) return -1;
    *value = host_value & w[GUEST_CPU_X86_XCR0];
    return 0;
}

// An ID register field: `value` at `shift` when the model has `feature`.
static uint64_t id_field(const uint64_t *words, GuestCpuFeature feature, unsigned shift, uint64_t value) {
    return guest_cpu_words_have(words, feature) ? value << shift : 0;
}

// The highest level of a field whose levels are features: levels[i] is the feature of value i + 1.
static uint64_t id_level(const uint64_t *words, unsigned shift, const GuestCpuFeature *levels, size_t count) {
    for (size_t i = count; i > 0; --i)
        if (guest_cpu_words_have(words, levels[i - 1])) return (uint64_t)i << shift;
    return 0;
}
#define LEVEL(shift, ...)                                                                                              \
    id_level(w, shift, (const GuestCpuFeature[]){__VA_ARGS__},                                                     \
             sizeof((const GuestCpuFeature[]){__VA_ARGS__}) / sizeof(GuestCpuFeature))
#define FIELD(feature, shift, value) id_field(w, feature, shift, value)

int guest_cpu_aarch64_id_register(const GuestCpuModel *model, uint32_t mrs, uint64_t *value) {
    if ((mrs & 0xfffff81fu) != 0xd5380000u) return -1; // MRS Xt, S3_0_C0_C0..7_*
    const uint64_t *w = model ? model->words : find_baseline(GUEST_AARCH64, GUEST_CPU_ARMV8)->words;
    enum { UNUSED = GUEST_CPU_FEATURE_UNRECORDED }; // a level no model reaches
    switch ((mrs >> 5) & 0x3f) { // CRm:op2
    case 000: *value = UINT64_C(0x410fd034); break; // MIDR_EL1: a Cortex-A53
    case 005: *value = UINT64_C(0x80000000); break; // MPIDR_EL1: Linux's safe value
    case 040: // ID_AA64PFR0_EL1: EL0 and EL1 (hidden, at their safe value), FP and AdvSIMD (0: present,
              // 1: with half precision, 0xf: absent), SVE, DIT
        *value = 0x11 |
                 (guest_cpu_words_have(w, GUEST_A64_FP) ? FIELD(GUEST_A64_FPHP, 16, 1) : UINT64_C(0xf) << 16) |
                 (guest_cpu_words_have(w, GUEST_A64_ASIMD) ? FIELD(GUEST_A64_ASIMDHP, 20, 1) : UINT64_C(0xf) << 20) |
                 FIELD(GUEST_A64_SVE, 32, 1) | FIELD(GUEST_A64_DIT, 48, 1);
        break;
    case 041: // ID_AA64PFR1_EL1: BT, SSBS, MTE, SME
        *value = FIELD(GUEST_A64_BTI, 0, 1) | FIELD(GUEST_A64_SSBS, 4, 2) | LEVEL(8, UNUSED, GUEST_A64_MTE, GUEST_A64_MTE3) |
                 LEVEL(24, GUEST_A64_SME, GUEST_A64_SME2);
        break;
    case 044: // ID_AA64ZFR0_EL1
        *value = LEVEL(0, GUEST_A64_SVE2, GUEST_A64_SVE2P1) | LEVEL(4, GUEST_A64_SVEAES, GUEST_A64_SVEPMULL) |
                 FIELD(GUEST_A64_SVEBITPERM, 16, 1) | LEVEL(20, GUEST_A64_SVEBF16, GUEST_A64_SVE_EBF16) |
                 FIELD(GUEST_A64_SVE_B16B16, 24, 1) | FIELD(GUEST_A64_SVESHA3, 32, 1) |
                 FIELD(GUEST_A64_SVESM4, 40, 1) | FIELD(GUEST_A64_SVEI8MM, 44, 1) |
                 FIELD(GUEST_A64_SVEF32MM, 52, 1) | FIELD(GUEST_A64_SVEF64MM, 56, 1);
        break;
    case 050: *value = 0x6; break; // ID_AA64DFR0_EL1: DebugVer (hidden, at its safe value)
    case 060: // ID_AA64ISAR0_EL1
        *value = LEVEL(4, GUEST_A64_AES, GUEST_A64_PMULL) | FIELD(GUEST_A64_SHA1, 8, 1) |
                 LEVEL(12, GUEST_A64_SHA2, GUEST_A64_SHA512) | FIELD(GUEST_A64_CRC32, 16, 1) |
                 LEVEL(20, UNUSED, GUEST_A64_ATOMICS, GUEST_A64_LSE128) | FIELD(GUEST_A64_ASIMDRDM, 28, 1) |
                 FIELD(GUEST_A64_SHA3, 32, 1) | FIELD(GUEST_A64_SM3, 36, 1) | FIELD(GUEST_A64_SM4, 40, 1) |
                 FIELD(GUEST_A64_ASIMDDP, 44, 1) | FIELD(GUEST_A64_ASIMDFHM, 48, 1) |
                 LEVEL(52, GUEST_A64_FLAGM, GUEST_A64_FLAGM2) | FIELD(GUEST_A64_RNG, 60, 1);
        break;
    case 061: // ID_AA64ISAR1_EL1
        *value = LEVEL(0, GUEST_A64_DCPOP, GUEST_A64_DCPODP) | FIELD(GUEST_A64_PACA, 8, 1) |
                 FIELD(GUEST_A64_JSCVT, 12, 1) | FIELD(GUEST_A64_FCMA, 16, 1) |
                 LEVEL(20, GUEST_A64_LRCPC, GUEST_A64_ILRCPC, GUEST_A64_LRCPC3) | FIELD(GUEST_A64_PACG, 28, 1) |
                 FIELD(GUEST_A64_FRINT, 32, 1) | FIELD(GUEST_A64_SB, 36, 1) |
                 LEVEL(44, GUEST_A64_BF16, GUEST_A64_EBF16) | FIELD(GUEST_A64_DGH, 48, 1) |
                 FIELD(GUEST_A64_I8MM, 52, 1);
        break;
    case 062: // ID_AA64ISAR2_EL1
        *value = FIELD(GUEST_A64_WFXT, 0, 2) | FIELD(GUEST_A64_RPRES, 4, 1) | FIELD(GUEST_A64_MOPS, 16, 1) |
                 FIELD(GUEST_A64_HBC, 20, 1) | FIELD(GUEST_A64_RPRFM, 48, 1) | FIELD(GUEST_A64_CSSC, 52, 1);
        break;
    case 070: *value = FIELD(GUEST_A64_ECV, 60, 1); break; // ID_AA64MMFR0_EL1
    case 071: *value = FIELD(GUEST_A64_AFP, 44, 1); break; // ID_AA64MMFR1_EL1
    case 072: *value = FIELD(GUEST_A64_USCAT, 32, 1); break; // ID_AA64MMFR2_EL1: AT
    default: *value = 0; break; // REVIDR_EL1, the AArch32 and reserved ID registers
    }
    return 0;
}
#undef LEVEL
#undef FIELD
