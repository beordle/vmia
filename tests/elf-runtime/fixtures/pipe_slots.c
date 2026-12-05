// Keep enough pipes live to cross the old per-instance queue limit, then reuse slots.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

enum { PIPE_COUNT = 256 };

int main(void) {
    int pipes[PIPE_COUNT][2];
    for (int i = 0; i < PIPE_COUNT; ++i) {
        if (pipe2(pipes[i], O_NONBLOCK | O_CLOEXEC)) {
            fprintf(stderr, "creating pipe %d failed with errno %d\n", i + 1, errno);
            return 1;
        }
        unsigned char byte = (unsigned char)i;
        if (write(pipes[i][1], &byte, 1) != 1) return 1;
    }
    for (int i = 0; i < PIPE_COUNT; i += 2) {
        if (close(pipes[i][0]) || close(pipes[i][1]) || pipe2(pipes[i], O_NONBLOCK | O_CLOEXEC)) return 1;
        int queued = -1;
        if (ioctl(pipes[i][1], FIONREAD, &queued) || queued != 0) return 1;
    }
    for (int i = 1; i < PIPE_COUNT; i += 2) {
        unsigned char byte;
        if (read(pipes[i][0], &byte, 1) != 1 || byte != (unsigned char)i) return 1;
    }
    printf("%d pipe queues remained independent while %d slots were reused\n", PIPE_COUNT, PIPE_COUNT / 2);
    return 0;
}
