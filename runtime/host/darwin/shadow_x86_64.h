#ifndef VMIA_DARWIN_SHADOW_X86_64_H
#define VMIA_DARWIN_SHADOW_X86_64_H

#include "core/host.h"
#include "engine/shadow/x86_64.h"

typedef struct {
    void *dispatch;
    void *signals;
} DarwinX86ThreadStacks;

const char *darwin_x86_shadow_init(GuestMemory *memory, const X86InsnPolicy *policy, X86ShadowSpace **engine);
const char *darwin_x86_shadow_enter(uint64_t rip, uint64_t rsp);
int darwin_x86_shadow_thread_stacks(X86ThreadState *state, DarwinX86ThreadStacks *stacks);
void darwin_x86_shadow_release_stacks(DarwinX86ThreadStacks *stacks);
_Noreturn void darwin_x86_shadow_run_thread(X86ThreadState *state);
int64_t darwin_x86_arch_prctl(const GuestMemory *memory, uint64_t request, uint64_t argument);

// Signal operations for the Darwin x86-64 worker.
extern const Host darwin_x86_signal_host;
_Noreturn void darwin_x86_default_signal(int signal_number);
int64_t darwin_x86_send_signal(struct KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                              const LinuxSignalfdSiginfo *info);
void darwin_x86_interrupt_thread(struct KernelTask *thread);

// The worker owns task state and the lock that guards guest mappings.
void darwin_x86_debug_stop(KernelTask *task);
int darwin_x86_ptrace_initial_signal(int signal);
void darwin_x86_deliver_signal(X86ThreadState *state, const X86ShadowSignal *signal);
void darwin_x86_lock_memory(void *context);
void darwin_x86_unlock_memory(void *context);
void darwin_x86_fault_context(GuestContext *regs, const X86ShadowSignal *signal);

#endif
