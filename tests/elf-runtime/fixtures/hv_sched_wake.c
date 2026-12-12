// A fixed amount of pipe traffic in the presence of unrelated sleeping threads.
// All pipe messages carry a sequence so a stale or duplicate read cannot pass.
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { MAX_SLEEPERS = 512 };
static int requests[2], replies[2], gate[2];
static atomic_int waiting;
static int rounds;

static void *sleeping(void *arg) {
    (void)arg;
    char c;
    atomic_fetch_add(&waiting, 1);
    assert(read(gate[0], &c, 1) == 0);
    return NULL;
}

static void send_seq(int fd, int n) {
    assert(write(fd, &n, sizeof(n)) == sizeof(n));
}

static void receive_seq(int fd, int expected) {
    int got;
    assert(read(fd, &got, sizeof(got)) == sizeof(got));
    assert(got == expected);
}

static void *peer(void *arg) {
    (void)arg;
    for (int n = 0; n < rounds; ++n) {
        receive_seq(requests[0], n);
        send_seq(replies[1], n);
    }
    return NULL;
}

static uint64_t monotonic(void) {
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int main(int argc, char **argv) {
    int count = argc > 1 ? atoi(argv[1]) : 32;
    rounds = argc > 2 ? atoi(argv[2]) : 128;
    assert(count >= 0 && count <= MAX_SLEEPERS && rounds > 0);
    assert(!pipe(requests) && !pipe(replies) && !pipe(gate));
    pthread_t sleepers[MAX_SLEEPERS], sender;
    for (int i = 0; i < count; ++i) assert(!pthread_create(&sleepers[i], NULL, sleeping, NULL));
    while (atomic_load(&waiting) != count) sched_yield();
    assert(!pthread_create(&sender, NULL, peer, NULL));
    uint64_t start = monotonic();
    for (int n = 0; n < rounds; ++n) {
        send_seq(requests[1], n);
        receive_seq(replies[0], n);
    }
    uint64_t ns = monotonic() - start;
    assert(!pthread_join(sender, NULL));
    assert(!close(gate[1]));
    for (int i = 0; i < count; ++i) assert(!pthread_join(sleepers[i], NULL));
    printf("sleepers=%d rounds=%d elapsed_ns=%llu\n", count, rounds, (unsigned long long)ns);
    return 0;
}
