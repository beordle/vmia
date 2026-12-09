// How much one read(2) or write(2) moves, where Linux moves all that was asked: a read of
// /dev/zero and /dev/urandom, a write to /dev/null, a write and a read of a regular file (in the
// directories the arguments name: by default /tmp, the Linux worker's host's, and /dev/shm,
// tmpfs in core/), and a blocking write to a pipe, which Linux finishes however large it is
// (pipe(7)). The host kernel runs it natively, which gives the expected lines (tests/linux/run.sh
// compares them with the worker's). dd with bs=1M counts a short read as a partial record and
// copies less than asked; that is how this was found.

#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SIZE = 3 << 20 };

static void device(const char *path, int writing, unsigned char *buffer) {
    int fd = open(path, writing ? O_WRONLY : O_RDONLY);
    if (fd < 0) {
        printf("%s: open failed\n", path);
        return;
    }
    long moved = writing ? (long)write(fd, buffer, SIZE) : (long)read(fd, buffer, SIZE);
    printf("%s: %s %ld of %d\n", path, writing ? "write" : "read", moved, SIZE);
    close(fd);
}

static void regular(const char *directory, unsigned char *buffer) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/rw_whole.%d", directory, (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        printf("%s: open failed\n", directory);
        return;
    }
    unlink(path);
    for (int i = 0; i < SIZE; ++i) buffer[i] = (unsigned char)(i * 7 + (i >> 12));
    long written = (long)write(fd, buffer, SIZE);
    memset(buffer, 0, SIZE);
    long got = (long)pread(fd, buffer, SIZE, 0);
    int same = 1;
    for (int i = 0; i < SIZE && same; ++i) same = buffer[i] == (unsigned char)(i * 7 + (i >> 12));
    lseek(fd, 0, SEEK_SET);
    long read_ = (long)read(fd, buffer, SIZE);
    printf("%s: write %ld, pread %ld (%s), read %ld of %d\n", directory, written, got, same ? "same" : "differs",
           read_, SIZE);
    close(fd);
}

static void pipe_write(unsigned char *buffer) {
    int ends[2];
    if (pipe(ends)) {
        printf("pipe: failed\n");
        return;
    }
    pid_t child = fork();
    if (child == 0) {
        close(ends[0]);
        long written = (long)write(ends[1], buffer, SIZE);
        _exit(written == SIZE ? 0 : 1);
    }
    close(ends[1]);
    long total = 0, got;
    while ((got = (long)read(ends[0], buffer, SIZE)) > 0) total += got;
    int status = 0;
    waitpid(child, &status, 0);
    printf("pipe: one blocking write of %d %s; %ld read\n", SIZE,
           WIFEXITED(status) && WEXITSTATUS(status) == 0 ? "whole" : "short", total);
    close(ends[0]);
}

int main(int argc, char **argv) {
    unsigned char *buffer = malloc(SIZE);
    if (!buffer) return 1;
    device("/dev/zero", 0, buffer);
    device("/dev/urandom", 0, buffer);
    device("/dev/null", 1, buffer);
    if (argc > 1)
        for (int i = 1; i < argc; ++i) regular(argv[i], buffer);
    else {
        regular("/tmp", buffer);
        regular("/dev/shm", buffer);
    }
    pipe_write(buffer);
    free(buffer);
    return 0;
}
