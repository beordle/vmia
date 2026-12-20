#ifndef ELF_RUNTIME_WINDOWS_CHILDREN_H
#define ELF_RUNTIME_WINDOWS_CHILDREN_H

// The instance's process table on Windows (core/instance/process_table.h).
//
// The table lives in an unnamed section that the instance's broker makes (host/win32/broker.h) and
// every worker of the instance inherits (the first in its options, a fork child in its snapshot,
// host/win32/fork.h), mapped read-write in each. A guest process's host identity is its worker's
// Windows process id; a thread's is its guest tid, which the worker's thread registry knows it by
// (host/win32/threads.h). A process is woken in wait4 (and in a wait for a remote call's answer)
// through an auto-reset event named after its Windows process id, which the process that changes
// the table sets; a watcher thread of the process sets, in turn, the event of each of its threads
// that waits, so that one thread's wait never takes another's wake-up. The SIGCHLD waits in the
// table for the parent's relay (kernel_signal_relay).
//
// The broker watches every worker and publishes its exit code and CPU usage after host death
// (kernel_instance_process_gone). A worker can sample its CPU counters before exit.

#include "core/instance/instance.h"
#include "core/event/waiter.h"

#include <stdint.h>

// The table's host part, for every process of the instance: its workers and its broker.
const KernelProcessTableHost *windows_process_table_host(void);

// Sets up `local` over the table in `section`, which this process inherited. Waits release what
// `block` says the worker holds during a system call. 0, or a negative Linux errno.
int windows_process_table_open(KernelLocalInstance *local, void *section, const KernelBlockHooks *block);

// The table's section, inheritable, for a fork child (windows_snapshot_inherit).
void *windows_process_table_section(void);

#endif
