// The aarch64 guest's instruction set (runtime/arch/aarch64/insn_isa.h): what each encoding needs
// of the CPU, what the shared policy (abi/isa_policy.h) makes of it for a model, and what the
// translator emits for each action: a trap for a forbidden instruction, a NOP for a hint the model
// lacks, an LL/SC loop for an emulated LSE atomic, the instruction as it is otherwise, and the
// model's value for an MRS of an ID register. Only the emitted code is inspected, so this runs on
// any host; tests/arch/aarch64/e2e (run.sh, under qemu-aarch64) runs it.

#include "arch/aarch64/decode.h"
#include "arch/aarch64/insn_isa.h"
#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// shadow_entry.S is aarch64 assembly, not built here. Only aarch64_build_bank_header refers to it,
// which no test calls.
#include "shadow_entry_stubs.h"

enum { NONE = GUEST_CPU_FEATURE_NONE, UNRECORDED = GUEST_CPU_FEATURE_UNRECORDED, NOP = 0xd503201fu };

// Encodings as llvm-mc -triple=aarch64 -mattr=+all gives them.
static const struct {
    uint32_t insn;
    GuestCpuFeature feature;
    const char *name;
} table[] = {
    {0xd503201f, NONE, "nop"},
    {0x8b020020, NONE, "add x0, x1, x2"},
    {0x0e22e020, NONE, "pmull v0.8h, v1.8b, v2.8b"},
    {0x4e22d420, NONE, "fadd v0.4s, v1.4s, v2.4s"},
    {0x1ee24020, NONE, "fcvt s0, h1"},
    {0x1e23c020, NONE, "fcvt h0, s1"},
    {0x6fa20020, NONE, "mla v0.4s, v1.4s, v2.s[1]"},
    {0x6fa29020, NONE, "fmulx v0.4s, v1.4s, v2.s[1]"},
    {0x0e216820, NONE, "fcvtn v0.4h, v1.4s"},
    {0xd5380600, NONE, "mrs x0, id_aa64isar0_el1"},
    {0x9ac24c20, GUEST_A64_CRC32, "crc32x w0, w1, x2"},
    {0x1ac25020, GUEST_A64_CRC32, "crc32cb w0, w1, w2"},
    {0xf8210062, GUEST_A64_ATOMICS, "ldadd x1, x2, [x3]"},
    {0x38e10062, GUEST_A64_ATOMICS, "ldaddalb w1, w2, [x3]"},
    {0xb821007f, GUEST_A64_ATOMICS, "stadd w1, [x3]"},
    {0xf8e183e2, GUEST_A64_ATOMICS, "swpal x1, x2, [sp]"},
    {0xc8a17c62, GUEST_A64_ATOMICS, "cas x1, x2, [x3]"},
    {0x48207c82, GUEST_A64_ATOMICS, "casp x0, x1, x2, x3, [x4]"},
    {0x78214062, GUEST_A64_ATOMICS, "ldsmaxh w1, w2, [x3]"},
    {0xf8bfc041, GUEST_A64_LRCPC, "ldapr x1, [x2]"},
    {0xd9408041, GUEST_A64_ILRCPC, "ldapur x1, [x2, #8]"},
    {0x4e284820, GUEST_A64_AES, "aese v0.16b, v1.16b"},
    {0x0ee2e020, GUEST_A64_PMULL, "pmull v0.1q, v1.1d, v2.1d"},
    {0x5e020020, GUEST_A64_SHA1, "sha1c q0, s1, v2.4s"},
    {0x5e024020, GUEST_A64_SHA2, "sha256h q0, q1, v2.4s"},
    {0x5e282820, GUEST_A64_SHA2, "sha256su0 v0.4s, v1.4s"},
    {0xce628020, GUEST_A64_SHA512, "sha512h q0, q1, v2.2d"},
    {0xcec08020, GUEST_A64_SHA512, "sha512su0 v0.2d, v1.2d"},
    {0xce020c20, GUEST_A64_SHA3, "eor3 v0.16b, v1.16b, v2.16b, v3.16b"},
    {0xce628c20, GUEST_A64_SHA3, "rax1 v0.2d, v1.2d, v2.2d"},
    {0xce820c20, GUEST_A64_SHA3, "xar v0.2d, v1.2d, v2.2d, #3"},
    {0xce420c20, GUEST_A64_SM3, "sm3ss1 v0.4s, v1.4s, v2.4s, v3.4s"},
    {0xce429020, GUEST_A64_SM3, "sm3tt1a v0.4s, v1.4s, v2.s[1]"},
    {0xcec08420, GUEST_A64_SM4, "sm4e v0.4s, v1.4s"},
    {0xce62c820, GUEST_A64_SM4, "sm4ekey v0.4s, v1.4s, v2.4s"},
    {0x1ee22820, GUEST_A64_FPHP, "fadd h0, h1, h2"},
    {0x1ee60020, GUEST_A64_FPHP, "fmov w0, h1"},
    {0x4e421420, GUEST_A64_ASIMDHP, "fadd v0.8h, v1.8h, v2.8h"},
    {0x4ef8f820, GUEST_A64_ASIMDHP, "fabs v0.8h, v1.8h"},
    {0x4e30c820, GUEST_A64_ASIMDHP, "fmaxnmv h0, v1.8h"},
    {0x4f121020, GUEST_A64_ASIMDHP, "fmla v0.8h, v1.8h, v2.h[1]"},
    {0x4f03fe00, GUEST_A64_ASIMDHP, "fmov v0.8h, #1.0"},
    {0x4e829420, GUEST_A64_ASIMDDP, "sdot v0.4s, v1.16b, v2.16b"},
    {0x6fa2e020, GUEST_A64_ASIMDDP, "udot v0.4s, v1.16b, v2.4b[1]"},
    {0x6e828420, GUEST_A64_ASIMDRDM, "sqrdmlah v0.4s, v1.4s, v2.4s"},
    {0x7fa2d020, GUEST_A64_ASIMDRDM, "sqrdmlah s0, s1, v2.s[1]"},
    {0x6e82cc20, GUEST_A64_FCMA, "fcmla v0.4s, v1.4s, v2.4s, #90"},
    {0x6e82e420, GUEST_A64_FCMA, "fcadd v0.4s, v1.4s, v2.4s, #90"},
    {0x1e7e0020, GUEST_A64_JSCVT, "fjcvtzs w0, d1"},
    {0xd65f0bff, GUEST_A64_PACA, "retaa"},
    {0xd71f0822, GUEST_A64_PACA, "braa x1, x2"},
    {0x9ac23020, GUEST_A64_PACG, "pacga x0, x1, x2"},
    {0xdac10020, GUEST_A64_PACA, "pacia x0, x1"},
    {0xf8200420, GUEST_A64_PACA, "ldraa x0, [x1]"},
    {0x1e284020, GUEST_A64_FRINT, "frint32z s0, s1"},
    {0x6e21f820, GUEST_A64_FRINT, "frint64x v0.4s, v1.4s"},
    {0x6e42fc20, GUEST_A64_BF16, "bfdot v0.4s, v1.8h, v2.8h"},
    {0x1e634020, GUEST_A64_BF16, "bfcvt h0, s1"},
    {0x6e42ec20, GUEST_A64_BF16, "bfmmla v0.4s, v1.8h, v2.8h"},
    {0x0ea16820, GUEST_A64_BF16, "bfcvtn v0.4h, v1.4s"},
    {0x4e82a420, GUEST_A64_I8MM, "smmla v0.4s, v1.16b, v2.16b"},
    {0x4e829c20, GUEST_A64_I8MM, "usdot v0.4s, v1.16b, v2.16b"},
    {0x4e22ec20, GUEST_A64_ASIMDFHM, "fmlal v0.4s, v1.4h, v2.4h"},
    {0x6f928020, GUEST_A64_ASIMDFHM, "fmlal2 v0.4s, v1.4h, v2.h[1]"},
    {0x6ea2cc20, GUEST_A64_ASIMDFHM, "fmlsl2 v0.4s, v1.4h, v2.4h"},
    {0xd500401f, GUEST_A64_FLAGM, "cfinv"},
    {0xd500405f, GUEST_A64_FLAGM2, "axflag"},
    {0xba018402, GUEST_A64_FLAGM, "rmif x0, #3, #2"},
    {0x3a00080d, GUEST_A64_FLAGM, "setf8 w0"},
    {0xd50330ff, GUEST_A64_SB, "sb"},
    {0xd50b7c20, GUEST_A64_DCPOP, "dc cvap, x0"},
    {0xd50b7d20, GUEST_A64_DCPODP, "dc cvadp, x0"},
    {0xd53b2400, GUEST_A64_RNG, "mrs x0, rndr"},
    {0xd503413f, GUEST_A64_SSBS, "msr ssbs, #1"},
    {0xd53b42a0, GUEST_A64_DIT, "mrs x0, dit"},
    {0xd9200820, GUEST_A64_MTE, "stg x0, [x1]"},
    {0x9adf1020, GUEST_A64_MTE, "irg x0, x1"},
    {0x91810820, GUEST_A64_MTE, "addg x0, x1, #16, #2"},
    {0xdac02020, GUEST_A64_CSSC, "abs x0, x1"},
    {0x9ac26020, GUEST_A64_CSSC, "smax x0, x1, x2"},
    {0x11cc0c20, GUEST_A64_CSSC, "umin w0, w1, #3"},
    {0x54000010, GUEST_A64_HBC, "bc.eq ."},
    {0x54000000, NONE, "b.eq ."},
    {0xa5e0a000, GUEST_A64_SVE, "ld1d {z0.d}, p0/z, [x0]"},
    {0xd503477f, GUEST_A64_SME, "smstart"},
    {0x19010440, GUEST_A64_MOPS, "cpyfp [x0]!, [x1]!, x2!"},
    {0x00000000, UNRECORDED, "udf #0"},
    {0xd5031000, GUEST_A64_WFXT, "wfet x0"},
    {0xd503201f | 6u << 5, GUEST_A64_DGH, "dgh"},
    {0xf83fd020, UNRECORDED, "ld64b x0, [x1]"},
    {0xd9011840, GUEST_A64_LRCPC3, "stilp x0, x1, [x2]"},
    {0x19211040, GUEST_A64_LSE128, "ldclrp x0, x1, [x2]"},
    {0xd503233f, GUEST_A64_PACA, "paciasp"},
    {0xd50323bf, GUEST_A64_PACA, "autiasp"},
    {0xd503245f, GUEST_A64_BTI, "bti c"},
    {0xd50320ff, GUEST_A64_PACA, "xpaclri"},
};

