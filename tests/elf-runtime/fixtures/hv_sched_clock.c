// One vCPU forces the two threads to reuse the same host execution slot.
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static int done[2];
static clockid_t sleeper;
static int64_t burned, drift;

static int64_t ns(clockid_t clock) {
    struct timespec ts;
    assert(!clock_gettime(clock, &ts));
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void *burn(void *unused) {
    (void)unused;
    int64_t other = ns(sleeper);
    int64_t start = ns(CLOCK_THREAD_CPUTIME_ID), now = start;
    do {
        for (volatile int i = 0; i < 20000; ++i) {}
        sched_yield();
        int64_t next = ns(CLOCK_THREAD_CPUTIME_ID);
        assert(next >= now);
        now = next;
    } while (now - start < 30000000);
    burned = now - start;
    drift = ns(sleeper) - other;
    assert(write(done[1], "x", 1) == 1);
    return NULL;
}

int main(void) {
    assert(!pipe(done));
    assert(!pthread_getcpuclockid(pthread_self(), &sleeper));
    int64_t start = ns(CLOCK_THREAD_CPUTIME_ID), total = ns(CLOCK_PROCESS_CPUTIME_ID);
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, burn, NULL));
    char c;
    assert(read(done[0], &c, 1) == 1 && c == 'x');
    assert(!pthread_join(worker, NULL));
    int64_t mine = ns(CLOCK_THREAD_CPUTIME_ID) - start;
    int64_t all = ns(CLOCK_PROCESS_CPUTIME_ID) - total;
    printf("cpu ns: busy=%lld sleeper=%lld remote drift=%lld process=%lld\n",
           (long long)burned, (long long)mine, (long long)drift, (long long)all);
    fflush(stdout);
    assert(drift >= 0 && drift < burned / 2);
    assert(mine >= 0 && mine < burned / 2);
    assert(all >= burned && all < burned + mine + 10000000);
    struct rusage usage;
    assert(!getrusage(RUSAGE_THREAD, &usage));
    int64_t charged = (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1000000000LL +
                      (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) * 1000LL;
    assert(charged < burned / 2);
    return 0;
}
