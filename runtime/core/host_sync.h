#ifndef ELF_RUNTIME_CORE_HOST_SYNC_H
#define ELF_RUNTIME_CORE_HOST_SYNC_H

// Locks, condition variables and clocks that core/ needs from the host.
//
// Every host provides two things:
//   host_sync_host.h  found through the include path (-I runtime/host/<name>). It defines the
//                     complete types KernelMutex and KernelCond, which are embedded in kernel
//                     objects, and these hot-path operations as static inline functions:
//                       void kernel_mutex_init(KernelMutex *m);
//                       void kernel_mutex_destroy(KernelMutex *m);
//                       void kernel_mutex_lock(KernelMutex *m);
//                       void kernel_mutex_unlock(KernelMutex *m);
//                       void kernel_cond_signal(KernelCond *c);
//                       void kernel_cond_broadcast(KernelCond *c);
//   host_sync.c       the out-of-line functions declared below.
//
// Hosts: host/posix (types for Darwin and Linux), host/darwin, host/linux, host/win32.

#include <stdint.h>

#include "clock.h"
#include "host_sync_host.h"

void kernel_cond_init(KernelCond *c);
void kernel_cond_destroy(KernelCond *c);

// Sleeps until signalled; spurious wake-ups are allowed. Returns 0 or a negative Linux errno.
int kernel_cond_wait(KernelCond *c, KernelMutex *m);

// Sleeps for at most timeout_ns nanoseconds of monotonic time. Returns 0 when woken (spurious
// wake-ups allowed), -LINUX_ETIMEDOUT only once the whole timeout has elapsed, or another
// negative Linux errno on failure. timeout_ns <= 0 returns -LINUX_ETIMEDOUT immediately.
int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns);

// host_sync.c also provides the host's clocks, host_clock_monotonic_ns and host_clock_realtime_ns
// (core/clock.h), from which core/clock.c makes the guest's.

#endif
