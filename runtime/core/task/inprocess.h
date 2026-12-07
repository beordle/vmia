#ifndef ELF_RUNTIME_CORE_TASK_INPROCESS_H
#define ELF_RUNTIME_CORE_TASK_INPROCESS_H

// Several guest processes in one host process (refactor/22-single-process.md, section 15): fork
// makes the child in the host process that forks, in an address space of its own (a guest window),
// and a vfork child's execve starts its program in a new one; a guest process other than the one
// the host process was started for (the root) ends alone. The way each is done is Linux's, and
// here, once, for every host: the host and its engine give only what they alone can do, the
// primitives of KernelInprocessOps, which the worker fills from its memory provider (core/mm/mm.h,
// core/mm/guest_window.h), its engine (a space's open, close and fork, a thread's attach) and its
// threads (start one; HostThread.interrupt kicks one). The architecture is the engine's alone: core
// sees no register.
//
// The host keeps a guest process in an object of its own (a worker's WorkerProcess); core reaches
// what it needs of it through KernelInprocessChild.

#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/mm/mm.h"
#include "core/task/process_set.h"
#include "core/task/sys_exec.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

// A guest process as core reaches it, the host's object behind it.
typedef struct {
    KernelProcess *process;
    KernelTask *task;       // its first thread's
    GuestFdTable *files;    // its descriptor table and file state, which core fills
    KernelFiles *kernel_files;
    void *host;             // the host's object
} KernelInprocessChild;

typedef struct KernelInprocessOps {
    // A new guest process for one `creator` (a task of the host process) makes: zeroed but for its
    // KernelProcess's memory and locks (and its futex words, where the host keeps a futex table for
    // each process), an empty address space like the creator's (a window of the same kind), the
    // engine of it open, its first task's storage. 0 or a negative Linux errno.
    int (*process_new)(void *context, KernelTask *creator, KernelInprocessChild *out);
    // The address space of `process` as core/mm/mm.h changes it.
    MmSpace (*space)(void *context, KernelProcess *process);
    // What the address space keeps beside its mappings (the program break) is the child's as the
    // parent's. Optional.
    void (*space_forked)(void *context, KernelInprocessChild *child, KernelProcess *parent);
    // The engine: the child's first thread takes `parent`'s guest state at its fork, with fork
    // returning 0 and `request`'s stack, TLS and clear-tid word, in the child's engine (the stack
    // pointer converted from the parent's window to the child's). 0 or a negative Linux errno.
    int (*thread_fork)(void *context, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request);
    // Loads the program `program` (the host's prepared program, which the child takes over) into the
    // child's empty address space, for its first thread to start (thread_start with `at_program`),
    // with the credentials of the child's first task. 0 or a negative Linux errno.
    int (*load)(void *context, KernelInprocessChild *child, void *program);
    // Starts the child's first thread on a new host thread: at the program `load` loaded, or where
    // thread_fork left it. The thread takes the process's locks before it runs guest code, so it
    // waits while the caller holds them (KERNEL_LOCKS_HOST: the host's own lock, which a host whose
    // guest processes share one, macOS's, has the caller's system call hold). Its host thread's
    // identity, or a negative Linux errno.
    int64_t (*thread_start)(void *context, KernelInprocessChild *child, int at_program);
    // What the host holds of the child goes: its engine space (closed, for another to reuse), its
    // address space, the host's threads it had of its own, its object. Core let go of the rest.
    void (*process_release)(void *context, KernelInprocessChild *child);
} KernelInprocessOps;

typedef struct {
    KernelProcessSet set;
    const KernelInprocessOps *ops;
    void *context;
    int64_t host; // the host's identity of this host process, which the process table routes by
} KernelInprocess;

// The host process runs `root` and, from now on, the fork children of its processes.
void kernel_inprocess_init(KernelInprocess *inprocess, KernelProcess *root, const KernelInprocessOps *ops,
                           void *context, int64_t host);

// Whether `process` ends alone: a guest process of the host process other than the root.
int kernel_inprocess_ends_alone(const KernelInprocess *inprocess, const KernelProcess *process);

// fork without CLONE_VM of `task` (in its system call, holding KSYS_LOCK_ALL), whose calls use
// `host`, for guest process `pid` (kernel_clone_task's): a copy of the caller's process and memory
// with its first thread running. What kernel_clone_task's `create` returns: the host's identity, or
// a negative Linux errno with nothing left.
int64_t kernel_inprocess_fork(KernelInprocess *inprocess, KernelTask *task, const GuestHost *host,
                              const KernelCloneArgs *request, int32_t pid);

// execve of the vfork child `task` runs (core/task/vfork.h), with the program checked (`exec`, and the
// host's prepared `program`): the program starts in a new guest process of the host process, which
// takes the child's pid, state and descriptors. A negative Linux errno before anything changed (the
// caller still has `program`, and the execve fails); else what kernel_vfork_join is to take: the
// host's identity of the new process, or 0 when it could not start past the point of no return and
// ended with SIGSEGV in the process table (kernel_vfork_exit).
int64_t kernel_inprocess_exec(KernelInprocess *inprocess, KernelTask *task, const GuestHost *host,
                              const KernelExec *exec, void *program);

// The last thread of `child`, which ends alone, ended and was let go of: the process leaves the host
// process, its descriptors close, its parent hears of its end with the wait status asked for
// (kernel_process_ending), else `exit_code`'s, and the host lets go of the rest (process_release).
// With no lock held: this takes the process's locks (KERNEL_LOCKS_HOST: the host's own,
// kernel_lock_host) and lets go of them before process_release.
void kernel_inprocess_end(KernelInprocess *inprocess, KernelInprocessChild *child, int exit_code);

// HostProc.end_alone for the host process's processes (kernel_process_end_request).
int kernel_inprocess_end_signal(KernelInprocess *inprocess, KernelProcess *process, int signal);

#endif
