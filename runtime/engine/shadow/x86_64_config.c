// The settings of the x86-64 engine (x86_64.h, x86_shadow_configure), which every worker that runs
// it reads the same way, whatever it reads them from: the Linux worker from ELFRUN_ENGINE,
// ELFRUN_INSN_POLICY and ELFRUN_CPU, the Windows x64 worker from its options (--engine,
// --insn-policy, --cpu).

#include "x86_64.h"

#include <string.h>

const char *x86_shadow_configure(const char *engine, const char *insn_policy, const char *cpu, X86ShadowMode *mode,
                                 X86InsnPolicy *policy, GuestCpuModel *model) {
    if (!engine || !*engine || !strcmp(engine, "aot")) *mode = X86_SHADOW_AHEAD_OF_TIME;
    else if (!strcmp(engine, "aot-wait")) *mode = X86_SHADOW_AHEAD_OF_TIME_WAIT;
    else if (!strcmp(engine, "shadow")) *mode = X86_SHADOW_ON_DEMAND;
    else return "the engine must be aot, aot-wait or shadow";
    const char *message = x86_insn_policy_parse(insn_policy, policy);
    if (message) return message;
    int baseline = cpu && *cpu ? guest_cpu_baseline_parse(GUEST_X86_64, cpu)
                               : (int)guest_cpu_default_baseline(GUEST_X86_64);
    if (baseline < 0) return "the CPU baseline must be host, x86-64-v1, x86-64-v2, x86-64-v3 or x86-64-v4";
    return x86_insn_policy_choose_cpu(policy, (GuestCpuBaseline)baseline, model);
}
