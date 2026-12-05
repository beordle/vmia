// A positioned call with no vectors still checks the open file's positioning operations.
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <unistd.h>

static ssize_t positioned(int fd, int writing) {
    return writing ? pwritev(fd, NULL, 0, 0) : preadv(fd, NULL, 0, 0);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    int writing = !strcmp(argv[1], "pwritev");
    if (!writing && strcmp(argv[1], "preadv")) return 2;
    int clock = !strcmp(argv[2], "CLOCK_MONOTONIC") ? CLOCK_MONOTONIC :
                !strcmp(argv[2], "CLOCK_BOOTTIME") ? CLOCK_BOOTTIME : -1;
    if (clock == -1) return 2;

    int timer = timerfd_create(clock, TFD_NONBLOCK);
    if (timer < 0) { perror("timerfd_create"); return 1; }
    errno = 0;
    ssize_t result = positioned(timer, writing);
    int error = errno;
    close(timer);
    if (result != -1 || error != ESPIPE) {
        fprintf(stderr, "%s %s: got %zd errno %d, expected ESPIPE\n", argv[1], argv[2], result, error);
        return 1;
    }

    char path[] = "/tmp/timerfd-empty-iov-XXXXXX";
    int file = mkstemp(path);
    if (file < 0) { perror("mkstemp"); return 1; }
    result = positioned(file, writing);
    close(file);
    unlink(path);
    if (result != 0) {
        fprintf(stderr, "%s regular file: got %zd, expected 0\n", argv[1], result);
        return 1;
    }
    printf("%s %s: timerfd ESPIPE, regular file 0\n", argv[1], argv[2]);
    return 0;
}
