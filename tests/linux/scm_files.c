/* SCM_RIGHTS passes any open file on Linux: /etc's files, /proc's and /sys's as well as a regular
   file. The receiver reads where the sender's reads left the offset, which the two then share (one
   open file description). Wine's server passes the files a Windows program opens this way: a
   Chromium network service opens /etc/hosts (C:\windows\system32\drivers\etc\hosts is Z:\etc\hosts),
   and the server kills the process when sendmsg fails. Self-checking; the native kernel is its
   oracle. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SKIP = 4, CAP = 1 << 16 };

static int send_fd(int sock, int fd) {
    char c = 'x';
    struct iovec v = {&c, 1};
    char buf[CMSG_SPACE(sizeof(int))];
    memset(buf, 0, sizeof buf);
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = buf, .msg_controllen = sizeof buf};
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET;
    h->cmsg_type = SCM_RIGHTS;
    h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &fd, sizeof fd);
    return sendmsg(sock, &m, 0) < 0 ? -errno : 0;
}

static int recv_fd(int sock) {
    char c;
    struct iovec v = {&c, 1};
    char buf[CMSG_SPACE(sizeof(int))];
    struct msghdr m = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = buf, .msg_controllen = sizeof buf};
    if (recvmsg(sock, &m, 0) <= 0) return -1;
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    if (!h || h->cmsg_type != SCM_RIGHTS) return -1;
    int fd;
    memcpy(&fd, CMSG_DATA(h), sizeof fd);
    return fd;
}

static ssize_t read_all(int fd, char *buffer, size_t cap) {
    size_t got = 0;
    for (;;) {
        ssize_t n = read(fd, buffer + got, cap - got);
        if (n < 0) return -1;
        if (n == 0 || (got += (size_t)n) == cap) return (ssize_t)got;
    }
}

static char want[CAP], seen[CAP];

// 0 when `path` passes; 1 when it does not; -1 when this system has no such file to read.
static int check(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t size = read_all(fd, want, sizeof want);
    if (size <= SKIP || lseek(fd, SKIP, SEEK_SET) != SKIP) {
        close(fd);
        return -1;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return perror("socketpair"), 1;
    pid_t child = fork();
    if (child == 0) {
        close(sv[0]);
        int got = recv_fd(sv[1]);
        ssize_t n = got < 0 ? -1 : read_all(got, seen, sizeof seen);
        if (n < 0) _exit(2);
        if (write(sv[1], seen, (size_t)n) != n) _exit(3);
        _exit(0);
    }
    close(sv[1]);
    int error = send_fd(sv[0], fd);
    int failed = 0;
    if (error) {
        printf("%s: sendmsg(SCM_RIGHTS): %s\n", path, strerror(-error));
        failed = 1;
        kill(child, SIGKILL);
    } else {
        ssize_t n = read_all(sv[0], seen, sizeof seen);
        if (n != size - SKIP || memcmp(seen, want + SKIP, (size_t)n)) {
            printf("%s: the receiver read %zd bytes from offset %d, not the %zd that follow there\n", path, n, SKIP,
                   size - SKIP);
            failed = 1;
        }
    }
    int status;
    waitpid(child, &status, 0);
    if (!error && (!WIFEXITED(status) || WEXITSTATUS(status))) {
        printf("%s: the receiver failed (status %#x)\n", path, status);
        failed = 1;
    }
    // One open file description: the receiver's reads moved the sender's offset too.
    off_t offset = lseek(fd, 0, SEEK_CUR);
    if (!failed && offset != size) {
        printf("%s: the sender's offset is %lld after the receiver read to the end, not %zd\n", path,
               (long long)offset, size);
        failed = 1;
    }
    close(sv[0]);
    close(fd);
    return failed;
}

int main(void) {
    static const char *const paths[] = {"/etc/hosts", "/etc/resolv.conf", "/etc/hostname", "/etc/passwd",
                                        "/proc/version", "/proc/sys/kernel/ostype", "/sys/kernel/mm/transparent_hugepage/enabled"};
    int failed = 0, checked = 0;
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; ++i) {
        int result = check(paths[i]);
        if (result < 0) continue;
        checked++;
        failed |= result;
    }
    if (!checked) {
        printf("scm_files: no file to pass\n");
        return 1;
    }
    if (failed) return 1;
    printf("scm_files ok\n");
    return 0;
}
