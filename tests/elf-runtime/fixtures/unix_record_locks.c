#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s failed (errno %d)\n", check, errno);
        exit(1);
    }
}

static int change_lock(int fd, int command, short type, short whence) {
    struct flock lock = {.l_type = type, .l_whence = whence, .l_len = 1};
    return fcntl(fd, command, &lock);
}

static void expect_lock(int fd, int command, short type, pid_t owner) {
    struct flock query = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    require(!fcntl(fd, command, &query), "query socket lock");
    require(query.l_type == type && (type == F_UNLCK || query.l_pid == owner), "socket lock type and owner");
}

static void check_posix(const int pair[2]) {
    require(!change_lock(pair[0], F_SETLK, F_WRLCK, SEEK_SET), "set POSIX lock");
    pid_t parent = getpid();
    pid_t child = fork();
    require(child >= 0, "fork socket observer");
    if (!child) {
        expect_lock(pair[0], F_GETLK, F_WRLCK, parent);
        expect_lock(pair[1], F_GETLK, F_UNLCK, 0);
        int result = change_lock(pair[0], F_SETLK, F_WRLCK, SEEK_SET);
        require(result == -1 && (errno == EACCES || errno == EAGAIN), "inherited socket lock conflicts");
        require(!close(pair[0]), "child closes socket FD");
        _exit(0);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "child lock checks");
    expect_lock(pair[0], F_OFD_GETLK, F_WRLCK, parent);
    int alias = dup(pair[0]);
    require(alias >= 0 && !close(alias), "owner closes socket alias");
    expect_lock(pair[0], F_OFD_GETLK, F_UNLCK, 0);
}

static int transfer_fd(int socket, int fd) {
    char byte = 'x';
    struct iovec data = {.iov_base = &byte, .iov_len = 1};
    union { struct cmsghdr aligned; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.bytes,
                              .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (fd >= 0) {
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(fd));
        memcpy(CMSG_DATA(header), &fd, sizeof(fd));
        require(sendmsg(socket, &message, 0) == 1, "queue locked socket");
        return 0;
    }
    require(recvmsg(socket, &message, 0) == 1, "receive locked socket");
    header = CMSG_FIRSTHDR(&message);
    require(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
            header->cmsg_len >= CMSG_LEN(sizeof(fd)), "receive socket right");
    memcpy(&fd, CMSG_DATA(header), sizeof(fd));
    return fd;
}

int main(void) {
    int pair[2], queue[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair), "create target socket pair");
    check_posix(pair);
    require(!change_lock(pair[0], F_OFD_SETLK, F_WRLCK, SEEK_CUR), "lock socket description at current offset");
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, queue), "create rights queue");
    transfer_fd(queue[0], pair[0]);
    require(!close(pair[0]), "close sending socket FD");
    int received = transfer_fd(queue[1], -1);
    require(received >= 0, "install received socket FD");
    expect_lock(received, F_GETLK, F_WRLCK, -1);
    require(!change_lock(received, F_OFD_SETLK, F_UNLCK, SEEK_SET), "received description unlocks its OFD lock");
    expect_lock(received, F_GETLK, F_UNLCK, 0);
    require(!close(received) && !close(pair[1]) && !close(queue[0]) && !close(queue[1]), "close sockets");
    puts("AF_UNIX kept POSIX and OFD lock ownership across fork and rights transfer");
    return 0;
}
