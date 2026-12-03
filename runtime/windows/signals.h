#ifndef ELF_RUNTIME_WINDOWS_SIGNALS_H
#define ELF_RUNTIME_WINDOWS_SIGNALS_H

// Signals on Windows: the host primitives of core/host.h for the Windows workers.
//
// Windows has no signals of its own, so every signal a guest gets was sent by a guest: by itself
// (kernel_signal_post, directly), or by another guest process through this process's mailbox, a
// named shared KernelSignalQueue that a thread of the worker drains into the kernel. They are
// delivered when a system call ends (kernel_syscall_exit), or at a safe point of the engine: a
// thread blocked in a call is woken and one running guest code is kicked (windows_thread_interrupt). A default action that ends the process
// ends it with an exit status that says which signal it was (windows_signal_exit_code).

#include "../core/task.h"
#include "../core/waiter.h"

// Gives `process` the Windows host (process->host) and opens its mailbox, named after the
// worker's Windows process id. With the instance's process table (windows/children.h), kill and
// its kin come here with host identities: Windows process ids, and guest tids for threads.
// Signals sent to a thread find it in the registry (windows/threads.h); `block` releases and
// retakes what the worker holds during a system call, around a wait for signals. 0, or -1 when
// the mailbox cannot be made.
int windows_signals_init(KernelProcess *process, const KernelBlockHooks *block);

// Posts a process-directed signal from any host thread: to this process, or to the mailbox of the
// worker with Windows process id `host`. 0 or a negative Linux errno.
void windows_signal_post(const LinuxSignalfdSiginfo *info);
int64_t windows_signal_post_to(int64_t host, const LinuxSignalfdSiginfo *info);

// The exit status of a process a signal ended, which no exit status a guest chooses (0..255) is,
// and back: the signal, or 0 for an ordinary exit.
enum { WINDOWS_SIGNAL_EXIT = 0x4c000000 };
static inline unsigned windows_signal_exit_code(int signal) { return WINDOWS_SIGNAL_EXIT | (unsigned)signal; }
static inline int windows_exit_signal(unsigned code) {
    return (code & ~0x7fu) == WINDOWS_SIGNAL_EXIT ? (int)(code & 0x7f) : 0;
}

#endif
