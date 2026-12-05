#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int check(int passed, const char *operation) {
    if (passed) return 0;
    fprintf(stderr, "%s failed (errno %d)\n", operation, errno);
    return 1;
}

static int check_path_fcntl(int fd) {
    static const struct {
        int command;
        const char *name;
    } forbidden[] = {
        {F_SETFL, "F_SETFL"}, {F_SETOWN, "F_SETOWN"}, {F_GETOWN, "F_GETOWN"},
        {F_SETOWN_EX, "F_SETOWN_EX"}, {F_GETOWN_EX, "F_GETOWN_EX"},
        {F_GETSIG, "F_GETSIG"}, {F_SETSIG, "F_SETSIG"}, {F_GETLEASE, "F_GETLEASE"},
        {F_SETLEASE, "F_SETLEASE"}, {0x7fff, "unknown fcntl"},
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); ++i) {
        int result = fcntl(fd, forbidden[i].command, 0L);
        failed |= check(result == -1 && errno == EBADF, forbidden[i].name);
    }

    int plain = fcntl(fd, F_DUPFD, 0);
    int cloexec = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (check(plain >= 0 && cloexec >= 0, "duplicate path FD")) return 1;
    failed |= check(fcntl(fd, F_GETFL) == O_PATH && fcntl(plain, F_GETFL) == O_PATH &&
                    fcntl(cloexec, F_GETFL) == O_PATH, "path status flags");
    failed |= check(fcntl(fd, F_GETFD) == 0 && fcntl(plain, F_GETFD) == 0 &&
                    fcntl(cloexec, F_GETFD) == FD_CLOEXEC, "duplicated FD flags");
    failed |= check(!fcntl(plain, F_SETFD, FD_CLOEXEC) && fcntl(plain, F_GETFD) == FD_CLOEXEC &&
                    fcntl(fd, F_GETFD) == 0, "set one descriptor's close-on-exec flag");
    failed |= check(!close(plain) && !close(cloexec), "close duplicated path FDs");
    return failed;
}

static int check_data_fcntl(int fd) {
    int changed = O_APPEND | O_NONBLOCK;
    int failed = check(!fcntl(fd, F_SETFL, changed), "set status flags on data FD");
    int flags = fcntl(fd, F_GETFL);
    failed |= check(flags >= 0 && (flags & (O_ACCMODE | changed)) == (O_RDWR | changed),
                    "read back status flags on data FD");
    failed |= check(fcntl(fd, 0x7fff, 0L) == -1 && errno == EINVAL, "unknown fcntl on data FD");
    return failed;
}

int main(void) {
    char path[] = "/dev/shm/vmia-path-fcntl.XXXXXX";
    int data_fd = mkstemp(path);
    if (check(data_fd >= 0, "open data FD")) return 1;
    int path_fd = open(path, O_PATH);
    if (check(path_fd >= 0 && !unlink(path), "open path FD")) return 1;
    int failed = check_path_fcntl(path_fd) | check_data_fcntl(data_fd);
    failed |= check(!close(path_fd) && !close(data_fd), "close file");
    if (failed) return 1;
    puts("fcntl checked path FD access and preserved descriptor operations");
    return 0;
}
