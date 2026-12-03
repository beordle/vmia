#ifndef ELF_RUNTIME_CORE_HOST_SYNC_H
#define ELF_RUNTIME_CORE_HOST_SYNC_H

// Locks, condition variables and clocks that core/ needs from the host.
//
// Every host provides two things:
//   host_sync_host.h  found through the include path (-I runtime/host/<name>). It defines the
//                     complete types KernelMutex, KernelRwLock and KernelCond, which are
//                     embedded in kernel objects, and these hot-path operations as static
//                     inline functions:
//                       void kernel_mutex_init(KernelMutex *m);
//                       void kernel_mutex_destroy(KernelMutex *m);
//                       void kernel_mutex_lock(KernelMutex *m);
//                       void kernel_mutex_unlock(KernelMutex *m);
//                       void kernel_rwlock_init(KernelRwLock *l);
//                       void kernel_rwlock_destroy(KernelRwLock *l);
//                       void kernel_rwlock_read_lock(KernelRwLock *l);
//                       void kernel_rwlock_read_unlock(KernelRwLock *l);
//                       void kernel_rwlock_write_lock(KernelRwLock *l);
//                       void kernel_rwlock_write_unlock(KernelRwLock *l);
//                     A read lock is shared with other readers and excludes writers; a write
//                     lock excludes everyone. Neither is recursive, and a reader cannot become
//                     a writer without letting go first.
//                       void kernel_cond_signal(KernelCond *c);
//                       void kernel_cond_broadcast(KernelCond *c);
//   host_sync.c       the out-of-line functions declared below.
//
// Hosts: host/posix (types for Darwin and Linux), host/darwin, host/linux, host/win32.

#include <stdint.h>

#include "host_sync_host.h"

// A mutex that passes itself to its waiters in turn where the host can, so that a thread that
// lets go of it and takes it again at once does not starve the others (Darwin's
// PTHREAD_MUTEX_POLICY_FAIRSHARE_NP); elsewhere an ordinary mutex. KernelLocks.big is one.
void kernel_mutex_init_fair(KernelMutex *m);

void kernel_cond_init(KernelCond *c);
void kernel_cond_destroy(KernelCond *c);

// Sleeps until signalled; spurious wake-ups are allowed. Returns 0 or a negative Linux errno.
int kernel_cond_wait(KernelCond *c, KernelMutex *m);

// Sleeps for at most timeout_ns nanoseconds of monotonic time. Returns 0 when woken (spurious
// wake-ups allowed), -LINUX_ETIMEDOUT only once the whole timeout has elapsed, or another
// negative Linux errno on failure. timeout_ns <= 0 returns -LINUX_ETIMEDOUT immediately.
int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns);

// Nanoseconds. The monotonic clock does not advance while the host is asleep, matching the
// clock the existing timeouts were written against.
int64_t kernel_clock_monotonic_ns(void);
int64_t kernel_clock_realtime_ns(void);

#endif
