#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int get_low_water(int fd, int option) {
    int value;
    socklen_t size = sizeof(value);
    assert(getsockopt(fd, SOL_SOCKET, option, &value, &size) == 0 && size == sizeof(value));
    return value;
}

static void set_low_water(int fd, int value) {
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &value, sizeof(value)) == 0);
}

static void check_options(int fd, int check_share) {
    assert(get_low_water(fd, SO_RCVLOWAT) == 1);
    assert(get_low_water(fd, SO_SNDLOWAT) == 1);
    int setting = 48;
    assert(setsockopt(fd, SOL_SOCKET, SO_SNDLOWAT, &setting, sizeof(setting)) == -1 && errno == ENOPROTOOPT);
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &setting, 1) == -1 && errno == EINVAL);
    set_low_water(fd, 0);
    assert(get_low_water(fd, SO_RCVLOWAT) == 1);
    set_low_water(fd, -1);
    assert(get_low_water(fd, SO_RCVLOWAT) == INT_MAX);
    if (check_share) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            set_low_water(fd, setting);
            _exit(0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    } else {
        set_low_water(fd, setting);
    }
    assert(get_low_water(fd, SO_RCVLOWAT) == setting);
}

static pid_t send_later(int sender, const char *data, size_t count) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        const struct timespec pause = {.tv_nsec = 100000000L};
        _exit(nanosleep(&pause, NULL) == 0 && send(sender, data, count, 0) == (ssize_t)count ? 0 : 1);
    }
    return child;
}

static void wait_sender(pid_t child) {
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static int64_t now_ms(void) {
    struct timespec time;
    assert(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void check_stream(const int pair[2]) {
    struct pollfd ready = {.fd = pair[1], .events = POLLIN};
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET};
    assert(epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, pair[1], &event) == 0);
    set_low_water(pair[1], 4);
    assert(send(pair[0], "ab", 2, 0) == 2);
    assert(poll(&ready, 1, 0) == 1 && ready.revents == POLLIN);
    assert(epoll_wait(epoll, &event, 1, 0) == 1 && event.events == EPOLLIN);
    assert(close(epoll) == 0);
    char bytes[6];
    assert(recv(pair[1], bytes, sizeof(bytes), MSG_DONTWAIT) == 2 && memcmp(bytes, "ab", 2) == 0);

    assert(send(pair[0], "ab", 2, 0) == 2);
    pid_t child = send_later(pair[0], "cd", 2);
    assert(read(pair[1], bytes, sizeof(bytes)) == 4 && memcmp(bytes, "abcd", 4) == 0);
    wait_sender(child);

    assert(send(pair[0], "e", 1, 0) == 1 && recv(pair[1], bytes, 1, 0) == 1 && bytes[0] == 'e');
    struct timeval timeout = {.tv_usec = 80000};
    assert(setsockopt(pair[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(send(pair[0], "ab", 2, 0) == 2);
    int64_t start = now_ms();
    assert(read(pair[1], bytes, sizeof(bytes)) == 2 && memcmp(bytes, "ab", 2) == 0);
    assert(now_ms() - start >= 45);

    timeout.tv_usec = 0;
    assert(setsockopt(pair[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(send(pair[0], "ab", 2, 0) == 2);
    assert(recv(pair[1], bytes, sizeof(bytes), MSG_PEEK | MSG_WAITALL) == 2 && memcmp(bytes, "ab", 2) == 0);
    assert(send(pair[0], "cdef", 4, 0) == 4);
    assert(recv(pair[1], bytes, sizeof(bytes), MSG_PEEK | MSG_WAITALL) == 6 && memcmp(bytes, "abcdef", 6) == 0);
    memset(bytes, 0, sizeof(bytes));
    assert(recv(pair[1], bytes, sizeof(bytes), MSG_WAITALL) == 6 && memcmp(bytes, "abcdef", 6) == 0);
}

static void check_rights_boundary(const int pair[2]) {
    int pipe_ends[2];
    assert(pipe(pipe_ends) == 0);
    int file = pipe_ends[0];
    union {
        struct cmsghdr alignment;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } control = {0};
    char data[8] = "x";
    struct iovec iov = {data, 1};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1,
                             .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    assert(header);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(file));
    memcpy(CMSG_DATA(header), &file, sizeof(file));
    assert(sendmsg(pair[0], &message, 0) == 1 && close(file) == 0);
    memset(control.bytes, 0, sizeof(control.bytes));
    iov.iov_len = sizeof(data);
    assert(recvmsg(pair[1], &message, MSG_WAITALL | MSG_CMSG_CLOEXEC) == 1 && data[0] == 'x');
    header = CMSG_FIRSTHDR(&message);
    assert(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS);
    memcpy(&file, CMSG_DATA(header), sizeof(file));
    assert(fcntl(file, F_GETFD) == FD_CLOEXEC);
    assert(write(pipe_ends[1], "z", 1) == 1 && read(file, data, 1) == 1 && data[0] == 'z');
    assert(close(pipe_ends[1]) == 0 && close(file) == 0);

    assert(send(pair[0], "y", 1, 0) == 1 && shutdown(pair[0], SHUT_WR) == 0);
    assert(recv(pair[1], data, sizeof(data), MSG_WAITALL | MSG_PEEK) == 1 && data[0] == 'y');
    assert(read(pair[1], data, sizeof(data)) == 1 && read(pair[1], data, sizeof(data)) == 0);
}

static void check_packets(const int pair[2]) {
    struct pollfd ready = {.fd = pair[1], .events = POLLIN};
    assert(send(pair[0], "a", 1, 0) == 1 && send(pair[0], "bc", 2, 0) == 2);
    assert(poll(&ready, 1, 0) == 1 && ready.revents == POLLIN);
    char bytes[6];
    assert(recv(pair[1], bytes, sizeof(bytes), MSG_WAITALL) == 1 && bytes[0] == 'a');
    assert(recv(pair[1], bytes, sizeof(bytes), 0) == 2 && memcmp(bytes, "bc", 2) == 0);
}

static void udp_pair(int pair[2]) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    pair[1] = socket(AF_INET, SOCK_DGRAM, 0);
    assert(pair[1] >= 0 && bind(pair[1], (struct sockaddr *)&address, size) == 0);
    assert(getsockname(pair[1], (struct sockaddr *)&address, &size) == 0 && address.sin_port);
    pair[0] = socket(AF_INET, SOCK_DGRAM, 0);
    assert(pair[0] >= 0 && connect(pair[0], (struct sockaddr *)&address, size) == 0);
}

int main(void) {
    const int types[] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET, SOCK_DGRAM};
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        int pair[2];
        if (i == 3) udp_pair(pair);
        else assert(socketpair(AF_UNIX, types[i], 0, pair) == 0);
        check_options(pair[1], i == 0 || i == 3);
        if (types[i] == SOCK_STREAM) {
            check_stream(pair);
            check_rights_boundary(pair);
        } else check_packets(pair);
        assert(close(pair[0]) == 0 && close(pair[1]) == 0);
    }
    puts("Socket receive low-water settings preserve Unix readiness and datagram boundaries");
}