static void test_table(void) {
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        GuestIsaRequirement r = aarch64_isa_requirement(table[i].insn);
        if (r.feature != table[i].feature)
            fprintf(stderr, "%s (%08x): feature %u, expected %u\n", table[i].name, table[i].insn, r.feature,
                    table[i].feature);
        CHECK_EQ(r.feature, table[i].feature);
        CHECK_EQ(r.encoding, NONE);
        // Only the LSE atomics and LDAPR are emulated; only hint-space instructions have a legacy meaning.
        CHECK_EQ(r.op, table[i].feature == GUEST_A64_ATOMICS ? AARCH64_ISA_OP_LSE
                       : table[i].feature == GUEST_A64_LRCPC ? AARCH64_ISA_OP_LDAPR
                                                             : AARCH64_ISA_OP_NONE);
        CHECK_EQ(r.legacy, (table[i].insn & 0xfffff01fu) == 0xd503201fu && table[i].feature != NONE);
    }
}

static GuestCpuModel model(GuestCpuBaseline baseline) {
    GuestCpuModel m;
    CHECK(!guest_cpu_model_init(&m, GUEST_AARCH64, baseline, NULL, NULL));
    return m;
}

// A v8.0 host with the crypto extension (a Cortex-A72), and one with everything.
static GuestCpuModel a72_host(void) {
    GuestCpuModel host = model(GUEST_CPU_ARMV8_CRYPTO);
    host.baseline = GUEST_CPU_HOST;
    return host;
}
static GuestCpuModel big_host(void) {
    GuestCpuModel host = a72_host();
    host.words[GUEST_CPU_AARCH64_HWCAP] = UINT64_C(0xffffffff);
    host.words[GUEST_CPU_AARCH64_HWCAP2] = UINT64_C(0xffffffffffff);
    return host;
}

