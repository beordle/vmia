#ifndef ELF_RUNTIME_CORE_HOST_SYNC_H
#define ELF_RUNTIME_CORE_HOST_SYNC_H

// Locks, condition variables, clocks, random bytes and yielding that core/ needs from the host.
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
//                       int kernel_mutex_trylock(KernelMutex *m); (nonzero: taken)
//                       void kernel_rwlock_init(KernelRwLock *l);
//                       void kernel_rwlock_destroy(KernelRwLock *l);
//                       void kernel_rwlock_read_lock(KernelRwLock *l);
//                       int kernel_rwlock_try_read_lock(KernelRwLock *l); (nonzero: taken; it
//                         never waits, for a thread that holds a lock which a writer of `l`
//                         may want next)
//                       void kernel_rwlock_read_unlock(KernelRwLock *l);
//                       void kernel_rwlock_write_lock(KernelRwLock *l);
//                       void kernel_rwlock_write_unlock(KernelRwLock *l);
//                     A read lock is shared with other readers and excludes writers; a write
//                     lock excludes everyone. Neither is recursive, and a reader cannot become
//                     a writer without letting go first.
//   host_sync.c       the out-of-line functions declared below.
//
// Hosts: host/posix (types for Darwin and Linux), host/darwin, host/linux, host/win32.

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "core/task/clock.h"
#include "host_sync_host.h"

// atomic_thread_fence, but for ThreadSanitizer, which does not model fences (GCC refuses them there):
// its build goes without. What such a fence orders is atomic on both sides, a sequence lock's count
// and the relaxed fields it covers, so that there is no data race to report either way; the order
// itself is not something that build checks.
static inline void kernel_fence(memory_order order) {
#if defined(__SANITIZE_THREAD__)
    (void)order;
#else
    atomic_thread_fence(order);
#endif
}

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

struct KernelTask;

// As above, with guest interruption enabled. A negative timeout waits without a deadline.
// The caller holds m, publishes its blocker, and checks pending guest signals before waiting.
int kernel_cond_wait_guest(KernelCond *c, KernelMutex *m, struct KernelTask *task,
                           int64_t timeout_ns);

// host_sync.c also provides the host's clocks, host_clock_monotonic_ns, host_clock_realtime_ns and
// host_clock_sample (core/task/clock.h), from which core/task/clock.c makes the guest's, and:

// `size` random bytes from the host's cryptographically secure generator into `buffer`, which
// never block once the host has seeded it (Linux getrandom, macOS arc4random_buf, Windows
// BCryptGenRandom): getrandom(2), /dev/urandom, AT_RANDOM, RDRAND and an instance's name. 0, or a
// negative Linux errno.
int host_random_bytes(void *buffer, size_t size);

// Lets the host run another thread: sched_yield(2).
void host_thread_yield(void);

// How many CPUs the host runs the instance's threads on at once, as the host counts them; 0 when
// it does not know. The guest's count is kernel_online_cpus (core/fs/procfs.c).
int host_online_cpus(void);

#endif
