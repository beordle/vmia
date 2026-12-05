#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/file.h>
#include <unistd.h>

static int require(int condition, const char *check) {
    if (condition) return 0;
    fprintf(stderr, "%s failed (errno %d)\n", check, errno);
    return 1;
}

static int check_commands(int path_fd) {
    static const struct {
        int operation;
        const char *name;
    } commands[] = {
        {F_SETLK, "F_SETLK"}, {F_SETLKW, "F_SETLKW"}, {F_GETLK, "F_GETLK"},
        {F_OFD_SETLK, "F_OFD_SETLK"}, {F_OFD_SETLKW, "F_OFD_SETLKW"}, {F_OFD_GETLK, "F_OFD_GETLK"},
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        struct flock lock = {.l_type = F_RDLCK, .l_whence = SEEK_SET, .l_start = 32, .l_len = 1};
        int result = fcntl(path_fd, commands[i].operation, &lock);
        failed |= require(result == -1 && errno == EBADF, commands[i].name);
    }
    failed |= require(fcntl(path_fd, F_GETLK, (void *)NULL) == -1 && errno == EBADF,
                      "path FD checked before flock pointer");
    failed |= require(flock(path_fd, LOCK_SH | LOCK_NB) == -1 && errno == EBADF, "flock on path FD");
    return failed;
}

static int check_close(int data_fd, int path_fd) {
    struct flock write_lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    if (require(!fcntl(data_fd, F_SETLK, &write_lock), "lock through data FD")) return 1;
    int alias = dup(path_fd);
    if (require(alias >= 0 && !close(path_fd) && !close(alias), "duplicate and close path FDs")) return 1;
    struct flock query = write_lock;
    if (require(!fcntl(data_fd, F_OFD_GETLK, &query) && query.l_type == F_WRLCK && query.l_pid == getpid(),
                "path FD close preserved the POSIX lock")) return 1;
    alias = dup(data_fd);
    if (require(alias >= 0 && !close(alias), "close data FD alias")) return 1;
    query = write_lock;
    return require(!fcntl(data_fd, F_OFD_GETLK, &query) && query.l_type == F_UNLCK,
                   "data FD close released the POSIX lock");
}

int main(void) {
    char path[] = "/dev/shm/vmia-lock-opath.XXXXXX";
    int data_fd = mkstemp(path);
    if (require(data_fd >= 0, "create file")) return 1;
    int path_fd = open(path, O_PATH);
    if (require(path_fd >= 0, "open O_PATH") || require(!unlink(path), "unlink file")) return 1;
    int flags = fcntl(path_fd, F_GETFL);
    if (require(flags >= 0 && (flags & O_PATH), "F_GETFL on path FD")) return 1;
    int failed = check_commands(path_fd);
    failed |= check_close(data_fd, path_fd);
    failed |= require(!close(data_fd), "close data FD");
    if (failed) return 1;
    puts("O_PATH rejected lock operations and preserved locks on close");
    return 0;
}
