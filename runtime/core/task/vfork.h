#ifndef ELF_RUNTIME_CORE_VFORK_H
#define ELF_RUNTIME_CORE_VFORK_H

// vfork (clone with CLONE_VM and CLONE_VFORK) where no two processes share memory, as no two
// workers do: the child runs first inside its parent, on the calling thread and in the same
// memory, while that thread waits, as on Linux: what it writes before execve, such as
// posix_spawn's error, is the parent's to see. When the child calls execve or exits, the host makes
// it a process of its own, which goes on from there, each host its way; then the thread is the
// parent again, its clone returning the child's pid. The child has its own pid and tid from the
// start (core/task/sys_process.h, kernel_clone_task). A vfork child may vfork in turn.
//
// As on Linux, only the calling thread is the child's meanwhile. kernel_vfork_start gives the child
// a process of its own (KernelVforkChild), which the calling task moves to: its pid, its
// dispositions, its pending signals, its thread list (the calling task alone), and a descriptor
// table and file state (working directory, umask) of its own, copies of the parent's. The
// parent's other threads go on as the parent, with the parent's pid, descriptors and
// dispositions; the calling task leaves the parent's thread list until kernel_vfork_join. The two
// processes share memory and with it the parent's locks (KernelProcess.shared_locks).
//
// Signals. The child is a process its parent's host process runs (KernelProcess.vfork_first): one
// queued for it in the process table reaches it there (kernel_signal_receive), and so does one for
// the calling thread as the parent's, which waits for the thread to be back. The signals pending
// for the calling thread itself when it vforks stay the parent's, with those sent to that thread
// of the parent while the child runs
// (kernel_vfork_thread_pending): the child starts with nothing pending, as on Linux, and the
// thread finds them again once it is back. While any thread runs a vfork child, the host catches
// every signal (neither process's ignored set is the host process's), and an execve of another
// thread, or a snapshot's freeze, waits for the child to be done (KernelProcess.vfork_children).
//
// A signal whose default action ends the child ends the child alone, as on Linux: it stays
// pending until the thread delivers it (kernel_syscall_exit, kernel_signal_deliver,
// kernel_signal_fault), which then marks the child killed (kernel_vfork_killed) and takes nothing
// more. The host then ends the child with that signal, as it would an exit, and joins it.
//
// The host's part, with the locks of KSYS_LOCK_ALL held, and with whatever the host posts to the
// calling thread's own signal queue from other threads or its signal handlers kept out while
// kernel_vfork_start and kernel_vfork_join move the thread (Linux: the thread blocks the host's
// signals; Windows: the thread registry's lock):
//   kernel_vfork_start                     the child starts
//   kernel_vfork_child (process)           the child's descriptors, file state, GuestHost and
//                                          sockets, for the calls the thread makes as the child
//   kernel_vfork_exit, or a host process   the child ends: in the table alone, or as a host
//   of its own (execve, exit, a signal)    process of its own that the host made
//   kernel_vfork_join                      the thread is the parent again
//   kernel_vfork_release                   what the child held goes

#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/net/socket.h"
#include "core/task/task.h"

// What a vfork child has of its own while it runs on its parent's thread. The host keeps the
// storage (it may embed it in a structure of its own) from kernel_vfork_start until
// kernel_vfork_release says it is done with it.
typedef struct KernelVforkChild {
    KernelProcess process; // first: a task's process is this while it runs the child
    GuestFdTable files;
    KernelFiles kernel_files; // the mount table, working directory and umask over `files`
    GuestSockets sockets;     // the parent's, over the child's descriptors and file state
    GuestHost host;           // likewise
} KernelVforkChild;

// Whether `process` is a vfork child that runs on a thread of its parent now.
int kernel_vfork_active(const KernelProcess *process);

// The vfork child `process` is (kernel_vfork_start), or NULL.
KernelVforkChild *kernel_vfork_child(const KernelProcess *process);

// What the calls of `process` use: a vfork child's GuestHost and GuestSockets, over its own
// descriptors and file state, or the host process's own, `own`.
const GuestHost *kernel_vfork_host(const KernelProcess *process, const GuestHost *own);
const GuestSockets *kernel_vfork_sockets(const KernelProcess *process, const GuestSockets *own);

