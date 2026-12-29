// A process that hangs, for selftest.sh: a thread waits for a futex no one wakes, and the first
// thread waits for that one ("stuck") or runs on ("spins"). state.py has to tell which, and where.

#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile uint32_t word = 7;

__attribute__((noinline)) static void waits_here(void) {
    while (word == 7) syscall(SYS_futex, &word, FUTEX_WAIT, 7, NULL, NULL, 0);
    __asm__ volatile(""); // no tail call: this function is on the stack
}

static void *waiter(void *unused) {
    waits_here();
    return unused;
}

__attribute__((noinline)) static void spins_here(void) {
    while (word == 7) __asm__ volatile("");
}

int main(int count, char **words) {
    pthread_t thread;
    if (count < 2 || pthread_create(&thread, NULL, waiter, NULL)) return 2;
    if (!strcmp(words[1], "spins")) spins_here();
    return pthread_join(thread, NULL);
}
