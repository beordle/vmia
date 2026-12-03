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
#include "signal.h"

typedef struct KernelProcess {
    GuestMachine machine;
    // The address space as the kernel sees it. The host owns the mappings behind it and changes
    // both together (HostMem; linux/memory.h, windows/memory.c, macOS's execution memory).
    GuestMemory *memory;
    LinuxSigAction actions[64]; // by signal number minus one (core/sys_signal.h)
} KernelProcess;

typedef struct KernelTask {
    KernelProcess *process;
    uint64_t signal_mask; // the signals this thread blocks (core/sys_signal.h)
} KernelTask;

#endif
