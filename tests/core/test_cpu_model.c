// The guest's CPU model (runtime/abi/cpu_model.h): baselines, the restore check, and what CPUID,
// XGETBV, the ID registers, the auxiliary vector and /proc/cpuinfo show of a model. Host CPUs are
// made up here, so the test means the same on every machine.

#include "abi/cpu_model.h"
#include "check.h"

#include <string.h>

#define BIT(n) (UINT64_C(1) << (n))
#define HIGH(n) BIT(32 + (n))

// A recent x86-64 host: v4 and then some (hypervisor bit, XSAVEC, AMX state, rdtscp, sha_ni).
static GuestCpuModel big_host(void) {
    GuestCpuModel host = {.format = GUEST_CPU_MODEL_FORMAT, .machine = GUEST_X86_64, .baseline = GUEST_CPU_HOST};
    host.words[GUEST_CPU_X86_LEAF1] = UINT64_C(0xfffbffff) << 32 | UINT64_C(0xbfebfbff);
    host.words[GUEST_CPU_X86_LEAF7] = UINT64_C(0x1bc1fbf) << 32 | UINT64_C(0xf3bfffff);
    host.words[GUEST_CPU_X86_LEAF7_EDX] = BIT(4) | HIGH(4);
    host.words[GUEST_CPU_X86_EXT1] = UINT64_C(0x121) << 32 | UINT64_C(0x2c100800);
    host.words[GUEST_CPU_X86_XCR0] = 0x602e7;
    host.words[GUEST_CPU_X86_XSAVE] = 0xf;
    return host;
}

// An AVX2 machine without AVX-512.
static GuestCpuModel avx2_host(void) {
    GuestCpuModel host = big_host();
    host.words[GUEST_CPU_X86_LEAF7] &= ~(BIT(16) | BIT(17) | BIT(28) | BIT(30) | BIT(31));
    host.words[GUEST_CPU_X86_XCR0] = 0x7;
    return host;
}

static void test_names(void) {
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_X86_64, "x86-64-v2"), GUEST_CPU_X86_64_V2);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_X86_64, "x86-64"), GUEST_CPU_X86_64_V1);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_X86_64, "host"), GUEST_CPU_HOST);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_X86_64, "armv8"), -1);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_AARCH64, "host"), GUEST_CPU_HOST);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_AARCH64, "armv8-crypto"), GUEST_CPU_ARMV8_CRYPTO);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_AARCH64, "armv8-crypto-lse"), GUEST_CPU_ARMV8_CRYPTO_LSE);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_AARCH64, "x86-64-v2"), -1);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_X86_64, NULL), -1);
    CHECK(!strcmp(guest_cpu_baseline_name(GUEST_CPU_X86_64_V3), "x86-64-v3"));
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_X86_64, "x86-64-v3-crypto"), GUEST_CPU_X86_64_V3_CRYPTO);
    CHECK_EQ(guest_cpu_baseline_parse(GUEST_X86_64, "x86-64-v2-crypto"), GUEST_CPU_X86_64_V2_CRYPTO);
    CHECK(!strcmp(guest_cpu_baseline_name(GUEST_CPU_X86_64_V3_CRYPTO), "x86-64-v3-crypto"));
}

// The default is a named baseline, so that every guest may be snapshotted, and one this machine
// has whole; the best of them on an x86-64 machine as recent as v3.
static void test_default(void) {
    GuestCpuModel host, model;
    int known = !guest_cpu_host(GUEST_X86_64, &host);
    GuestCpuBaseline baseline = guest_cpu_default_baseline(GUEST_X86_64);
    CHECK(baseline != GUEST_CPU_HOST);
    if (!known) return;
    CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, baseline, &host, NULL));
    if (!guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V3_CRYPTO, &host, NULL))
        CHECK_EQ(baseline, GUEST_CPU_X86_64_V3_CRYPTO);
}

