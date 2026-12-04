#ifndef VMIA_DARWIN_SHADOW_X86_64_H
#define VMIA_DARWIN_SHADOW_X86_64_H

#include "engine/shadow/x86_64.h"

typedef struct {
    void *dispatch;
    void *signals;
} DarwinX86ThreadStacks;

const char *darwin_x86_shadow_init(const GuestMemory *memory, const X86InsnPolicy *policy);
const char *darwin_x86_shadow_enter(uint64_t rip, uint64_t rsp);
int darwin_x86_shadow_thread_stacks(X86ThreadState *state, DarwinX86ThreadStacks *stacks);
void darwin_x86_shadow_release_stacks(DarwinX86ThreadStacks *stacks);
_Noreturn void darwin_x86_shadow_run_thread(X86ThreadState *state);
int64_t darwin_x86_arch_prctl(const GuestMemory *memory, uint64_t request, uint64_t argument);

// Signal operations for the Darwin x86-64 worker.
struct Host;
extern const struct Host darwin_x86_signal_host;
_Noreturn void darwin_x86_default_signal(int signal_number);

// The worker owns task state and the lock that guards guest mappings.
void darwin_x86_deliver_signal(X86ThreadState *state, const X86ShadowSignal *signal);
void darwin_x86_lock_memory(void);
void darwin_x86_unlock_memory(void);
void darwin_x86_fault_context(GuestContext *regs, const X86ShadowSignal *signal);

#endif
