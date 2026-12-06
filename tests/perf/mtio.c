// Guest microbenchmark for tests/perf/bench.py (mt.io*): threads of one process doing descriptor
// I/O at once, each on descriptors of its own. Prints, per case, one line (NS is nanoseconds):
//
//   mtio [-b BUDGET_MS] [-t THREADS] CASE...
//
//   mt.io NS OPS            each thread writes one byte to its own socket pair and reads it back
//                           from the other end, for the time budget: ns per write and read of a
//                           thread. Nothing sleeps; a runtime that runs the descriptor calls of one
//                           process one at a time reports about THREADS times the one-thread number.
//   mt.io-pingpong NS OPS   THREADS / 2 pairs of threads, each pair bouncing one byte back and forth
//                           over a socket pair of its own (each read sleeps until the partner
//                           writes): ns per round trip of a pair.
//   mt.io-blocked NS OPS    one thread sleeps in read(2) of an empty pipe for the whole case while
//                           THREADS - 1 others do mt.io's loop: what a sleeping reader costs the
//                           others (compare with mt.io at THREADS - 1).
//   mt.io-file NS OPS       each thread writes one byte to a regular file of its own with pwrite(2)
//                           and reads it back with pread(2) (an unlinked file in /tmp):
//                           descriptor calls the host kernel does, with nothing shared
//                           between the threads in the runtime above the process's descriptor table.
//
// Each case also checks that its bytes arrive as sent.

#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { MAX_THREADS = 64 };

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void die(const char *what) {
    perror(what);
    exit(1);
}

static unsigned threads = 4;
static uint64_t budget_ns;
static pthread_barrier_t start_line;
static atomic_int stop;

typedef struct {
    unsigned index;
    pthread_t thread;
    int fds[2];
    int partner_fd; // mt.io-pingpong: the other end of the pair's socket
    uint64_t ops;   // done before `stop`
} Worker;

static Worker workers[MAX_THREADS];

static void transfer(int fd, int writing, unsigned char *byte) {
    ssize_t n = writing ? write(fd, byte, 1) : read(fd, byte, 1);
    if (n != 1) die(writing ? "write" : "read");
}

// ---- mt.io and mt.io-blocked ----------------------------------------------------------------------

static void *echo_worker(void *arg) {
    Worker *w = arg;
    pthread_barrier_wait(&start_line);
    uint64_t ops = 0;
    for (unsigned char sent = (unsigned char)w->index; !atomic_load_explicit(&stop, memory_order_relaxed); ++sent) {
        unsigned char got = 0;
        transfer(w->fds[0], 1, &sent);
        transfer(w->fds[1], 0, &got);
        if (got != sent) {
            fprintf(stderr, "mtio: thread %u read %u, wrote %u\n", w->index, got, sent);
            exit(1);
        }
        ++ops;
    }
    w->ops = ops;
    return NULL;
}

static int sleeper_pipe[2];

static void *sleeper(void *arg) {
    (void)arg;
    unsigned char byte = 0;
    pthread_barrier_wait(&start_line);
    transfer(sleeper_pipe[0], 0, &byte);
    if (byte != 0x5a) {
        fprintf(stderr, "mtio: sleeper read %u\n", byte);
        exit(1);
    }
    return NULL;
}

// Runs `count` workers of `body` and, with `sleeping`, one more that sleeps in read(2) meanwhile;
// returns ns per op of a worker (the median worker would hide a starved one, so the total).
static double run_workers(unsigned count, void *(*body)(void *), int sleeping) {
    pthread_t sleeper_thread;
    if (pthread_barrier_init(&start_line, NULL, count + (unsigned)sleeping + 1)) die("pthread_barrier_init");
    atomic_store(&stop, 0);
    for (unsigned i = 0; i < count; ++i) {
        workers[i].index = i;
        workers[i].ops = 0;
        if (pthread_create(&workers[i].thread, NULL, body, &workers[i])) die("pthread_create");
    }
    if (sleeping) {
        if (pipe(sleeper_pipe)) die("pipe");
        if (pthread_create(&sleeper_thread, NULL, sleeper, NULL)) die("pthread_create");
    }
    pthread_barrier_wait(&start_line);
    // The sleeper's read has begun by the time the workers are well under way.
    uint64_t start = now_ns();
    struct timespec budget = {(time_t)(budget_ns / 1000000000u), (long)(budget_ns % 1000000000u)};
    nanosleep(&budget, NULL);
    atomic_store(&stop, 1);
    uint64_t ops = 0;
    for (unsigned i = 0; i < count; ++i) {
        pthread_join(workers[i].thread, NULL);
        ops += workers[i].ops;
    }
    uint64_t elapsed = now_ns() - start;
    if (sleeping) {
        unsigned char byte = 0x5a;
        transfer(sleeper_pipe[1], 1, &byte);
        pthread_join(sleeper_thread, NULL);
        close(sleeper_pipe[0]);
        close(sleeper_pipe[1]);
    }
    pthread_barrier_destroy(&start_line);
    // ns per op of one thread: the time each worker ran over the ops it did, on average.
    return ops ? (double)elapsed * count / (double)ops : 0;
}

