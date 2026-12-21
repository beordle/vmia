// The guest's instruction set as the translator enforces it (runtime/arch/x86_64/insn_isa.h): what
// each instruction needs, what a guest of each baseline may run, and the code the translator
// emits for an instruction the guest's CPU lacks (a trap the engine turns into SIGILL at the
// instruction, with the guest's registers as they were before it), for one only the host lacks
// (a MOV of its operand, then the engine's emulation, which must give what the CPU gives) and for
// LZCNT and TZCNT on a CPU without them (BSR and BSF, as such a CPU runs them).

#include "block_harness.h"
#include "arch/x86_64/insn_policy.h"

#include <cpuid.h>

static GuestIsaRequirement requirement_of(const unsigned char *insn, size_t len) {
    X86Decoded d;
    CHECK_EQ(x86_decode_as(insn, len, &d, X86_DECODE_AS_AMD), 0); // XOP's, as an AMD CPU has it
    CHECK_EQ(d.len, len);
    return x86_isa_requirement(&d);
}

#define CHECK_NEEDS(feature_, encoding_, insn)                       \
    do {                                                             \
        GuestIsaRequirement r_ = requirement_of(insn);                 \
        CHECK_EQ(r_.feature, feature_);                              \
        CHECK_EQ(r_.encoding, encoding_);                            \
    } while (0)

enum { NONE = GUEST_CPU_FEATURE_NONE };

