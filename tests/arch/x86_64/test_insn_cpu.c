// The instruction policy with a guest CPU model (runtime/arch/x86_64/insn_policy.h,
// runtime/abi/cpu_model.h): a named baseline makes CPUID and XGETBV emulated, and emulation on
// this host's CPU shows the baseline, not the host.

#include "arch/x86_64/insn_policy.h"
#include "check.h"

#include <cpuid.h>
#include <string.h>

// Emulates the instruction of `cls` with rax and rcx as given; returns x86_insn_emulate's result.
static int emulate(const X86InsnPolicy *policy, unsigned cls, uint32_t rax, uint32_t rcx, X86ThreadState *state) {
    memset(state, 0, sizeof(*state));
    state->saved_rax = rax;
    state->saved_rcx = rcx;
    static const X86InsnHost host = {0};
    return x86_insn_emulate(policy, &host, x86_trap_info(cls, 3, 0, X86_TRAP_WIDTH_32), state);
}

// Shows `cpu` on `host`, holding it to its instruction set.
static void set_cpu(X86InsnPolicy *policy, const GuestCpuModel *cpu, const GuestCpuModel *host) {
    GuestIsaPolicy isa;
    guest_isa_policy_init(&isa, cpu, host, &x86_isa_translator);
    x86_insn_policy_set_cpu(policy, cpu, &isa);
}

static void test_classify(void) {
    CHECK_EQ(x86_insn_classify(1, 0x01, 1, 0xd0), X86_INSN_XGETBV);
    CHECK_EQ(x86_insn_classify(1, 0x01, 1, 0xf9), X86_INSN_RDTSCP);
    CHECK_EQ(x86_insn_classify(1, 0x01, 1, 0xd1), -1); // XSETBV
    CHECK_EQ(x86_insn_classify(1, 0xa2, 0, 0), X86_INSN_CPUID);
    X86InsnPolicy policy;
    CHECK(!x86_insn_policy_parse("xgetbv=forbid", &policy));
    CHECK_EQ(policy.actions[X86_INSN_XGETBV], X86_INSN_FORBID);
}

static void test_set_cpu(void) {
    GuestCpuModel host, v1, as_host;
    CHECK_EQ(guest_cpu_host(GUEST_X86_64, &host), 0);
    CHECK(!guest_cpu_model_init(&v1, GUEST_X86_64, GUEST_CPU_X86_64_V1, &host, NULL));
    CHECK(!guest_cpu_model_init(&as_host, GUEST_X86_64, GUEST_CPU_HOST, &host, NULL));
    X86InsnPolicy policy;
    // The host's CPU needs no emulation.
    CHECK(!x86_insn_policy_parse(NULL, &policy));
    set_cpu(&policy, &as_host, &host);
    CHECK(x86_insn_policy_is_default(&policy));
    // A baseline emulates CPUID and XGETBV, and leaves a forbidden one forbidden.
    CHECK(!x86_insn_policy_parse("cpuid=forbid", &policy));
    set_cpu(&policy, &v1, &host);
    CHECK_EQ(policy.actions[X86_INSN_CPUID], X86_INSN_FORBID);
    CHECK_EQ(policy.actions[X86_INSN_XGETBV], X86_INSN_EMULATE);
    CHECK_EQ(policy.actions[X86_INSN_RDTSC], X86_INSN_RUN);
}

static void test_emulate(void) {
    GuestCpuModel host, v2, v3;
    CHECK_EQ(guest_cpu_host(GUEST_X86_64, &host), 0);
    CHECK(!guest_cpu_model_init(&v2, GUEST_X86_64, GUEST_CPU_X86_64_V2, &host, NULL));
    X86InsnPolicy policy;
    X86ThreadState state;
    CHECK(!x86_insn_policy_parse(NULL, &policy));
    set_cpu(&policy, &v2, &host);

    // CPUID 1 on this host, as x86-64-v2 shows it: SSE4.2 but neither AVX nor OSXSAVE.
    CHECK_EQ(emulate(&policy, X86_INSN_CPUID, 1, 0, &state), 0);
    CHECK(state.saved_rcx & 1u << 20);
    CHECK(!(state.saved_rcx & (1u << 27 | 1u << 28)));
    unsigned a, b, c, d;
    __cpuid(1, a, b, c, d);
    CHECK_EQ(state.saved_rax, a); // the signature is the host's
    CHECK_EQ(state.saved_rdx, d & 0x07888111u);
    // A v2 guest has no XGETBV: SIGILL, as on a CPU without OSXSAVE.
    CHECK_EQ(emulate(&policy, X86_INSN_XGETBV, 0, 0, &state), -1);

    // CPUID 7 shows no AVX2 to v2; overrides still apply on top of the baseline.
    CHECK(!x86_insn_policy_parse("cpuid-set=7:0:ebx:0x20", &policy));
    set_cpu(&policy, &v2, &host);
    CHECK_EQ(emulate(&policy, X86_INSN_CPUID, 7, 0, &state), 0);
    CHECK_EQ(state.saved_rbx, 0x21); // and FSGSBASE, which the engine has whatever the host (cpu_model.c)

    if (guest_cpu_model_init(&v3, GUEST_X86_64, GUEST_CPU_X86_64_V3, &host, NULL)) {
        printf("x86-64-v3 tests skipped: the host CPU lacks some of it\n");
        return;
    }
    CHECK(!x86_insn_policy_parse(NULL, &policy));
    set_cpu(&policy, &v3, &host);
    CHECK_EQ(emulate(&policy, X86_INSN_CPUID, 7, 0, &state), 0);
    CHECK(state.saved_rbx & 1u << 5);       // avx2
    CHECK(!(state.saved_rbx & 1u << 16));   // no avx512f, whatever the host has
    CHECK_EQ(emulate(&policy, X86_INSN_XGETBV, 0, 0, &state), 0);
    CHECK_EQ(state.saved_rax, 0x7);
    CHECK_EQ(state.saved_rdx, 0);
    CHECK_EQ(emulate(&policy, X86_INSN_XGETBV, 0, 1, &state), -1);
    CHECK_EQ(emulate(&policy, X86_INSN_XGETBV, 0, 2, &state), -1);
    CHECK_EQ(emulate(&policy, X86_INSN_CPUID, 0xd, 0, &state), 0);
    CHECK_EQ(state.saved_rax, 0x7);
    CHECK(state.saved_rbx >= 2696);
    printf("x86-64-v3 on this host: XSAVE area %llu bytes\n", (unsigned long long)state.saved_rbx);
}

int main(void) {
    test_classify();
    test_set_cpu();
    test_emulate();
    return check_result();
}
