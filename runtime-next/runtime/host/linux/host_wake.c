// The Linux host's part of cross-process wake-ups (core/event/wake.h): a doorbell is a futex in memory
// the instance's processes share (MAP_SHARED), so the wake needs no handle of the other process,
// and a relay is a pthread that blocks every signal, so the guest's signals stay with its threads.

#include "core/event/wake.h"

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

static void futex_wake(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context, (void)host;
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}

typedef struct {
    void (*run)(void *);
    void *argument;
} Start;

static void *thread_main(void *argument) {
    Start start = *(Start *)argument;
    free(argument);
    start.run(start.argument);
    return NULL;
}

static int start_thread(void *context, void (*run)(void *), void *argument) {
    (void)context;
    Start *start = malloc(sizeof(*start));
    if (!start) return -12;
    *start = (Start){run, argument};
    // The new thread takes the creator's mask: every signal blocked (rt_sigprocmask directly, as
    // <signal.h> is core's own in some builds).
    uint64_t all = ~(uint64_t)0, saved = 0;
    syscall(SYS_rt_sigprocmask, 2 /* SIG_SETMASK */, &all, &saved, sizeof(all));
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attributes, 64 * 1024);
    pthread_t thread;
    int error = pthread_create(&thread, &attributes, thread_main, start);
    pthread_attr_destroy(&attributes);
    syscall(SYS_rt_sigprocmask, 2 /* SIG_SETMASK */, &saved, NULL, sizeof(saved));
    if (error) free(start);
    return error ? -11 : 0;
}

static const KernelWakeHost host = {.wait = futex_wait, .wake = futex_wake, .thread = start_thread};

const KernelWakeHost *kernel_wake_host(void) { return &host; }