static void test_requirements(void) {
    // Legacy SSE and the scalar extensions, by mandatory prefix.
    CHECK_NEEDS(NONE, NONE, BYTES(0x66, 0x0f, 0xfe, 0xc1));                    // paddd (SSE2)
    CHECK_NEEDS(GUEST_X86_SSE3, NONE, BYTES(0xf2, 0x0f, 0x7c, 0xc1));          // haddps
    CHECK_NEEDS(GUEST_X86_SSE3, NONE, BYTES(0xdf, 0x0f));                      // fisttp [rdi]
    CHECK_NEEDS(GUEST_X86_SSSE3, NONE, BYTES(0x66, 0x0f, 0x38, 0x00, 0xc1));   // pshufb
    CHECK_NEEDS(GUEST_X86_SSSE3, NONE, BYTES(0x66, 0x0f, 0x3a, 0x0f, 0xc1, 4)); // palignr
    CHECK_NEEDS(GUEST_X86_SSE4_1, NONE, BYTES(0x66, 0x0f, 0x38, 0x17, 0xc1));  // ptest
    CHECK_NEEDS(GUEST_X86_SSE4_2, NONE, BYTES(0x66, 0x0f, 0x3a, 0x61, 0xc1, 0)); // pcmpestri
    CHECK_NEEDS(GUEST_X86_SSE4_2, NONE, BYTES(0xf2, 0x0f, 0x38, 0xf1, 0xc1));  // crc32 eax, ecx
    CHECK_NEEDS(GUEST_X86_SSE4_2, NONE, BYTES(0x66, 0xf2, 0x0f, 0x38, 0xf1, 0xc1)); // crc32 eax, cx
    CHECK_NEEDS(GUEST_X86_MOVBE, NONE, BYTES(0x0f, 0x38, 0xf0, 0x07));         // movbe eax, [rdi]
    CHECK_NEEDS(GUEST_X86_MOVBE, NONE, BYTES(0x66, 0x0f, 0x38, 0xf1, 0x07));   // movbe [rdi], ax
    CHECK_NEEDS(GUEST_X86_POPCNT, NONE, BYTES(0xf3, 0x0f, 0xb8, 0xc1));
    CHECK_NEEDS(NONE, NONE, BYTES(0x0f, 0xbd, 0xc1));                          // bsr
    CHECK_NEEDS(GUEST_X86_LZCNT, NONE, BYTES(0xf3, 0x0f, 0xbd, 0xc1));
    CHECK_NEEDS(GUEST_X86_BMI1, NONE, BYTES(0xf3, 0x48, 0x0f, 0xbc, 0xc1));    // tzcnt rax, rcx
    CHECK(requirement_of(BYTES(0xf3, 0x0f, 0xbc, 0xc1)).legacy);
    CHECK_EQ(requirement_of(BYTES(0xf3, 0x0f, 0xb8, 0xc1)).op, X86_ISA_OP_POPCNT);
    CHECK_NEEDS(GUEST_X86_ADX, NONE, BYTES(0x66, 0x0f, 0x38, 0xf6, 0xc1));     // adcx
    CHECK_NEEDS(GUEST_X86_CX16, NONE, BYTES(0x48, 0x0f, 0xc7, 0x0f));          // cmpxchg16b [rdi]
    CHECK_NEEDS(NONE, NONE, BYTES(0x0f, 0xc7, 0x0f));                          // cmpxchg8b [rdi]
    CHECK_NEEDS(GUEST_X86_LAHF_LM, NONE, BYTES(0x9f));
    CHECK_NEEDS(GUEST_X86_AES, NONE, BYTES(0x66, 0x0f, 0x38, 0xdc, 0xc1));     // aesenc
    CHECK_NEEDS(GUEST_X86_PCLMULQDQ, NONE, BYTES(0x66, 0x0f, 0x3a, 0x44, 0xc1, 0));
    CHECK_NEEDS(GUEST_X86_SHA, NONE, BYTES(0x0f, 0x38, 0xcb, 0xc1));           // sha256rnds2
    CHECK_NEEDS(GUEST_X86_XSAVE, NONE, BYTES(0x0f, 0xae, 0x27));               // xsave [rdi]
    CHECK_NEEDS(GUEST_X86_XSAVEC, NONE, BYTES(0x0f, 0xc7, 0x27));              // xsavec [rdi]
    CHECK_NEEDS(GUEST_X86_RDRAND, NONE, BYTES(0x0f, 0xc7, 0xf0));
    CHECK_NEEDS(GUEST_X86_RDPID, NONE, BYTES(0xf3, 0x0f, 0xc7, 0xf8));
    CHECK_NEEDS(GUEST_X86_RTM, NONE, BYTES(0xc7, 0xf8, 0, 0, 0, 0));           // xbegin
    CHECK_NEEDS(GUEST_X86_FSGSBASE, NONE, BYTES(0xf3, 0x48, 0x0f, 0xae, 0xd0)); // wrfsbase rax
    CHECK_NEEDS(NONE, NONE, BYTES(0x0f, 0xae, 0xf0));                          // mfence
    // VEX: AVX, and AVX2 for the 256-bit integer operations; the scalar BMI ones need no AVX.
    CHECK_NEEDS(NONE, GUEST_X86_AVX, BYTES(0xc5, 0xf9, 0xfe, 0xc1));           // vpaddd xmm
    CHECK_NEEDS(GUEST_X86_AVX2, GUEST_X86_AVX, BYTES(0xc5, 0xfd, 0xfe, 0xc1)); // vpaddd ymm
    CHECK_NEEDS(NONE, GUEST_X86_AVX, BYTES(0xc5, 0xfc, 0x58, 0xc1));           // vaddps ymm
    CHECK_NEEDS(NONE, GUEST_X86_AVX, BYTES(0xc5, 0xfe, 0x6f, 0x07));           // vmovdqu ymm, [rdi]
    CHECK_NEEDS(GUEST_X86_AVX2, GUEST_X86_AVX, BYTES(0xc4, 0xe2, 0x7d, 0x00, 0xc1)); // vpshufb ymm
    CHECK_NEEDS(GUEST_X86_AVX2, GUEST_X86_AVX, BYTES(0xc4, 0xe3, 0xfd, 0x00, 0xc1, 0)); // vpermq
    CHECK_NEEDS(GUEST_X86_FMA, GUEST_X86_AVX, BYTES(0xc4, 0xe2, 0x71, 0xb8, 0xc2)); // vfmadd231ps
    CHECK_NEEDS(GUEST_X86_F16C, GUEST_X86_AVX, BYTES(0xc4, 0xe2, 0x79, 0x13, 0xc1)); // vcvtph2ps
    CHECK_NEEDS(GUEST_X86_AES, GUEST_X86_AVX, BYTES(0xc4, 0xe2, 0x71, 0xdc, 0xc2)); // vaesenc xmm
    CHECK_NEEDS(GUEST_X86_VAES, GUEST_X86_AVX, BYTES(0xc4, 0xe2, 0x75, 0xdc, 0xc2)); // vaesenc ymm
    CHECK_NEEDS(GUEST_X86_BMI2, NONE, BYTES(0xc4, 0xe2, 0xf9, 0xf7, 0xc1));     // shlx rax, rcx, rax
    CHECK_NEEDS(GUEST_X86_BMI1, NONE, BYTES(0xc4, 0xe2, 0x78, 0xf2, 0xc1));     // andn eax, eax, ecx
    CHECK_NEEDS(GUEST_X86_BMI2, NONE, BYTES(0xc4, 0xe3, 0x7b, 0xf0, 0xc1, 3));  // rorx eax, ecx, 3
    CHECK_NEEDS(GUEST_X86_AVX_VNNI, GUEST_X86_AVX, BYTES(0xc4, 0xe2, 0x71, 0x50, 0xc2)); // {vex} vpdpbusd
    CHECK_NEEDS(GUEST_X86_AMX_TILE, NONE, BYTES(0xc4, 0xe2, 0x78, 0x49, 0x07)); // ldtilecfg [rdi]
    CHECK_NEEDS(GUEST_X86_AVX512F, GUEST_X86_AVX, BYTES(0xc5, 0xf8, 0x92, 0xc8)); // kmovw k1, eax
    // EVEX: AVX512F, and the subsets x86-64-v4 does not have.
    CHECK_NEEDS(NONE, GUEST_X86_AVX512F, BYTES(0x62, 0xf1, 0x75, 0x48, 0xfe, 0xc2)); // vpaddd zmm
    CHECK_NEEDS(GUEST_X86_AVX512VNNI, GUEST_X86_AVX512F, BYTES(0x62, 0xf2, 0x75, 0x48, 0x50, 0xc2));
    CHECK_NEEDS(GUEST_X86_AVX512FP16, GUEST_X86_AVX512F, BYTES(0x62, 0xf5, 0x74, 0x48, 0x58, 0xc2)); // vaddph
    CHECK_NEEDS(GUEST_X86_AVX512VBMI, GUEST_X86_AVX512F, BYTES(0x62, 0xf2, 0x75, 0x48, 0x8d, 0xc2)); // vpermb
    CHECK_NEEDS(NONE, GUEST_X86_AVX512F, BYTES(0x62, 0xf2, 0xf5, 0x48, 0x8d, 0xc2)); // vpermw (BW)
    CHECK_NEEDS(GUEST_X86_AVX512IFMA, GUEST_X86_AVX512F, BYTES(0x62, 0xf2, 0xf5, 0x48, 0xb4, 0xc2));
    CHECK_NEEDS(GUEST_X86_AVX512VPOPCNTDQ, GUEST_X86_AVX512F, BYTES(0x62, 0xf2, 0x7d, 0x48, 0x55, 0xc1));
    CHECK_NEEDS(GUEST_X86_GFNI, GUEST_X86_AVX512F, BYTES(0x62, 0xf2, 0x75, 0x48, 0xcf, 0xc2));
    CHECK_NEEDS(GUEST_X86_VPCLMULQDQ, GUEST_X86_AVX512F, BYTES(0x62, 0xf3, 0x75, 0x48, 0x44, 0xc2, 0));
    CHECK_NEEDS(GUEST_X86_AVX512BF16, GUEST_X86_AVX512F, BYTES(0x62, 0xf2, 0x76, 0x48, 0x52, 0xc2)); // vdpbf16ps
    // XOP and its kin.
    CHECK_NEEDS(GUEST_X86_XOP, NONE, BYTES(0x8f, 0xe8, 0x78, 0xc0, 0xca, 0xc3)); // vprotb
}

