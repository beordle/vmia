#ifndef VMIA_DARWIN_PERF_H
#define VMIA_DARWIN_PERF_H

#include "core/perf/perf.h"
#include "core/task/task.h"

// The perf events of the macOS x86-64 worker (core/perf/perf.h), whose processes have no
// instance: what core/ needs of the host, and no more. The records and the doorbells are in the
// signal mailbox's memory, which every worker of the family maps (host/darwin/signal_mailbox.h);
// a ring is named POSIX shared memory, which any worker opens by its name; wake-ups go through
// __ulock (host/darwin/host_wake.h); permission to count another worker's thread looks at the
// facts the mailbox keeps of it.
typedef struct {
    KernelPerfShared records;
    KernelWakeArea wake;
} DarwinPerfArea;

// This process sees the family's events (KernelProcess.perf): no host call, nothing touched.
void darwin_perf_init(KernelProcess *process);
// In a fork child, before its descriptors' after_fork: the views' lock, and its own doorbell.
void darwin_perf_forked(void);
// Guest process `pid` was reaped: the events it held, and those of its threads.
void darwin_perf_process_gone(int32_t pid);

#endif
