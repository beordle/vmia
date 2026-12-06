#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void check_ready(int epoll, unsigned flags);

static void set_option(int fd, int level, int option, int value) {
    assert(setsockopt(fd, level, option, &value, sizeof(value)) == 0);
}

static int low_water(int fd) {
    int value;
    socklen_t size = sizeof(value);
    assert(getsockopt(fd, SOL_SOCKET, SO_RCVLOWAT, &value, &size) == 0 && size == sizeof(value));
    return value;
}

static void set_low_water(int fd, int value) {
    set_option(fd, SOL_SOCKET, SO_RCVLOWAT, value);
}

static void connected_pair(int pair[2]) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    assert(listener >= 0 && low_water(listener) == 1);
    set_option(listener, SOL_SOCKET, SO_RCVBUF, 4096);
    set_low_water(listener, INT_MAX);
    assert(low_water(listener) == 4096);
    set_low_water(listener, 4);
    assert(bind(listener, (struct sockaddr *)&address, size) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0 && listen(listener, 1) == 0);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(pair[0] >= 0 && connect(pair[0], (struct sockaddr *)&address, size) == 0);
    set_option(pair[0], IPPROTO_TCP, TCP_NODELAY, 1);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0 && low_water(pair[1]) == 4 && close(listener) == 0);
}

static pid_t send_later(int fd, const char *bytes, size_t size) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        const struct timespec delay = {.tv_nsec = 100000000};
        _exit(nanosleep(&delay, NULL) == 0 && send(fd, bytes, size, 0) == (ssize_t)size ? 0 : 1);
    }
    return child;
}

static void wait_ok(pid_t child) {
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void wait_for_queued_byte(int fd, char expected) {
    const struct timespec resample = {.tv_nsec = 1000000};
    for (int retry = 0; retry < 2000; ++retry) {
        char byte;
        ssize_t count = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (count == 1) {
            assert(byte == expected);
            return;
        }
        assert(count == -1 && errno == EAGAIN && nanosleep(&resample, NULL) == 0);
    }
    assert(0 && "data did not reach the receive queue");
}

static pid_t send_after_partial_read(int sender, int receiver) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        char byte;
        const struct timespec resample = {.tv_nsec = 1000000};
        while (recv(receiver, &byte, 1, MSG_PEEK | MSG_DONTWAIT) == 1)
            assert(nanosleep(&resample, NULL) == 0);
        assert(errno == EAGAIN);
        assert(send(sender, "cd", 2, 0) == 2);
        const struct timespec delay = {.tv_nsec = 100000000};
        assert(nanosleep(&delay, NULL) == 0);
        _exit(send(sender, "ef", 2, 0) == 2 ? 0 : 1);
    }
    return child;
}

