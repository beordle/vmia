// The raw select timeval ABI normalizes microseconds before validating the duration.
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static long select_ready(int fd, struct timeval *timeout) {
    uint64_t set = UINT64_C(1) << fd;
    return syscall(SYS_select, fd + 1, &set, NULL, NULL, timeout);
}

static int check_zero(int fd, long seconds, long microseconds) {
    struct timeval timeout = {.tv_sec = seconds, .tv_usec = microseconds};
    return select_ready(fd, &timeout) == 1 && timeout.tv_sec == seconds && timeout.tv_usec == microseconds;
}

int main(void) {
    int ends[2];
    if (pipe(ends) || ends[0] >= 64 || write(ends[1], "x", 1) != 1) return 1;

    struct timeval timeout = {.tv_sec = 0, .tv_usec = 1200000};
    if (select_ready(ends[0], &timeout) != 1 || timeout.tv_sec < 0 || timeout.tv_sec > 1 ||
        timeout.tv_usec < 0 || timeout.tv_usec >= 1000000) {
        fputs("select did not carry excess microseconds into the seconds field\n", stderr);
        return 1;
    }
    if (!check_zero(ends[0], -1, 1000000) || !check_zero(ends[0], 1, -1000000)) {
        fputs("select must leave a timeval that normalizes to zero untouched\n", stderr);
        return 1;
    }

    timeout = (struct timeval){.tv_sec = 1, .tv_usec = -1};
    if (select_ready(ends[0], &timeout) != -1 || errno != EINVAL ||
        timeout.tv_sec != 1 || timeout.tv_usec != -1)
        return 1;
    timeout = (struct timeval){.tv_sec = INT64_MAX, .tv_usec = 1000000};
    if (select_ready(ends[0], &timeout) != -1 || errno != EINVAL) return 1;

    struct timespec noncanonical = {.tv_sec = 0, .tv_nsec = 1000000000};
    uint64_t set = UINT64_C(1) << ends[0];
    if (syscall(SYS_pselect6, ends[0] + 1, &set, NULL, NULL, &noncanonical, NULL) != -1 || errno != EINVAL ||
        syscall(SYS_ppoll, NULL, 0, &noncanonical, NULL, 0) != -1 || errno != EINVAL)
        return 1;
    if (close(ends[0]) || close(ends[1])) return 1;
    puts("PASSED: select timeval carry and zero writeback, strict pselect6 and ppoll timespecs");
    return 0;
}
