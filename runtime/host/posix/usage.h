#ifndef ELF_RUNTIME_POSIX_USAGE_H
#define ELF_RUNTIME_POSIX_USAGE_H

#include "core/task/clock.h"

#include <sys/resource.h>

// A POSIX host's struct rusage as Linux's (KernelRusage, core/task/clock.h): ru_maxrss in KiB, which
// macOS counts in bytes.
void host_rusage_to_kernel(const struct rusage *usage, KernelRusage *out);
// The host's getrusage of the process (KERNEL_RUSAGE_SELF), of its children it waited for
// (KERNEL_RUSAGE_CHILDREN) or, on Linux, of the calling thread (KERNEL_RUSAGE_THREAD; other hosts:
// -ENOSYS, the worker asks its own). 0 or a negative Linux errno.
int host_process_usage(int who, KernelRusage *out);

#endif