// x86-64-v3-crypto is v3 and AES-NI and PCLMULQDQ: a v3 machine without them cannot show it.
static void test_crypto(void) {
    GuestCpuModel host = avx2_host(), model;
    CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V3_CRYPTO, &host, NULL));
    CHECK(model.words[GUEST_CPU_X86_LEAF1] & HIGH(25));
    CHECK(model.words[GUEST_CPU_X86_LEAF1] & HIGH(1));
    CHECK(!(model.words[GUEST_CPU_X86_LEAF7] & BIT(29))); // no sha_ni: Intel's cores lacked it until 2019
    CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V3, &host, NULL));
    CHECK(!(model.words[GUEST_CPU_X86_LEAF1] & HIGH(25)));
    host.words[GUEST_CPU_X86_LEAF1] &= ~HIGH(25);
    CHECK(guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V3_CRYPTO, &host, NULL) != NULL);
    CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V3, &host, NULL));
}

static void test_init(void) {
    GuestCpuModel host = avx2_host(), model;
    CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V3, &host, NULL));
    CHECK_EQ(model.format, GUEST_CPU_MODEL_FORMAT);
    CHECK_EQ(model.baseline, GUEST_CPU_X86_64_V3);
    CHECK(model.words[GUEST_CPU_X86_LEAF7] & BIT(5));         // avx2
    CHECK(!(model.words[GUEST_CPU_X86_LEAF1] & HIGH(31)));    // no hypervisor bit
    CHECK(!(model.words[GUEST_CPU_X86_EXT1] & BIT(27)));      // no rdtscp
    CHECK_EQ(model.words[GUEST_CPU_X86_XCR0], 0x7);
    // v4 needs AVX-512, which this host lacks.
    CHECK(guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_X86_64_V4, &host, NULL) != NULL);
    // A baseline for the other architecture.
    CHECK(guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_ARMV8, &host, NULL) != NULL);
    // The host baseline is the host, and needs it.
    CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_HOST, &host, NULL));
    CHECK(!memcmp(model.words, host.words, sizeof(model.words)));
    CHECK(guest_cpu_model_init(&model, GUEST_X86_64, GUEST_CPU_HOST, NULL, NULL) != NULL);
    // Named baselines are taken on trust when the host cannot be asked.
    CHECK(!guest_cpu_model_init(&model, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO, NULL, NULL));
}

static void test_check(void) {
    GuestCpuModel big = big_host(), small = avx2_host(), v3, v4, recorded;
    GuestCpuShortfall shortfall;
    CHECK(!guest_cpu_model_init(&v3, GUEST_X86_64, GUEST_CPU_X86_64_V3, &big, NULL));
    CHECK(!guest_cpu_model_init(&v4, GUEST_X86_64, GUEST_CPU_X86_64_V4, &big, NULL));
    // A v3 guest moves between both hosts; a v4 guest does not go to the AVX2 machine.
    CHECK(!guest_cpu_model_check(&v3, &small, NULL, &shortfall));
    CHECK(shortfall.fatal == NULL && shortfall.emulated == NULL);
    CHECK(!guest_cpu_model_check(&v3, &big, NULL, NULL));
    CHECK(guest_cpu_model_check(&v4, &small, NULL, &shortfall) != NULL);
    CHECK(shortfall.fatal && !strcmp(shortfall.fatal, "avx512f"));
    // A host-baseline guest needs everything its host had.
    CHECK(!guest_cpu_model_init(&recorded, GUEST_X86_64, GUEST_CPU_HOST, &big, NULL));
    CHECK(guest_cpu_model_check(&recorded, &small, NULL, &shortfall) != NULL);
    CHECK(!guest_cpu_model_check(&recorded, &big, NULL, NULL));
    // A record survives being copied as bytes, and its format is checked.
    unsigned char bytes[sizeof(GuestCpuModel)];
    memcpy(bytes, &v3, sizeof(bytes));
    memcpy(&recorded, bytes, sizeof(bytes));
    CHECK(!guest_cpu_model_check(&recorded, &small, NULL, NULL));
    recorded.format = 99;
    CHECK(guest_cpu_model_check(&recorded, &small, NULL, NULL) != NULL);
    // Another architecture.
    GuestCpuModel arm;
    CHECK(!guest_cpu_model_init(&arm, GUEST_AARCH64, GUEST_CPU_ARMV8, NULL, NULL));
    CHECK(guest_cpu_model_check(&arm, &big, NULL, NULL) != NULL);
    GuestCpuModel arm_crypto;
    CHECK(!guest_cpu_model_init(&arm_crypto, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO, NULL, NULL));
    CHECK(!guest_cpu_model_check(&arm, &arm_crypto, NULL, NULL));
    CHECK(guest_cpu_model_check(&arm_crypto, &arm, NULL, &shortfall) != NULL);
    CHECK(shortfall.fatal && !strcmp(shortfall.fatal, "aes"));
}