static void check_local(void) {
    int pair[2];
    connected_pair(pair);
    int sender = pair[0], receiver = pair[1];
    struct pollfd ready = {.fd = receiver, .events = POLLIN | POLLRDHUP};
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 42};
    assert(epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, receiver, &event) == 0);
    assert(send(sender, "ab", 2, 0) == 2);
    assert(poll(&ready, 1, 35) == 0 && ready.revents == 0);
    assert(epoll_wait(epoll, &event, 1, 35) == 0);
    set_low_water(receiver, 2);
    check_ready(epoll, EPOLLIN);
    assert(epoll_wait(epoll, &event, 1, 0) == 0);
    set_low_water(receiver, 4);
    assert(epoll_wait(epoll, &event, 1, 0) == 0);
    set_low_water(receiver, 2);
    check_ready(epoll, EPOLLIN);
    assert(close(epoll) == 0);
    set_low_water(receiver, 4);
    char bytes[6];
    assert(recv(receiver, bytes, sizeof(bytes), MSG_DONTWAIT) == 2 && memcmp(bytes, "ab", 2) == 0);
    assert(send(sender, "x", 1, 0) == 1);
    // The short read starts with bytes already available. A sleeping read follows the watermark.
    wait_for_queued_byte(receiver, 'x');
    assert(recv(receiver, bytes, 1, 0) == 1 && bytes[0] == 'x');

    assert(send(sender, "ab", 2, 0) == 2);
    wait_for_queued_byte(receiver, 'a');
    // After the first two bytes are consumed, the waiting reader wakes when four new bytes
    // are queued even though its original minimum needs only two more.
    pid_t child = send_after_partial_read(sender, receiver);
    assert(read(receiver, bytes, sizeof(bytes)) == 6 && memcmp(bytes, "abcdef", 6) == 0);
    wait_ok(child);

    struct timeval timeout = {.tv_usec = 80000};
    assert(setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(send(sender, "ab", 2, 0) == 2);
    struct timespec start, end;
    assert(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    assert(read(receiver, bytes, sizeof(bytes)) == 2 && memcmp(bytes, "ab", 2) == 0);
    assert(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    assert((end.tv_sec - start.tv_sec) * 1000000000L + end.tv_nsec - start.tv_nsec >= 45000000L);

    timeout.tv_usec = 0;
    assert(setsockopt(receiver, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(send(sender, "ab", 2, 0) == 2);
    child = send_later(sender, "cdef", 4);
    assert(recv(receiver, bytes, sizeof(bytes), MSG_PEEK | MSG_WAITALL) == 6 && memcmp(bytes, "abcdef", 6) == 0);
    assert(recv(receiver, bytes, sizeof(bytes), MSG_WAITALL) == 6 && memcmp(bytes, "abcdef", 6) == 0);
    wait_ok(child);

    assert(send(sender, "ef", 2, 0) == 2 && shutdown(sender, SHUT_WR) == 0);
    assert(poll(&ready, 1, 2000) == 1 && (ready.revents & (POLLIN | POLLRDHUP)) == (POLLIN | POLLRDHUP));
    assert(recv(receiver, bytes, sizeof(bytes), MSG_PEEK | MSG_WAITALL) == 2 && memcmp(bytes, "ef", 2) == 0);
    assert(read(receiver, bytes, sizeof(bytes)) == 2 && memcmp(bytes, "ef", 2) == 0);
    assert(read(receiver, bytes, sizeof(bytes)) == 0);
    assert(close(receiver) == 0 && close(sender) == 0);
}

static void check_ready(int epoll, unsigned flags) {
    struct epoll_event event;
    assert(epoll_wait(epoll, &event, 1, 2000) == 1);
    assert((event.events & flags) == flags && event.data.u64 == 42);
}

static void expect_byte(int fd, char expected) {
    char byte;
    assert(read(fd, &byte, 1) == 1 && byte == expected);
}

static void check_remote(void) {
    int pair[2], command[2], reply[2];
    connected_pair(pair);
    assert(pipe(command) == 0 && pipe(reply) == 0);
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLRDHUP | EPOLLET, .data.u64 = 42};
    assert(epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, pair[1], &event) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(epoll) == 0 && close(pair[0]) == 0 && close(command[1]) == 0 && close(reply[0]) == 0);
        // This child is the only holder of the target after the parent closes its copy.
        assert(write(reply[1], "r", 1) == 1);
        expect_byte(command[0], 'd');
        char bytes[4];
        assert(read(pair[1], bytes, sizeof(bytes)) == 4 && memcmp(bytes, "abcd", 4) == 0);
        assert(write(reply[1], "r", 1) == 1);
        expect_byte(command[0], 'l');
        set_low_water(pair[1], 1);
        expect_byte(command[0], 'h');
        expect_byte(pair[1], 'e');
        set_low_water(pair[1], 4);
        assert(write(reply[1], "r", 1) == 1);
        expect_byte(command[0], 'q');
        _exit(0);
    }
    assert(close(pair[1]) == 0 && close(command[0]) == 0 && close(reply[1]) == 0);
    expect_byte(reply[0], 'r');
    assert(send(pair[0], "ab", 2, 0) == 2 && epoll_wait(epoll, &event, 1, 60) == 0);
    assert(send(pair[0], "cd", 2, 0) == 2);
    check_ready(epoll, EPOLLIN);
    assert(write(command[1], "d", 1) == 1);
    expect_byte(reply[0], 'r');
    assert(send(pair[0], "e", 1, 0) == 1 && epoll_wait(epoll, &event, 1, 60) == 0);
    assert(write(command[1], "l", 1) == 1);
    check_ready(epoll, EPOLLIN);
    assert(write(command[1], "h", 1) == 1);
    expect_byte(reply[0], 'r');
    assert(send(pair[0], "f", 1, 0) == 1 && epoll_wait(epoll, &event, 1, 60) == 0);
    assert(shutdown(pair[0], SHUT_WR) == 0);
    check_ready(epoll, EPOLLIN | EPOLLRDHUP);
    assert(write(command[1], "q", 1) == 1);
    wait_ok(child);
    assert(close(pair[0]) == 0 && close(epoll) == 0 && close(command[1]) == 0 && close(reply[0]) == 0);
}

int main(int argc, char **argv) {
    assert(argc == 1 || (argc == 2 && strcmp(argv[1], "--local") == 0));
    check_local();
    if (argc == 2) {
        puts("TCP receive low-water governs stream reads and local readiness");
        return 0;
    }
    check_remote();
    puts("TCP receive low-water governs stream reads and local and remote readiness");
    return 0;
}
