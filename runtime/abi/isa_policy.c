// The guest's instruction set as a contract (isa_policy.h): what every architecture's translator
// shares.

#include "isa_policy.h"

#include <string.h>

void guest_isa_policy_init(GuestIsaPolicy *policy, const GuestCpuModel *guest, const GuestCpuModel *host,
                           const GuestIsaTranslator *translator) {
    memset(policy, 0, sizeof(*policy));
    if (guest->baseline == GUEST_CPU_HOST || guest->machine != translator->machine) return;
    policy->enforced = 1;
    for (size_t i = 0; i < GUEST_CPU_WORDS; ++i) {
        uint64_t have = host ? host->words[i] : ~UINT64_C(0);
        policy->native[i] = guest->words[i] & have;
        policy->emulated[i] = guest->words[i] & ~have & translator->emulated[i];
    }
}

GuestIsaAction guest_isa_action(const GuestIsaPolicy *policy, const GuestIsaRequirement *r) {
    if (!policy || !policy->enforced) return GUEST_ISA_RUN;
    // No encoding needs an emulated feature: the emulated ones are scalar extensions.
    if (!guest_cpu_words_have(policy->native, r->encoding)) return GUEST_ISA_FORBID;
    if (guest_cpu_words_have(policy->native, r->feature)) return GUEST_ISA_RUN;
    if (guest_cpu_words_have(policy->emulated, r->feature)) return r->op ? GUEST_ISA_EMULATE : GUEST_ISA_FORBID;
    return r->legacy ? GUEST_ISA_LEGACY : GUEST_ISA_FORBID; // the guest's CPU lacks it
}

const char *guest_isa_choose(const GuestIsaTranslator *translator, GuestCpuBaseline baseline, GuestCpuModel *cpu,
                             GuestIsaPolicy *policy, GuestCpuModel *host_out) {
    GuestCpuModel host;
    int known = !guest_cpu_host(translator->machine, &host);
    if (host_out) *host_out = host;
    // What the host offers the guest: only what the translator carries (the `host` baseline shows
    // it). A named baseline is checked against all of it.
    GuestCpuModel offered = host;
    for (size_t i = 0; known && i < GUEST_CPU_WORDS; ++i) offered.words[i] &= translator->carried[i];
    const char *message =
        baseline == GUEST_CPU_HOST
            ? guest_cpu_model_init(cpu, translator->machine, baseline, known ? &offered : NULL, NULL)
            : guest_cpu_model_init(cpu, translator->machine, baseline, known ? &host : NULL, translator->emulated);
    if (message) return message;
    guest_isa_policy_init(policy, cpu, known ? &host : NULL, translator);
    return NULL;
}

const char *guest_isa_restore(const GuestCpuModel *recorded, int recorded_enforced, const GuestCpuModel *host,
                              const GuestIsaTranslator *translator, GuestIsaPolicy *policy,
                              GuestCpuShortfall *shortfall) {
    if (shortfall) *shortfall = (GuestCpuShortfall){0};
    if (recorded->machine != translator->machine) return "the CPU model is of another guest architecture";
    if (host) {
        const char *message = guest_cpu_model_check(recorded, host, translator->emulated, shortfall);
        if (message) return message;
    }
    guest_isa_policy_init(policy, recorded, host, translator);
    // A model whose instruction set was not held may have run what it lacks, and one that was
    // held must not start to.
    if (!policy->enforced != !recorded_enforced)
        return recorded_enforced ? "the snapshot's instruction set was enforced, and would not be here"
                                 : "the snapshot's instruction set was not enforced, and would be here";
    return NULL;
}

void guest_isa_policy_hash(const GuestIsaPolicy *policy, Sha256 *hash) {
    sha256_update(hash, &policy->enforced, sizeof(policy->enforced));
    for (size_t i = 0; i < GUEST_CPU_WORDS; ++i) {
        sha256_update(hash, &policy->native[i], sizeof(policy->native[i]));
        sha256_update(hash, &policy->emulated[i], sizeof(policy->emulated[i]));
    }
}
