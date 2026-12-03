#ifndef ELF_RUNTIME_CORE_VFORK_H
#define ELF_RUNTIME_CORE_VFORK_H

// vfork (clone with CLONE_VM and CLONE_VFORK) where no two processes share memory, as no two
// workers do: the child runs first inside its parent, on the calling thread and in the same
// memory, while the parent waits, as on Linux: what it writes before execve, such as
// posix_spawn's error, is the parent's to see. What the parent must find as it left it is kept
// here: its registers, signal mask and dispositions, file descriptors, and what the host keeps of
// its own (TLS, working directory...). When the child calls execve or exits, the host makes it a
// process of its own, which goes on from there, each host its way; then the thread is the parent
// again (kernel_vfork_finish), its clone returning the child's pid. The child has its own pid and
// tid from the start (core/sys_process.h, kernel_clone_task); the parent's come back with the
// rest. A vfork child may vfork in turn.

#include "fd_table.h"
#include "task.h"

// Whether `process` runs a vfork child now.
int kernel_vfork_active(const KernelProcess *process);

// The calling thread's clone(CLONE_VM | CLONE_VFORK): saves the parent's state, with `host`,
// the host's own, which kernel_vfork_finish hands back. The thread goes on as the child: its
// stack and TLS are the caller's to set. 0 or -ENOMEM.
int kernel_vfork_start(KernelTask *task, GuestFdTable *files, void *host);

// The child became a process (or failed to): the thread is the parent again, with its ids,
// registers, mask, dispositions and descriptors (`files`), and the caller puts back the host state
// it gets. *result is the host's identity of the new process, or a negative errno, and becomes
// what the parent's clone returns: the child's pid, or the error.
void *kernel_vfork_finish(KernelTask *task, GuestFdTable *files, int64_t *result);

// In the new process that a vfork child became: the parents waiting in the old one are not this
// one's. `release` frees each one's host state.
void kernel_vfork_forget(KernelProcess *process, void (*release)(void *host));

#endif
