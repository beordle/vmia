#ifndef ELF_RUNTIME_CORE_SYS_SIGNAL_H
#define ELF_RUNTIME_CORE_SYS_SIGNAL_H

// Signal dispositions and masks (refactor/04-kernel.md, 4b): rt_sigaction and rt_sigprocmask,
// the mask ppoll, pselect6 and epoll_pwait run with, and what execve resets. The dispositions
// are the process's (KernelProcess.actions), the mask the thread's (KernelTask.signal_mask).
// Callers serialize these with the rest of the process's state (the process lock).

#include "task.h"

enum {
    KERNEL_SIG_DFL = 0,
    KERNEL_SIG_IGN = 1,
    KERNEL_SIGKILL = 9,
    KERNEL_SIGSTOP = 19,
};

// What no mask can block: SIGKILL and SIGSTOP.
#define KERNEL_SIGNAL_UNBLOCKABLE ((UINT64_C(1) << (KERNEL_SIGKILL - 1)) | (UINT64_C(1) << (KERNEL_SIGSTOP - 1)))

// rt_sigaction(signal, act, oldact, sigsetsize), the pointers guest addresses.
int64_t kernel_sigaction(KernelTask *task, uint64_t signal, uint64_t act, uint64_t oldact, uint64_t sigsetsize);
// rt_sigprocmask(how, set, oldset, sigsetsize).
int64_t kernel_sigprocmask(KernelTask *task, uint64_t how, uint64_t set, uint64_t oldset, uint64_t sigsetsize);

// Sets the thread's mask, leaving out what cannot be blocked; returns the one it replaces.
uint64_t kernel_signal_swap_mask(KernelTask *task, uint64_t mask);

// The disposition of `signal` (1..64).
static inline LinuxSigAction *kernel_signal_action(KernelProcess *process, int signal) {
    return &process->actions[signal - 1];
}

// execve: handled signals go back to their default action; ignored ones stay ignored.
void kernel_signal_on_exec(KernelProcess *process);

#endif