static void open_pairs(unsigned count) {
    for (unsigned i = 0; i < count; ++i)
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, workers[i].fds)) die("socketpair");
}

static void close_pairs(unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        close(workers[i].fds[0]);
        close(workers[i].fds[1]);
    }
}

// ---- mt.io-file -----------------------------------------------------------------------------------

static void *file_worker(void *arg) {
    Worker *w = arg;
    int fd = w->fds[0];
    pthread_barrier_wait(&start_line);
    uint64_t ops = 0;
    for (unsigned char sent = (unsigned char)w->index; !atomic_load_explicit(&stop, memory_order_relaxed); ++sent) {
        unsigned char got = 0;
        if (pwrite(fd, &sent, 1, 0) != 1) die("pwrite");
        if (pread(fd, &got, 1, 0) != 1) die("pread");
        if (got != sent) {
            fprintf(stderr, "mtio: thread %u read %u, wrote %u\n", w->index, got, sent);
            exit(1);
        }
        ++ops;
    }
    w->ops = ops;
    return NULL;
}

static void open_files(unsigned count) {
    for (unsigned i = 0; i < count; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "/tmp/mtio-%d-%u.tmp", (int)getpid(), i);
        workers[i].fds[0] = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (workers[i].fds[0] < 0) die(name);
        unlink(name);
        workers[i].fds[1] = -1;
    }
}

// ---- mt.io-pingpong -------------------------------------------------------------------------------

// Worker 2k serves, 2k + 1 asks; they share worker 2k's socket pair.
static void *pingpong_worker(void *arg) {
    Worker *w = arg;
    Worker *pair = &workers[w->index & ~1u];
    int asking = w->index & 1;
    int fd = pair->fds[asking];
    pthread_barrier_wait(&start_line);
    uint64_t ops = 0;
    unsigned char byte = 0;
    for (;;) {
        if (asking) {
            byte = atomic_load_explicit(&stop, memory_order_relaxed) ? 0xff : (unsigned char)(ops & 0x7f);
            transfer(fd, 1, &byte);
            unsigned char back;
            transfer(fd, 0, &back);
            if (back != byte) {
                fprintf(stderr, "mtio: pair %u got %u back for %u\n", w->index / 2, back, byte);
                exit(1);
            }
            if (byte == 0xff) break;
        } else {
            transfer(fd, 0, &byte);
            transfer(fd, 1, &byte);
            if (byte == 0xff) break;
        }
        ++ops;
    }
    w->ops = asking ? ops : 0;
    return NULL;
}

int main(int argc, char **argv) {
    uint64_t budget_ms = 200;
    int opt;
    while ((opt = getopt(argc, argv, "b:t:")) != -1) {
        if (opt == 'b') budget_ms = strtoull(optarg, NULL, 10);
        else if (opt == 't') threads = (unsigned)strtoul(optarg, NULL, 10);
        else {
            fprintf(stderr, "usage: mtio [-b BUDGET_MS] [-t THREADS] CASE...\n");
            return 2;
        }
    }
    if (threads < 1 || threads > MAX_THREADS) {
        fprintf(stderr, "mtio: 1 to %d threads\n", MAX_THREADS);
        return 2;
    }
    budget_ns = budget_ms * 1000000u;
    for (int i = optind; i < argc; ++i) {
        const char *name = argv[i];
        double ns;
        uint64_t ops = 0;
        unsigned count = threads;
        if (!strcmp(name, "mt.io") || !strcmp(name, "mt.io-blocked")) {
            int sleeping = !strcmp(name, "mt.io-blocked");
            if (sleeping && count > 1) --count;
            open_pairs(count);
            ns = run_workers(count, echo_worker, sleeping);
            close_pairs(count);
        } else if (!strcmp(name, "mt.io-file")) {
            open_files(count);
            ns = run_workers(count, file_worker, 0);
            for (unsigned w = 0; w < count; ++w) close(workers[w].fds[0]);
        } else if (!strcmp(name, "mt.io-pingpong")) {
            count = threads < 2 ? 2 : threads & ~1u;
            for (unsigned p = 0; p < count; p += 2)
                if (socketpair(AF_UNIX, SOCK_STREAM, 0, workers[p].fds)) die("socketpair");
            ns = run_workers(count, pingpong_worker, 0) / 2; // only the askers count: per pair
            for (unsigned p = 0; p < count; p += 2) {
                close(workers[p].fds[0]);
                close(workers[p].fds[1]);
            }
        } else {
            fprintf(stderr, "mtio: unknown case %s\n", name);
            return 2;
        }
        for (unsigned w = 0; w < count; ++w) ops += workers[w].ops;
        printf("%s %.1f %llu\n", name, ns, (unsigned long long)ops);
        fflush(stdout);
    }
    return 0;
}
