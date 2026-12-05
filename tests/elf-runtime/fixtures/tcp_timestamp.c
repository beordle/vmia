#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef TCP_INQ
#define TCP_INQ 36
#endif
#ifndef SO_TIMESTAMPNS_NEW
#define SO_TIMESTAMPNS_NEW 64
#endif

typedef union {
    unsigned char bytes[CMSG_SPACE(2 * sizeof(int64_t)) + CMSG_SPACE(sizeof(int))];
    struct cmsghdr alignment;
} Control;

static int get_option(int fd, int option) {
    int enabled = -1;
    socklen_t length = sizeof(enabled);
    assert(getsockopt(fd, SOL_SOCKET, option, &enabled, &length) == 0 && length == sizeof(enabled));
    return enabled;
}

static void set_option(int fd, int level, int option, int enabled) {
    assert(setsockopt(fd, level, option, &enabled, sizeof(enabled)) == 0);
}

static void tcp_pair(int pair[2]) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && pair[0] >= 0 && get_option(listener, SO_TIMESTAMP) == 0);
    set_option(listener, SOL_SOCKET, SO_TIMESTAMP, 1);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    assert(bind(listener, (struct sockaddr *)&address, length) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    assert(connect(pair[0], (struct sockaddr *)&address, length) == 0);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0 && close(listener) == 0);
    assert(get_option(pair[1], SO_TIMESTAMP) == 1);
    set_option(pair[1], IPPROTO_TCP, TCP_INQ, 1);
}

static int64_t realtime_ns(void) {
    struct timespec value;
    assert(clock_gettime(CLOCK_REALTIME, &value) == 0);
    return (int64_t)value.tv_sec * 1000000000 + value.tv_nsec;
}

static int64_t queue_byte(const int pair[2]) {
    assert(write(pair[0], "x", 1) == 1);
    struct pollfd ready = {.fd = pair[1], .events = POLLIN};
    assert(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
    return realtime_ns();
}

static void receive(int fd, Control *control, struct msghdr *message, size_t capacity, int flags) {
    char byte;
    struct iovec vector = {.iov_base = &byte, .iov_len = 1};
    *message = (struct msghdr){.msg_iov = &vector, .msg_iovlen = 1,
        .msg_control = control->bytes, .msg_controllen = capacity};
    assert(recvmsg(fd, message, flags) == 1 && byte == 'x');
}

static int64_t timestamp_ns(const struct cmsghdr *header, int option) {
    int64_t value[2];
    assert(header && header->cmsg_len == CMSG_LEN(sizeof(value)));
    assert(header->cmsg_level == SOL_SOCKET && header->cmsg_type == option);
    memcpy(value, CMSG_DATA(header), sizeof(value));
    int64_t fraction = option == SO_TIMESTAMP ? value[1] * 1000 : value[1];
    assert(fraction >= 0 && fraction < 1000000000);
    return value[0] * 1000000000 + fraction;
}

static void expect_inq(const unsigned char *bytes, int expected) {
    struct cmsghdr header;
    int count;
    memcpy(&header, bytes, sizeof(header));
    memcpy(&count, bytes + CMSG_LEN(0), sizeof(count));
    assert(header.cmsg_len == CMSG_LEN(sizeof(count)));
    assert(header.cmsg_level == IPPROTO_TCP && header.cmsg_type == TCP_INQ && count == expected);
}

static void check_waitall_stamp(const int pair[2]) {
    int64_t first_queued = queue_byte(pair);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(pair[1]) == 0);
        usleep(30000);
        assert(write(pair[0], "y", 1) == 1);
        _exit(0);
    }
    char bytes[2];
    Control control;
    struct iovec vector = {.iov_base = bytes, .iov_len = sizeof(bytes)};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.bytes,
                             .msg_controllen = sizeof(control.bytes)};
    assert(recvmsg(pair[1], &message, MSG_WAITALL) == 2 && !memcmp(bytes, "xy", 2));
    assert(timestamp_ns(CMSG_FIRSTHDR(&message), SO_TIMESTAMPNS_NEW) > first_queued);
    assert(message.msg_flags == 0 && message.msg_controllen == sizeof(control.bytes));
    expect_inq(control.bytes + CMSG_SPACE(2 * sizeof(int64_t)), 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void) {
    int pair[2];
    tcp_pair(pair);
    Control control;
    struct msghdr message;
    const size_t timestamp_space = CMSG_SPACE(2 * sizeof(int64_t));
    int64_t first_timestamp = 0;
    for (int attempt = 0; attempt < 20 && !first_timestamp; ++attempt) {
        int64_t before_send = realtime_ns();
        int64_t queued = queue_byte(pair);
        usleep(30000);
        receive(pair[1], &control, &message, sizeof(control.bytes), MSG_PEEK);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        assert(header);
        if (header->cmsg_level == SOL_SOCKET) {
            first_timestamp = timestamp_ns(header, SO_TIMESTAMP);
            // The timeval's microsecond rounding can precede our starting sample by one microsecond.
            assert(first_timestamp >= before_send - 1000 && first_timestamp <= queued);
            assert(message.msg_flags == 0 && message.msg_controllen == sizeof(control.bytes));
            expect_inq(control.bytes + timestamp_space, 1);
            receive(pair[1], &control, &message, sizeof(control.bytes), 0);
            assert(timestamp_ns(CMSG_FIRSTHDR(&message), SO_TIMESTAMP) == first_timestamp);
            expect_inq(control.bytes + timestamp_space, 0);
        } else {
            // Linux may defer enabling packet timestamp generation after the first setsockopt.
            receive(pair[1], &control, &message, sizeof(control.bytes), 0);
        }
    }
    assert(first_timestamp);

    set_option(pair[1], SOL_SOCKET, SO_TIMESTAMPNS_NEW, 1);
    assert(get_option(pair[1], SO_TIMESTAMP) == 0 && get_option(pair[1], SO_TIMESTAMPNS_NEW) == 1);
    int64_t before_send = realtime_ns();
    int64_t queued = queue_byte(pair);
    usleep(30000);
    receive(pair[1], &control, &message, timestamp_space, 0);
    int64_t stamp = timestamp_ns(CMSG_FIRSTHDR(&message), SO_TIMESTAMPNS_NEW);
    assert(stamp >= before_send && stamp <= queued);
    assert(message.msg_controllen == timestamp_space && message.msg_flags == MSG_CTRUNC);
    check_waitall_stamp(pair);

    set_option(pair[1], SOL_SOCKET, SO_TIMESTAMPNS_NEW, 0);
    queue_byte(pair);
    receive(pair[1], &control, &message, sizeof(control.bytes), 0);
    assert(message.msg_flags == 0 && message.msg_controllen == CMSG_SPACE(sizeof(int)));
    expect_inq(control.bytes, 0);
    assert(close(pair[0]) == 0 && close(pair[1]) == 0);
    puts("TCP receive timestamps describe packet arrival and precede TCP_INQ");
    return 0;
}