static GuestIsaAction action(const GuestIsaPolicy *policy, uint32_t insn) {
    GuestIsaRequirement r = aarch64_isa_requirement(insn);
    return guest_isa_action(policy, &r);
}

static void test_policy(void) {
    GuestCpuModel a72 = a72_host(), big = big_host();
    GuestCpuModel v8 = model(GUEST_CPU_ARMV8), crypto = model(GUEST_CPU_ARMV8_CRYPTO), lse = model(GUEST_CPU_ARMV8_CRYPTO_LSE);
    GuestIsaPolicy policy;
    enum { CRC32X = 0x9ac24c20, LDADD = 0xf8210062, CAS = 0xc8a17c62, AESE = 0x4e284820, PACIASP = 0xd503233f,
           FADD_H = 0x1ee22820, SDOT = 0x4e829420, ADD = 0x8b020020 };

    guest_isa_policy_init(&policy, &v8, &big, &aarch64_isa_translator);
    CHECK(policy.enforced);
    CHECK_EQ(action(&policy, ADD), GUEST_ISA_RUN);
    CHECK_EQ(action(&policy, CRC32X), GUEST_ISA_FORBID);
    CHECK_EQ(action(&policy, AESE), GUEST_ISA_FORBID);
    CHECK_EQ(action(&policy, LDADD), GUEST_ISA_FORBID);
    CHECK_EQ(action(&policy, PACIASP), GUEST_ISA_LEGACY);
    CHECK_EQ(action(&policy, FADD_H), GUEST_ISA_FORBID);
    CHECK_EQ(action(&policy, SDOT), GUEST_ISA_FORBID);

    guest_isa_policy_init(&policy, &crypto, &big, &aarch64_isa_translator);
    CHECK_EQ(action(&policy, CRC32X), GUEST_ISA_RUN);
    CHECK_EQ(action(&policy, AESE), GUEST_ISA_RUN);
    CHECK_EQ(action(&policy, CAS), GUEST_ISA_FORBID);

    // LSE runs where the host has it, and is emulated on a v8.0 host.
    guest_isa_policy_init(&policy, &lse, &big, &aarch64_isa_translator);
    CHECK_EQ(action(&policy, LDADD), GUEST_ISA_RUN);
    guest_isa_policy_init(&policy, &lse, &a72, &aarch64_isa_translator);
    CHECK_EQ(action(&policy, LDADD), GUEST_ISA_EMULATE);
    CHECK_EQ(action(&policy, CAS), GUEST_ISA_EMULATE);
    CHECK_EQ(action(&policy, CRC32X), GUEST_ISA_RUN);
    CHECK_EQ(action(&policy, SDOT), GUEST_ISA_FORBID);

    // The host baseline enforces nothing: what the host runs, the guest runs.
    GuestCpuModel shown;
    CHECK(!guest_cpu_model_init(&shown, GUEST_AARCH64, GUEST_CPU_HOST, &big, NULL));
    guest_isa_policy_init(&policy, &shown, &big, &aarch64_isa_translator);
    CHECK(!policy.enforced);
    CHECK_EQ(action(&policy, 0xa5e0a000), GUEST_ISA_RUN); // SVE
    CHECK_EQ(action(NULL, CRC32X), GUEST_ISA_RUN);
}