// A model of `baseline` on a made-up host with every feature (or the host's own model).
static GuestCpuModel model(GuestCpuBaseline baseline) {
    GuestCpuModel host, out;
    CHECK_EQ(guest_cpu_host(GUEST_X86_64, &host), 0);
    if (baseline == GUEST_CPU_HOST) {
        CHECK(!guest_cpu_model_init(&out, GUEST_X86_64, baseline, &host, NULL));
    } else {
        CHECK(!guest_cpu_model_init(&out, GUEST_X86_64, baseline, NULL, NULL));
    }
    return out;
}

static GuestIsaAction action_of(const GuestIsaPolicy *policy, const unsigned char *insn, size_t len) {
    GuestIsaRequirement r = requirement_of(insn, len);
    return guest_isa_action(policy, &r);
}

static void test_actions(void) {
    GuestCpuModel v1 = model(GUEST_CPU_X86_64_V1), v2 = model(GUEST_CPU_X86_64_V2), v3 = model(GUEST_CPU_X86_64_V3),
                  v4 = model(GUEST_CPU_X86_64_V4), host = model(GUEST_CPU_HOST);
    GuestIsaPolicy p1, p2, p3, p4, ph;
    guest_isa_policy_init(&p1, &v1, NULL, &x86_isa_translator);
    guest_isa_policy_init(&p2, &v2, NULL, &x86_isa_translator);
    guest_isa_policy_init(&p3, &v3, NULL, &x86_isa_translator);
    guest_isa_policy_init(&p4, &v4, NULL, &x86_isa_translator);
    guest_isa_policy_init(&ph, &host, &host, &x86_isa_translator);
    CHECK(!ph.enforced);
    CHECK(p2.enforced);
    // The host baseline runs everything as it is.
    CHECK_EQ(action_of(&ph, BYTES(0x62, 0xf5, 0x74, 0x48, 0x58, 0xc2)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(NULL, BYTES(0xc5, 0xfd, 0xfe, 0xc1)), GUEST_ISA_RUN);
    // v1: SSE2 but not SSE3; POPCNT is SIGILL; LZCNT is BSR.
    CHECK_EQ(action_of(&p1, BYTES(0x66, 0x0f, 0xfe, 0xc1)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p1, BYTES(0x66, 0x0f, 0x38, 0x00, 0xc1)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p1, BYTES(0xf3, 0x0f, 0xb8, 0xc1)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p1, BYTES(0x48, 0x0f, 0xc7, 0x0f)), GUEST_ISA_FORBID);
    // v2: SSE4.2, POPCNT, CMPXCHG16B, but no VEX at all, no MOVBE, BMI.
    CHECK_EQ(action_of(&p2, BYTES(0xf3, 0x0f, 0xb8, 0xc1)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p2, BYTES(0x66, 0x0f, 0x3a, 0x61, 0xc1, 0)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p2, BYTES(0xc5, 0xf9, 0xfe, 0xc1)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p2, BYTES(0xc4, 0xe2, 0xf9, 0xf7, 0xc1)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p2, BYTES(0x0f, 0x38, 0xf0, 0x07)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p2, BYTES(0xf3, 0x0f, 0xbd, 0xc1)), GUEST_ISA_LEGACY);
    CHECK_EQ(action_of(&p2, BYTES(0xf3, 0x0f, 0xbc, 0xc1)), GUEST_ISA_LEGACY);
    CHECK_EQ(action_of(&p2, BYTES(0x0f, 0xae, 0x27)), GUEST_ISA_FORBID); // xsave: no XSAVE in v2
    // v3: AVX2, BMI, FMA, MOVBE, LZCNT; no AVX-512, no AES or SHA, no RDTSCP or RDRAND.
    CHECK_EQ(action_of(&p3, BYTES(0xc5, 0xfd, 0xfe, 0xc1)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p3, BYTES(0xc4, 0xe2, 0xf9, 0xf7, 0xc1)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p3, BYTES(0xf3, 0x0f, 0xbd, 0xc1)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p3, BYTES(0x0f, 0xae, 0x27)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p3, BYTES(0x0f, 0xc7, 0x27)), GUEST_ISA_FORBID); // xsavec
    CHECK_EQ(action_of(&p3, BYTES(0x62, 0xf1, 0x75, 0x48, 0xfe, 0xc2)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p3, BYTES(0xc5, 0xf8, 0x92, 0xc8)), GUEST_ISA_FORBID); // kmovw
    CHECK_EQ(action_of(&p3, BYTES(0x66, 0x0f, 0x38, 0xdc, 0xc1)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p3, BYTES(0x0f, 0x01, 0xf9)), GUEST_ISA_FORBID);  // rdtscp
    CHECK_EQ(action_of(&p3, BYTES(0x0f, 0xc7, 0xf0)), GUEST_ISA_FORBID);  // rdrand
    // v4: AVX-512 F, CD, BW, DQ, VL, and nothing past them.
    CHECK_EQ(action_of(&p4, BYTES(0x62, 0xf1, 0x75, 0x48, 0xfe, 0xc2)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p4, BYTES(0x62, 0xf2, 0xf5, 0x48, 0x8d, 0xc2)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p4, BYTES(0xc5, 0xf8, 0x92, 0xc8)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p4, BYTES(0x62, 0xf2, 0x75, 0x48, 0x50, 0xc2)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p4, BYTES(0x62, 0xf5, 0x74, 0x48, 0x58, 0xc2)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p4, BYTES(0x62, 0xf2, 0x75, 0x48, 0x8d, 0xc2)), GUEST_ISA_FORBID);
    CHECK_EQ(action_of(&p4, BYTES(0xc4, 0xe2, 0x78, 0x49, 0x07)), GUEST_ISA_FORBID);
    // A v3 guest on a host without LZCNT and POPCNT: those are emulated, AVX2 still runs.
    GuestCpuModel old = host;
    old.words[GUEST_X86_LZCNT / 64] &= ~(UINT64_C(1) << GUEST_X86_LZCNT % 64);
    old.words[GUEST_X86_POPCNT / 64] &= ~(UINT64_C(1) << GUEST_X86_POPCNT % 64);
    GuestIsaPolicy p3_old;
    guest_isa_policy_init(&p3_old, &v3, &old, &x86_isa_translator);
    CHECK_EQ(action_of(&p3_old, BYTES(0xf3, 0x0f, 0xbd, 0xc1)), GUEST_ISA_EMULATE);
    CHECK_EQ(action_of(&p3_old, BYTES(0xf3, 0x0f, 0xb8, 0xc1)), GUEST_ISA_EMULATE);
    CHECK_EQ(action_of(&p3_old, BYTES(0xf3, 0x0f, 0xbc, 0xc1)), GUEST_ISA_RUN);
    CHECK_EQ(action_of(&p3_old, BYTES(0xc5, 0xfd, 0xfe, 0xc1)), GUEST_ISA_RUN);
    // and a v2 guest there: POPCNT emulated, LZCNT still BSR as on any v2 CPU.
    GuestIsaPolicy p2_old;
    guest_isa_policy_init(&p2_old, &v2, &old, &x86_isa_translator);
    CHECK_EQ(action_of(&p2_old, BYTES(0xf3, 0x0f, 0xb8, 0xc1)), GUEST_ISA_EMULATE);
    CHECK_EQ(action_of(&p2_old, BYTES(0xf3, 0x0f, 0xbd, 0xc1)), GUEST_ISA_LEGACY);
}

static uint64_t trap_info(void) { return state.scratch[3]; }

// Translates `insns` under `policy` and runs them, expecting the block to leave at the trap for
// the instruction at `offset`, the guest's registers as the instructions before it left them.
// Returns the trap's info.
static uint64_t run_to_trap(const GuestIsaPolicy *policy, const unsigned char *insns, size_t len, size_t offset) {
    test_isa = policy;
    X86TranslateResult result;
    unsigned char *entry = translate(insns, len, GUEST_RIP, &result);
    test_isa = NULL;
    CHECK(entry != NULL);
    if (!entry) return 0;
    CHECK_EQ(result.guest_bytes, len);
    free(result.code);
    test_entry = (uintptr_t)entry;
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "%s:%d: the translation faulted\n", __FILE__, __LINE__);
        ++check_failures;
        return 0;
    }
    test_run_block();
    CHECK_EQ(test_exit_rip, GUEST_RIP + offset);
    return trap_info();
}

