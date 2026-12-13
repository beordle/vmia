// Two identical workers. Only the choice of shared vs separate counters changes.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { STEPS = 250000 };
static _Alignas(256) uint64_t words[64];
static pthread_barrier_t start;
struct job {
    uint64_t *word;
    uint64_t cpu, begin, end, tickets;
};

static uint64_t now(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts)) exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

extern uint64_t count(uint64_t *word, unsigned long steps);
// Keep the loop in one unit. Check both the old and new register after
// a successful update. The same code runs on an ordinary Linux CPU.
__asm__(".text\n"
        ".p2align 10\n"
        "count: mov x12, x0; mov x0, #0\n"
        "1: ldxr x8, [x12]; add x10, x8, #1; stxr w9, x10, [x12]; cbnz w9, 1b\n"
        "   sub x10, x10, x8; cmp x10, #1; b.ne 2f\n"
        "   add x0, x0, x8; subs x1, x1, #1; b.ne 1b; ret\n"
        "2: brk #0\n");

static void *worker(void *arg) {
    struct job *job = arg;
    pthread_barrier_wait(&start);
    job->begin = now(CLOCK_MONOTONIC);
    uint64_t cpu = now(CLOCK_THREAD_CPUTIME_ID);
    job->tickets = count(job->word, STEPS);
    job->cpu = now(CLOCK_THREAD_CPUTIME_ID) - cpu;
    job->end = now(CLOCK_MONOTONIC);
    return NULL;
}

static int run(int shared) {
    words[0] = words[32] = 0;
    struct job jobs[2] = {{.word = words}, {.word = words + (shared ? 0 : 32)}};
    pthread_t threads[2];
    for (int i = 0; i < 2; ++i)
        if (pthread_create(&threads[i], NULL, worker, &jobs[i])) return 2;
    for (int i = 0; i < 2; ++i)
        if (pthread_join(threads[i], NULL)) return 3;
    uint64_t n = shared ? STEPS * 2 : STEPS;
    if (words[0] != n || words[32] != 2 * STEPS - n ||
        jobs[0].tickets + jobs[1].tickets != (uint64_t)STEPS * (n - 1)) return 4;
    uint64_t first = jobs[0].begin < jobs[1].begin ? jobs[0].begin : jobs[1].begin;
    uint64_t last = jobs[0].end > jobs[1].end ? jobs[0].end : jobs[1].end;
    printf("%s cpu_us=%llu wall_us=%llu\n", shared ? "shared" : "separate",
           (unsigned long long)((jobs[0].cpu + jobs[1].cpu) / 1000),
           (unsigned long long)((last - first) / 1000));
    return 0;
}

int main(void) {
    if (pthread_barrier_init(&start, NULL, 2)) return 1;
    for (int i = 0; i < 4; ++i)
        if (run(i & 1) || run(!(i & 1))) return 5;
    return pthread_barrier_destroy(&start) != 0;
}
