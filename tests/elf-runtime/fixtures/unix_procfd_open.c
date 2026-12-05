#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s (errno %d)\n", check, errno);
        exit(1);
    }
}

static void fd_path(int fd, char path[64]) {
    snprintf(path, 64, "/proc/self/fd/%d", fd);
}

static void expect_failed_open(const char *path, int flags, int expected, const char *check) {
    require(open(path, flags) == -1 && errno == expected, check);
}

static void check_socket(const int pair[2], int expect_eof) {
    char path[64];
    fd_path(pair[0], path);
    expect_failed_open(path, O_RDONLY, ENXIO, "ordinary read-only procfd open");
    expect_failed_open(path, O_WRONLY, ENXIO, "ordinary write-only procfd open");
    expect_failed_open(path, O_RDONLY | O_NOFOLLOW, ELOOP, "ordinary nofollow procfd open");
    expect_failed_open(path, O_DIRECTORY, ENOTDIR, "socket inode is not a directory");
    expect_failed_open(path, O_PATH | O_DIRECTORY, ENOTDIR, "path-only directory open of socket");
    expect_failed_open(path, O_PATH | O_DIRECTORY | O_NOFOLLOW, ENOTDIR, "proc symlink is not a directory");

    struct stat socket_status, path_status, link_status;
    require(fstat(pair[0], &socket_status) == 0 && stat(path, &path_status) == 0 &&
            S_ISSOCK(path_status.st_mode) && path_status.st_ino == socket_status.st_ino &&
            path_status.st_dev == socket_status.st_dev, "procfd stat follows the socket inode");
    require(lstat(path, &link_status) == 0 && S_ISLNK(link_status.st_mode), "procfd lstat reports a symlink");

    int node = open(path, O_PATH | O_CLOEXEC);
    require(node >= 0 && fcntl(node, F_GETFL) == O_PATH && fcntl(node, F_GETFD) == FD_CLOEXEC,
            "following O_PATH has independent flags");
    require(fstat(node, &path_status) == 0 && S_ISSOCK(path_status.st_mode) &&
            path_status.st_ino == socket_status.st_ino && path_status.st_dev == socket_status.st_dev,
            "O_PATH names the same socket inode");
    char byte;
    require(read(node, &byte, 1) == -1 && errno == EBADF, "path-only descriptor rejects reads");
    int type;
    socklen_t length = sizeof(type);
    require(getsockopt(node, SOL_SOCKET, SO_TYPE, &type, &length) == -1 && errno == EBADF,
            "path-only descriptor rejects socket operations");
    char alias[64];
    fd_path(node, alias);
    expect_failed_open(alias, O_RDONLY, ENXIO, "following a path-only descriptor cannot open the socket");

    int link = open(path, O_PATH | O_NOFOLLOW);
    require(link >= 0 && fcntl(link, F_GETFL) == (O_PATH | O_NOFOLLOW), "no-follow O_PATH opens the link itself");
    require(fstat(link, &path_status) == 0 && S_ISLNK(path_status.st_mode) && path_status.st_ino == link_status.st_ino,
            "link descriptor names the proc symlink inode");
    char expect[64], actual[64];
    ssize_t size = readlink(path, expect, sizeof(expect));
    require(size > 0 && (size_t)size < sizeof(expect) &&
            readlinkat(link, "", actual, sizeof(actual)) == size && !memcmp(actual, expect, (size_t)size),
            "readlinkat uses the proc symlink descriptor");
    fd_path(link, alias);
    expect_failed_open(alias, O_RDONLY, ELOOP, "ordinary open of a path-only symlink");

    close(pair[0]);
    if (expect_eof) require(recv(pair[1], &byte, 1, MSG_DONTWAIT) == 0, "path-only descriptors do not keep the endpoint open");
    require(fstat(node, &path_status) == 0 && path_status.st_ino == socket_status.st_ino, "socket inode remains on O_PATH");
    require(readlinkat(link, "", actual, sizeof(actual)) == -1 && errno == ENOENT, "proc symlink resolves the live FD slot");
    close(link);
    close(node);
    close(pair[1]);
}

int main(void) {
    const int types[] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET};
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        int pair[2];
        require(socketpair(AF_UNIX, types[i] | SOCK_NONBLOCK, 0, pair) == 0, "create socketpair");
        check_socket(pair, types[i] != SOCK_DGRAM);
    }
    puts("AF_UNIX procfd opens preserve path identity without owning the socket endpoint");
    return 0;
}
