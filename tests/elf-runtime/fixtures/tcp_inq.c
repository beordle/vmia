#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef TCP_INQ
#define TCP_INQ 36
#endif

typedef union {
    unsigned char bytes[CMSG_SPACE(sizeof(int))];
    struct cmsghdr alignment;
} Control;

static void set_inq(int fd, int enable) {
    assert(setsockopt(fd, IPPROTO_TCP, TCP_INQ, &enable, sizeof(enable)) == 0);
}

static int get_inq(int fd) {
    int value = -1;
    socklen_t length = sizeof(value);
    assert(getsockopt(fd, IPPROTO_TCP, TCP_INQ, &value, &length) == 0 && length == sizeof(value));
    return value;
}

static void tcp_pair(int pair[2], int enable) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && pair[0] >= 0);
    assert(get_inq(listener) == 0 && get_inq(pair[0]) == 0);
    set_inq(listener, enable);
    assert(bind(listener, (struct sockaddr *)&address, length) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    assert(connect(pair[0], (struct sockaddr *)&address, length) == 0);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0 && close(listener) == 0);
    assert(get_inq(pair[1]) == enable);
}

static void check_option(int fd) {
    int invalid = 2;
    assert(setsockopt(fd, IPPROTO_TCP, TCP_INQ, &invalid, sizeof(invalid)) == -1 && errno == EINVAL);
    invalid = -1;
    assert(setsockopt(fd, IPPROTO_TCP, TCP_INQ, &invalid, sizeof(invalid)) == -1 && errno == EINVAL);
    assert(setsockopt(fd, IPPROTO_TCP, TCP_INQ, &invalid, 1) == -1 && errno == EINVAL);
    unsigned char short_value = 255;
    socklen_t length = sizeof(short_value);
    assert(getsockopt(fd, IPPROTO_TCP, TCP_INQ, &short_value, &length) == 0 && length == 1 && short_value == 1);

    int alias = dup(fd);
    assert(alias >= 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(fd) == 0);
        set_inq(alias, 0);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(get_inq(fd) == 0);
    set_inq(alias, 1);
    assert(close(alias) == 0 && get_inq(fd) == 1);
}

static void expect_inq(struct msghdr *message, int expected) {
    struct cmsghdr *header = CMSG_FIRSTHDR(message);
    int value;
    assert(header && header->cmsg_len == CMSG_LEN(sizeof(value)));
    assert(header->cmsg_level == IPPROTO_TCP && header->cmsg_type == TCP_INQ);
    memcpy(&value, CMSG_DATA(header), sizeof(value));
    assert(value == expected && message->msg_flags == 0);
    assert(message->msg_controllen == CMSG_SPACE(sizeof(value)));
}

static void receive_inq(int fd, const char *expected, size_t size, size_t requested, int flags, int hint) {
    char text[16];
    Control control;
    struct iovec vector = {.iov_base = text, .iov_len = requested};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                             .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    assert(recvmsg(fd, &message, flags) == (ssize_t)size && !memcmp(text, expected, size));
    expect_inq(&message, hint);
}

static void check_batch(int fd) {
    const char expected[2][2] = {{'a', 'b'}, {'c', 'd'}};
    char text[2][2];
    Control control[2];
    struct iovec vectors[2];
    struct mmsghdr messages[2] = {0};
    for (int i = 0; i < 2; ++i) {
        vectors[i] = (struct iovec){text[i], sizeof(text[i])};
        messages[i].msg_hdr = (struct msghdr){.msg_iov = &vectors[i], .msg_iovlen = 1,
            .msg_control = control[i].bytes, .msg_controllen = sizeof(control[i].bytes)};
    }
    assert(recvmmsg(fd, messages, 2, MSG_DONTWAIT, NULL) == 2);
    for (int i = 0; i < 2; ++i) {
        assert(messages[i].msg_len == 2 && !memcmp(text[i], expected[i], 2));
        expect_inq(&messages[i].msg_hdr, 10 - 2 * i);
    }
}

static void check_truncation(int fd) {
    char byte;
    Control control;
    struct iovec vector = {.iov_base = &byte, .iov_len = 1};
    size_t truncated = CMSG_LEN(sizeof(int)) - 2;
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                             .msg_control = control.bytes, .msg_controllen = truncated};
    assert(recvmsg(fd, &message, 0) == 1 && byte == 'e');
    assert(message.msg_controllen == truncated && message.msg_flags == MSG_CTRUNC);
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    assert(header && header->cmsg_len == truncated && header->cmsg_type == TCP_INQ);
    message.msg_control = NULL;
    message.msg_controllen = sizeof(control.bytes);
    assert(recvmsg(fd, &message, 0) == 1 && byte == 'f');
    assert(message.msg_controllen == 0 && message.msg_flags == MSG_CTRUNC);
}

static void check_reset(void) {
    int pair[2];
    tcp_pair(pair, 1);
    struct linger abortive = {.l_onoff = 1, .l_linger = 0};
    assert(setsockopt(pair[0], SOL_SOCKET, SO_LINGER, &abortive, sizeof(abortive)) == 0);
    assert(close(pair[0]) == 0);
    char byte;
    Control control;
    struct iovec vector = {.iov_base = &byte, .iov_len = 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1,
                             .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    assert(recvmsg(pair[1], &message, 0) == -1 && errno == ECONNRESET);
    receive_inq(pair[1], "", 0, 1, 0, 0);
    assert(close(pair[1]) == 0);
}

int main(void) {
    int pair[2];
    tcp_pair(pair, 1);
    check_option(pair[1]);
    assert(write(pair[0], "abcdefghijkl", 12) == 12);
    struct pollfd ready = {.fd = pair[1], .events = POLLIN};
    assert(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
    receive_inq(pair[1], "ab", 2, 2, MSG_PEEK, 12);
    check_batch(pair[1]);
    check_truncation(pair[1]);
    assert(shutdown(pair[0], SHUT_WR) == 0);
    ready.events = POLLRDHUP;
    assert(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLRDHUP));
    receive_inq(pair[1], "gh", 2, 2, MSG_PEEK, 7);
    receive_inq(pair[1], "ghijkl", 6, 8, MSG_WAITALL, 1);
    receive_inq(pair[1], "", 0, 1, 0, 1);
    assert(close(pair[0]) == 0 && close(pair[1]) == 0);
    check_reset();
    puts("TCP_INQ reports queue bytes, preserves peek and distinguishes FIN from reset");
    return 0;
}
