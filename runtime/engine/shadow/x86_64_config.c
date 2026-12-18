// The settings of the x86-64 engine (x86_64.h, x86_shadow_configure), which every worker that runs
// it reads the same way, whatever it reads them from: the Linux worker from its RunSpec (--insn-policy,
// --cpu), the Windows x64 worker from its options of the same names.

#include "x86_64.h"

#include "core/util/debug_options.h"

const char *x86_shadow_configure(const char *insn_policy, const char *cpu, X86InsnPolicy *policy,
                                 GuestCpuModel *model) {
    const char *message = x86_insn_policy_parse(insn_policy, policy);
    if (message) return message;
    int baseline = cpu && *cpu ? guest_cpu_baseline_parse(GUEST_X86_64, cpu)
                               : (int)guest_cpu_default_baseline(GUEST_X86_64);
    if (baseline < 0) return "the CPU baseline must be host, x86-64-v1, x86-64-v2, x86-64-v3 or x86-64-v4";
    message = x86_insn_policy_choose_cpu(policy, (GuestCpuBaseline)baseline, model);
    if (message) return message;
    // --debug tsc-hz=HZ reports the guest's TSC at a chosen constant rate (refactor/50-virtual-time.md).
    // Rescaling needs RDTSC/RDTSCP emulated: a native RDTSC cannot be retimed. With them emulated the
    // engine's read_tsc (guest_clock_counter) applies the rate, and the vDSO's fast clocks read the
    // same counter, so every clock the guest sees stays mutually consistent.
    if (debug_option("tsc-hz")) {
        policy->actions[X86_INSN_RDTSC] = X86_INSN_EMULATE;
        policy->actions[X86_INSN_RDTSCP] = X86_INSN_EMULATE;
    }
    return NULL;
}