// What a host CPUID might return, for the leaves the model changes.
static void host_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    GuestCpuModel h = big_host();
    memset(regs, 0, 4 * sizeof(regs[0]));
    switch (leaf) {
    case 1:
        regs[0] = 0x806f8;
        regs[1] = 0x00400800;
        regs[2] = (uint32_t)(h.words[GUEST_CPU_X86_LEAF1] >> 32);
        regs[3] = (uint32_t)h.words[GUEST_CPU_X86_LEAF1];
        break;
    case 7:
        regs[0] = subleaf == 0 ? 2 : 0x1234;
        regs[1] = subleaf == 0 ? (uint32_t)h.words[GUEST_CPU_X86_LEAF7] : 0x55;
        regs[2] = 0x66;
        regs[3] = 0x77;
        break;
    case 0xd:
        if (subleaf == 0) regs[0] = 0x602e7, regs[1] = 0x2b00, regs[2] = 0x2b00;
        else if (subleaf == 1) regs[0] = 0xf, regs[1] = 0x2c00, regs[2] = 0x1800;
        else regs[0] = 256, regs[1] = 576;
        break;
    case 0x80000001u:
        regs[2] = (uint32_t)(h.words[GUEST_CPU_X86_EXT1] >> 32);
        regs[3] = (uint32_t)h.words[GUEST_CPU_X86_EXT1];
        break;
    default: regs[0] = regs[1] = regs[2] = regs[3] = 0xabcd; break;
    }
}

