// core/host_sync.h for Linux.

#include "../posix/host_sync_posix.h"

// glibc's mutexes have no fair policy.
void kernel_mutex_init_fair(KernelMutex *m) { pthread_mutex_init(m, NULL); }

void kernel_cond_init(KernelCond *c) {
    // Timed waits are absolute on CLOCK_MONOTONIC so wall-clock changes do not move deadlines.
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(c, &attr);
    pthread_condattr_destroy(&attr);
}

void kernel_cond_destroy(KernelCond *c) { pthread_cond_destroy(c); }
int kernel_cond_wait(KernelCond *c, KernelMutex *m) { return host_sync_cond_wait(c, m); }

int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns) {
    if (timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    int64_t now;
    int err = host_sync_clock_ns(CLOCK_MONOTONIC, &now);
    if (err) return err;
    int64_t deadline = now > INT64_MAX - timeout_ns ? INT64_MAX : now + timeout_ns;
    struct timespec abs = host_sync_ns_timespec(deadline);
    int rc = pthread_cond_timedwait(c, m, &abs);
    if (rc == 0) return 0;
    if (rc == ETIMEDOUT) return -LINUX_ETIMEDOUT;
    return -linux_errno_from_posix(rc);
}

int64_t host_clock_monotonic_ns(void) {
    int64_t ns;
    host_sync_clock_ns(CLOCK_MONOTONIC, &ns);
    return ns;
}

int64_t host_clock_coarse_ns(void) {
    int64_t ns;
    host_sync_clock_ns(CLOCK_MONOTONIC_COARSE, &ns);
    return ns;
}

int64_t host_clock_realtime_ns(void) {
    int64_t ns;
    host_sync_clock_ns(CLOCK_REALTIME, &ns);
    return ns;
}
