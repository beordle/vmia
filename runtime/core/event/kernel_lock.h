#ifndef ELF_RUNTIME_CORE_KERNEL_LOCK_H
#define ELF_RUNTIME_CORE_KERNEL_LOCK_H

// The process's locks, and which of them a system call holds (refactor/02-context.md 2.8).
//
// Which lock a system call needs is Linux semantics, so core/ decides it: every system call the
// dispatcher (core/syscall.c) runs has a lock class in core/syscall_table.c, and the dispatcher
// takes the locks of that class before it runs the call. The task records what it took; the
// worker ends the call with kernel_lock_release, which lets go of exactly that. A call that
// sleeps lets go of the same record through kernel_block_begin and takes it back through
// kernel_block_end (kernel_block_hooks, for the core/ code that takes KernelBlockHooks), so a
// sleep can never release a lock that was not taken, nor keep one that was.
//
// Hosts provide only the primitives (core/host_sync.h). The order in which the locks are taken
// is the hierarchy of core/event/waiter.h: big (level 1), then mm (level 2), then files (level 4).

#include <stdint.h>

#include "core/host_sync.h"
#include "core/event/waiter.h"

struct KernelTask;
struct KernelProcess;

// What a system call needs to hold while it runs. The class says what the call touches, not
// which lock covers it: KernelLocks.mode turns a class into locks.
typedef enum {
    KSYS_LOCK_NONE,     // nothing shared: ids, constants, sched_yield, exit
    KSYS_LOCK_MM_READ,  // reads or writes guest memory; the address space must not change
    KSYS_LOCK_MM_WRITE, // changes the address space (mprotect, munmap, brk, mremap, madvise)
    KSYS_LOCK_FD,       // guest memory, and the descriptor table, mount table, cwd or umask
    KSYS_LOCK_SIGNAL,   // guest memory, and the signal dispositions (rt_sigaction, delivery)
    KSYS_LOCK_ALL,      // the whole process: fork, clone, execve, mmap of a file
} KernelLockClass;

typedef enum {
    // The host takes its own locks around system calls; the dispatcher takes none and
    // kernel_block_begin releases nothing. A zeroed KernelProcess is in this mode, which is how
    // the workers that have not adopted KernelLocks yet run (Windows ARM64, macOS).
    KERNEL_LOCKS_HOST,
    // Every class takes `big`: one system call runs at a time (the Linux worker; macOS's single
    // process lock once it adopts this). `mm` is then for code that reads guest memory without
    // `big`, such as an engine translating guest code: the host's mapping code takes it for
    // writing around each change to the address space.
    KERNEL_LOCKS_COARSE,
    // Classes take `mm` (read for MM_READ, FD and SIGNAL; write for MM_WRITE and ALL) and
    // `files` (FD, SIGNAL and ALL), each held for the whole call (the Windows x64 worker). The
    // host's mapping code takes no lock of its own: the dispatcher holds `mm` for writing.
    KERNEL_LOCKS_FINE,
} KernelLocksMode;

typedef struct KernelLocks {
    KernelLocksMode mode;
    KernelMutex big;   // level 1 of core/event/waiter.h
    KernelRwLock mm;   // level 2: the address space
    KernelMutex files; // level 4: the descriptor and mount tables, cwd, umask, dispositions
    // KERNEL_LOCKS_HOST: the host's own process lock, which its threads hold around every system
    // call, as the hooks that let go of it and take it back (the ones it hands core/ objects that
    // sleep). Optional; with it, a worker thread that runs no system call (a snapshot's control
    // thread, kernel_snapshot_take) holds it as a tracked lock (kernel_lock_host).
    const KernelBlockHooks *host;
} KernelLocks;

// The locks a task holds, as KernelTask.locks_held records them.
enum {
    KERNEL_HELD_BIG = 1u << 0,
    KERNEL_HELD_MM_READ = 1u << 1,
    KERNEL_HELD_MM_WRITE = 1u << 2,
    KERNEL_HELD_FILES = 1u << 3,
    KERNEL_HELD_HOST = 1u << 4, // KernelLocks.host, at level 1 like `big`
};

// Initializes the locks of a process in `mode`, before any of its threads runs.
void kernel_locks_init(KernelLocks *locks, KernelLocksMode mode);

// In the child of a host fork, on the thread that forked: makes the process's locks new, since
// one that another thread of the parent held (an engine reading guest code under mm) would stay
// held in the child for good, and takes again the ones `task` held.
void kernel_locks_after_fork(struct KernelTask *task);

// Takes the locks of `cls` that `task` does not hold yet and records them. A task may add to
// what it holds (a system call that delivers a signal adds SIGNAL) as long as the new locks come
// after the held ones in the hierarchy; anything else, such as making a held read lock a write
// lock, is a bug and ends the process with a message.
void kernel_lock_acquire(struct KernelTask *task, KernelLockClass cls);

// In KERNEL_LOCKS_HOST mode with KernelLocks.host, for a thread outside the host's system calls
// that must hold what they hold (the control thread that freezes the process): takes the host's
// lock and records it, so that kernel_block_begin lets go of it while the thread sleeps and
// kernel_lock_release releases it. Does nothing in the other modes, or when `task` holds a lock
// already; the dispatcher never takes it (the host takes it itself around a system call).
void kernel_lock_host(struct KernelTask *task);

// Lets go of every lock `task` holds, in reverse order, and clears the record. Not between
// kernel_block_begin and kernel_block_end.
void kernel_lock_release(struct KernelTask *task);

// Around a sleep: kernel_block_begin lets go of the locks `task` holds and remembers them;
// kernel_block_end takes the same locks back in order. The engine hears of both while the locks
// are held (ExecHooks.host_block and host_unblock, core/task/exec_hooks.h). The pairs may nest, and
// only the outermost pair releases and retakes. With a NULL task, or one that holds nothing,
// they release nothing, so they are safe outside system calls (a worker setting up its process).
// The outermost pair also tells the process table that the thread sleeps, then that it runs
// (kernel_task_sleeping: S and R in /proc): a call begins only once its checks that could end it
// at once are done, so that a signal sent to a thread seen sleeping interrupts its wait.
void kernel_block_begin(struct KernelTask *task);
void kernel_block_end(struct KernelTask *task);

// The same for the task whose system call this host thread runs (kernel_current), for hooks
// that take no argument (GuestSockets.unlock and .lock).
void kernel_block_begin_current(void);
void kernel_block_end_current(void);

// KernelBlockHooks that call kernel_block_begin and kernel_block_end on kernel_current: what a
// worker that adopted KernelLocks hands every core/ object that may sleep.
extern const KernelBlockHooks kernel_block_hooks;

#endif
