#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void tcp_pair(int pair[2]) {
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && pair[0] >= 0);
    assert(bind(listener, (struct sockaddr *)&address, size) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    assert(connect(pair[0], (struct sockaddr *)&address, size) == 0);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0 && close(listener) == 0);
}

static void wait_reset(int fd) {
    const struct timespec interval = {.tv_nsec = 1000000};
    struct pollfd ready = {.fd = fd};
    for (int attempt = 0; attempt < 2000; ++attempt) {
        assert(poll(&ready, 1, 0) >= 0);
        if (ready.revents & POLLERR) return;
        nanosleep(&interval, NULL);
    }
    assert(0 && "TCP reset never reported POLLERR");
}

static void expect_error(int fd, int wanted) {
    int error = -1;
    socklen_t size = sizeof(error);
    assert(getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) == 0);
    assert(size == sizeof(error) && error == wanted);
}

static void expect_closed(int fd) {
    char byte;
    expect_error(fd, 0);
    assert(recv(fd, &byte, 1, 0) == 0);
    assert(send(fd, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    struct pollfd ready = {.fd = fd};
    assert(poll(&ready, 1, 0) == 1);
    assert((ready.revents & (POLLHUP | POLLERR)) == POLLHUP);
}

static void set_abortive(int fd) {
    struct linger option = {.l_onoff = 1, .l_linger = 0};
    assert(setsockopt(fd, SOL_SOCKET, SO_LINGER, &option, sizeof(option)) == 0);
}

static void check_abortive(int read_first) {
    int pair[2];
    tcp_pair(pair);
    int alias = dup(pair[1]);
    assert(alias >= 0);
    set_abortive(pair[0]);
    assert(close(pair[0]) == 0);
    wait_reset(pair[1]);
    if (read_first) {
        char byte;
        assert(recv(pair[1], &byte, 1, 0) == -1 && errno == ECONNRESET);
    } else {
        assert(send(pair[1], "x", 1, MSG_NOSIGNAL) == -1 && errno == ECONNRESET);
    }
    expect_closed(alias);
    assert(close(alias) == 0 && close(pair[1]) == 0);
}

static void check_fork(void) {
    int pair[2], sync[2];
    tcp_pair(pair);
    assert(pipe(sync) == 0);
    set_abortive(pair[0]);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(pair[0]) == 0 && close(sync[1]) == 0);
        char byte;
        assert(read(sync[0], &byte, 1) == 1 && byte == 'r');
        expect_closed(pair[1]);
        _exit(0);
    }
    assert(close(sync[0]) == 0 && close(pair[0]) == 0);
    wait_reset(pair[1]);
    expect_error(pair[1], ECONNRESET);
    assert(write(sync[1], "r", 1) == 1 && close(sync[1]) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    expect_closed(pair[1]);
    assert(close(pair[1]) == 0);
}

static void check_fin_then_reset(int error_first) {
    int pair[2];
    tcp_pair(pair);
    assert(close(pair[0]) == 0);
    struct pollfd fin = {.fd = pair[1], .events = POLLIN};
    assert(poll(&fin, 1, 2000) == 1 && (fin.revents & POLLIN));
    assert(send(pair[1], "x", 1, MSG_NOSIGNAL) == 1);
    wait_reset(pair[1]);
    if (error_first) {
        char byte;
        assert(recv(pair[1], &byte, 1, 0) == 0);
        expect_error(pair[1], EPIPE);
    } else {
        assert(send(pair[1], "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    }
    expect_closed(pair[1]);
    assert(close(pair[1]) == 0);
}

static void check_observed_fin_then_reset(void) {
    int pair[2];
    tcp_pair(pair);
    assert(shutdown(pair[0], SHUT_WR) == 0);
    struct pollfd fin = {.fd = pair[1], .events = POLLIN};
    assert(poll(&fin, 1, 2000) == 1 && (fin.revents & POLLIN));
    set_abortive(pair[0]);
    assert(close(pair[0]) == 0);
    wait_reset(pair[1]);
    expect_error(pair[1], EPIPE);
    expect_closed(pair[1]);
    assert(close(pair[1]) == 0);
}

static void check_buffered_reset(void) {
    int pair[2], sync[2];
    tcp_pair(pair);
    int events = epoll_create1(0);
    assert(events >= 0 && pipe(sync) == 0);
    struct epoll_event watch = {.data.u64 = 42};
    assert(epoll_ctl(events, EPOLL_CTL_ADD, pair[1], &watch) == 0);
    assert(write(pair[0], "payload", 7) == 7);
    struct pollfd readable = {.fd = pair[1], .events = POLLIN};
    assert(poll(&readable, 1, 2000) == 1 && (readable.revents & POLLIN));
    set_abortive(pair[0]);

    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(pair[0]) == 0 && close(pair[1]) == 0 && close(sync[0]) == 0);
        assert(write(sync[1], "r", 1) == 1 && close(sync[1]) == 0);
        struct epoll_event ready;
        assert(epoll_wait(events, &ready, 1, 2000) == 1 && ready.data.u64 == 42);
        assert((ready.events & (EPOLLERR | EPOLLHUP)) == (EPOLLERR | EPOLLHUP));
        _exit(0);
    }

    assert(close(events) == 0 && close(sync[1]) == 0);
    char bytes[16];
    assert(read(sync[0], bytes, 1) == 1 && bytes[0] == 'r' && close(sync[0]) == 0);
    assert(close(pair[0]) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(recv(pair[1], bytes, sizeof(bytes), MSG_WAITALL) == 7 && !memcmp(bytes, "payload", 7));
    wait_reset(pair[1]);
    expect_error(pair[1], ECONNRESET);
    expect_closed(pair[1]);
    assert(close(pair[1]) == 0);
}

int main(int argc, char *argv[]) {
    if (argc == 2 && !strcmp(argv[1], "buffered")) {
        check_buffered_reset();
        puts("TCP reset preserves queued bytes and notifies an epoll holder with no socket FD");
        return 0;
    }
    check_abortive(0);
    check_abortive(1);
    check_fork();
    check_fin_then_reset(0);
    check_fin_then_reset(1);
    check_observed_fin_then_reset();
    puts("TCP reset errors are consumed once and preserve EOF after FIN");
    return 0;
}