// The guest's registers at the trap, as the engine's thread state holds them.
static void state_from_exit(X86ThreadState *out, uint64_t rflags) {
    memset(out, 0, sizeof(*out));
    memcpy(&out->saved_rax, test_regs_out.gpr, sizeof(test_regs_out.gpr));
    out->saved_rflags = rflags;
}

// A v2 guest's AVX2 vpaddd, BMI2 shlx, EVEX vpaddd and MOVBE; a v3 guest's EVEX vpaddd: each
// ends the block in a trap at the instruction, after `mov eax, 5` ran, which the engine turns
// into SIGILL (x86_insn_emulate fails). The same bytes under the host baseline are the
// instructions themselves.
static void check_forbidden(const GuestIsaPolicy *policy, const unsigned char *insn, size_t len, int host_has) {
    unsigned char insns[32] = {0xb8, 5, 0, 0, 0}; // mov eax, 5
    memcpy(insns + 5, insn, len);
    reset();
    uint64_t info = run_to_trap(policy, insns, 5 + len, 5);
    CHECK_EQ(x86_trap_class(info), X86_TRAP_ISA_MISSING);
    CHECK_EQ(x86_trap_length(info), len);
    CHECK_EQ(test_regs_out.gpr[RAX], 5);
    check_others_kept(1u << RAX);
    X86InsnPolicy insn_policy = {.isa = *policy};
    X86ThreadState trapped;
    state_from_exit(&trapped, 0x202);
    static const X86InsnHost no_host = {0};
    CHECK_EQ(x86_insn_emulate(&insn_policy, &no_host, info, &trapped), -1);

    // Not enforced: copied as they are, and run when this host has them.
    X86TranslateResult result;
    unsigned char *entry = translate(insns, 5 + len, GUEST_RIP, &result);
    CHECK(entry && result.guest_bytes == 5 + len && !memcmp(entry, insns, 5 + len));
    free(result.code);
    if (entry && host_has) {
        reset();
        test_regs_in.gpr[RDI] = (uint64_t)(uintptr_t)fs_area;
        test_entry = (uintptr_t)entry;
        if (!sigsetjmp(fault_env, 1)) {
            test_run_block();
            CHECK_EQ(test_exit_rip, GUEST_RIP + 5 + len);
        } else {
            fprintf(stderr, "%s:%d: the host could not run it\n", __FILE__, __LINE__);
            ++check_failures;
        }
    }
}

