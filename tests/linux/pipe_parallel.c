// Pipes of different processes are used at once: a write and a read of a pipe cost about the same
// whether another three processes write and read pipes of their own at the same time or not, as on
// Linux, where a pipe has a lock of its own. A Windows program under Wine has many threads in
// several processes, each talking to its server (wineserver) through pipes of its own; a runtime
// whose pipes of an instance shared one lock made each of them wait for all the others.
//
// PROCS processes (at most the CPUs there are, at least 2) each write and read a pipe of their own,
// non-blocking, one 64-byte message at a time; another process holds every pipe too, as the server
// holds its clients' (under vmia they are then the instance's pipes, not one process's). The test
// measures ns per write and read with one such process and with PROCS at once, and fails when PROCS
// at once take more than RATIO times as long. Each measure is the best of a few, interleaved, so
// that a busy machine does not fail it: at least MIN_TRIES, at most TRIES, stopping once within
// RATIO. A failure prints every try.
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { MAX_PROCS = 4, ROUNDS = 100000, MIN_TRIES = 3, TRIES = 10 };
static const double RATIO = 2.5;

static double now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}

// ns per write and read, the mean of `procs` processes that do it at once.
static double measure(int procs) {
    double *result = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (result == MAP_FAILED) return -1;
    volatile int *ready = (volatile int *)(result + MAX_PROCS), *go = ready + 1;
    int hold[2];
    if (pipe(hold)) return -1;
    pid_t holder = fork(); // made first, so that it holds every pipe made after it too
    if (holder < 0) return -1;
    if (!holder) {
        char c;
        close(hold[1]);
        while (read(hold[0], &c, 1) > 0) {
        }
        _exit(0);
    }
    close(hold[0]);
    pid_t workers[MAX_PROCS];
    for (int p = 0; p < procs; ++p) {
        workers[p] = fork();
        if (workers[p] < 0) return -1;
        if (!workers[p]) {
            int fds[2];
            if (pipe2(fds, O_NONBLOCK)) _exit(1);
            // The holder gets both ends as a server gets its client's: by fork, here before it.
            __atomic_fetch_add(ready, 1, __ATOMIC_SEQ_CST);
            while (!__atomic_load_n(go, __ATOMIC_ACQUIRE)) {
            }
            char buf[64] = {0};
            double t0 = now_ns();
            for (int i = 0; i < ROUNDS; ++i)
                if (write(fds[1], buf, sizeof(buf)) != (ssize_t)sizeof(buf) ||
                    read(fds[0], buf, sizeof(buf)) != (ssize_t)sizeof(buf))
                    _exit(2);
            result[p] = (now_ns() - t0) / ROUNDS;
            _exit(0);
        }
    }
    while (__atomic_load_n(ready, __ATOMIC_ACQUIRE) < procs) usleep(1000);
    __atomic_store_n(go, 1, __ATOMIC_RELEASE);
    double sum = 0;
    int failed = 0;
    for (int p = 0; p < procs; ++p) {
        int status;
        if (waitpid(workers[p], &status, 0) != workers[p] || !WIFEXITED(status) || WEXITSTATUS(status)) failed = 1;
        sum += result[p];
    }
    close(hold[1]);
    waitpid(holder, NULL, 0);
    munmap(result, 4096);
    return failed ? -1 : sum / procs;
}

int main(void) {
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    int procs = cpus < MAX_PROCS ? (int)cpus : MAX_PROCS;
    if (procs < 2) {
        printf("pipe_parallel: one CPU, nothing runs at once; skipped\npipe_parallel ok\n");
        return 0;
    }
    double alone[TRIES], together[TRIES], best_alone = 0, best_together = 0;
    int tries = 0;
    while (tries < TRIES) {
        alone[tries] = measure(1);
        together[tries] = measure(procs);
        if (alone[tries] <= 0 || together[tries] <= 0) {
            printf("pipe_parallel: a process failed\n");
            return 1;
        }
        if (!tries || alone[tries] < best_alone) best_alone = alone[tries];
        if (!tries || together[tries] < best_together) best_together = together[tries];
        ++tries;
        if (tries >= MIN_TRIES && best_together <= RATIO * best_alone) break;
    }
    printf("pipe_parallel: write+read %.0f ns alone, %.0f ns with %d at once (%.2fx, best of %d)\n", best_alone,
           best_together, procs, best_together / best_alone, tries);
    if (best_together <= RATIO * best_alone) {
        printf("pipe_parallel ok\n");
        return 0;
    }
    for (int i = 0; i < tries; ++i) printf("  try %d: %.0f ns alone, %.0f ns at once\n", i, alone[i], together[i]);
    printf("pipe_parallel FAILED: more than %.1f times as long at once\n", RATIO);
    return 1;
}
