#ifndef ELF_RUNTIME_CORE_TASK_PROCESS_SET_H
#define ELF_RUNTIME_CORE_TASK_PROCESS_SET_H

// The guest processes one host process runs (refactor/22-single-process.md, section 15): a host
// that runs a fork child in the host process that forks, each in an address space of its own (a
// guest window), lists them here. The host process was started for one of them, its root: when the
// root ends, the host process ends, as it does with only one. The others end alone
// (HostProc.end_alone, kernel_process_end_request), and leave the set.
//
// The host process's doorbell (core/event/wake.h) is one for all of them: its relay is
// kernel_process_set_relay, which hands each process what the process table queued for it
// (kernel_signal_relay). The host's own signals are one table for the host process too: what its
// controlling terminal sends goes to every process of the set, each of which keeps it when the
// terminal's foreground group has it (kernel_process_set_terminal); the rest the host hands the
// process of the thread it arrived at, or the root.
//
// The set's lock is held only while the list changes or is read, never with a process's locks
// taken under it: a fork adds its child holding its own. The relay takes the processes' locks with
// the list read before; a process that leaves waits for the passes that may have read it.

#include "core/host_sync.h"
#include "core/task/task.h"

#include <stdatomic.h>

typedef struct KernelProcessSet {
    KernelMutex lock;
    KernelProcess *root;
    KernelProcess *first; // through KernelProcess.set_next
    unsigned count;
    unsigned relaying; // passes of the relay that read the list (kernel_process_set_relay)
    // What the host's controlling terminal sent, by bit, and the terminal (kernel_signal_from_terminal).
    _Atomic uint64_t terminal_signals;
    _Atomic uint32_t terminal;
} KernelProcessSet;

// A set of `root` alone.
void kernel_process_set_init(KernelProcessSet *set, KernelProcess *root);
void kernel_process_set_add(KernelProcessSet *set, KernelProcess *process);
// `process` leaves the set, once no pass of the relay may still hand it anything; how many remain.
// Called with no process's locks held.
unsigned kernel_process_set_remove(KernelProcessSet *set, KernelProcess *process);
unsigned kernel_process_set_count(KernelProcessSet *set);
// The pid of a process of the set other than `process`, or 0 when it is alone.
int32_t kernel_process_set_other(KernelProcessSet *set, const KernelProcess *process);
// The doorbell's relay (kernel_wake_set_receiver): each process takes what was queued for it.
void kernel_process_set_relay(void *set);
// The host's controlling terminal `terminal` sent `signal`, which arrived at a thread of `any` (a
// process of the set): the relay passes it to each process. Async-signal-safe.
void kernel_process_set_terminal(KernelProcessSet *set, KernelProcess *any, uint32_t terminal, int signal);

#endif
