// fast_calls: system calls so quick that an engine may make them without leaving the guest's code.
// A signal that comes between two of them is taken at once, however many follow without one that
// waits; and each call returns what it should, the registers a call sets included.
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t taken;
static void on_signal(int signal) { (void)signal; ++taken; }

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * INT64_C(1000000000) + t.tv_nsec;
}

static __attribute__((noinline)) long call2(long number, long a, long b) {
    long result;
    __asm__ volatile("syscall" : "=a"(result) : "a"(number), "D"(a), "S"(b) : "rcx", "r11", "memory");
    return result;
}

int main(void) {
    struct sigaction action = {.sa_handler = on_signal};
    sigaction(SIGALRM, &action, NULL);
    long parent = getppid(), wrong = 0;
    unsigned late = 0;
    for (unsigned round = 0; round < 40; ++round) {
        int before = taken;
        struct itimerval timer = {.it_value.tv_usec = 3000};
        int64_t due = now_ns() + 3000000;
        setitimer(ITIMER_REAL, &timer, NULL);
        // The clock is read seldom: it is itself a call an engine may answer in another way.
        for (unsigned long n = 1; taken == before; ++n) {
            wrong += call2(SYS_getppid, 0, 0) != parent;
            if (n % 4096 == 0 && now_ns() - due > INT64_C(2000000000)) { ++late; break; }
        }
    }
    unsigned long base, other = 0x1234000, got = 0;
    call2(SYS_arch_prctl, ARCH_GET_GS, (long)&base);
    for (unsigned i = 0; i < 200000; ++i) {
        uint16_t selector = 1;
        wrong += call2(SYS_arch_prctl, ARCH_SET_GS, (long)(other + i)) != 0;
        __asm__ volatile("mov %%gs, %w0" : "=r"(selector));
        wrong += selector != 0;
        if (i % 1000) continue;
        wrong += call2(SYS_arch_prctl, ARCH_GET_GS, (long)&got) != 0 || got != other + i;
    }
    call2(SYS_arch_prctl, ARCH_SET_GS, (long)base);
    printf("signals taken %d of 40, late %u, wrong results %ld\n", (int)taken, late, wrong);
    return taken != 40 || late || wrong;
}
