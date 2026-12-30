// Signals to threads that run at the same time (core/task/sys_signal.c). One thread installs a
// handler, sends the signal to every other thread, waits until each has answered from it and then
// ignores the signal, over and over: what musl's __synccall and its emulated membarrier do, which
// every setuid, setrlimit and dlopen of a program with threads comes to. A thread the signal ends
// (its default action, or a frame that did not fit) takes the process with it.
//
//   thread_signals [ROUNDS (25)]
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { THREADS = 8 };

static sem_t answered;
static _Atomic int stop;
static _Atomic int tids[THREADS];
static _Atomic uint64_t handled, wrong;
static _Atomic unsigned word;

static void handler(int signal, siginfo_t *info, void *context) {
    (void)context;
    if (signal != SIGRTMIN + 5 || info->si_code != SI_TKILL || info->si_pid != getpid()) atomic_fetch_add(&wrong, 1);
    atomic_fetch_add(&handled, 1);
    sem_post(&answered);
}

// What a thread does when the signal comes: compute, change its memory, sleep, wait on a futex, make calls.
static void *thread(void *argument) {
    int number = (int)(intptr_t)argument;
    atomic_store(&tids[number], (int)syscall(SYS_gettid));
    volatile double sum = 0;
    for (unsigned i = 0; !atomic_load(&stop); ++i) {
        switch (number % 5) {
        case 0:
            for (int k = 0; k < 2000; ++k) sum += k * 0.5;
            break;
        case 1: {
            unsigned char *p = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) { atomic_fetch_add(&wrong, 1); break; }
            p[i % (1 << 16)] = 1;
            munmap(p, 1 << 16);
            break;
        }
        case 2: nanosleep(&(struct timespec){0, 50000}, NULL); break;
        case 3: {
            struct timespec wait = {0, 2000000};
            syscall(SYS_futex, &word, 0 /* FUTEX_WAIT */, atomic_load(&word), &wait, NULL, 0);
            break;
        }
        default: getppid(); break;
        }
    }
    return NULL;
}

int main(int argc, char **argv) {
    int rounds = argc > 1 ? atoi(argv[1]) : 25;
    pthread_t threads[THREADS];
    sem_init(&answered, 0, 0);
    for (int i = 0; i < THREADS; ++i) {
        if (pthread_create(&threads[i], NULL, thread, (void *)(intptr_t)i)) return perror("pthread_create"), 1;
        while (!atomic_load(&tids[i])) usleep(100);
    }
    for (int round = 0; round < rounds; ++round) {
        struct sigaction action = {.sa_sigaction = handler, .sa_flags = SA_SIGINFO | SA_RESTART}, old;
        sigfillset(&action.sa_mask);
        sigaction(SIGRTMIN + 5, &action, &old);
        for (int i = 0; i < THREADS; ++i)
            if (syscall(SYS_tkill, atomic_load(&tids[i]), SIGRTMIN + 5)) return perror("tkill"), 1;
        for (int i = 0; i < THREADS; ++i)
            while (sem_wait(&answered) && errno == EINTR) {}
        signal(SIGRTMIN + 5, SIG_IGN);
        atomic_fetch_add(&word, 1);
        syscall(SYS_futex, &word, 1 /* FUTEX_WAKE */, 64, NULL, NULL, 0);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < THREADS; ++i) pthread_join(threads[i], NULL);
    printf("thread signals %s, %llu of %llu taken\n", atomic_load(&wrong) ? "FAILED" : "ok",
           (unsigned long long)atomic_load(&handled), (unsigned long long)rounds * THREADS);
    return atomic_load(&wrong) != 0;
}