static void test_forbidden(void) {
    GuestCpuModel v2 = model(GUEST_CPU_X86_64_V2), v3 = model(GUEST_CPU_X86_64_V3);
    GuestIsaPolicy p2, p3;
    guest_isa_policy_init(&p2, &v2, NULL, &x86_isa_translator);
    guest_isa_policy_init(&p3, &v3, NULL, &x86_isa_translator);
    check_forbidden(&p2, BYTES(0xc5, 0xfd, 0xfe, 0xc1), __builtin_cpu_supports("avx2"));                    // vpaddd ymm0, ymm0, ymm1
    check_forbidden(&p2, BYTES(0xc4, 0xe2, 0xf1, 0xf7, 0xc2), __builtin_cpu_supports("bmi2"));              // shlx rax, rdx, rcx
    check_forbidden(&p2, BYTES(0x62, 0xf1, 0x75, 0x48, 0xfe, 0xc2), __builtin_cpu_supports("avx512f"));     // vpaddd zmm0, zmm1, zmm2
    check_forbidden(&p2, BYTES(0x0f, 0x38, 0xf0, 0x0f), __builtin_cpu_supports("movbe"));                   // movbe ecx, [rdi]
    check_forbidden(&p3, BYTES(0x62, 0xf1, 0x75, 0x48, 0xfe, 0xc2), __builtin_cpu_supports("avx512f"));
    check_forbidden(&p3, BYTES(0x62, 0xf2, 0x75, 0x48, 0x50, 0xc2), __builtin_cpu_supports("avx512vnni")); // vpdpbusd zmm
}

