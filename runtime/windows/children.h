#ifndef ELF_RUNTIME_WINDOWS_CHILDREN_H
#define ELF_RUNTIME_WINDOWS_CHILDREN_H

// The instance's process table on Windows (core/process_table.h), and the host processes a
// worker started.
//
// The table lives in an unnamed section that the first worker of an instance makes and every
// fork child inherits (windows/fork.h), mapped read-write in each. A guest process's host
// identity is its worker's Windows process id; a thread's is its guest tid, which the worker's
// thread registry knows it by (windows/threads.h). A process sleeps in wait4 on a manual-reset
// event named after its Windows process id, which the process that changes the table sets; the
// SIGCHLD goes to the parent's mailbox (windows/signals.h).
//
// A worker ends its guest process in the table itself as it exits (kernel_process_exit). The
// worker that started a host process holds its handle and marks it ended when it dies otherwise
// (a signal's default action, TerminateProcess), with the exit code's wait status.

#include "../core/instance.h"
#include "../core/waiter.h"

#include <stdint.h>

// Sets up `local` over the table: a new one when `section` is NULL (the instance's first
// process), else the section a fork child inherited. Waits release what `block` says the worker
// holds during a system call. 0, or a negative Linux errno.
int windows_process_table_open(KernelLocalInstance *local, void *section, const KernelBlockHooks *block);

// The table's section, inheritable, for a fork child (windows_snapshot_inherit).
void *windows_process_table_section(void);

// A host process this one started for a guest process (fork): its handle (SYNCHRONIZE and
// PROCESS_QUERY_LIMITED_INFORMATION), owned from now on, and its Windows process id. 0, or a
// negative Linux errno.
int windows_child_add(void *process, int64_t host);

#endif
