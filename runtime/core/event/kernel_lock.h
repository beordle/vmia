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
// is the hierarchy of core/event/waiter.h: the host's own lock (level 1, KERNEL_LOCKS_HOST only),
// then mm (level 2), then files (level 4), then signals.

#include <stdint.h>

#include "core/host_sync.h"
#include "core/event/waiter.h"

struct KernelTask;
struct KernelProcess;

// What a system call needs to hold while it runs. The class says what the call touches, not
// which lock covers it: KernelLocks.mode turns a class into locks.
typedef enum {
    KSYS_LOCK_NONE,     // nothing shared: ids, constants, sched_yield, exit; futex, whose word what
                        // reads it takes a lock for (core/syscall_table.c)
    KSYS_LOCK_MM_READ,  // reads or writes guest memory; the address space must not change
    KSYS_LOCK_MM_WRITE, // changes the address space (mprotect, munmap, brk, mremap, madvise)
    KSYS_LOCK_FD,       // guest memory, and the descriptor table, mount table, cwd or umask
    KSYS_LOCK_SIGNAL,   // guest memory, and the signal dispositions and thread list (rt_sigaction,
                        // delivery)
    KSYS_LOCK_ALL,      // the whole process: fork, clone, execve, mmap of a file
    // Guest memory, and the mount table, cwd, umask and descriptor table as they are: a call that
    // resolves a path or looks at an open file without changing what the process's file state
    // names (stat, open, getdents, getcwd), which runs beside others of its class. What it
    // changes has locks of its own: a descriptor it adds takes the table's (GuestFdTable.lock),
    // a directory's position its open file's (guest_file_position_lock), the caches theirs. A
    // call of this class that finds what it may not do so (the mount namespace changed since
    // the process last took it in, a file system its path leads into or an open file that is not
    // KernelFsOps.concurrent or KernelFileOps.concurrent, core/fd/files.h, kernel_files_may_use)
    // returns KERNEL_RESTART_EXCLUSIVE before it changed anything: the dispatcher runs it again as
    // KSYS_LOCK_FD. A file system that is not concurrent costs only the calls that reach it.
    KSYS_LOCK_PATH,
    // Guest memory, and an open file the call takes a reference to (guest_fd_use, Linux's fdget)
    // and uses without changing what a descriptor names: read, write, lseek, their vector and
    // positioned forms, and the socket calls that move data or look at the socket. Holds what
    // KSYS_LOCK_PATH holds and runs beside the calls of both classes, threads of a process each
    // on its own file or on one; the file keeps its state under locks of its own
    // (KernelFileOps.concurrent). Unlike a path call it resolves no path, so the mount table may
    // be anything; a file that is not concurrent sends it back with KERNEL_RESTART_EXCLUSIVE.
    KSYS_LOCK_FILE,
} KernelLockClass;

// What a KSYS_LOCK_PATH or KSYS_LOCK_FILE call returns to be run again as KSYS_LOCK_FD (no Linux
// errno is so large).
enum { KERNEL_RESTART_EXCLUSIVE = -0x7fff };

typedef enum {
    // The host takes its own locks around system calls; the dispatcher takes none and
    // kernel_block_begin releases nothing. A zeroed KernelProcess is in this mode, which is how
    // the workers that have not adopted KernelLocks yet run (Windows ARM64, macOS).
    KERNEL_LOCKS_HOST,
    // Classes take, each for the whole call (the Linux x86-64 and Windows x64 workers):
    //   mm       read for MM_READ and SIGNAL; write for MM_WRITE and ALL
    //   files    read for PATH and FILE; write for FD, MM_WRITE and ALL
    //   signals  SIGNAL and ALL
    // `files` stands in for the read side of `mm`: everything that changes the address space
    // holds it for writing too, so a call that holds `files` either way finds the address space
    // as it is without taking `mm` (KERNEL_HELD_MEMORY). A path call then costs one lock, as the
    // single process lock did, not two: two atomic operations fewer for each stat. Which calls
    // exclude which is the same as with `mm` taken too.
    // The host's mapping code takes no lock of its own: the dispatcher holds `mm` for writing.
    KERNEL_LOCKS_FINE,
} KernelLocksMode;