// LZCNT and TZCNT on a v2 guest: BSR and BSF, whatever the host has.
static void test_legacy(void) {
    GuestCpuModel v2 = model(GUEST_CPU_X86_64_V2);
    GuestIsaPolicy p2;
    guest_isa_policy_init(&p2, &v2, NULL, &x86_isa_translator);
    test_isa = &p2;
    reset();
    test_regs_in.gpr[RCX] = 0x00f0;
    test_regs_in.gpr[RDX] = 0x00f0;
    // lzcnt rax, rcx; tzcnt rbx, rdx
    if (translate_and_run(BYTES(0xf3, 0x48, 0x0f, 0xbd, 0xc1, 0xf3, 0x48, 0x0f, 0xbc, 0xda), GUEST_RIP,
                          BYTES(0x48, 0x0f, 0xbd, 0xc1, 0x48, 0x0f, 0xbc, 0xda), 1)) {
        CHECK_EQ(test_regs_out.gpr[RAX], 7); // bsr: the highest set bit
        CHECK_EQ(test_regs_out.gpr[RBX], 4); // bsf: the lowest
        check_others_kept(1u << RAX | 1u << RBX);
    }
    test_isa = NULL;
}

// What the CPU computes for `insn` (popcnt or lzcnt, 16, 32 or 64 bits wide, from rcx into rax),
// with RFLAGS: rax starts as `rax`.
#define NATIVE(insn, value, rax_in, out_rax, out_flags)                                                       \
    __asm__ volatile("push %[f]\n\tpopfq\n\t" insn "\n\tpushfq\n\tpop %[f]"                                  \
                     : "=a"(out_rax), [f] "=r"(out_flags)                                                    \
                     : "0"(rax_in), "c"(value), "1"((uint64_t)0x8d7)                                         \
                     : "cc")

