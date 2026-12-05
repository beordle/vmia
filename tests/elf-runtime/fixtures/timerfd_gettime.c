// An expired timer remains readable after its remaining time has been queried.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int fail(const char *operation) {
    perror(operation);
    return 2;
}

static void print_spec(const char *phase, const struct itimerspec *spec) {
    printf("%s remaining=%lld.%09ld interval=%lld.%09ld\n", phase,
           (long long)spec->it_value.tv_sec, spec->it_value.tv_nsec,
           (long long)spec->it_interval.tv_sec, spec->it_interval.tv_nsec);
}

static int valid_remaining(const struct itimerspec *spec, int periodic) {
    if (spec->it_interval.tv_sec != (periodic ? 60 : 0) || spec->it_interval.tv_nsec != 0) return 0;
    if (periodic) return spec->it_value.tv_sec >= 30 && spec->it_value.tv_sec <= 60;
    return spec->it_value.tv_sec == 0 && spec->it_value.tv_nsec == 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    int periodic = strcmp(argv[1], "periodic") == 0;
    if (!periodic && strcmp(argv[1], "one-shot") != 0) return 2;
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    if (fd < 0) return fail("timerfd_create");

    struct itimerspec timer = { .it_interval = { .tv_sec = periodic ? 60 : 0 } };
    if (clock_gettime(CLOCK_MONOTONIC, &timer.it_value) < 0) return fail("clock_gettime");
    if (timer.it_value.tv_sec > 0) --timer.it_value.tv_sec;
    if (!timer.it_value.tv_sec && !timer.it_value.tv_nsec) timer.it_value.tv_nsec = 1;
    if (timerfd_settime(fd, TFD_TIMER_ABSTIME, &timer, NULL) < 0) return fail("timerfd_settime");
    struct pollfd pending = { .fd = fd, .events = POLLIN };
    int ready = poll(&pending, 1, 5000);
    if (ready != 1 || !(pending.revents & POLLIN)) {
        fprintf(stderr, "PRECONDITION poll result=%d events=%d\n", ready, pending.revents);
        return 2;
    }

    struct itimerspec before, after;
    if (timerfd_gettime(fd, &before) < 0) return fail("timerfd_gettime before read");
    print_spec("BEFORE_READ", &before);
    uint64_t expirations = 0;
    ssize_t bytes = read(fd, &expirations, sizeof expirations);
    int error = bytes < 0 ? errno : 0;
    printf("READ bytes=%zd errno=%d count=%llu\n", bytes, error, (unsigned long long)expirations);
    if (timerfd_gettime(fd, &after) < 0) return fail("timerfd_gettime after read");
    print_spec("AFTER_READ", &after);
    uint64_t next_count = 0;
    ssize_t next = read(fd, &next_count, sizeof next_count);
    int next_error = next < 0 ? errno : 0;
    printf("SECOND_READ bytes=%zd errno=%d\n", next, next_error);
    return !(valid_remaining(&before, periodic) && valid_remaining(&after, periodic) &&
             bytes == sizeof expirations && expirations == 1 && next == -1 && next_error == EAGAIN);
}
