// Waking a thread of another host process (host/darwin/host_wake.h).

#include "host_wake.h"
#include "core/errno_map.h"

#include <pthread.h>
#include <signal.h>
#include <stdlib.h>

enum { UL_COMPARE_AND_WAIT_SHARED = 3, ULF_WAKE_ALL = 0x100 };

extern int __ulock_wait2(uint32_t operation, void *address, uint64_t value, uint64_t timeout_ns, uint64_t value2);
extern int __ulock_wake(uint32_t operation, void *address, uint64_t value);

static void wait_word(void *context, _Atomic uint32_t *word, uint32_t seen, int timeout_ms) {
    (void)context;
    if (!timeout_ms || atomic_load(word) != seen) return;
    // A timeout of 0 waits indefinitely.
    uint64_t timeout_ns = timeout_ms < 0 ? 0 : (uint64_t)timeout_ms * 1000000;
    __ulock_wait2(UL_COMPARE_AND_WAIT_SHARED, (void *)word, seen, timeout_ns, 0);
}

static void wake_word(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context;
    (void)host;
    __ulock_wake(UL_COMPARE_AND_WAIT_SHARED | ULF_WAKE_ALL, (void *)word, 0);
}

typedef struct {
    void (*run)(void *);
    void *argument;
} Relay;

static void *run_relay(void *argument) {
    Relay relay = *(Relay *)argument;
    free(argument);
    relay.run(relay.argument);
    return NULL;
}

// The relay blocks every host signal: the worker's guest signals go to guest threads only.
static int relay_thread(void *context, void (*run)(void *), void *argument) {
    (void)context;
    Relay *relay = malloc(sizeof(*relay));
    if (!relay) return -LINUX_ENOMEM;
    *relay = (Relay){run, argument};
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_t thread;
    int error = pthread_create(&thread, NULL, run_relay, relay);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        free(relay);
        return -linux_errno_from_posix(error);
    }
    pthread_detach(thread);
    return 0;
}

static const KernelWakeHost wake_host = {.wait = wait_word, .wake = wake_word, .thread = relay_thread};

const KernelWakeHost *darwin_wake_host(void) { return &wake_host; }