static void test_cpuid(void) {
    GuestCpuModel host = big_host(), v2, v3, v4;
    CHECK(!guest_cpu_model_init(&v2, GUEST_X86_64, GUEST_CPU_X86_64_V2, &host, NULL));
    CHECK(!guest_cpu_model_init(&v3, GUEST_X86_64, GUEST_CPU_X86_64_V3, &host, NULL));
    CHECK(!guest_cpu_model_init(&v4, GUEST_X86_64, GUEST_CPU_X86_64_V4, &host, NULL));
    uint32_t r[4];

    // Leaf 1: v2 has SSE4.2 and POPCNT but no AVX, XSAVE or OSXSAVE; the other registers stay.
    host_cpuid(1, 0, r);
    guest_cpu_x86_cpuid(&v2, 1, 0, r);
    CHECK_EQ(r[0], 0x806f8);
    CHECK_EQ(r[1], 0x00400800);
    CHECK(r[2] & 1u << 20 && r[2] & 1u << 23);
    CHECK(!(r[2] & (1u << 26 | 1u << 27 | 1u << 28 | 1u << 31)));
    CHECK_EQ(r[3], 0x07888111); // fpu tsc cx8 cmov clflush mmx fxsr sse sse2
    host_cpuid(1, 0, r);
    guest_cpu_x86_cpuid(&v3, 1, 0, r);
    CHECK(r[2] & 1u << 28 && r[2] & 1u << 27 && !(r[2] & 1u << 31));

    // Leaf 7: FSGSBASE for all, which the engine has on every host; AVX2 for v3, AVX-512 only for v4;
    // no subleaf beyond 0.
    host_cpuid(7, 0, r);
    guest_cpu_x86_cpuid(&v2, 7, 0, r);
    CHECK_EQ(r[0], 0);
    CHECK_EQ(r[1], 1u << 0);
    CHECK_EQ(r[2], 0);
    CHECK_EQ(r[3], 0);
    host_cpuid(7, 0, r);
    guest_cpu_x86_cpuid(&v3, 7, 0, r);
    CHECK_EQ(r[1], (1u << 0 | 1u << 3 | 1u << 5 | 1u << 8));
    host_cpuid(7, 0, r);
    guest_cpu_x86_cpuid(&v4, 7, 0, r);
    CHECK(r[1] & 1u << 16 && r[1] & 1u << 31 && !(r[1] & 1u << 29)); // avx512f, avx512vl, no sha_ni
    host_cpuid(7, 1, r);
    guest_cpu_x86_cpuid(&v4, 7, 1, r);
    CHECK(!r[0] && !r[1] && !r[2] && !r[3]);

    // Leaf 0xd: nothing without XSAVE; the guest's components, and an area no smaller than any
    // host's XSAVE writes.
    host_cpuid(0xd, 0, r);
    guest_cpu_x86_cpuid(&v2, 0xd, 0, r);
    CHECK(!r[0] && !r[1] && !r[2] && !r[3]);
    host_cpuid(0xd, 0, r);
    guest_cpu_x86_cpuid(&v3, 0xd, 0, r);
    CHECK_EQ(r[0], 0x7);
    CHECK_EQ(r[3], 0);
    CHECK_EQ(r[1], 0x2b00); // the host's is bigger than the portable minimum
    CHECK_EQ(r[2], 0x2b00);
    r[0] = 0x7, r[1] = 0x340, r[2] = 0x340, r[3] = 0; // an AVX2 host
    guest_cpu_x86_cpuid(&v3, 0xd, 0, r);
    CHECK_EQ(r[1], 2696);
    CHECK_EQ(r[2], 2696);
    host_cpuid(0xd, 1, r);
    guest_cpu_x86_cpuid(&v3, 0xd, 1, r);
    CHECK_EQ(r[0], 1); // XSAVEOPT only
    CHECK(!r[1] && !r[2] && !r[3]);
    // No host behind the engine (the IR's on WebAssembly answers zeros): the same leaf, so that a
    // guest sees one XSAVE on every host it moves between.
    memset(r, 0, sizeof r);
    guest_cpu_x86_cpuid(&v3, 0xd, 0, r);
    CHECK(r[0] == 7 && r[1] == 2696 && r[2] == 2696 && r[3] == 0);
    memset(r, 0, sizeof r);
    guest_cpu_x86_cpuid(&v3, 0xd, 1, r);
    CHECK(r[0] == 1 && !r[1] && !r[2] && !r[3]);
    host_cpuid(0xd, 2, r);
    guest_cpu_x86_cpuid(&v3, 0xd, 2, r); // AVX state: kept
    CHECK_EQ(r[0], 256);
    CHECK_EQ(r[1], 576);
    host_cpuid(0xd, 5, r);
    guest_cpu_x86_cpuid(&v3, 0xd, 5, r); // opmask: hidden from v3
    CHECK_EQ(r[0], 0);
    // A component is where the model's area has it, whatever the host says (this one's are all
    // at 576): the guest's signal frames have it there too (test_xstate_layout).
    host_cpuid(0xd, 5, r);
    guest_cpu_x86_cpuid(&v4, 0xd, 5, r);
    CHECK_EQ(r[0], 64);
    CHECK_EQ(r[1], 1088);
    host_cpuid(0xd, 7, r);
    guest_cpu_x86_cpuid(&v4, 0xd, 7, r);
    CHECK_EQ(r[0], 1024);
    CHECK_EQ(r[1], 1664);
    host_cpuid(0xd, 9, r);
    guest_cpu_x86_cpuid(&v4, 0xd, 9, r); // PKRU: no level has it
    CHECK(!r[0] && !r[1] && !r[2] && !r[3]);

    // 0x80000001: lahf_lm for v2, lzcnt for v3; never rdtscp or 1 GiB pages.
    host_cpuid(0x80000001u, 0, r);
    guest_cpu_x86_cpuid(&v2, 0x80000001u, 0, r);
    CHECK_EQ(r[2], 1);
    CHECK_EQ(r[3], (1u << 11 | 1u << 20 | 1u << 29));
    host_cpuid(0x80000001u, 0, r);
    guest_cpu_x86_cpuid(&v3, 0x80000001u, 0, r);
    CHECK_EQ(r[2], (1u << 0 | 1u << 5));

    // 0x80000008: named baselines clamp linear address bits (15:8) to 48 even on 5-level (57-bit) hosts.
    r[0] = (57u << 8) | 46u; r[1] = r[2] = r[3] = 0;
    guest_cpu_x86_cpuid(&v3, 0x80000008u, 0, r);
    CHECK_EQ(r[0], (48u << 8) | 46u);

    // Hypervisor leaves are hidden; other leaves (vendor, caches) are the host's.
    host_cpuid(0x40000000u, 0, r);
    guest_cpu_x86_cpuid(&v3, 0x40000000u, 0, r);
    CHECK(!r[0] && !r[1] && !r[2] && !r[3]);
    host_cpuid(0, 0, r);
    guest_cpu_x86_cpuid(&v3, 0, 0, r);
    CHECK_EQ(r[1], 0xabcd);

    // The host baseline, and a zeroed model, change nothing.
    GuestCpuModel as_host, zero = {0};
    CHECK(!guest_cpu_model_init(&as_host, GUEST_X86_64, GUEST_CPU_HOST, &host, NULL));
    host_cpuid(7, 0, r);
    guest_cpu_x86_cpuid(&as_host, 7, 0, r);
    CHECK_EQ(r[0], 2);
    CHECK_EQ(r[1], (uint32_t)host.words[GUEST_CPU_X86_LEAF7]);
    host_cpuid(1, 0, r);
    guest_cpu_x86_cpuid(&zero, 1, 0, r);
    CHECK(r[2] & 1u << 31);
}

