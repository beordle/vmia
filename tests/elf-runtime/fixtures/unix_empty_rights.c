#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef union {
    struct cmsghdr aligned;
    unsigned char bytes[128];
} Control;

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s (errno %d)\n", check, errno);
        exit(1);
    }
}

static size_t append_rights(Control *control, size_t offset, const void *payload, size_t length) {
    size_t end = offset + CMSG_SPACE(length);
    require(end <= sizeof(control->bytes), "control records fit");
    struct cmsghdr *header = (struct cmsghdr *)(control->bytes + offset);
    header->cmsg_len = CMSG_LEN(length);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    if (length) memcpy(CMSG_DATA(header), payload, length);
    return end;
}

static ssize_t send_control(int fd, Control *control, size_t length, char byte) {
    struct iovec data = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control->bytes, .msg_controllen = length};
    return sendmsg(fd, &msg, 0);
}

static int receive(int fd, const char *expected, int with_right) {
    char bytes[8];
    Control control;
    struct iovec data = {.iov_base = bytes, .iov_len = sizeof(bytes)};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.bytes,
                         .msg_controllen = sizeof(control.bytes)};
    size_t length = strlen(expected);
    require(recvmsg(fd, &msg, MSG_DONTWAIT) == (ssize_t)length && !memcmp(bytes, expected, length), "receive queued payload");
    require(!(msg.msg_flags & MSG_CTRUNC), "no ancillary truncation");
    struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
    if (!with_right) {
        require(!header && !msg.msg_controllen, "empty records publish no control message");
        return -1;
    }
    require(header && msg.msg_controllen == CMSG_SPACE(sizeof(int)) &&
            header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
            header->cmsg_len == CMSG_LEN(sizeof(int)), "exactly one complete descriptor is delivered");
    int received;
    memcpy(&received, CMSG_DATA(header), sizeof(received));
    require(received >= 0, "received descriptor is installed");
    return received;
}

static void check_pair(int type) {
    int pair[2];
    require(socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, pair) == 0, "create channel");
    Control control = {0};
    size_t length = append_rights(&control, 0, NULL, 0);
    require(send_control(pair[0], &control, length, 'a') == 1, "send header-only SCM_RIGHTS");
    require(send(pair[0], "b", 1, 0) == 1, "send plain bytes");
    if (type == SOCK_STREAM) receive(pair[1], "ab", 0);
    else {
        receive(pair[1], "a", 0);
        receive(pair[1], "b", 0);
    }

    const unsigned char fragment[sizeof(int) - 1] = {0xa5};
    for (size_t size = 1; size <= sizeof(fragment); ++size) {
        length = append_rights(&control, 0, fragment, size);
        require(send_control(pair[0], &control, length, 'c') == 1, "send a partial descriptor field");
        receive(pair[1], "c", 0);
    }

    int peer[2];
    require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, peer) == 0, "create target socket");
    unsigned char mixed[sizeof(int) + 1] = {0};
    memcpy(mixed, &peer[1], sizeof(peer[1]));
    mixed[sizeof(int)] = 0xa5;
    length = append_rights(&control, 0, NULL, 0);
    length = append_rights(&control, length, mixed, sizeof(mixed));
    length = append_rights(&control, length, fragment, sizeof(fragment));
    require(send_control(pair[0], &control, length, 'd') == 1, "send a full descriptor between empty records");
    close(peer[1]);
    int received = receive(pair[1], "d", 1);
    char got = 0;
    require(send(received, "x", 1, 0) == 1 && recv(peer[0], &got, 1, 0) == 1 && got == 'x', "receive and use socket right");
    close(received);
    require(recv(peer[0], &got, 1, 0) == 0, "closing the received right releases the peer");
    close(peer[0]);

    int invalid = -1;
    length = append_rights(&control, 0, NULL, 0);
    length = append_rights(&control, length, &invalid, sizeof(invalid));
    require(send_control(pair[0], &control, length, 'e') == -1 && errno == EBADF, "empty record does not hide an invalid FD");
    length = append_rights(&control, 0, NULL, 0);
    --control.aligned.cmsg_len;
    require(send_control(pair[0], &control, length, 'f') == -1 && errno == EINVAL, "malformed header is rejected");
    require(recv(pair[1], &got, 1, 0) == -1 && errno == EAGAIN, "failing sends leave the receiver queue empty");
    close(pair[0]);
    close(pair[1]);
}

int main(void) {
    check_pair(SOCK_STREAM);
    check_pair(SOCK_DGRAM);
    check_pair(SOCK_SEQPACKET);
    puts("AF_UNIX empty SCM_RIGHTS records preserve data and neighboring descriptor records");
    return 0;
}
