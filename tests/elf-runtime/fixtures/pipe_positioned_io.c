// A pipe rejects positioned I/O before touching buffers or checking the open end's direction.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

enum { LINUX_RWF_NOWAIT = 8 };

static int expect_error(const char *name, long result, int expected) {
    int error = result < 0 ? errno : 0;
    printf("%s result=%ld errno=%d\n", name, result, error);
    return result != -1 || error != expected;
}

static int open_ends(int ends[2], int named) {
    if (!named) return pipe2(ends, O_NONBLOCK);
    char path[] = "/dev/shm/pipe-positioned-XXXXXX";
    int file = mkstemp(path);
    if (file < 0 || close(file) || unlink(path) || mkfifo(path, 0600)) return -1;
    ends[0] = open(path, O_RDONLY | O_NONBLOCK);
    ends[1] = open(path, O_WRONLY | O_NONBLOCK);
    int error = unlink(path);
    return ends[0] < 0 || ends[1] < 0 || error ? -1 : 0;
}

static int check_regular(void) {
    char path[] = "/tmp/positioned-file-XXXXXX", byte = 0;
    int read_write = mkstemp(path);
    if (read_write < 0) return 1;
    int reader = open(path, O_RDONLY), writer = open(path, O_WRONLY);
    int path_only = open(path, O_PATH);
    if (reader < 0 || writer < 0 || path_only < 0 || unlink(path)) return 1;
    int failed = 0;
    failed |= expect_error("regular pread on write end", syscall(SYS_pread64, writer, NULL, 1, 0), EBADF);
    failed |= expect_error("regular pwritev on read end", syscall(SYS_pwritev, reader, NULL, 0, 0, 0), EBADF);
    failed |= expect_error("regular pread path-only FD", syscall(SYS_pread64, path_only, NULL, 1, 0), EBADF);
    failed |= preadv(reader, NULL, 0, 0) != 0 || pwritev(writer, NULL, 0, 0) != 0;
    failed |= pwrite(read_write, "x", 1, 2) != 1 || pread(read_write, &byte, 1, 2) != 1 || byte != 'x';
    close(writer);
    close(reader);
    close(path_only);
    close(read_write);
    return failed;
}

int main(int argc, char **argv) {
    if (argc != 2 || (strcmp(argv[1], "pipe") && strcmp(argv[1], "fifo"))) return 2;
    int ends[2];
    if (open_ends(ends, !strcmp(argv[1], "fifo"))) {
        perror("open ends");
        return 2;
    }
    char byte = 0;
    struct iovec iov = {&byte, 1};
    int failed = 0;
    failed |= expect_error("pread on write end", pread(ends[1], &byte, 1, 0), ESPIPE);
    failed |= expect_error("pwrite on read end", pwrite(ends[0], &byte, 1, 0), ESPIPE);
    failed |= expect_error("pread invalid buffer", syscall(SYS_pread64, ends[0], NULL, 1, 0), ESPIPE);
    failed |= expect_error("pwrite invalid buffer", syscall(SYS_pwrite64, ends[1], NULL, 1, 0), ESPIPE);
    failed |= expect_error("preadv zero vectors", preadv(ends[0], NULL, 0, 0), ESPIPE);
    failed |= expect_error("pwritev zero vectors", pwritev(ends[1], NULL, 0, 0), ESPIPE);
    failed |= expect_error("preadv invalid array", syscall(SYS_preadv, ends[1], NULL, 1, 0, 0), ESPIPE);
    failed |= expect_error("pwritev invalid count", syscall(SYS_pwritev, ends[0], &iov, 1025, 0, 0), ESPIPE);
    failed |= expect_error("preadv2 positional", syscall(SYS_preadv2, ends[0], &iov, 1, 0, 0, 0), ESPIPE);
    failed |= expect_error("preadv2 flagged pipe", syscall(SYS_preadv2, ends[0], &iov, 1, 0, 0, LINUX_RWF_NOWAIT),
                           ESPIPE);
    failed |= expect_error("pread negative offset", pread(-1, &byte, 1, -1), EINVAL);
    failed |= expect_error("pread closed descriptor", pread(-1, &byte, 1, 0), EBADF);
    failed |= write(ends[1], "q", 1) != 1 || syscall(SYS_preadv2, ends[0], &iov, 1, -1L, 0, 0) != 1 || byte != 'q';
    close(ends[1]);
    close(ends[0]);
    return failed | check_regular();
}
