#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef union {
    struct cmsghdr aligned;
    unsigned char bytes[CMSG_SPACE(sizeof(int))];
} Control;

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s (errno %d)\n", check, errno);
        exit(1);
    }
}

static void send_right(int fd, int right) {
    char byte = 'x';
    Control control = {0};
    struct iovec data = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.bytes,
                         .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(right));
    memcpy(CMSG_DATA(header), &right, sizeof(right));
    require(sendmsg(fd, &msg, 0) == 1, "queue a data byte and one right");
}

static int zero_receive(int fd, int flags, int with_control, int want_right, int truncation) {
    Control control = {0};
    struct msghdr msg = {.msg_control = with_control ? control.bytes : NULL,
                         .msg_controllen = with_control ? sizeof(control.bytes) : 0};
    require(recvmsg(fd, &msg, flags) == 0, "receive control without payload capacity");
    require((msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == truncation, "data and control truncation flags");
    struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
    if (!want_right) {
        require(!msg.msg_controllen && !header, "no descriptor in this receive");
        return -1;
    }
    require(header && msg.msg_controllen == CMSG_SPACE(sizeof(int)) && header->cmsg_level == SOL_SOCKET &&
            header->cmsg_type == SCM_RIGHTS && header->cmsg_len == CMSG_LEN(sizeof(int)), "deliver one socket right");
    int received = -1;
    memcpy(&received, CMSG_DATA(header), sizeof(received));
    require(received >= 0, "install descriptor from zero-length receive");
    return received;
}

static void use_right(int keeper, int received) {
    char byte;
    require(send(received, "y", 1, 0) == 1 && recv(keeper, &byte, 1, 0) == 1 && byte == 'y', "use received right");
    close(received);
}

static void check_payload(int fd, int type) {
    char byte = 0;
    ssize_t bytes = recv(fd, &byte, 1, 0);
    if (type == SOCK_STREAM) require(bytes == 1 && byte == 'x', "stream payload stays queued");
    else require(bytes == -1 && errno == EAGAIN, "packet payload is consumed");
}

static void check_type(int type) {
    int pair[2], right[2];
    require(socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, pair) == 0, "create control channel");
    struct msghdr empty = {0};
    require(recvmsg(pair[1], &empty, 0) == -1 && errno == EAGAIN, "nonblocking zero-length receive on empty queue");
    require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, right) == 0, "create transferred socket");
    send_right(pair[0], right[1]);
    close(right[1]);
    char byte;
    if (type == SOCK_STREAM) require(read(pair[1], &byte, 0) == 0, "zero-length read leaves the control message queued");
    int truncation = type == SOCK_STREAM ? 0 : MSG_TRUNC;
    use_right(right[0], zero_receive(pair[1], MSG_PEEK, 1, 1, truncation));
    use_right(right[0], zero_receive(pair[1], 0, 1, 1, truncation));
    require(recv(right[0], &byte, 1, 0) == 0, "taking and closing the right releases its peer");
    close(right[0]);
    if (type == SOCK_STREAM) zero_receive(pair[1], 0, 1, 0, 0);
    check_payload(pair[1], type);

    require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, right) == 0, "create discarded right");
    send_right(pair[0], right[1]);
    close(right[1]);
    zero_receive(pair[1], 0, 0, 0, truncation | MSG_CTRUNC);
    require(recv(right[0], &byte, 1, 0) == 0, "missing control buffer releases the discarded right");
    close(right[0]);
    if (type == SOCK_STREAM) zero_receive(pair[1], 0, 1, 0, 0);
    check_payload(pair[1], type);
    close(pair[0]);
    close(pair[1]);
}

int main(void) {
    check_type(SOCK_STREAM);
    check_type(SOCK_DGRAM);
    check_type(SOCK_SEQPACKET);
    puts("AF_UNIX zero-length recvmsg handles rights and preserves stream payload");
    return 0;
}