// An LDAPR the host lacks is the LDAR of its size and registers, enforced policy or not.
static void test_ldapr_lowered(void) {
    static const uint32_t sizes[4] = {0x38bfc041u, 0x78bfc041u, 0xb8bfc041u, 0xf8bfc041u}; // ldapr{b,h,,} x1, [x2]
    for (int enforced = 0; enforced < 2; ++enforced) {
        GuestIsaPolicy policy = {.enforced = enforced};
        memcpy(policy.emulated, aarch64_isa_translator.emulated, sizeof(policy.emulated));
        for (uint32_t size = 0; size < 4; ++size) {
            AArch64Decoded got, ldar;
            aarch64_decode(sizes[size], 0x1000, &policy, NULL, &got);
            aarch64_decode(0x08dffc41u | size << 30, 0x1000, NULL, NULL, &ldar); // ldar{b,h,,} x1, [x2]
            CHECK_EQ(got.insn, ldar.insn);
            CHECK_EQ(got.kind, ldar.kind);
        }
    }
}

// What a worker shows: the host baseline carries only what the translator rewrites correctly.
static void test_carried(void) {
    const uint64_t *carried = aarch64_isa_translator.carried;
    CHECK(guest_cpu_words_have(carried, GUEST_A64_ATOMICS));
    CHECK(guest_cpu_words_have(carried, GUEST_A64_CPUID));
    CHECK(guest_cpu_words_have(carried, GUEST_A64_ASIMDDP));
    CHECK(guest_cpu_words_have(carried, GUEST_A64_HBC));
    CHECK(!guest_cpu_words_have(carried, GUEST_A64_SVE));
    CHECK(!guest_cpu_words_have(carried, GUEST_A64_SME));
    CHECK(!guest_cpu_words_have(carried, GUEST_A64_MTE));
    CHECK(!guest_cpu_words_have(carried, GUEST_A64_PACA));
    CHECK(!guest_cpu_words_have(carried, GUEST_A64_BTI));
    CHECK(!guest_cpu_words_have(carried, GUEST_A64_MOPS));
    // Each emulated feature is carried.
    for (size_t i = 0; i < GUEST_CPU_WORDS; ++i)
        CHECK_EQ(aarch64_isa_translator.emulated[i] & ~carried[i], 0);
}