static void test_xgetbv(void) {
    GuestCpuModel host = big_host(), v2, v3, as_host;
    CHECK(!guest_cpu_model_init(&v2, GUEST_X86_64, GUEST_CPU_X86_64_V2, &host, NULL));
    CHECK(!guest_cpu_model_init(&v3, GUEST_X86_64, GUEST_CPU_X86_64_V3, &host, NULL));
    CHECK(!guest_cpu_model_init(&as_host, GUEST_X86_64, GUEST_CPU_HOST, &host, NULL));
    uint64_t value = 0;
    CHECK_EQ(guest_cpu_x86_xgetbv(&v3, 0, 0x602e7, &value), 0);
    CHECK_EQ(value, 0x7);
    CHECK_EQ(guest_cpu_x86_xgetbv(&v3, 1, 0x3, &value), -1); // no XGETBV1
    CHECK_EQ(guest_cpu_x86_xgetbv(&v2, 0, 0x602e7, &value), -1); // no OSXSAVE
    CHECK_EQ(guest_cpu_x86_xgetbv(&as_host, 0, 0x602e7, &value), 0);
    CHECK_EQ(value, 0x602e7);
}

static void test_views(void) {
    GuestCpuModel host = big_host(), v2;
    CHECK(!guest_cpu_model_init(&v2, GUEST_X86_64, GUEST_CPU_X86_64_V2, &host, NULL));
    GuestCpuAux aux;
    guest_cpu_auxv(&v2, &aux);
    CHECK_EQ(aux.hwcap, 0x07888111);
    CHECK_EQ(aux.hwcap2, 1u << 1); // HWCAP2_FSGSBASE
    CHECK(!strcmp(aux.platform, "x86_64"));
    char text[512];
    size_t length = guest_cpu_features_text(&v2, text, sizeof(text));
    CHECK_EQ(length, strlen(text));
    CHECK(!strcmp(text, "fpu tsc cx8 cmov clflush mmx fxsr sse sse2 syscall nx lm pni ssse3 cx16 sse4_1 sse4_2 "
                        "popcnt lahf_lm fsgsbase"));
    // Cut to fit, at a name's end.
    length = guest_cpu_features_text(&v2, text, 12);
    CHECK(!strcmp(text, "fpu tsc cx8"));
    CHECK_EQ(length, 11);

    GuestCpuModel arm;
    CHECK(!guest_cpu_model_init(&arm, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO, NULL, NULL));
    guest_cpu_auxv(&arm, &aux);
    CHECK_EQ(aux.hwcap, 0x8fb); // with HWCAP_CPUID: MRS of the ID registers is emulated
    CHECK(!strcmp(aux.platform, "aarch64"));
    guest_cpu_features_text(&arm, text, sizeof(text));
    CHECK(!strcmp(text, "fp asimd aes pmull sha1 sha2 crc32 cpuid"));
}

