#ifndef ELF_RUNTIME_CORE_SYS_TASK_H
#define ELF_RUNTIME_CORE_SYS_TASK_H

// clone, clone3, fork and vfork as one request (refactor/04-kernel.md, 4d): which kind of task the guest
// asks for, with the arguments in one order whatever the architecture's. The flag checks are made
// here once; hosts get only requests they can carry out.

#include "core/task/task.h"
#include "core/types.h"

#include <stdint.h>

enum {
    KERNEL_CSIGNAL = 0xff,
    KERNEL_CLONE_VM = 0x100,
    KERNEL_CLONE_FS = 0x200,
    KERNEL_CLONE_FILES = 0x400,
    KERNEL_CLONE_SIGHAND = 0x800,
    KERNEL_CLONE_PIDFD = 0x1000,
    KERNEL_CLONE_VFORK = 0x4000,
    KERNEL_CLONE_PARENT = 0x8000,
    KERNEL_CLONE_THREAD = 0x10000,
    KERNEL_CLONE_NEWNS = 0x20000,
    KERNEL_CLONE_SYSVSEM = 0x40000,
    KERNEL_CLONE_SETTLS = 0x80000,
    KERNEL_CLONE_PARENT_SETTID = 0x100000,
    KERNEL_CLONE_CHILD_CLEARTID = 0x200000,
    KERNEL_CLONE_DETACHED = 0x400000,
    KERNEL_CLONE_CHILD_SETTID = 0x1000000,
    KERNEL_CLONE_NEWCGROUP = 0x02000000,
    KERNEL_CLONE_NEWUTS = 0x04000000,
    KERNEL_CLONE_NEWIPC = 0x08000000,
    KERNEL_CLONE_NEWUSER = 0x10000000,
    KERNEL_CLONE_NEWPID = 0x20000000,
    KERNEL_CLONE_NEWNET = 0x40000000,
};
#define KERNEL_CLONE_CLEAR_SIGHAND UINT64_C(0x100000000)

// What GUEST_CLONE_THREAD and GUEST_FORK receive, in this order, as their uint64_t args[6];
// `pidfd` is core/'s alone: where CLONE_PIDFD's descriptor goes (core/task/pidfd.h).
typedef struct {
    uint64_t flags, stack, parent_tid, child_tid, tls;
    uint64_t pidfd;
} KernelCloneArgs;

typedef enum {
    // A thread of this process: shares memory and signal handlers; CLONE_FILES
    // and CLONE_FS independently choose whether the other state is shared.
    KERNEL_TASK_THREAD = 1,
    // A new process with a copy of this one's memory and files; with CLONE_VM (only together with
    // CLONE_VFORK) one that shares the parent's memory, the parent waiting, until it calls execve
    // or exits. A host that cannot share gives the child a copy.
    KERNEL_TASK_PROCESS = 2,
} KernelTaskKind;

// The arguments of clone (x86-64 56, AArch64 220) in `raw`, the architecture's order. Returns the
// kind of task, or a negative Linux errno: EINVAL for a combination Linux refuses, and for one
// this kernel does not carry out (a process sharing memory without
// CLONE_VFORK, namespaces), as a Linux kernel configured without it refuses it.
int kernel_clone_decode(GuestMachine machine, const uint64_t raw[6], KernelCloneArgs *out);
// Reads clone3's length-versioned guest structure and normalizes it to the same request. A stack
// must lie below `task_size` (GuestAbi.task_size), as Linux's access_ok checks it.
int kernel_clone3_decode(const GuestMemory *memory, uint64_t task_size, uint64_t address, uint64_t size,
                         KernelCloneArgs *out);
// Check namespace permissions and availability before allocating a child or calling its host.
int kernel_clone_check_namespaces(const KernelTask *task, uint64_t flags);
// Creates a task from a validated request while the caller holds the clone locks.
int64_t kernel_clone_guest(KernelTask *task, KernelCloneArgs request, int kind);

// fork and vfork (x86-64 57 and 58) as clone requests.
KernelCloneArgs kernel_clone_fork(int vfork);

// The KernelTask of a thread `parent` creates: in the parent's process, with what Linux passes on
// to a new thread (the signal mask, the credentials).
void kernel_task_clone(KernelTask *child, const KernelTask *parent, int thread);
// Apply CLONE_FILES and CLONE_FS to an already initialized child thread.
int kernel_task_clone_files(KernelTask *child, const KernelTask *parent, uint64_t flags);
KernelFiles *kernel_task_files(const KernelTask *task);
// A fork of a new host process by `task`, for guest process `child`: Linux gives the child a copy of
// the forking thread's files, which are not its process's when the thread was made without
// CLONE_FILES or CLONE_FS. The parent prepares every description the child's copies of both hold
// (kernel_files_fork_prepare_with; `undo` after a fork that failed), and the child, the forking
// thread now its only one, makes the thread's files the process's (`files`, whose own table is
// `table`): the process's copies go, and with them their holds.
int kernel_task_fork_prepare_files(KernelTask *task, int32_t child, int undo);
void kernel_task_files_become_process(KernelTask *task, KernelFiles *files, GuestFdTable *table);
void kernel_task_publish_mountns(const KernelTask *task);
// Lets go of what `task` holds of its own (its seccomp filters, its transfer buffer), once its
// thread runs no more guest code: it ended, or it was another thread of a parent that forked, which
// the child does not have. The task's memory is the host's to free after.
void kernel_task_release(KernelTask *task);
// Names `task` (KernelTask.comm) `name`, cut to 15 bytes: what /proc/PID/task/TID/comm shows other
// processes (its process table record) and what the host calls its thread (HostThread.named). On
// the thread itself.
void kernel_task_set_comm(KernelTask *task, const char *name);

// The process's thread list (KernelProcess.tasks), which a host that interrupts threads
// (HostThread.interrupt) keeps under the locks of the SIGNAL class: a thread joins once it can be
// interrupted and leaves before it ends, which wakes a kernel_signal_stop_others waiting for it
// (core/task/sys_signal.h). kernel_task_alone makes `task` the only one, as in a fork child.
void kernel_task_link(KernelTask *task);
// The thread's tid is `tid` now (execve, fork, a vfork child and back, a restore): what its system
// calls have to do is looked at again, in its new record (kernel_observe_bind).
void kernel_task_set_tid(KernelTask *task, int32_t tid);
void kernel_task_unlink(KernelTask *task);
void kernel_task_alone(KernelTask *task);

#endif
