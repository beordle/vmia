// membarrier(2), checked against the native kernel as the oracle: tests/linux/run.sh runs this
// program natively and under the worker, and it exits 0 only when what it sees is Linux's.
//
// The errors and what fork and execve do to a registration, then what the call is for: two threads
// that each store to one word and load the other's, where the fast one has no fence at all. With
// membarrier between the slow one's store and its load, one of the two sees the other's store.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { QUERY = 0, GLOBAL = 1, REGISTER_GLOBAL_EXPEDITED = 4, PRIVATE = 8, REGISTER_PRIVATE = 16, REGISTRATIONS = 512 };

static int failures;

static long membarrier(int command, unsigned flags) {
    long result = syscall(SYS_membarrier, command, flags, 0);
    return result < 0 ? -errno : result;
}

static void expect(const char *what, long got, long want) {
    if (got == want) return;
    fprintf(stderr, "%s: %ld, not %ld\n", what, got, want);
    ++failures;
}

static void ended_well(const char *what, pid_t child) {
    int status = -1;
    if (waitpid(child, &status, 0) != child || status) expect(what, status, 0);
}

// ---- The barrier ----------------------------------------------------------------------------------

static _Alignas(64) atomic_int fast_word;
static _Alignas(64) atomic_int slow_word;
static _Alignas(64) atomic_int round_of, fast_done;
static int fast_saw, rounds;

static void *fast(void *unused) {
    (void)unused;
    for (int round = 1; round <= rounds; ++round) {
        while (atomic_load_explicit(&round_of, memory_order_acquire) != round) sched_yield();
        atomic_store_explicit(&fast_word, round, memory_order_relaxed);
        atomic_signal_fence(memory_order_seq_cst); // the compiler's order only
        fast_saw = atomic_load_explicit(&slow_word, memory_order_relaxed);
        atomic_store_explicit(&fast_done, round, memory_order_release);
    }
    return NULL;
}

static void both_ways(void) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, fast, NULL)) abort();
    int missed = 0;
    for (int round = 1; round <= rounds; ++round) {
        atomic_store_explicit(&round_of, round, memory_order_release);
        atomic_store_explicit(&slow_word, round, memory_order_relaxed);
        if (membarrier(PRIVATE, 0)) ++failures;
        int saw = atomic_load_explicit(&fast_word, memory_order_relaxed);
        while (atomic_load_explicit(&fast_done, memory_order_acquire) != round) sched_yield();
        missed += saw != round && fast_saw != round;
    }
    pthread_join(thread, NULL);
    expect("rounds in which neither thread saw the other's store", missed, 0);
}

// ---- Several threads that ask at once, beside one that never leaves its loop -----------------------

static atomic_int stop;

static void *spins(void *unused) {
    (void)unused;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {}
    return NULL;
}

static void *asks(void *unused) {
    (void)unused;
    long wrong = 0;
    for (int i = 0; i < 20; ++i) wrong += membarrier(PRIVATE, 0) != 0;
    return (void *)wrong;
}

static void at_once(void) {
    pthread_t spinner, asking[3];
    if (pthread_create(&spinner, NULL, spins, NULL)) abort();
    for (int i = 0; i < 3; ++i)
        if (pthread_create(&asking[i], NULL, asks, NULL)) abort();
    for (int i = 0; i < 3; ++i) {
        void *wrong;
        pthread_join(asking[i], &wrong);
        expect("calls that failed", (long)wrong, 0);
    }
    atomic_store(&stop, 1);
    pthread_join(spinner, NULL);
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1][0] == 'x') { // the program an execve started
        expect("after execve", membarrier(PRIVATE, 0), -EPERM);
        return failures;
    }
    rounds = argc > 1 ? atoi(argv[1]) : 2000;
    long commands = membarrier(QUERY, 0);
    if (commands < 0) {
        printf("membarrier: %s\n", commands == -ENOSYS ? "not on this host" : "failed");
        return 1;
    }
    expect("QUERY's private expedited commands", commands & (PRIVATE | REGISTER_PRIVATE), PRIVATE | REGISTER_PRIVATE);
    expect("command -1", membarrier(-1, 0), -EINVAL);
    expect("two commands", membarrier(PRIVATE | REGISTER_PRIVATE, 0), -EINVAL);
    expect("QUERY with a flag", membarrier(QUERY, 1), -EINVAL);
    expect("not registered", membarrier(PRIVATE, 0), -EPERM);
    expect("register", membarrier(REGISTER_PRIVATE, 0), 0);
    expect("register again", membarrier(REGISTER_PRIVATE, 0), 0);
    expect("registered", membarrier(PRIVATE, 0), 0);
    expect("registered, with a flag", membarrier(PRIVATE, 1), -EINVAL);
    if (commands & REGISTRATIONS) expect("registrations", membarrier(REGISTRATIONS, 0), REGISTER_PRIVATE);
    if (commands & GLOBAL) expect("global", membarrier(GLOBAL, 0), 0);
    pid_t child = fork();
    if (!child) {
        expect("in a fork child", membarrier(PRIVATE, 0), 0);
        if (failures) _exit(1);
        execl("/proc/self/exe", "membarrier", "x", NULL);
        _exit(1);
    }
    ended_well("the fork child", child);
    child = vfork();
    if (!child) {
        execl("/proc/self/exe", "membarrier", "x", NULL);
        _exit(1);
    }
    ended_well("the vfork child", child);
    expect("after a vfork child's execve", membarrier(PRIVATE, 0), 0);
    both_ways();
    at_once();
    if (!failures) puts("membarrier ok");
    return failures != 0;
}
