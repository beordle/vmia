#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static _Atomic uint32_t word;
static atomic_int ready;
static atomic_int done;

_Static_assert(sizeof(word) == 4, "Linux futex words are four bytes");

static long wait_on_word(uint32_t expected, const struct timespec *timeout) {
    return syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, expected, timeout, NULL, 0);
}

static long wake_one(void) {
    return syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

static void *wait_racing_with_wake(void *argument) {
    int *outcome = argument;
    const struct timespec timeout = { .tv_sec = 1 };
    atomic_store(&ready, 1);
    while (atomic_load(&word) == 0) {
        if (wait_on_word(0, &timeout) < 0 && errno != EAGAIN && errno != EINTR) {
            *outcome = errno;
            break;
        }
    }
    atomic_store(&done, 1);
    return NULL;
}

static int race(void) {
    for (unsigned i = 0; i < 128; i++) {
        pthread_t thread;
        int outcome = 0;
        atomic_store(&word, 0);
        atomic_store(&ready, 0);
        atomic_store(&done, 0);
        if (pthread_create(&thread, NULL, wait_racing_with_wake, &outcome)) return 1;
        while (!atomic_load(&ready)) sched_yield();
        atomic_store(&word, 1);
        long woken = wake_one();
        if (pthread_join(thread, NULL) || outcome || woken < 0 || woken > 1) {
            fprintf(stderr, "wait/wake round %u, woken=%ld, waiter errno=%d\n", i, woken, outcome);
            return 1;
        }
    }
    puts("futex wait/wake OK");
    return 0;
}

static int wake_blocked(void) {
    pthread_t thread;
    int outcome = 0;
    if (pthread_create(&thread, NULL, wait_racing_with_wake, &outcome)) return 1;
    long woken = 0;
    while (!atomic_load(&done) && woken == 0) {
        woken = wake_one();
        if (woken == 0) sched_yield();
    }
    atomic_store(&word, 1);
    long final_wake = wake_one();
    if (pthread_join(thread, NULL) || outcome || woken != 1 || final_wake < 0 || final_wake > 1) {
        fprintf(stderr, "blocked waiter: first wake=%ld, final wake=%ld, waiter errno=%d\n",
                woken, final_wake, outcome);
        return 1;
    }
    puts("futex woke blocked waiter OK");
    return 0;
}

static int check_wait_error(uint32_t expected, int target_errno, const char *message) {
    const struct timespec timeout = { .tv_nsec = 5000000 };
    long result = wait_on_word(expected, &timeout);
    if (result != -1 || errno != target_errno) {
        fprintf(stderr, "futex returned %ld and errno %d, expected errno %d\n", result, errno, target_errno);
        return 1;
    }
    puts(message);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (strcmp(argv[1], "mismatch") == 0) return check_wait_error(1, EAGAIN, "futex EAGAIN OK");
    if (strcmp(argv[1], "timeout") == 0) return check_wait_error(0, ETIMEDOUT, "futex ETIMEDOUT OK");
    if (strcmp(argv[1], "race") == 0) return race();
    if (strcmp(argv[1], "blocked") == 0) return wake_blocked();
    return 2;
}
