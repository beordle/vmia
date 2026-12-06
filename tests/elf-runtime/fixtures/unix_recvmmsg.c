#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void check_batch(int type) {
    int pair[2];
    assert(socketpair(AF_UNIX, type, 0, pair) == 0);
    char payload[2][3];
    struct iovec iov[2] = {{payload[0], 3}, {payload[1], 3}};
    struct mmsghdr messages[2] = {
        {.msg_hdr = {.msg_iov = &iov[0], .msg_iovlen = 1}},
        {.msg_hdr = {.msg_iov = &iov[1], .msg_iovlen = 1}},
    };

    struct timespec invalid = {.tv_nsec = 1000000000L};
    assert(recvmmsg(-1, messages, 2, 0, &invalid) == -1 && errno == EINVAL);
    invalid = (struct timespec){.tv_sec = -1};
    assert(recvmmsg(pair[1], messages, 2, 0, &invalid) == -1 && errno == EINVAL);

    assert(send(pair[0], "abc", 3, 0) == 3);
    assert(send(pair[0], "def", 3, 0) == 3);
    struct timespec timeout = {.tv_sec = 10};
    assert(recvmmsg(pair[1], messages, 2, 0, &timeout) == 2);
    assert(messages[0].msg_len == 3 && messages[1].msg_len == 3);
    assert(memcmp(payload, "abcdef", sizeof(payload)) == 0);
    assert(timeout.tv_sec >= 0 && timeout.tv_sec < 10);

    assert(send(pair[0], "ghi", 3, 0) == 3);
    assert(send(pair[0], "jkl", 3, 0) == 3);
    timeout = (struct timespec){0};
    messages[1].msg_len = 99;
    assert(recvmmsg(pair[1], messages, 2, 0, &timeout) == 1);
    assert(messages[0].msg_len == 3 && messages[1].msg_len == 99);
    assert(memcmp(payload[0], "ghi", 3) == 0);
    assert(timeout.tv_sec == 0 && timeout.tv_nsec == 0);

    // A blocking socket waits for the first message and switches to nonblocking afterwards.
    const struct timeval receive_timeout = {.tv_sec = 3};
    assert(setsockopt(pair[1], SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof(receive_timeout)) == 0);
    struct timespec before, after;
    assert(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    assert(recvmmsg(pair[1], messages, 2, MSG_WAITFORONE, NULL) == 1);
    assert(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    assert(after.tv_sec - before.tv_sec < 2);
    assert(messages[0].msg_len == 3 && messages[1].msg_len == 99);
    assert(memcmp(payload[0], "jkl", 3) == 0);
    int pending = -1;
    socklen_t size = sizeof(pending);
    assert(getsockopt(pair[1], SOL_SOCKET, SO_ERROR, &pending, &size) == 0 && pending == 0);

    assert(send(pair[0], "mno", 3, 0) == 3);
    assert(send(pair[0], "pqr", 3, 0) == 3);
    messages[1].msg_hdr.msg_iov = NULL;
    assert(recvmmsg(pair[1], messages, 2, MSG_DONTWAIT, NULL) == 1);
    assert(messages[0].msg_len == 3 && messages[1].msg_len == 99);
    assert(memcmp(payload[0], "mno", 3) == 0);
    assert(getsockopt(pair[1], SOL_SOCKET, SO_ERROR, &pending, &size) == 0 && pending == EFAULT);
    assert(getsockopt(pair[1], SOL_SOCKET, SO_ERROR, &pending, &size) == 0 && pending == 0);
    assert(recv(pair[1], payload[0], 3, MSG_DONTWAIT) == 3 && memcmp(payload[0], "pqr", 3) == 0);
    assert(close(pair[0]) == 0 && close(pair[1]) == 0);
}

static void check_rights(void) {
    int pair[2], descriptors[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    assert(pipe(descriptors) == 0);
    char byte = 'x';
    struct iovec iov = {&byte, 1};
    union {
        struct cmsghdr align;
        unsigned char data[CMSG_SPACE(sizeof(int))];
    } control = {0};
    struct msghdr send_header = {.msg_iov = &iov, .msg_iovlen = 1,
                                .msg_control = control.data, .msg_controllen = sizeof(control.data)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&send_header);
    assert(header);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &descriptors[0], sizeof(int));
    assert(send(pair[0], "a", 1, 0) == 1);
    assert(sendmsg(pair[0], &send_header, 0) == 1);
    assert(close(descriptors[0]) == 0);

    char received[2] = {0};
    struct iovec vectors[2] = {{&received[0], 1}, {&received[1], 1}};
    memset(control.data, 0, sizeof(control.data));
    struct mmsghdr messages[2] = {
        {.msg_hdr = {.msg_iov = &vectors[0], .msg_iovlen = 1}},
        {.msg_hdr = {.msg_iov = &vectors[1], .msg_iovlen = 1,
                     .msg_control = control.data, .msg_controllen = sizeof(control.data)}},
    };
    assert(recvmmsg(pair[1], messages, 2, MSG_CMSG_CLOEXEC, NULL) == 2);
    assert(messages[0].msg_len == 1 && messages[1].msg_len == 1);
    assert(memcmp(received, "ax", sizeof(received)) == 0);
    header = CMSG_FIRSTHDR(&messages[1].msg_hdr);
    assert(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS);
    assert(header->cmsg_len == CMSG_LEN(sizeof(int)));
    int fd;
    memcpy(&fd, CMSG_DATA(header), sizeof(fd));
    assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    assert(write(descriptors[1], "y", 1) == 1 && read(fd, &byte, 1) == 1 && byte == 'y');
    assert(close(fd) == 0 && close(descriptors[1]) == 0);
    assert(close(pair[0]) == 0 && close(pair[1]) == 0);
}

int main(void) {
    check_batch(SOCK_STREAM);
    check_batch(SOCK_DGRAM);
    check_batch(SOCK_SEQPACKET);
    check_rights();
    puts("AF_UNIX recvmmsg preserves batch results, pending errors and descriptor delivery");
}
