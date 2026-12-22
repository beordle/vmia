#ifndef ELF_RUNTIME_CORE_TASK_SYS_SCHED_H
#define ELF_RUNTIME_CORE_TASK_SYS_SCHED_H

// What the guest sees of its threads' scheduling: policy and real-time priority
// (sched_setscheduler, sched_setparam, sched_setattr and their get forms), CPU affinity
// (sched_setaffinity, getcpu) and I/O priority (ioprio_set). Each thread's is its record in the
// process table (KernelPidSched, core/instance/process_table.h), which any process of the instance
// reads and changes by tid under the table's lock, and which a new thread or process takes from
// the thread that made it. Nothing here reaches the host: the worker's threads are scheduled as
// the host schedules them, which no guest can tell apart (refactor/04-kernel.md, "调度属性").

#include "core/task/task.h"

#include <stdint.h>

int64_t kernel_sched_getaffinity(KernelTask *task, const uint64_t args[6]);
int64_t kernel_sched_setaffinity(KernelTask *task, const uint64_t args[6]);
int64_t kernel_getcpu(KernelTask *task, const uint64_t args[6]);
int64_t kernel_sched_getscheduler(KernelTask *task, int32_t pid);
int64_t kernel_sched_getparam(KernelTask *task, int32_t pid, uint64_t param);
// sched_setscheduler (`keep_policy` 0) and sched_setparam (1).
int64_t kernel_sched_setscheduler(KernelTask *task, int32_t pid, int32_t policy, uint64_t param, int keep_policy);
int64_t kernel_sched_setattr(KernelTask *task, const uint64_t args[6]);
int64_t kernel_sched_getattr(KernelTask *task, const uint64_t args[6]);
int64_t kernel_ioprio_set(KernelTask *task, const uint64_t args[6]);
int64_t kernel_ioprio_get(KernelTask *task, const uint64_t args[6]);

#endif