// The process whose thread the vfork child `process` runs on, or NULL.
KernelProcess *kernel_vfork_parent(const KernelProcess *process);
// The tid the thread that runs vfork child `process` has as its parent's thread, 0 for a process
// that is no vfork child.
int32_t kernel_vfork_parent_tid(const KernelProcess *process);

// The calling thread's clone(CLONE_VM | CLONE_VFORK): the task moves to `child`, zeroed storage,
// which becomes the child's process with its own pending queue and dispositions copied or shared
// according to `flags`,
// and its file state, with `host` and `sockets` over it. CLONE_FILES borrows the parent's FD
// table for the lifetime of the synchronous child. The registers, signal mask
// and credentials of the thread are saved for the parent, with `saved`, the host's own state,
// which kernel_vfork_join hands back. The thread goes on as the child: its stack and TLS are the
// caller's to set. 0 or -ENOMEM, with nothing left to release.
int kernel_vfork_start(KernelTask *task, KernelVforkChild *child, const GuestHost *host, const GuestSockets *sockets,
                       uint64_t flags, void *saved);
// Give a child its own FD slots before exec closes FD_CLOEXEC descriptors, or while installing
// its file state after a native fork. Returns the previously shared table, if any, for rollback
// when exec handoff preparation fails. The descriptions keep their existing identity.
GuestFdTable *kernel_vfork_unshare_files(KernelVforkChild *child);
void kernel_vfork_rejoin_files(KernelVforkChild *child, GuestFdTable *shared);

// The signal whose default action ended the child `process` (core/task/sys_signal.c delivers it), 0
// while it runs.
int kernel_vfork_killed(const KernelProcess *process);
// Ends the child `process` with `signal`: called as the thread delivers it.
void kernel_vfork_kill(KernelProcess *process, int signal);

// The child ends with wait status `status` (its exit code shifted left by 8, or the signal that
// killed it), in the table alone, a host process of its own being of no use to it: its
// descriptors close, then its parent is told, as Linux's exit does it. kernel_vfork_join follows.
void kernel_vfork_exit(KernelTask *task, int32_t status);

// The child became a process (or failed to, or ended: kernel_vfork_exit): the task is the parent's
// thread again, with its tid, registers, mask, credentials and pending signals, and its process is
// the parent's. *result is the host's identity of the new process, or a negative errno, and
// becomes what the parent's clone returns: the child's pid, or the error (the pid after
// kernel_vfork_exit, whatever *result is). Returns `saved` of kernel_vfork_start. The child is the
// caller's to release (kernel_vfork_release).
void *kernel_vfork_join(KernelTask *task, int64_t *result);

// Lets go of what the child `child` holds, its descriptors last (they may be signalfds on its
// process). Returns 1 when its storage is the host's again, 0 when a signalfd still names it.
int kernel_vfork_release(KernelVforkChild *child);
// Discard another thread's copied child in a native fork.
int kernel_vfork_abandon(KernelVforkChild *child);

// In the host process that a vfork child became (the only thread left is the calling task): `own`,
// the host process's KernelProcess, which its first program started with, takes over the child's
// state and the task moves back to it; the parents in the chain are not this process's. The
// child's descriptors and file state are the host's to move first. `release` gets each child of
// the chain with its saved state, the child's own last, to release (kernel_vfork_release).
void kernel_vfork_become(KernelTask *task, KernelProcess *own, void (*release)(void *saved, KernelVforkChild *child));

// Where a thread-directed signal for `process` is to wait when it arrives at `task`: the task's
// own queue when it runs `process`; the queue kept for `process` while the task runs a vfork
// child of it (or of a child of it), which kernel_vfork_join gives back; NULL when the task is
// none of `process`'s.
KernelSignalQueue *kernel_vfork_thread_pending(KernelTask *task, const KernelProcess *process);
// The mask of this thread as part of the signal's target process.
uint64_t kernel_vfork_thread_mask(const KernelTask *task, const KernelProcess *process);

#endif