// A snapshot's restore (guest_isa_restore): the enforced flag must be what it was, and a host
// short of a feature is fatal unless the translator emulates it.
static void test_restore(void) {
    GuestCpuModel a72 = a72_host(), big = big_host(), lse = model(GUEST_CPU_ARMV8_CRYPTO_LSE);
    GuestCpuModel v8 = model(GUEST_CPU_ARMV8);
    GuestCpuModel shown;
    CHECK(!guest_cpu_model_init(&shown, GUEST_AARCH64, GUEST_CPU_HOST, &big, NULL));
    GuestIsaPolicy policy;
    GuestCpuShortfall shortfall;
    CHECK(!guest_isa_restore(&lse, 1, &a72, &aarch64_isa_translator, &policy, &shortfall));
    CHECK(policy.enforced);
    CHECK(shortfall.fatal == NULL && shortfall.emulated && !strcmp(shortfall.emulated, "atomics"));
    CHECK(guest_isa_restore(&lse, 0, &big, &aarch64_isa_translator, &policy, NULL) != NULL);
    CHECK(guest_isa_restore(&shown, 1, &big, &aarch64_isa_translator, &policy, NULL) != NULL);
    CHECK(!guest_isa_restore(&shown, 0, &big, &aarch64_isa_translator, &policy, NULL));
    CHECK(!policy.enforced);
    // A host-baseline guest from a big machine does not go to a small one: nothing is emulated for it.
    CHECK(guest_isa_restore(&shown, 0, &a72, &aarch64_isa_translator, &policy, &shortfall) != NULL);
    // Crypto cannot be made up for.
    GuestCpuModel bare = v8;
    bare.baseline = GUEST_CPU_HOST;
    CHECK(guest_isa_restore(&lse, 1, &bare, &aarch64_isa_translator, &policy, &shortfall) != NULL);
    CHECK(shortfall.fatal && !strcmp(shortfall.fatal, "aes"));
    // A model of the other architecture.
    GuestCpuModel x86 = {.format = GUEST_CPU_MODEL_FORMAT, .machine = GUEST_X86_64, .baseline = GUEST_CPU_X86_64_V2};
    CHECK(guest_isa_restore(&x86, 1, &big, &aarch64_isa_translator, &policy, NULL) != NULL);
}

