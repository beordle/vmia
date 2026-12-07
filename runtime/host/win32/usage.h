#ifndef ELF_RUNTIME_WIN32_USAGE_H
#define ELF_RUNTIME_WIN32_USAGE_H

#include "core/task/clock.h"

// The resource usage of the process on Windows (KernelHostUsage, core/task/clock.h): the CPU times
// Windows keeps of the process (GetProcessTimes) and of the calling thread (GetThreadTimes), and
// those of the children waited for that core counts (kernel_children_usage). Windows keeps none of
// Linux's counters: they stay 0.
int windows_usage(struct KernelTask *task, int who, KernelRusage *out);

#endif
