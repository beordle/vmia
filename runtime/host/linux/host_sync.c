// core/host_sync.h for Linux.

#include "../posix/host_sync_posix.h"
#include "../../core/task/task.h"

#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

void kernel_rwlock_sleep(KernelRwLock *l, uint32_t seen) {
    syscall(SYS_futex, &l->word, FUTEX_WAIT_PRIVATE, seen, NULL, NULL, 0);
}

void kernel_rwlock_wake_all(KernelRwLock *l) {
    syscall(SYS_futex, &l->word, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

// glibc's mutexes have no fair policy.
void kernel_mutex_init_fair(KernelMutex *m) { pthread_mutex_init(m, NULL); }

void kernel_cond_init(KernelCond *c) { atomic_init(c, 0); }
void kernel_cond_destroy(KernelCond *c) { (void)c; }

static void cond_wake(KernelCond *c, int count) {
    atomic_fetch_add_explicit(c, 1, memory_order_relaxed);
    syscall(SYS_futex, c, FUTEX_WAKE_PRIVATE, count);
}

void kernel_cond_signal(KernelCond *c) { cond_wake(c, 1); }
void kernel_cond_broadcast(KernelCond *c) { cond_wake(c, INT_MAX); }

int kernel_cond_wait_guest(KernelCond *c, KernelMutex *m, KernelTask *task, int64_t timeout_ns) {
    if (!timeout_ns) return -LINUX_ETIMEDOUT;
    struct timespec rel;
    const struct timespec *timeout = NULL;
    if (timeout_ns > 0) {
        rel = host_sync_ns_timespec(timeout_ns);
        timeout = &rel;
    }
    // A wake between unlocking and entering the futex changes the expected value.
    uint32_t expected = atomic_load_explicit(c, memory_order_relaxed);
    const Host *host = task ? task->process->host : NULL;
    const HostThread *thread = host ? host->thread : NULL;
    kernel_mutex_unlock(m);
    long result;
    if (thread && thread->host_call) {
        // The engine also catches a kick that arrives just before the syscall.
        const uint64_t args[6] = {(uintptr_t)c, FUTEX_WAIT_PRIVATE, expected, (uintptr_t)timeout};
        result = thread->host_call(task, SYS_futex, args);
    } else {
        result = syscall(SYS_futex, c, FUTEX_WAIT_PRIVATE, expected, timeout);
        if (result < 0) result = -linux_errno_from_posix(errno);
    }
    kernel_mutex_lock(m);
    if (result == -LINUX_EAGAIN || (!task && result == -LINUX_EINTR)) return 0;
    return (int)result;
}

int kernel_cond_wait(KernelCond *c, KernelMutex *m) {
    return kernel_cond_wait_guest(c, m, NULL, -1);
}

int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns) {
    if (timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    return kernel_cond_wait_guest(c, m, NULL, timeout_ns);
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

int64_t host_thread_cpu_ns(void) {
    int64_t ns;
    host_sync_clock_ns(CLOCK_THREAD_CPUTIME_ID, &ns);
    return ns;
}

// The CPUs this process may run on, as musl's sysconf(_SC_NPROCESSORS_ONLN) counts them. Not
// glibc's sysconf: it opens /sys/devices/system/cpu/online, and a caged worker may open no file
// itself (syscall_filter.c), so a glibc worker (CC=cc, check K's) was killed when the guest asked.
int host_online_cpus(void) {
    cpu_set_t set;
    if (!sched_getaffinity(0, sizeof(set), &set)) {
        int count = CPU_COUNT(&set);
        if (count > 0) return count;
    }
    return 1;
}

void host_thread_faults(uint64_t *minor, uint64_t *major) {
    struct rusage usage;
    if (getrusage(RUSAGE_THREAD, &usage)) return;
    *minor = (uint64_t)usage.ru_minflt;
    *major = (uint64_t)usage.ru_majflt;
}

// The host is Linux: its clocks are the guest's ids.
int host_clock_sample(uint32_t clock, int resolution, int64_t value[2]) {
    if ((int32_t)clock < 0) return -LINUX_EINVAL; // another process's CPU clock: not the host's ids
    struct timespec time;
    if ((resolution ? clock_getres : clock_gettime)((clockid_t)clock, &time)) return -linux_errno_from_posix(errno);
    value[0] = time.tv_sec;
    value[1] = time.tv_nsec;
    return 0;
}

int host_random_bytes(void *buffer, size_t size) {
    for (size_t done = 0; done < size;) {
        long got = syscall(SYS_getrandom, (char *)buffer + done, size - done, 0);
        if (got < 0) {
            if (errno == EINTR) continue;
            return -linux_errno_from_posix(errno);
        }
        done += (size_t)got;
    }
    return 0;
}

void host_thread_yield(void) { sched_yield(); }
