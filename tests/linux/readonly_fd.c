// A file where nothing is changed (a read-only root, a read-only -v, a layer below --upper) opened to
// read: its descriptor changes nothing either, directly or through /proc/self/fd. Also after an exec,
// which hands the descriptor over, and of a descriptor another process sent.
// usage: readonly_fd FILE   prints "readonly_fd ok"
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int failures;

static void refused(const char *stage, const char *what, int result, int exact) {
    if (result >= 0 || (exact && errno != EROFS)) {
        printf("%s: %s gave %d (%s)\n", stage, what, result, result < 0 ? strerror(errno) : "changed");
        ++failures;
    }
}

static void check(const char *stage, int fd) {
    struct stat before, after;
    struct timespec times[2] = {{1000, 0}, {1000, 0}};
    char path[64];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    if (fstat(fd, &before)) { perror(stage); exit(1); }
    refused(stage, "fchmod", fchmod(fd, 0601), 1);
    refused(stage, "fchown", fchown(fd, getuid(), getgid()), 1);
    refused(stage, "futimens", futimens(fd, times), 1);
    refused(stage, "fsetxattr", fsetxattr(fd, "user.t", "x", 1, 0), 1);
    refused(stage, "chmod by link", chmod(path, 0601), 1);
    // By the link these are refused too, though some with another error than EROFS.
    refused(stage, "chown by link", chown(path, getuid(), getgid()), 0);
    refused(stage, "utimensat by link", utimensat(AT_FDCWD, path, times, 0), 0);
    refused(stage, "setxattr by link", setxattr(path, "user.t", "x", 1, 0), 0);
    refused(stage, "open to write by link", open(path, O_WRONLY), 1);
    refused(stage, "open to truncate by link", open(path, O_RDONLY | O_TRUNC), 1);
    refused(stage, "truncate by link", truncate(path, 0), 1);
    int again = open(path, O_RDONLY); // to read is right, and gives a file that changes no more
    if (again < 0) { perror("open to read by link"); ++failures; }
    else {
        refused(stage, "fchmod of the file opened again", fchmod(again, 0601), 1);
        close(again);
    }
    if (fstat(fd, &after) || after.st_mode != before.st_mode || after.st_size != before.st_size ||
        after.st_mtim.tv_sec != before.st_mtim.tv_sec || after.st_ctim.tv_sec != before.st_ctim.tv_sec ||
        after.st_ctim.tv_nsec != before.st_ctim.tv_nsec) {
        printf("%s: the file changed\n", stage);
        ++failures;
    }
}

static int pass(int fd) {
    int pair[2], got = -1;
    char byte = 0, control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec data = {&byte, 1};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
    pid_t child = fork();
    if (!child) {
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &fd, sizeof(int));
        _exit(sendmsg(pair[0], &message, 0) != 1);
    }
    if (recvmsg(pair[1], &message, 0) == 1 && CMSG_FIRSTHDR(&message)) memcpy(&got, CMSG_DATA(CMSG_FIRSTHDR(&message)), sizeof(int));
    waitpid(child, NULL, 0);
    close(pair[0]);
    close(pair[1]);
    return got;
}

int main(int argc, char **argv) {
    if (argc == 3) { // after the exec
        check("exec", atoi(argv[2]));
        if (!failures) puts("readonly_fd ok");
        return failures != 0;
    }
    if (argc != 2) return 2;
    int fd = open(argv[1], O_RDONLY);
    if (fd < 0) { perror(argv[1]); return 1; }
    check("opened", fd);
    int sent = pass(fd);
    if (sent < 0) { puts("no descriptor came"); return 1; }
    check("sent", sent);
    if (failures) return 1;
    char number[16];
    snprintf(number, sizeof(number), "%d", fd);
    fflush(stdout);
    execl("/proc/self/exe", argv[0], argv[1], number, (char *)NULL);
    perror("exec");
    return 1;
}
