#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Atomic int ready;
static _Atomic int done;
static int word;

static void *waiter(void *unused) {
    (void)unused;
    atomic_store(&ready, 1);
    struct timespec limit = {.tv_sec = 2};
    int result = (int)syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, &limit, NULL, 0);
    atomic_store(&done, result == 0 ? 1 : -1);
    return NULL;
}

static void pause_briefly(void) {
    struct timespec delay = {.tv_nsec = 50000000};
    nanosleep(&delay, NULL);
}

int main(void) {
    int to_child[2], from_child[2];
    if (pipe(to_child) || pipe(from_child)) return 1;
    int child = fork();
    if (child < 0) return 2;
    pthread_t thread;
    if (!child) {
        close(to_child[1]);
        close(from_child[0]);
        if (pthread_create(&thread, NULL, waiter, NULL)) _exit(3);
        while (!atomic_load(&ready)) pause_briefly();
        if (write(from_child[1], "R", 1) != 1) _exit(4);
        char signal;
        if (read(to_child[0], &signal, 1) != 1) _exit(5);
        int woke = (int)syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
        pthread_join(thread, NULL);
        _exit(woke == 1 && atomic_load(&done) == 1 ? 0 : 6);
    }
    close(to_child[0]);
    close(from_child[1]);
    char signal;
    if (read(from_child[0], &signal, 1) != 1) return 7;
    pause_briefly();
    if (pthread_create(&thread, NULL, waiter, NULL)) return 8;
    while (!atomic_load(&ready)) pause_briefly();
    pause_briefly();
    int woke = (int)syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
    pthread_join(thread, NULL);
    int local = atomic_load(&done);
    if (write(to_child[1], "W", 1) != 1) return 9;
    int status;
    if (waitpid(child, &status, 0) != child) return 10;
    if (woke != 1 || local != 1 || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "private futex parent wake=%d done=%d child status=%d\n", woke, local, status);
        return 11;
    }
    puts("private futex process isolation passed");
    return 0;
}
