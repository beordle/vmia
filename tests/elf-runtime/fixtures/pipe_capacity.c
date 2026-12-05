// Pipe capacity belongs to the queue and is visible from every end and alias.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static int check(long actual, long expected, int expected_errno, const char *operation) {
    if (actual == expected && (actual >= 0 || errno == expected_errno)) return 1;
    fprintf(stderr, "%s returned %ld (errno %d), expected %ld (errno %d)\n",
            operation, actual, errno, expected, expected_errno);
    return 0;
}

int main(void) {
    int ends[2];
    if (pipe(ends) < 0) {
        perror("pipe");
        return 2;
    }
    int capacity = fcntl(ends[0], F_GETPIPE_SZ);
    if (capacity <= 0) {
        perror("F_GETPIPE_SZ");
        return 2;
    }
    int alias = dup(ends[1]);
    int nonpipe = open("/dev/null", O_RDONLY);
    if (alias < 0 || nonpipe < 0 || close(ends[1]) < 0) {
        perror("setup");
        return 2;
    }

    long with_high_bits = (long)((UINT64_C(1) << 32) | (uint32_t)capacity);
    if (!check(fcntl(alias, F_GETPIPE_SZ), capacity, 0, "writer alias GET") ||
        !check(fcntl(ends[0], F_SETPIPE_SZ, capacity), capacity, 0, "same capacity SET") ||
        !check(syscall(SYS_fcntl, alias, F_SETPIPE_SZ, with_high_bits), capacity, 0, "32-bit SET argument") ||
        !check(fcntl(alias, F_SETPIPE_SZ, -1), -1, EINVAL, "out-of-range SET") ||
        !check(fcntl(nonpipe, F_GETPIPE_SZ), -1, EBADF, "non-pipe GET") ||
        !check(fcntl(nonpipe, F_SETPIPE_SZ, -1), -1, EBADF, "non-pipe SET") ||
        !check(fcntl(ends[0], F_GETPIPE_SZ), capacity, 0, "GET after errors"))
        return 1;
    printf("both ends report %d bytes and invalid fcntl calls preserve the capacity\n", capacity);
    return 0;
}