enum { STATUS_FLAGS = 0x8d5, CF_ZF = 0x41 };

// Emulates the instruction at GUEST_RIP (its operand in rcx, or at [rdi + 8], or fs:[rbx]) on a
// v3 guest whose host lacks POPCNT and LZCNT, and compares rax and the flags with the CPU's own.
static void check_emulated(const GuestIsaPolicy *policy, const unsigned char *insn, size_t len, const unsigned char *mov,
                           size_t mov_len, uint64_t value, uint64_t native_rax, uint64_t native_flags, uint64_t compared) {
    reset();
    test_regs_in.gpr[RAX] = 0x1122334455667788ull;
    test_regs_in.gpr[RCX] = value;
    test_regs_in.gpr[RDI] = (uint64_t)(uintptr_t)fs_area;
    memcpy(fs_area + 8, &value, 8);
    memcpy(fs_area, &value, 8);
    test_regs_in.gpr[RBX] = 0;
    test_isa = policy;
    X86TranslateResult result;
    unsigned char *entry = translate(insn, len, GUEST_RIP, &result);
    test_isa = NULL;
    CHECK(entry != NULL);
    if (!entry) return;
    CHECK(!mov || contains(&result, mov, mov_len)); // the operand loaded by a mov, then the trap
    free(result.code);
    test_entry = (uintptr_t)entry;
    if (sigsetjmp(fault_env, 1)) {
        fprintf(stderr, "%s:%d: the translation faulted\n", __FILE__, __LINE__);
        ++check_failures;
        return;
    }
    test_run_block();
    CHECK_EQ(test_exit_rip, GUEST_RIP);
    uint64_t info = trap_info();
    CHECK_EQ(x86_trap_class(info), X86_TRAP_ISA_EMULATE);
    CHECK_EQ(x86_trap_length(info), len);
    X86InsnPolicy insn_policy = {.isa = *policy};
    X86ThreadState trapped;
    state_from_exit(&trapped, 0x8d7 | 0x202);
    static const X86InsnHost no_host = {0};
    CHECK_EQ(x86_insn_emulate(&insn_policy, &no_host, info, &trapped), 0);
    CHECK_EQ(trapped.saved_rax, native_rax);
    CHECK_EQ(trapped.saved_rflags & compared, native_flags & compared);
    CHECK_EQ(trapped.saved_rcx, value);
}