static void test_id_registers(void) {
    uint64_t value;
    // Without a model: the armv8 baseline.
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd5380600u, &value), 0); // ID_AA64ISAR0_EL1
    CHECK_EQ(value, 0);
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd5380000u, &value), 0); // MIDR_EL1
    CHECK_EQ(value, 0x410fd034);
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd53800a0u, &value), 0); // MPIDR_EL1
    CHECK_EQ(value, 0x80000000);
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd5380400u, &value), 0); // ID_AA64PFR0_EL1: EL0, EL1, FP, AdvSIMD
    CHECK_EQ(value, 0x11);
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd5380500u, &value), 0); // ID_AA64DFR0_EL1
    CHECK_EQ(value, 6);
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd5380700u, &value), 0); // ID_AA64MMFR0_EL1
    CHECK_EQ(value, 0);
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd53b0020u, &value), -1); // CTR_EL0: not an ID register
    CHECK_EQ(guest_cpu_aarch64_id_register(NULL, 0xd5390000u, &value), -1); // op1 1: not an ID register
    GuestCpuModel arm;
    CHECK(!guest_cpu_model_init(&arm, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO, NULL, NULL));
    CHECK_EQ(guest_cpu_aarch64_id_register(&arm, 0xd5380600u, &value), 0);
    CHECK_EQ(value, 0x11120); // PMULL (AES 2), SHA1, SHA2, CRC32
    CHECK(!guest_cpu_model_init(&arm, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO_LSE, NULL, NULL));
    CHECK_EQ(guest_cpu_aarch64_id_register(&arm, 0xd5380600u, &value), 0);
    CHECK_EQ(value, 0x211120); // and Atomic 2
    // A host-baseline model: every field follows its HWCAP bits, and nothing else of the host.
    GuestCpuModel host = {.format = GUEST_CPU_MODEL_FORMAT, .machine = GUEST_AARCH64, .baseline = GUEST_CPU_HOST};
    host.words[GUEST_CPU_AARCH64_HWCAP] = BIT(GUEST_A64_FP) | BIT(GUEST_A64_ASIMD) | BIT(GUEST_A64_FPHP) |
                                          BIT(GUEST_A64_ASIMDHP) | BIT(GUEST_A64_SHA512 % 64) | BIT(GUEST_A64_SHA2) |
                                          BIT(GUEST_A64_LRCPC) | BIT(GUEST_A64_ILRCPC) | BIT(GUEST_A64_SVE) |
                                          BIT(GUEST_A64_DIT) | BIT(GUEST_A64_PACA) | BIT(GUEST_A64_USCAT);
    host.words[GUEST_CPU_AARCH64_HWCAP2] = BIT(GUEST_A64_BF16 % 64) | BIT(GUEST_A64_EBF16 % 64) |
                                           BIT(GUEST_A64_MTE % 64) | BIT(GUEST_A64_SVE2 % 64) |
                                           BIT(GUEST_A64_CSSC % 64);
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd5380400u, &value), 0); // PFR0
    CHECK_EQ(value, UINT64_C(0x0001000100110011));
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd5380420u, &value), 0); // PFR1: MTE 2
    CHECK_EQ(value, 0x200);
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd5380480u, &value), 0); // ZFR0: SVE2
    CHECK_EQ(value, 1);
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd5380600u, &value), 0); // ISAR0: SHA2 2
    CHECK_EQ(value, 0x2000);
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd5380620u, &value), 0); // ISAR1: API, LRCPC 2, BF16 2
    CHECK_EQ(value, UINT64_C(0x0000200000200100));
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd5380640u, &value), 0); // ISAR2: CSSC
    CHECK_EQ(value, UINT64_C(0x0010000000000000));
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd5380740u, &value), 0); // MMFR2: AT
    CHECK_EQ(value, UINT64_C(0x100000000));
    CHECK_EQ(guest_cpu_aarch64_id_register(&host, 0xd53800c0u, &value), 0); // REVIDR_EL1
    CHECK_EQ(value, 0);
}

