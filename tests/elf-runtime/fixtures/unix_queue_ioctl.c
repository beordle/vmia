#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s (errno %d)\n", check, errno);
        exit(1);
    }
}

static int queued(int fd, int request) {
    int value = -1;
    if (ioctl(fd, request, &value) != 0 || value < 0) {
        fprintf(stderr, "queue ioctl %#x failed (errno %d)\n", (unsigned)request, errno);
        exit(1);
    }
    return value;
}

static void check_pair(int type) {
    int pair[2];
    require(socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, pair) == 0, "create queue endpoints");
    require(queued(pair[1], FIONREAD) == 0 && queued(pair[0], TIOCOUTQ) == 0, "new socket queues are empty");
    require(ioctl(pair[0], TIOCOUTQ, (void *)0) == -1 && errno == EFAULT, "invalid output address is rejected");
    require(send(pair[0], "abc", 3, 0) == 3 && send(pair[0], "WXYZ", 4, 0) == 4, "queue two writes");
    int readable = type == SOCK_DGRAM ? 3 : 7;
    require(queued(pair[1], FIONREAD) == readable, "receive queue reports payload by socket type");
    int charge = queued(pair[0], TIOCOUTQ);
    require(charge > 0, "queued data charges the sender");

    char data[8];
    require(recv(pair[1], data, 1, MSG_PEEK) == 1 && data[0] == 'a', "peek at the receive queue");
    require(queued(pair[1], FIONREAD) == readable && queued(pair[0], TIOCOUTQ) == charge, "peek preserves both counters");
    require(recv(pair[1], data, 1, 0) == 1 && data[0] == 'a', "consume one byte or the first packet");
    int remaining = type == SOCK_STREAM ? 6 : 4;
    require(queued(pair[1], FIONREAD) == remaining, "receive count follows consumption");
    int reduced = queued(pair[0], TIOCOUTQ);
    require(reduced > 0 && reduced <= charge, "remaining data is still charged");
    if (type != SOCK_STREAM) require(reduced < charge, "consumed packet releases its charge");
    const char *suffix = type == SOCK_STREAM ? "bcWXYZ" : "WXYZ";
    require(recv(pair[1], data, sizeof(data), 0) == remaining && !memcmp(data, suffix, (size_t)remaining),
            "receive the remaining data");
    require(queued(pair[1], FIONREAD) == 0 && queued(pair[0], TIOCOUTQ) == 0, "draining releases both counts");

    if (type == SOCK_DGRAM) {
        require(send(pair[0], "", 0, 0) == 0 && send(pair[0], "!", 1, 0) == 1, "queue empty and nonempty datagrams");
        require(queued(pair[1], FIONREAD) == 0 && queued(pair[0], TIOCOUTQ) > 0, "empty head packet still charges the sender");
        require(recv(pair[1], data, sizeof(data), 0) == 0 && queued(pair[1], FIONREAD) == 1, "reading empty packet reveals the next packet");
        require(recv(pair[1], data, sizeof(data), 0) == 1 && data[0] == '!', "read the next datagram");
    }

    require(send(pair[0], "z", 1, 0) == 1, "queue data for peer-close check");
    charge = queued(pair[0], TIOCOUTQ);
    require(charge > 0 && shutdown(pair[0], SHUT_WR) == 0, "shut down writing with queued data");
    require(queued(pair[0], TIOCOUTQ) == charge && queued(pair[1], FIONREAD) == 1, "write shutdown preserves queued data");
    int alias = dup(pair[1]);
    require(alias >= 0 && close(pair[1]) == 0, "close one receiving descriptor");
    require(queued(pair[0], TIOCOUTQ) == charge, "receiver alias retains the queue charge");
    require(close(alias) == 0 && queued(pair[0], TIOCOUTQ) == 0, "last peer close releases unread data");
    close(pair[0]);
}

static void check_listener(void) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int name = snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1, "vmia-queue-ioctl-%ld", (long)getpid());
    require(name > 0 && (size_t)name < sizeof(address.sun_path) - 1, "encode abstract address");
    socklen_t length = offsetof(struct sockaddr_un, sun_path) + 1 + name;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    require(fd >= 0 && bind(fd, (const struct sockaddr *)&address, length) == 0 && listen(fd, 1) == 0,
            "create a listening socket");
    int value;
    require(ioctl(fd, FIONREAD, &value) == -1 && errno == EINVAL, "listener has no receive data queue");
    require(queued(fd, TIOCOUTQ) == 0, "listener has no charged sends");
    close(fd);
}

int main(void) {
    check_pair(SOCK_STREAM);
    check_pair(SOCK_SEQPACKET);
    check_pair(SOCK_DGRAM);
    check_listener();
    puts("AF_UNIX queue ioctls track readable payload and live send-buffer charges");
    return 0;
}