// Translates a page whose first word is `insn` (the rest NOPs) for `cpu` and `policy`; the code of
// the first word in *code (its length in *count). Returns the result, to be freed.
static AArch64TranslateResult translate(uint32_t insn, const GuestCpuModel *cpu, const GuestIsaPolicy *policy,
                                        int redirect, const uint32_t **code, size_t *count) {
    static uint32_t source[FN_CODE_WORDS];
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) source[w] = NOP;
    source[0] = insn;
    AArch64TranslateRequest request = {
        .source = source, .guest_page = UINT64_C(0x400000), .bank_base = (uintptr_t)UINT64_C(0x100000000),
        .shadow_base = (uintptr_t)UINT64_C(0x100010000), .fixed_bias = (uintptr_t)UINT64_C(0x200000000),
        .redirect_low_window = redirect, .immutable = 1, .cpu = cpu, .isa = policy,
    };
    AArch64TranslateResult result;
    CHECK_EQ(aarch64_translate_page(&request, &result), 0);
    *code = result.code;
    *count = aarch64_offset_bytes(&result.offsets, 1) / 4;
    return result;
}

static void release(AArch64TranslateResult *result) {
    free(result->code);
    aarch64_offset_map_free(result->offsets);
    free(result->stub_pcs);
}

static int contains(const uint32_t *code, size_t count, uint32_t mask, uint32_t value) {
    for (size_t i = 0; i < count; ++i)
        if ((code[i] & mask) == value) return 1;
    return 0;
}

