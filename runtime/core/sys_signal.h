#ifndef ELF_RUNTIME_CORE_SYS_SIGNAL_H
#define ELF_RUNTIME_CORE_SYS_SIGNAL_H

// Signals (refactor/04-kernel.md, 4b): dispositions and masks (rt_sigaction, rt_sigprocmask, the
// mask ppoll, pselect6 and epoll_pwait run with, what execve resets), pending signals, and their
// delivery when a system call ends. The dispositions are the process's (KernelProcess.actions),
// the mask, alternate stack and thread-directed signals the thread's (KernelTask).
//
// Signals come in through kernel_signal_post, which a host signal handler may call. The host
// sends them where the guest's dispositions say (HostProc.route_signal): it carries out default
// actions and ignores itself, and posts the signals the guest catches. They are delivered at the
// end of a system call (kernel_syscall_exit), where the engine hands core/ the guest's registers:
// the call is restarted or fails with EINTR, and a frame for each handler goes on the guest's
// stack (GuestAbi.signal_frame_push), which rt_sigreturn takes off again.
//
// Callers serialize all but kernel_signal_post with the rest of the process's state (the process
// lock).

#include "task.h"

typedef struct GuestContext GuestContext;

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

// execve: handled signals go back to their default action; ignored ones stay ignored. The
// thread's alternate stack is gone with the old program.
void kernel_signal_on_exec(KernelTask *task);
// fork, in the child: nothing is pending in a new process.
void kernel_signal_on_fork(KernelTask *task);
// Tells the host the guest's disposition of every signal (HostProc.route_signal), as after the
// host's own were lost or changed: at the start, or when a vfork child gave its parent's back.
void kernel_signal_route_all(KernelProcess *process);

// Makes signal info->ssi_signo pending for `task`, or for the process when `task` is NULL, and
// wakes the threads waiting for signals. Async-signal-safe: the host's signal handlers call it.
void kernel_signal_post(KernelProcess *process, KernelTask *task, const LinuxSignalfdSiginfo *info);
// The signals pending for the thread (its own and the process's) that it does not block.
uint64_t kernel_signal_deliverable(const KernelTask *task);

// The end of system call `number`, which returned `result`, in the registers the engine handed
// over (task->regs; nothing happens without them): the result in its register, the call
// restarted or made to fail with EINTR where a signal interrupted it, and the deliverable
// signals delivered: default actions carried out by the host, handlers entered. The host calls
// it last, once its own part of the call is done.
void kernel_syscall_exit(KernelTask *task, uint64_t number, int64_t result);

// rt_sigreturn: the registers as the signal frame at the stack pointer saved them, with the mask
// and alternate stack it saved. Returns what the interrupted code's result register held.
int64_t kernel_sigreturn(KernelTask *task);
// sigaltstack(ss, old_ss).
int64_t kernel_sigaltstack(KernelTask *task, uint64_t ss, uint64_t old_ss);
// rt_sigsuspend(mask, sigsetsize): waits with `mask` until a signal is deliverable.
int64_t kernel_sigsuspend(KernelTask *task, uint64_t mask, uint64_t sigsetsize);
// pause: waits with the thread's own mask.
int64_t kernel_pause(KernelTask *task);
// rt_sigpending(set, sigsetsize).
int64_t kernel_sigpending(KernelTask *task, uint64_t set, uint64_t sigsetsize);

#endif
