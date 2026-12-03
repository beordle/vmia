#ifndef ELF_RUNTIME_CORE_VFORK_H
#define ELF_RUNTIME_CORE_VFORK_H

// vfork (clone with CLONE_VM and CLONE_VFORK) where no two processes share memory, as no two
// workers do: the child runs first inside its parent, on the calling thread and in the same
// memory, while that thread waits, as on Linux: what it writes before execve, such as
// posix_spawn's error, is the parent's to see. When the child calls execve or exits, the host makes
// it a process of its own, which goes on from there, each host its way; then the thread is the
// parent again, its clone returning the child's pid. The child has its own pid and tid from the
// start (core/sys_process.h, kernel_clone_task). A vfork child may vfork in turn.
//
// As on Linux, only the calling thread is the child's meanwhile. kernel_vfork_split gives the child
// a KernelProcess of its own, which the calling task moves to: its pid, its dispositions, its
// pending signals, its thread list (the calling task alone), with a descriptor table and file
// state (working directory, umask) of its own that the host keeps beside it (a copy of the
// parent's). The parent's other threads go on as the parent, with the parent's pid, descriptors
// and dispositions; the calling task leaves the parent's thread list until kernel_vfork_join.
// The two processes share memory and with it the parent's locks (KernelProcess.shared_locks). A
// signal for the child reaches the calling thread (the process table records it as a vfork child
// on that host thread: KERNEL_PID_VFORK, HOST_SIGNAL_VFORK); one for the parent that the host
// gives that thread is the parent's, passed on to one of its other threads. While any thread runs
// a vfork child, the host catches every signal (neither process's ignored set is the host
// process's), and an execve of another thread, or a snapshot's freeze, waits for the child to be
// done (KernelProcess.vfork_children).
//
// The Windows x64 worker still has the older form, in which the child takes over its parent's
// process while it runs (kernel_vfork_start, kernel_vfork_finish, kernel_vfork_forget): what the
// parent must find as it left it (registers, signal mask and dispositions, descriptors) is saved
// and given back, and the parent's other threads see the child's identity meanwhile.

#include "fd_table.h"
#include "task.h"

// Whether `process` is a vfork child that runs on a thread of its parent now (kernel_vfork_split),
// or, in the older form, runs one.
int kernel_vfork_active(const KernelProcess *process);

// The calling thread's clone(CLONE_VM | CLONE_VFORK), with the locks of KSYS_LOCK_ALL held: the
// task moves to `child`, zeroed storage the host keeps until kernel_vfork_join, which becomes the
// child's process with a copy of the parent's dispositions and nothing pending. Its registers,
// signal mask and credentials are saved for the parent, with `host`, the host's own state, which
// kernel_vfork_join hands back. The thread goes on as the child: its stack and TLS are the
// caller's to set, and so are the child's descriptor table and file state. 0 or -ENOMEM.
int kernel_vfork_split(KernelTask *task, KernelProcess *child, void *host);

// The child became a process (or failed to), with the locks of KSYS_LOCK_ALL held: the task is the
// parent's thread again, with its tid, registers, mask and credentials, and its process is the
// parent's. *result is the host's identity of the new process, or a negative errno, and becomes
// what the parent's clone returns: the child's pid, or the error. Returns `host` of
// kernel_vfork_split; the child's process storage is the caller's again (it holds nothing).
void *kernel_vfork_join(KernelTask *task, int64_t *result);

// In the host process that a vfork child became (the only thread left is the calling task): `own`,
// the host process's KernelProcess, which its first program started with, takes over the child's
// state and the task moves back to it; the parents in the chain are not this process's.
// `release` gets each one's host state and process storage, the child's own last.
void kernel_vfork_become(KernelTask *task, KernelProcess *own, void (*release)(void *host, KernelProcess *process));

// The process whose thread a vfork child runs on (kernel_vfork_split), or NULL.
KernelProcess *kernel_vfork_parent(const KernelProcess *process);

// The older form, in which the child takes over its parent's process (the Windows x64 worker).
// kernel_vfork_start saves the parent's state, with `host`, the host's own, which
// kernel_vfork_finish hands back. The thread goes on as the child: its stack and TLS are the
// caller's to set. 0 or -ENOMEM.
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