static void test_emulated(void) {
    if (!__builtin_cpu_supports("popcnt") || !__builtin_cpu_supports("abm")) {
        printf("emulation comparisons skipped: the host CPU lacks POPCNT or LZCNT\n");
        return;
    }
    GuestCpuModel v3 = model(GUEST_CPU_X86_64_V3), old = model(GUEST_CPU_HOST);
    old.words[GUEST_X86_LZCNT / 64] &= ~(UINT64_C(1) << GUEST_X86_LZCNT % 64);
    old.words[GUEST_X86_POPCNT / 64] &= ~(UINT64_C(1) << GUEST_X86_POPCNT % 64);
    GuestIsaPolicy policy;
    guest_isa_policy_init(&policy, &v3, &old, &x86_isa_translator);
    static const uint64_t values[] = {0, 1, 0x80, 0xffff, 0x8000, 0x12345678, 0x80000000u, 0xffffffffu,
                                      0x100000000ull, 0x8000000000000000ull, ~0ull, 0x00ff00ff00ff00ffull};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        uint64_t v = values[i], rax_in = 0x1122334455667788ull, rax, flags;
        NATIVE("popcnt %%rcx, %%rax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0xf3, 0x48, 0x0f, 0xb8, 0xc1), BYTES(0x48, 0x8b, 0xc1), v, rax, flags, STATUS_FLAGS);
        NATIVE("popcnt %%ecx, %%eax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0xf3, 0x0f, 0xb8, 0xc1), BYTES(0x8b, 0xc1), v, rax, flags, STATUS_FLAGS);
        NATIVE("popcnt %%cx, %%ax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0x66, 0xf3, 0x0f, 0xb8, 0xc1), BYTES(0x66, 0x8b, 0xc1), v, rax, flags, STATUS_FLAGS);
        NATIVE("lzcnt %%rcx, %%rax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0xf3, 0x48, 0x0f, 0xbd, 0xc1), BYTES(0x48, 0x8b, 0xc1), v, rax, flags, CF_ZF);
        NATIVE("lzcnt %%ecx, %%eax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0xf3, 0x0f, 0xbd, 0xc1), BYTES(0x8b, 0xc1), v, rax, flags, CF_ZF);
        NATIVE("lzcnt %%cx, %%ax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0x66, 0xf3, 0x0f, 0xbd, 0xc1), BYTES(0x66, 0x8b, 0xc1), v, rax, flags, CF_ZF);
        // Memory operands: [rdi + 8], and fs:[rbx], which the fs rewrite addresses.
        NATIVE("popcnt %%rcx, %%rax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0xf3, 0x48, 0x0f, 0xb8, 0x47, 0x08), BYTES(0x48, 0x8b, 0x47, 0x08), v, rax, flags,
                       STATUS_FLAGS);
        NATIVE("lzcnt %%rcx, %%rax", v, rax_in, rax, flags);
        check_emulated(&policy, BYTES(0x64, 0xf3, 0x48, 0x0f, 0xbd, 0x03), NULL, 0, v, rax, flags, CF_ZF);
    }
}

int main(void) {
    if (harness_init(NULL)) return 1;
    test_requirements();
    test_actions();
    test_forbidden();
    test_legacy();
    test_emulated();
    return check_result();
}