static void test_translation(void) {
    GuestCpuModel a72 = a72_host(), big = big_host(), v8 = model(GUEST_CPU_ARMV8), lse = model(GUEST_CPU_ARMV8_CRYPTO_LSE);
    GuestIsaPolicy forbid, emulate, run;
    guest_isa_policy_init(&forbid, &v8, &big, &aarch64_isa_translator);
    guest_isa_policy_init(&emulate, &lse, &a72, &aarch64_isa_translator);
    guest_isa_policy_init(&run, &lse, &big, &aarch64_isa_translator);
    const uint32_t *code;
    size_t count;

    // Forbidden: a B to the instruction's stub after the page's code, where x26 = FN_TRAP_ILLEGAL,
    // saved as the trap's argument; then the guest pc; then a B to the bank's trap stub. Nothing of
    // the instruction runs.
    AArch64TranslateResult r = translate(0x9ac24c20, &v8, &forbid, 0, &code, &count); // crc32x
    CHECK_EQ(count, 1);
    CHECK_EQ(code[0] & 0xfc000000u, 0x14000000u);
    const uint32_t *stub = code + (code[0] & 0x03ffffffu);
    CHECK_EQ(stub[0], 0xd2800000u | FN_TRAP_ILLEGAL << 5 | 26u);
    CHECK(!contains(code, r.code_bytes / 4, 0xffffffffu, 0x9ac24c20));
    CHECK(contains(stub, (size_t)(code + r.code_bytes / 4 - stub), 0xfc000000u, 0x14000000u)); // b to the bank's trap stub
    release(&r);
    // The same instruction where the model has it.
    r = translate(0x9ac24c20, &lse, &run, 0, &code, &count);
    CHECK_EQ(count, 1);
    CHECK_EQ(code[0], 0x9ac24c20);
    release(&r);
    // Without a policy (the host baseline), as it is.
    r = translate(0x9ac24c20, NULL, NULL, 0, &code, &count);
    CHECK_EQ(count, 1);
    CHECK_EQ(code[0], 0x9ac24c20);
    release(&r);

    // A PAC hint the model lacks: a NOP, as on a CPU without PAC.
    r = translate(0xd503233f, &v8, &forbid, 0, &code, &count);
    CHECK_EQ(count, 1);
    CHECK_EQ(code[0], NOP);
    release(&r);

    // LSE on a host without it: an LL/SC loop, with no LSE instruction left.
    static const uint32_t atomics[] = {0xf8210062, 0x38e10062, 0xb821007f, 0xf8e183e2, 0xc8a17c62,
                                       0x48207c82, 0x78214062, 0xf83a0362, 0x083c7f5a, 0x4872ffdc, 0xf83c7352};
    for (size_t i = 0; i < sizeof(atomics) / sizeof(atomics[0]); ++i) {
        for (int redirect = 0; redirect <= 1; ++redirect) {
            r = translate(atomics[i], &lse, &emulate, redirect, &code, &count);
            CHECK(contains(code, count, 0x3fff7c00u, 0x085f7c00u) || contains(code, count, 0xbfff0000u, 0x887f0000u));
            CHECK(contains(code, count, 0x3fe07c00u, 0x08007c00u) || contains(code, count, 0xbfe00000u, 0x88200000u));
            CHECK(!contains(code, count, 0x3f200c00u, 0x38200000u)); // no LD<op>, SWP
            CHECK(!contains(code, count, 0x3fa07c00u, 0x08a07c00u)); // no CAS
            CHECK(!contains(code, count, 0xbfa07c00u, 0x08207c00u)); // no CASP
            // Every register borrowed is put back from its saved_x slot.
            CHECK_EQ(contains(code, count, 0xfffffc00u, 0xf9000000u | (28u << 5)),
                     contains(code, count, 0xfffffc00u, 0xf9400000u | (28u << 5)));
            unsigned rn = (atomics[i] >> 5) & 31u; // below 4 GiB, but for sp: add x26, x26, x27
            CHECK_EQ(redirect && rn != 31, contains(code, count, 0xffffffffu, 0x8b1b035au));
            release(&r);
        }
    }
    // An acquire-release atomic loads with acquire and stores with release.
    r = translate(0xf8e183e2, &lse, &emulate, 0, &code, &count); // swpal x1, x2, [sp]
    CHECK(contains(code, count, 0xfffffc1fu, 0xc85ffc00u)); // ldaxr x?, [x26]
    CHECK(contains(code, count, 0xffe0ffffu, 0xc800fc00u | (26u << 5) | 1u)); // stlxr w?, x1, [x26]
    CHECK(contains(code, count, 0xffffffffu, 0x910003fau));                    // mov x26, sp
    release(&r);
    // A min/max saves NZCV around the loop.
    r = translate(0x78214062, &lse, &emulate, 0, &code, &count); // ldsmaxh
    CHECK(contains(code, count, 0xffffffe0u, 0xd53b4200u));
    CHECK(contains(code, count, 0xffffffe0u, 0xd51b4200u));
    release(&r);
    // Where the host has LSE, the instruction runs as it is.
    r = translate(0xf8210062, &lse, &run, 0, &code, &count);
    CHECK_EQ(count, 1);
    CHECK_EQ(code[0], 0xf8210062);
    release(&r);

    // MRS of an ID register reads the model, whatever the policy: x5 = ISAR0 of armv8-crypto-lse.
    r = translate(0xd5380605, &lse, &run, 0, &code, &count); // mrs x5, id_aa64isar0_el1
    CHECK_EQ(code[0], 0xd2800000u | (0x1120u << 5) | 5u);   // movz x5, #0x1120
    CHECK_EQ(code[1], 0xf2a00000u | (0x21u << 5) | 5u);     // movk x5, #0x21, lsl #16
    release(&r);
}

