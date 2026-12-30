// A signal another thread sends, then a wait: the wait sleeps until it is woken, however late the
// interruption that came with the signal gets to the host thread (--debug kick-gap, tests/linux/run.sh).
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { ROUNDS = 40 };

static atomic_int handled, waiting, done;
static atomic_uint word;

static void handler(int signal) {
    (void)signal;
    atomic_fetch_add(&handled, 1);
}

// CPUID is the engine's to answer, outside any system call: the thread passes a safe point after it.
static void reaches_a_safe_point(void) {
    unsigned a = 0, b, c = 0, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
}

static void rest(long us) { nanosleep(&(struct timespec){.tv_nsec = us * 1000}, NULL); }

static void *sender(void *argument) {
    pid_t target = *(pid_t *)argument;
    for (int round = 1; round <= ROUNDS; ++round) {
        if (syscall(SYS_tgkill, getpid(), target, SIGUSR1)) abort();
        while (atomic_load(&waiting) < round) rest(100);
        rest(2000);
        atomic_store(&word, (unsigned)round);
        syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        for (int looks = 0; atomic_load(&done) < round; ++looks) {
            if (looks > 5000) { // no signal ends this: one would interrupt the thread anew
                printf("FAILED: round %d: a wait that was woken goes on\n", round);
                fflush(stdout);
                _exit(1);
            }
            rest(1000);
        }
    }
    return NULL;
}

int main(void) {
    sigaction(SIGUSR1, &(struct sigaction){.sa_handler = handler, .sa_flags = SA_RESTART}, NULL);
    pid_t self = (pid_t)syscall(SYS_gettid);
    pthread_t thread;
    if (pthread_create(&thread, NULL, sender, &self)) return 2;
    for (int round = 1; round <= ROUNDS; ++round) {
        while (atomic_load(&handled) < round) reaches_a_safe_point();
        atomic_store(&waiting, round);
        while (atomic_load(&word) < (unsigned)round)
            syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, (unsigned)round - 1, NULL, NULL, 0);
        atomic_store(&done, round);
    }
    pthread_join(thread, NULL);
    puts("PASSED");
    return 0;
}
