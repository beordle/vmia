// PUSHF while signals come: the pushed RFLAGS never has TF, which only a single-stepping program
// sets. One thread runs long straight runs of PUSHFQ and POPFQ (the way Wine's system call
// dispatcher saves a context's EFlags and later restores them); another sends it SIGUSR1 as fast as
// it can. A worker that runs translated code steps a thread through its block to a safe point to
// deliver a signal, with the host's TF: a PUSHFQ stepped so must not show it, or the POPFQ that
// takes the image back turns the guest's own single-stepping on and it gets a SIGTRAP it never
// asked for (Wine: "Unhandled exception 0x80000004", EXCEPTION_SINGLE_STEP). Natively neither
// happens.

#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile int stop, ready;
static volatile pid_t target;
static volatile unsigned long traps, signals, rounds, leaks;

static void on_usr1(int sig) { (void)sig; }

static void on_trap(int sig, siginfo_t *info, void *context) {
    (void)sig, (void)info, (void)context;
    ++traps;
}

// 32 PUSHFQ images ORed together, each taken back by POPFQ as Wine's dispatcher does: what TF they
// had, and the SIGTRAPs that a TF taken back raises.
#define PUSHF_POPF " pushfq\n mov (%%rsp), %%rax\n or %%rax, %%rdx\n popfq\n lea 1(%%rcx), %%rcx\n"
#define EIGHT PUSHF_POPF PUSHF_POPF PUSHF_POPF PUSHF_POPF PUSHF_POPF PUSHF_POPF PUSHF_POPF PUSHF_POPF

static void *spin(void *arg) {
    (void)arg;
    target = (pid_t)syscall(SYS_gettid);
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    while (!stop) {
        uint64_t seen = 0, count = 0;
        __asm__ volatile("xor %%edx, %%edx\n" EIGHT EIGHT EIGHT EIGHT
                         : "=d"(seen), "+c"(count)
                         :
                         : "rax", "cc", "memory");
        if (seen & 0x100) ++leaks;
        ++rounds;
    }
    return NULL;
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_trap;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGTRAP, &sa, NULL);
    pthread_t thread;
    if (pthread_create(&thread, NULL, spin, NULL)) return 2;
    while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) sched_yield();
    struct timespec start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    pid_t pid = getpid();
    do {
        for (int i = 0; i < 64; ++i) {
            syscall(SYS_tgkill, pid, target, SIGUSR1);
            ++signals;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
    } while ((now.tv_sec - start.tv_sec) * 1000000000L + (now.tv_nsec - start.tv_nsec) < 2000000000L);
    stop = 1;
    pthread_join(thread, NULL);
    if (leaks || traps) {
        printf("pushf_steer: TF in %lu of %lu rounds, %lu SIGTRAPs, %lu signals\n", leaks, rounds, traps, signals);
        return 1;
    }
    printf("pushf_steer ok\n");
    fprintf(stderr, "pushf_steer: %lu rounds, %lu signals\n", rounds, signals);
    return 0;
}
