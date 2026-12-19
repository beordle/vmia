// The Linux host's part of cross-process wake-ups (core/event/wake.h): a doorbell is a futex in memory
// the instance's processes share (MAP_SHARED), so the wake needs no handle of the other process,
// and a relay is a pthread that blocks every signal, so the guest's signals stay with its threads.

#include "core/event/wake.h"
#include "core/task/task.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static void futex_wait(void *context, _Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    (void)context;
    struct timespec timeout = {0};
    if (timeout_ms >= 0) {
        timeout.tv_sec = timeout_ms / 1000;
        timeout.tv_nsec = (timeout_ms % 1000) * 1000000L;
    }
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAIT, seen, timeout_ms < 0 ? NULL : &timeout, NULL, 0);
}

// A guest thread's sleep on a word of the instance's memory (kernel_wake_direct_wait): through the
// thread's host call, as kernel_cond_wait_guest's, so that a guest signal (the engine's kick) ends
// it, even one that comes just before the futex. Only a kick makes host_call fail with EINTR.
static int futex_wait_ns(void *context, _Atomic uint32_t *word, uint32_t seen, int64_t duration) {
    (void)context;
    struct timespec timeout = {0};
    if (duration >= 0) {
        timeout.tv_sec = (time_t)(duration / 1000000000);
        timeout.tv_nsec = (long)(duration % 1000000000);
    }
    KernelTask *task = kernel_current;
    const Host *host = task && task->process ? task->process->host : NULL;
    const HostThread *thread = host ? host->thread : NULL;
    if (thread && thread->host_call) {
        const uint64_t args[6] = {(uintptr_t)word, FUTEX_WAIT, seen, duration < 0 ? 0 : (uintptr_t)&timeout};
        return thread->host_call(task, SYS_futex, args) == -EINTR;
    }
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAIT, seen, duration < 0 ? NULL : &timeout, NULL, 0);
    return 0;
}

static void futex_wake(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context, (void)host;
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}

static void *thread_main(void *argument) {
    const KernelWakeThread *start = argument;
    start->run(start->argument);
    return NULL;
}

static int start_thread(void *context, const KernelWakeThread *start) {
    (void)context;
    // The new thread takes the creator's mask: every signal blocked (rt_sigprocmask directly, as
    // <signal.h> is core's own in some builds).
    uint64_t all = ~(uint64_t)0, saved = 0;
    syscall(SYS_rt_sigprocmask, 2 /* SIG_SETMASK */, &all, &saved, sizeof(all));
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attributes, 64 * 1024);
    pthread_t thread;
    int error = pthread_create(&thread, &attributes, thread_main, (void *)start);
    pthread_attr_destroy(&attributes);
    syscall(SYS_rt_sigprocmask, 2 /* SIG_SETMASK */, &saved, NULL, sizeof(saved));
    return error ? -11 : 0;
}

static const KernelWakeHost host = {
    .wait = futex_wait, .wake = futex_wake, .wait_ns = futex_wait_ns, .thread = start_thread, .direct = 1};

const KernelWakeHost *kernel_wake_host(void) { return &host; }
