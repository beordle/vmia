#ifndef ELF_RUNTIME_WINDOWS_SIGNALS_H
#define ELF_RUNTIME_WINDOWS_SIGNALS_H

// Signals on Windows: the host primitives of core/host.h for the Windows workers.
//
// Windows has no signals of its own, so every signal a guest gets was sent by a guest: by itself
// (kernel_signal_post, directly), or by another guest process through this process's mailbox, a
// named shared KernelSignalQueue that a thread of the worker drains into the kernel. They are
// delivered when a system call ends (kernel_syscall_exit); a thread running guest code or
// blocked in a host call notices them at its next one. A default action that ends the process
// ends it with an exit status that says which signal it was (windows_signal_exit_code).

#include "../core/task.h"
#include "../core/waiter.h"

typedef struct {
    // The thread of this process with guest tid `tid`, or NULL. Called with no worker lock held.
    KernelTask *(*find_thread)(int32_t tid);
    // Releases and retakes what the worker holds during a system call, around a wait for signals.
    KernelBlockHooks block;
} WindowsSignalWorker;

// Gives `process` the Windows host (process->host) and opens its mailbox, named after
// process->pid. 0, or -1 when the mailbox cannot be made.
int windows_signals_init(KernelProcess *process, const WindowsSignalWorker *worker);

// The exit status of a process a signal ended, which no exit status a guest chooses (0..255) is,
// and back: the signal, or 0 for an ordinary exit.
enum { WINDOWS_SIGNAL_EXIT = 0x4c000000 };
static inline unsigned windows_signal_exit_code(int signal) { return WINDOWS_SIGNAL_EXIT | (unsigned)signal; }
static inline int windows_exit_signal(unsigned code) {
    return (code & ~0x7fu) == WINDOWS_SIGNAL_EXIT ? (int)(code & 0x7f) : 0;
}

#endif
