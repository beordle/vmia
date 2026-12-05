#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s failed (errno %d)\n", check, errno);
        exit(1);
    }
}

static int set_lock(int fd, short type, off_t start, off_t len) {
    struct flock record = {.l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = len};
    return fcntl(fd, F_SETLK, &record);
}

static void expect_lock(int fd, int command, off_t offset, pid_t owner, off_t start, off_t len) {
    struct flock query = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = offset, .l_len = 1};
    require(!fcntl(fd, command, &query), "query single byte");
    if (!owner) require(query.l_type == F_UNLCK, "query found no lock");
    else require(query.l_type == F_WRLCK && query.l_pid == owner && query.l_whence == SEEK_SET &&
                 query.l_start == start && query.l_len == len, "query reported lock range and owner");
}

int main(void) {
    char path[] = "/dev/shm/vmia-lock-range.XXXXXX";
    int fd = mkstemp(path);
    require(fd >= 0, "open tmpfs file");
    require(!unlink(path), "unlink tmpfs file");
    const off_t last = INT64_MAX;
    require(set_lock(fd, F_WRLCK, last, 2) == -1 && errno == EOVERFLOW, "reject range past maximum offset");
    require(set_lock(fd, F_WRLCK, -1, INT64_MIN) == -1 && errno == EINVAL, "reject negative range");
    require(!set_lock(fd, F_WRLCK, last, 1), "lock last byte");
    pid_t parent = getpid();
    pid_t child = fork();
    require(child >= 0, "fork");
    if (!child) {
        expect_lock(fd, F_GETLK, last, parent, last, 0);
        int result = set_lock(fd, F_WRLCK, last, 0);
        require(result == -1 && (errno == EAGAIN || errno == EACCES), "last byte conflicts with unbounded lock");
        _exit(0);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child checks");
    require(!set_lock(fd, F_WRLCK, last, -2), "merge preceding two bytes with last byte");
    expect_lock(fd, F_OFD_GETLK, last, parent, last - 2, 0);
    require(!set_lock(fd, F_UNLCK, last - 1, 1), "split lock at penultimate byte");
    expect_lock(fd, F_OFD_GETLK, last - 2, parent, last - 2, 1);
    expect_lock(fd, F_OFD_GETLK, last - 1, 0, 0, 0);
    expect_lock(fd, F_OFD_GETLK, last, parent, last, 0);
    require(!set_lock(fd, F_UNLCK, last, 0), "unlock last byte");
    expect_lock(fd, F_OFD_GETLK, last, 0, 0, 0);
    require(!close(fd), "close tmpfs file");
    puts("record lock bounds included the maximum file offset");
    return 0;
}
