#ifndef ELF_RUNTIME_CORE_TASK_H
#define ELF_RUNTIME_CORE_TASK_H

// The kernel's process and thread objects (refactor/02-context.md). Every system call runs for
// one KernelTask, and through it for its KernelProcess: the state Linux keeps per thread and per
// process lives here, in core/, not in each worker. Members join as their system calls move into
// core/.
//
// Workers embed a KernelTask in their own thread object, which finds its way back from it, and
// keep one KernelProcess per guest process; a fork child has the copies the host's fork made.

#include "guest.h"
#include "host.h"
#include "signal.h"

struct GuestAbi;

typedef struct KernelProcess {
    GuestMachine machine;
    // The guest architecture's ABI (abi/guest_abi.h) and the host's primitives (core/host.h).
    // Without them, core/ leaves what needs them to the worker's operations: signal delivery,
    // rt_sigreturn, sigaltstack, sigsuspend, pause and rt_sigpending.
    const struct GuestAbi *abi;
    const Host *host;
    // The address space as the kernel sees it. The host owns the mappings behind it and changes
    // both together (HostMem; linux/memory.h, windows/memory.c, macOS's execution memory).
    GuestMemory *memory;
    // Signals (core/sys_signal.h): the dispositions, by signal number minus one; the signals sent
    // to the process rather than one of its threads; and a counter of signals posted, which
    // threads waiting for one watch (HostThread.wait_signal).
    LinuxSigAction actions[64];
    KernelSignalQueue shared_pending;
    _Atomic uint32_t signal_events;
} KernelProcess;

typedef struct KernelTask {
    KernelProcess *process;
    // During a system call, its GuestSyscall.regs: the guest's registers, or NULL.
    struct GuestContext *regs;
    // Signals (core/sys_signal.h): the ones this thread blocks, the ones sent to it, and its
    // alternate stack. A call that runs with a temporary mask (sigsuspend, ppoll) keeps the
    // thread's own in saved_mask until the signals it let in are delivered.
    uint64_t signal_mask;
    KernelSignalQueue pending;
    LinuxStackT altstack;
    uint64_t saved_mask;
    int has_saved_mask;
} KernelTask;

#endif
