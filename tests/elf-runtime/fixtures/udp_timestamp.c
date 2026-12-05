#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SO_TIMESTAMPNS_NEW
#define SO_TIMESTAMPNS_NEW 64
#endif

enum { stamp_us_old = 0x8906, stamp_ns_old = 0x8907 };
static const unsigned long stamp_new = 0x80108906ul;
static const unsigned long stamp_ns_new = 0x80108907ul;

static int64_t clock_ns(void) {
    struct timespec now;
    assert(clock_gettime(CLOCK_REALTIME, &now) == 0);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int64_t ioctl_stamp(int fd, unsigned long request, int nanos) {
    int64_t value[2];
    assert(ioctl(fd, request, value) == 0);
    int64_t fraction = nanos ? value[1] : value[1] * 1000;
    assert(fraction >= 0 && fraction < 1000000000);
    return value[0] * 1000000000 + fraction;
}

static int64_t queue_packet(const int sockets[2], size_t size) {
    assert(write(sockets[0], "x", size) == (ssize_t)size);
    struct pollfd readable = {.fd = sockets[1], .events = POLLIN};
    assert(poll(&readable, 1, 2000) == 1 && (readable.revents & POLLIN));
    return clock_ns();
}

static int64_t receive_stamp(int fd, int option, size_t expected, int flags) {
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(2 * sizeof(int64_t))]; } control;
    char byte;
    struct iovec vector = {.iov_base = &byte, .iov_len = sizeof(byte)};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control.bytes,
                             .msg_controllen = sizeof(control.bytes)};
    assert(recvmsg(fd, &message, flags) == (ssize_t)expected);
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    int64_t value[2];
    assert(message.msg_flags == 0 && message.msg_controllen == sizeof(control.bytes));
    assert(header && header->cmsg_len == CMSG_LEN(sizeof(value)));
    assert(header->cmsg_level == SOL_SOCKET && header->cmsg_type == option);
    memcpy(value, CMSG_DATA(header), sizeof(value));
    int64_t fraction = option == SO_TIMESTAMP ? value[1] * 1000 : value[1];
    assert(fraction >= 0 && fraction < 1000000000);
    return value[0] * 1000000000 + fraction;
}

int main(void) {
    int sockets[2] = {socket(AF_INET, SOCK_DGRAM, 0), socket(AF_INET, SOCK_DGRAM, 0)};
    assert(sockets[0] >= 0 && sockets[1] >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    assert(bind(sockets[1], (struct sockaddr *)&address, length) == 0);
    assert(getsockname(sockets[1], (struct sockaddr *)&address, &length) == 0);
    assert(connect(sockets[0], (struct sockaddr *)&address, length) == 0);
    struct timeval empty;
    assert(ioctl(sockets[1], stamp_us_old, &empty) == -1 && errno == ENOENT);

    int64_t before = clock_ns();
    queue_packet(sockets, 1);
    usleep(30000);
    char byte;
    assert(recv(sockets[1], &byte, 1, MSG_PEEK) == 1 && byte == 'x');
    int64_t peek_history = ioctl_stamp(sockets[1], stamp_ns_old, 1);
    assert(peek_history >= before - 1000 && peek_history <= clock_ns());
    assert(read(sockets[1], &byte, 1) == 1 && byte == 'x');
    int64_t previous = ioctl_stamp(sockets[1], stamp_ns_new, 1);
    assert(previous >= peek_history && previous <= clock_ns());
    assert(ioctl_stamp(sockets[1], stamp_new, 0) == previous / 1000 * 1000);

    before = clock_ns();
    int64_t queued = queue_packet(sockets, 0);
    usleep(30000);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(ioctl_stamp(sockets[1], stamp_ns_old, 1) == previous);
        int enabled = 1;
        assert(setsockopt(sockets[1], SOL_SOCKET, SO_TIMESTAMP, &enabled, sizeof(enabled)) == 0);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    int enabled = 0;
    socklen_t option_size = sizeof(enabled);
    assert(getsockopt(sockets[1], SOL_SOCKET, SO_TIMESTAMP, &enabled, &option_size) == 0 && enabled);

    int64_t peeked = receive_stamp(sockets[1], SO_TIMESTAMP, 0, MSG_PEEK);
    assert(peeked >= before - 1000 && peeked <= queued);
    assert(receive_stamp(sockets[1], SO_TIMESTAMP, 0, 0) == peeked);
    assert(ioctl_stamp(sockets[1], stamp_ns_old, 1) == previous);

    assert(setsockopt(sockets[1], SOL_SOCKET, SO_TIMESTAMPNS_NEW, &enabled, sizeof(enabled)) == 0);
    before = clock_ns();
    queued = queue_packet(sockets, 1);
    int64_t nano = receive_stamp(sockets[1], SO_TIMESTAMPNS_NEW, 1, 0);
    assert(nano >= before - 1000 && nano <= queued);
    assert(ioctl_stamp(sockets[1], stamp_ns_old, 1) == previous);

    enabled = 0;
    assert(setsockopt(sockets[1], SOL_SOCKET, SO_TIMESTAMPNS_NEW, &enabled, sizeof(enabled)) == 0);
    queue_packet(sockets, 1);
    assert(read(sockets[1], &byte, 1) == 1);
    int64_t updated = ioctl_stamp(sockets[1], stamp_ns_old, 1);
    assert(updated > previous && updated <= clock_ns());
    assert(close(sockets[0]) == 0 && close(sockets[1]) == 0);
    puts("UDP arrival timestamps survive peek and fork and keep the ioctl history");
    return 0;
}
