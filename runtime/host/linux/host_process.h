#ifndef ELF_RUNTIME_LINUX_HOST_PROCESS_H
#define ELF_RUNTIME_LINUX_HOST_PROCESS_H

// The host processes of a Linux instance, as its workers and its broker (host/linux/broker.h) see them:
// whether one is still there, its parent, reaping one, and the keeper of a worker with shared
// memory.
//
// The keeper (core/instance/instance.h, "Keepers") is a host process that shares the worker's address space
// (clone with CLONE_VM, but not a thread of it), so the worker's memory outlives the worker. It
// sleeps until the worker is gone, however it went (exit, SIGKILL, a crash of the engine), walks
// the robust futex lists that the worker's guest processes left in that memory
// (kernel_process_robust_gone), and exits. A process killed by SIGKILL runs no code of its own, and
// once it is a zombie its memory is gone, even to a parent that waits with WNOWAIT
// (process_vm_readv answers ESRCH); the keeper's reference to the address space is what keeps it.
// Whoever reaps the worker waits for its keeper first (linux_reap_child), so the walk is over
// before the table ends the process: before its parent's wait returns, and while the worker's host
// pid and its guest tids are still its own.
//
// The keeper shares nothing else: it has its own descriptor table, with only a pidfd of the worker
// in it (the copies of the worker's descriptors it starts with are closed before the worker goes
// on, so that none of the worker's open files outlives the worker's own descriptors), blocks every signal, and takes no lock, since the worker may have died holding any. It
// runs on the thread-local storage of a host thread of the worker that never ends (the one that
// starts it), so what the walk's C library calls write there stays valid. It is the worker's
// child: when the worker is gone, the instance's broker, the host subreaper, adopts and reaps it.
// It shows itself as "vmia-keeper" (comm), and counts as a host process (RLIMIT_NPROC).

#include "core/instance/instance.h"
#include "core/task/task.h"

#include <sys/resource.h>
#include <sys/types.h>

// Whether host process `pid` is still running: neither gone nor a zombie, which only waits for its
// reaper (perhaps the caller). KernelProcessTableHost.alive for the workers and the broker.
int linux_host_alive(void *context, int64_t pid);

// The parent of host process `pid`, from /proc; -1 when it is gone.
pid_t linux_host_parent(pid_t pid);

// Starts this host process's keeper for `process`, whose instance it registers with
// (kernel_instance_keep), and returns once it has; nothing when the process has one already, or
// tried to. Where the host cannot make one (a kernel without pidfd_open, no room left) the process
// goes without it. Threads do not survive fork, nor does the keeper: a fork child that needs one
// calls it again.
//
// Only a process that has a shared mapping needs one (worker.c, keep_shared_memory): a walk
// changes nothing another process can see unless a word it writes is in memory another process
// maps, and a robust futex in private memory dies with the process. Its worker calls this before
// the guest can reach such memory: in the mmap that makes the first shared mapping, as a fork
// child that inherited one starts, and as a snapshot with one is restored.
void linux_keeper_start(KernelProcess *process);

// In a new host process that fork made: it has no keeper yet, whatever its parent had.
void linux_keeper_forked(void);

// Reaps a child of this host process that ended, stopped or continued (as wait4 with WNOHANG,
// WUNTRACED, WCONTINUED and __WALL), one that ended once its keeper is done
// (kernel_instance_process_ending). Its pid, with its wait status and resource usage, or 0 when no
// child is ready. Of one that ended it first tells the instance it is reaping it
// (kernel_instance_reap_begin): the caller ends that with kernel_instance_reap_end once it has
// reported the end (kernel_instance_process_gone).
pid_t linux_reap_child(Instance *instance, int *status, struct rusage *usage);

#endif
