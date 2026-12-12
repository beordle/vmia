// core/host_sync.h for Darwin.

#include "../posix/host_sync_posix.h"
#include "ulock.h"

#include <unistd.h>

#include <sched.h>
#include <stdlib.h>

// Keep ownership in the worker's atomic word. A thread interrupted by a guest
// signal must recheck that word on return, including after an interrupted sleep.
void kernel_rwlock_sleep(KernelRwLock *l, uint32_t seen) {
    __ulock_wait2(UL_COMPARE_AND_WAIT, &l->word, seen, 0, 0);
}

void kernel_rwlock_wake_all(KernelRwLock *l) {
    while (__ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL, &l->word, 0) < 0 && errno == EINTR) {}
}

void kernel_mutex_init_fair(KernelMutex *m) {
    pthread_mutexattr_t attributes;
    pthread_mutexattr_init(&attributes);
    pthread_mutexattr_setpolicy_np(&attributes, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    pthread_mutex_init(m, &attributes);
    pthread_mutexattr_destroy(&attributes);
}

void kernel_cond_init(KernelCond *c) { pthread_cond_init(c, NULL); }
void kernel_cond_destroy(KernelCond *c) { pthread_cond_destroy(c); }
int kernel_cond_wait(KernelCond *c, KernelMutex *m) {
    int rc = pthread_cond_wait(c, m);
    return rc ? -linux_errno_from_posix(rc) : 0;
}

int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns) {
    if (timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    // Darwin has no monotonic pthread_condattr_setclock; the relative wait is measured on the
    // same clock as host_clock_monotonic_ns.
    struct timespec rel = host_sync_ns_timespec(timeout_ns);
    int rc = pthread_cond_timedwait_relative_np(c, m, &rel);
    if (rc == 0) return 0;
    if (rc == ETIMEDOUT) return -LINUX_ETIMEDOUT;
    return -linux_errno_from_posix(rc);
}

int kernel_cond_wait_guest(KernelCond *c, KernelMutex *m, struct KernelTask *task,
                           int64_t timeout_ns) {
    (void)task;
    return timeout_ns < 0 ? kernel_cond_wait(c, m) : kernel_cond_wait_ns(c, m, timeout_ns);
}

int64_t host_clock_monotonic_ns(void) {
    int64_t ns;
    host_sync_clock_ns(CLOCK_UPTIME_RAW, &ns);
    return ns;
}

int64_t host_clock_coarse_ns(void) { return (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW_APPROX); }

int64_t host_clock_realtime_ns(void) {
    int64_t ns;
    host_sync_clock_ns(CLOCK_REALTIME, &ns);
    return ns;
}

int64_t host_thread_cpu_ns(void) { return (int64_t)clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); }

int host_online_cpus(void) { return (int)sysconf(_SC_NPROCESSORS_ONLN); }

// macOS counts faults per task, not per thread: perf's fault counters see the guest's own only.
void host_thread_faults(uint64_t *minor, uint64_t *major) { (void)minor, (void)major; }

// Linux's clocks as macOS has them: the monotonic ones are CLOCK_UPTIME_RAW (host_clock_monotonic_ns,
// which stops while the host sleeps), CLOCK_BOOTTIME is CLOCK_MONOTONIC (which does not), the
// coarse ones are the precise ones cut to a millisecond.
int host_clock_sample(uint32_t clock, int resolution, int64_t value[2]) {
    static const clockid_t clocks[] = {
        CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID,
        CLOCK_UPTIME_RAW, CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_MONOTONIC,
    };
    if (clock >= sizeof(clocks) / sizeof(clocks[0])) return -LINUX_EINVAL;
    int coarse = clock == 5 || clock == 6;
    struct timespec time;
    if (coarse && resolution) {
        time = (struct timespec){.tv_nsec = 1000000};
    } else {
        if ((resolution ? clock_getres : clock_gettime)(clocks[clock], &time)) return -linux_errno_from_posix(errno);
        if (coarse) time.tv_nsec -= time.tv_nsec % 1000000;
    }
    value[0] = time.tv_sec;
    value[1] = time.tv_nsec;
    return 0;
}

int host_random_bytes(void *buffer, size_t size) {
    arc4random_buf(buffer, size);
    return 0;
}

void host_thread_yield(void) { sched_yield(); }
