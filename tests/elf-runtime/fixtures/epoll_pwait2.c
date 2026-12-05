#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_epoll_pwait2
#define SYS_epoll_pwait2 441
#endif

static volatile sig_atomic_t handled;

static void handle(int signal) { handled = signal; }

static long wait_epoll(int epoll, struct epoll_event *out, const struct timespec *timeout,
                       const uint64_t *mask, size_t size) {
    return syscall(SYS_epoll_pwait2, epoll, out, 1, timeout, mask, size);
}

static int check_mask(int epoll) {
    struct sigaction action = {.sa_handler = handle, .sa_flags = SA_RESTART};
    sigset_t blocked;
    sigemptyset(&action.sa_mask);
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    if (sigaction(SIGUSR1, &action, NULL) || sigprocmask(SIG_BLOCK, &blocked, NULL) || raise(SIGUSR1)) return 1;

    struct epoll_event out;
    const uint64_t mask = 0;
    const struct timespec timeout = {.tv_sec = 1};
    long result = wait_epoll(epoll, &out, &timeout, &mask, sizeof(mask));
    if (result != -1 || errno != EINTR || handled != SIGUSR1) return 1;
    if (sigprocmask(SIG_SETMASK, NULL, &blocked) || sigismember(&blocked, SIGUSR1) != 1) return 1;
    return 0;
}

int main(void) {
    int epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event out;
    struct timespec zero = {0};
    const uint64_t mask = 0;
    if (epoll < 0 || wait_epoll(epoll, &out, &zero, NULL, 0) != 0) {
        perror("epoll_pwait2 nonblocking");
        return 1;
    }
    const struct timespec invalid = {.tv_nsec = 1000000000};
    if (wait_epoll(epoll, &out, &invalid, NULL, 0) != -1 || errno != EINVAL) return 1;
    if (wait_epoll(epoll, &out, (const struct timespec *)(uintptr_t)1, NULL, 0) != -1 || errno != EFAULT) return 1;
    if (wait_epoll(epoll, &out, &zero, &mask, 1) != -1 || errno != EINVAL) return 1;

    struct timespec timeout = {.tv_nsec = 500000};
    struct timespec start, end;
    if (clock_gettime(CLOCK_MONOTONIC, &start) || wait_epoll(epoll, &out, &timeout, NULL, 0) != 0 ||
        clock_gettime(CLOCK_MONOTONIC, &end)) return 1;
    int64_t elapsed = (int64_t)(end.tv_sec - start.tv_sec) * INT64_C(1000000000) + end.tv_nsec - start.tv_nsec;
    if (elapsed < 500000 || timeout.tv_sec != 0 || timeout.tv_nsec != 500000) return 1;
    if (check_mask(epoll)) {
        fputs("temporary epoll_pwait2 signal mask failed\n", stderr);
        return 1;
    }
    int counter = eventfd(1, EFD_CLOEXEC);
    struct epoll_event interest = {.events = EPOLLIN, .data.u64 = 42};
    if (counter < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, counter, &interest) ||
        wait_epoll(epoll, &out, NULL, NULL, 0) != 1 || out.events != EPOLLIN || out.data.u64 != 42) return 1;
    puts("epoll_pwait2 validated timeout, readiness and temporary signal mask");
    return 0;
}