// Regression tests for AArch64 shadow isolation under --cpu host (policy == NULL):
//   1. PAC indirect branches (RETAA/RETAB/BRAAZ/BRABZ/BRAA/BLRAA), ERET, HVC, SMC, and unallowed
//      SYS/MSR/MRS instructions MUST trap with FN_TRAP_ILLEGAL rather than copy verbatim.
//   2. MRS Xt, TPIDRRO_EL0 on Linux guests (darwin_syscalls == 0) MUST read deterministic 0
//      (remapping virtual registers x18/x26..x28) instead of leaking host macOS pthread TSD.
//   3. Allowed EL0 MRS into virtualized x28 (e.g. MRS x28, FPCR) MUST remap x28 via AArch64ThreadState.
static void test_shadow_isolation(void) {
    const uint32_t *code;
    size_t count;
    static const uint32_t must_trap[] = {
        0xd65f0bffu, // retaa
        0xd65f0fffu, // retab
        0xd61f081fu, // braaz x0
        0xd61f0c1fu, // brabz x0
        0xd71f0822u, // braa x1, x2
        0xd73f0822u, // blraa x1, x2
        0xd69f03e0u, // eret
        0xd4000002u, // hvc #0
        0xd4000003u, // smc #0
        0xd51bd060u, // msr tpidrro_el0, x0
        0xd508781cu, // at s1e1r, x28 (unallowed SYS touching x28)
        0xd5381000u, // mrs x0, sctlr_el1
        0xf83fd01cu, // ld64b x28, [x0] (FEAT_LS64 8-reg access)
        0x00000000u, // udf #0 (unallocated op0 space)
    };
    for (size_t i = 0; i < sizeof(must_trap) / sizeof(must_trap[0]); ++i) {
        AArch64TranslateResult r = translate(must_trap[i], NULL, NULL, 0, &code, &count);
        CHECK_EQ(count, 1);
        CHECK_EQ(code[0] & 0xfc000000u, 0x14000000u); // B to trap stub
        const uint32_t *stub = code + (code[0] & 0x03ffffffu);
        CHECK_EQ(stub[0], 0xd2800000u | FN_TRAP_ILLEGAL << 5 | 26u);
        CHECK(!contains(code, r.code_bytes / 4, 0xffffffffu, must_trap[i]));
        release(&r);
    }

    // MRS x5, TPIDRRO_EL0 -> movz x5, #0 (never raw 0xd53bd065!)
    AArch64TranslateResult r = translate(0xd53bd065u, NULL, NULL, 0, &code, &count);
    CHECK_EQ(count, 1);
    CHECK_EQ(code[0], 0xd2800005u);
    CHECK(!contains(code, r.code_bytes / 4, 0xffffffe0u, 0xd53bd060u));
    release(&r);

    // MRS x28, TPIDRRO_EL0 -> writes 0 into virtual x28 slot [x28, #24], never clobbers host x28!
    r = translate(0xd53bd07cu, NULL, NULL, 0, &code, &count);
    CHECK(!contains(code, r.code_bytes / 4, 0xffffffe0u, 0xd53bd060u));
    CHECK(contains(code, count, 0xffffffffu, 0xf9000f9au)); // str x26, [x28, #24]
    release(&r);

    // MRS x28, FPCR -> mrs x9, fpcr; str x9, [x28, #24] (host x28 preserved!)
    r = translate(0xd53b441cu, NULL, NULL, 0, &code, &count);
    CHECK(!contains(code, r.code_bytes / 4, 0xffffffffu, 0xd53b441cu));
    CHECK(contains(code, count, 0xffffffffu, 0xd53b4409u)); // mrs x9, fpcr
    CHECK(contains(code, count, 0xffffffffu, 0xf9000f89u)); // str x9, [x28, #24]
    release(&r);

    // PACIA x28, x0 -> ldr x9, [x28, #24]; pacia x9, x0; str x9, [x28, #24] (RU_RW, not RU_WRITE!)
    r = translate(0xdac1001cu, NULL, NULL, 0, &code, &count);
    CHECK(!contains(code, r.code_bytes / 4, 0xffffffffu, 0xdac1001cu));
    CHECK(contains(code, count, 0xffffffffu, 0xf9400f89u)); // ldr x9, [x28, #24]
    CHECK(contains(code, count, 0xffffffffu, 0xdac10009u)); // pacia x9, x0
    CHECK(contains(code, count, 0xffffffffu, 0xf9000f89u)); // str x9, [x28, #24]
    release(&r);
}

int main(void) {
    test_table();
    test_policy();
    test_ldapr_lowered();
    test_carried();
    test_restore();
    test_translation();
    test_shadow_isolation();
    return check_result();
}
