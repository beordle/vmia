// Threads that wait for each other all the time (the futex of guest/wasm32/musl-arch/vmia_musl_bridge.c): a lock that all
// want, a ball that goes round through a condition, and waits with a timeout. Then threads that yield until something
// happens (vmia_yield there): what another thread writes, a signal, and the end of the program, which nothing tells them.
// thread_futex THREADS ROUNDS prints "nobody was lost" and how long the rounds took.
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER, table = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t turned = PTHREAD_COND_INITIALIZER, never = PTHREAD_COND_INITIALIZER;
static sem_t full;
static int threads, rounds, ball, early;
static long under_lock, taken;

static void *work(void *arg) {
    const int me = (int)(intptr_t)arg;
    for (int i = 0; i < rounds; ++i) {
        pthread_mutex_lock(&lock);
        for (volatile int j = 0; j < 50; ++j) {}
        ++under_lock;
        pthread_mutex_unlock(&lock);
        if (i % 16 == 0) {
            pthread_mutex_lock(&table);
            while (ball % threads != me) pthread_cond_wait(&turned, &table);
            ++ball;
            pthread_cond_broadcast(&turned);
            pthread_mutex_unlock(&table);
            sem_post(&full);
        }
        if (i % 16 == 8) { sem_wait(&full); __atomic_fetch_add(&taken, 1, __ATOMIC_SEQ_CST); }
    }
    struct timespec until, now;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_nsec += 50 * 1000000;
    if (until.tv_nsec >= 1000000000) { until.tv_nsec -= 1000000000; ++until.tv_sec; }
    pthread_mutex_lock(&table);
    while (pthread_cond_timedwait(&never, &table, &until) != ETIMEDOUT) {}
    pthread_mutex_unlock(&table);
    clock_gettime(CLOCK_REALTIME, &now);
    if (now.tv_sec < until.tv_sec || (now.tv_sec == until.tv_sec && now.tv_nsec < until.tv_nsec - 1000000)) early = 1;
    return 0;
}

static int started, told;
static volatile sig_atomic_t rang;

static void ring(int number) { (void)number; rang = 1; }

static void *yield_until_told(void *forever) {
    __atomic_fetch_add(&started, 1, __ATOMIC_SEQ_CST);
    while (forever || !__atomic_load_n(&told, __ATOMIC_ACQUIRE)) sched_yield();
    return 0;
}

static int yield_until_something_happens(void) {
    pthread_t all[2], last;
    for (int i = 0; i < 2; ++i) if (pthread_create(&all[i], 0, yield_until_told, 0)) return 1;
    while (__atomic_load_n(&started, __ATOMIC_ACQUIRE) != 2) sched_yield();
    signal(SIGUSR1, ring);
    kill(getpid(), SIGUSR1);
    while (!rang) sched_yield();
    __atomic_store_n(&told, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 2; ++i) pthread_join(all[i], 0);
    if (pthread_create(&last, 0, yield_until_told, &last)) return 1; // still yields when main returns
    while (__atomic_load_n(&started, __ATOMIC_ACQUIRE) != 3) sched_yield();
    return 0;
}

int main(int argc, char **argv) {
    threads = argc > 1 ? atoi(argv[1]) : 4;
    rounds = argc > 2 ? atoi(argv[2]) : 16000;
    pthread_t all[64];
    struct timespec from, to;
    sem_init(&full, 0, 0);
    clock_gettime(CLOCK_MONOTONIC, &from);
    for (int i = 0; i < threads; ++i) if (pthread_create(&all[i], 0, work, (void *)(intptr_t)i)) return 1;
    for (int i = 0; i < threads; ++i) pthread_join(all[i], 0);
    clock_gettime(CLOCK_MONOTONIC, &to);
    const long turns = (long)threads * ((rounds + 15) / 16), waits = (long)threads * ((rounds + 7) / 16);
    if (under_lock != (long)threads * rounds || ball != turns || taken != waits || early) {
        printf("%ld of %ld under the lock, %d of %ld turns, %ld of %ld waits%s\n", under_lock, (long)threads * rounds, ball, turns,
               taken, waits, early ? ", a timeout came early" : "");
        return 1;
    }
    if (yield_until_something_happens()) return 1;
    printf("nobody was lost, %ld ms\n", (long)((to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000));
    return 0;
}