// Features the engine emulates (the x86-64 translator's are POPCNT and LZCNT): a host without
// them can still run a baseline that has them, and the check says which ones are emulated.
static void test_emulated(void) {
    uint64_t emulated[GUEST_CPU_WORDS] = {0};
    emulated[GUEST_X86_POPCNT / 64] |= BIT(GUEST_X86_POPCNT % 64);
    emulated[GUEST_X86_LZCNT / 64] |= BIT(GUEST_X86_LZCNT % 64);
    GuestCpuModel old = avx2_host(), v3, v2, recorded;
    old.words[GUEST_CPU_X86_EXT1] &= ~HIGH(5); // no LZCNT
    CHECK(guest_cpu_model_init(&v3, GUEST_X86_64, GUEST_CPU_X86_64_V3, &old, NULL) != NULL);
    CHECK(!guest_cpu_model_init(&v3, GUEST_X86_64, GUEST_CPU_X86_64_V3, &old, emulated));
    GuestCpuShortfall shortfall;
    CHECK(!guest_cpu_model_check(&v3, &old, emulated, &shortfall));
    CHECK(shortfall.fatal == NULL);
    CHECK(shortfall.emulated && !strcmp(shortfall.emulated, "abm"));
    CHECK(guest_cpu_model_check(&v3, &old, NULL, &shortfall) != NULL);
    CHECK(shortfall.fatal && !strcmp(shortfall.fatal, "abm"));
    // Emulation does not make up for what is not emulated: AVX2 stays fatal, named first.
    old.words[GUEST_CPU_X86_LEAF7] &= ~BIT(5);
    CHECK(guest_cpu_model_check(&v3, &old, emulated, &shortfall) != NULL);
    CHECK(shortfall.fatal && !strcmp(shortfall.fatal, "avx2"));
    CHECK(shortfall.emulated && !strcmp(shortfall.emulated, "abm"));
    // A v2 guest on a host without POPCNT.
    GuestCpuModel no_popcnt = avx2_host();
    no_popcnt.words[GUEST_CPU_X86_LEAF1] &= ~HIGH(23);
    CHECK(!guest_cpu_model_init(&v2, GUEST_X86_64, GUEST_CPU_X86_64_V2, &no_popcnt, emulated));
    CHECK(!guest_cpu_model_check(&v2, &no_popcnt, emulated, &shortfall));
    CHECK(shortfall.emulated && !strcmp(shortfall.emulated, "popcnt"));
    // A host-baseline guest runs its instructions as they are: nothing is emulated for it.
    GuestCpuModel big = big_host();
    CHECK(!guest_cpu_model_init(&recorded, GUEST_X86_64, GUEST_CPU_HOST, &big, NULL));
    CHECK(guest_cpu_model_check(&recorded, &no_popcnt, emulated, &shortfall) != NULL);
    CHECK(shortfall.fatal && !strcmp(shortfall.fatal, "popcnt"));
    // The feature numbers are the model's bits, by their cpuinfo names.
    CHECK(!strcmp(guest_cpu_feature_name(GUEST_X86_64, GUEST_X86_AVX2), "avx2"));
    CHECK(!strcmp(guest_cpu_feature_name(GUEST_X86_64, GUEST_X86_AVX512FP16), "avx512_fp16"));
    CHECK(!strcmp(guest_cpu_feature_name(GUEST_AARCH64, GUEST_A64_ATOMICS), "atomics"));
    CHECK(guest_cpu_feature_name(GUEST_X86_64, GUEST_CPU_FEATURE_UNRECORDED) == NULL);
    CHECK(guest_cpu_words_have(v2.words, GUEST_X86_POPCNT));
    CHECK(!guest_cpu_words_have(v2.words, GUEST_X86_AVX));
    CHECK(guest_cpu_words_have(v2.words, GUEST_CPU_FEATURE_NONE));
    CHECK(!guest_cpu_words_have(big.words, GUEST_CPU_FEATURE_UNRECORDED));
}

int main(void) {
    test_names();
    test_default();
    test_crypto();
    test_init();
    test_check();
    test_emulated();
    test_cpuid();
    test_xgetbv();
    test_views();
    test_id_registers();
    return check_result();
}