typedef struct KernelLocks {
    KernelLocksMode mode;
    KernelRwLock mm;      // level 2 of core/event/waiter.h: the address space
    KernelRwLock files;   // level 4: the mount table, cwd, umask, and the descriptor table's
                          // contents (what a descriptor names; GuestFdTable.lock adds one)
    KernelMutex signals;  // after files: the signal dispositions and the thread list
    // KERNEL_LOCKS_HOST: the host's own process lock, which its threads hold around every system
    // call, as the hooks that let go of it and take it back (the ones it hands core/ objects that
    // sleep). Optional; with it, a worker thread that runs no system call (a snapshot's control
    // thread, kernel_snapshot_take) holds it as a tracked lock (kernel_lock_host).
    const KernelBlockHooks *host;
} KernelLocks;

// The locks a task holds, as KernelTask.locks_held records them.
enum {
    KERNEL_HELD_MM_READ = 1u << 1,
    KERNEL_HELD_MM_WRITE = 1u << 2,
    KERNEL_HELD_FILES = 1u << 3, // for writing
    KERNEL_HELD_HOST = 1u << 4,  // KernelLocks.host, at level 1
    KERNEL_HELD_FILES_READ = 1u << 5,
    KERNEL_HELD_SIGNALS = 1u << 6,
    // Any of these keeps the address space as it is (KERNEL_LOCKS_FINE: whatever changes it holds
    // `files` for writing too): a thread that holds one reads guest memory without taking `mm`.
    KERNEL_HELD_MEMORY = KERNEL_HELD_MM_READ | KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES | KERNEL_HELD_FILES_READ,
};

// Whether the task's system call holds the descriptor table and mount table only for reading
// (KSYS_LOCK_PATH, KSYS_LOCK_FILE): what it may not change, it hands back with
// KERNEL_RESTART_EXCLUSIVE.
int kernel_lock_files_shared(const struct KernelTask *task);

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

// For a call that needs more than it holds where the order forbids taking the rest now (a write
// lock of what it holds for reading): lets go of what `task` holds and takes the locks of `cls`,
// returning what it held, which kernel_lock_narrow takes back. What the locks kept may change
// between the two. Nothing is let go of when `task` holds what `cls` needs already. Not between
// kernel_block_begin and kernel_block_end.
unsigned kernel_lock_widen(struct KernelTask *task, KernelLockClass cls);
void kernel_lock_narrow(struct KernelTask *task, unsigned held);

// Lets go of every lock `task` holds, in reverse order, and clears the record. Not between
// kernel_block_begin and kernel_block_end.
void kernel_lock_release(struct KernelTask *task);

// The locks a task holds, taken off it so that its record can go while they are still held: a
// host lets go of a thread that ended under the locks a fork takes, its record last, and only then
// of the locks (kernel_lock_drop). Not between kernel_block_begin and kernel_block_end.
typedef struct {
    KernelLocks *locks;
    unsigned held;
} KernelLockHold;
KernelLockHold kernel_lock_take_off(struct KernelTask *task);
// Lets go of them, in reverse order, as kernel_lock_release would have.
void kernel_lock_drop(KernelLockHold hold);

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

// The sleep of a system call that parked (core/event/park.h), outside any object's hooks: the
// dispatcher has let go of the locks it took, and in KERNEL_LOCKS_HOST this lets go of the host's
// own lock too, which the host holds around the call untracked, through KernelLocks.host (as
// unlock_before_sleep would); the engine hears of it first. Returns what kernel_block_call_end
// takes back. A thread that holds the host's lock tracked (kernel_lock_host) lets go of it in
// kernel_block_begin as before.
int kernel_block_call_begin(struct KernelTask *task);
void kernel_block_call_end(struct KernelTask *task, int host_released);

// The same for the task whose system call this host thread runs (kernel_current), for hooks
// that take no argument (GuestSockets.unlock and .lock).
void kernel_block_begin_current(void);
void kernel_block_end_current(void);

// KernelBlockHooks that call kernel_block_begin and kernel_block_end on kernel_current: what a
// worker that adopted KernelLocks hands every core/ object that may sleep.
extern const KernelBlockHooks kernel_block_hooks;

#endif
