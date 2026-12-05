#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void set_linger(int fd, int enabled, int seconds) {
    struct linger option = {.l_onoff = enabled, .l_linger = seconds};
    assert(setsockopt(fd, SOL_SOCKET, SO_LINGER, &option, sizeof(option)) == 0);
}

static void expect_linger(int fd, int enabled, int seconds) {
    struct linger option = {-1, -1};
    socklen_t length = sizeof(option);
    assert(getsockopt(fd, SOL_SOCKET, SO_LINGER, &option, &length) == 0);
    assert(length == sizeof(option) && option.l_onoff == enabled && option.l_linger == seconds);
}

static void check_options(int fd) {
    expect_linger(fd, 0, 0);
    set_linger(fd, 2, 70000);
    expect_linger(fd, 1, 70000);
    set_linger(fd, 0, 0);
    expect_linger(fd, 0, 70000);

    struct linger option = {.l_onoff = 1, .l_linger = 1};
    assert(setsockopt(fd, SOL_SOCKET, SO_LINGER, &option, sizeof(int)) == -1 && errno == EINVAL);
    assert(setsockopt(fd, SOL_SOCKET, SO_LINGER, NULL, sizeof(option)) == -1 && errno == EFAULT);
    socklen_t length = sizeof(int);
    assert(getsockopt(fd, SOL_SOCKET, SO_LINGER, &option, &length) == 0);
    assert(length == sizeof(int) && option.l_onoff == 0 && option.l_linger == 1);
    expect_linger(fd, 0, 70000);
}

static void tcp_pair(int pair[2], int listener_timeout) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    assert(listener >= 0);
    if (listener_timeout) set_linger(listener, 1, listener_timeout);
    assert(bind(listener, (struct sockaddr *)&address, length) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(pair[0] >= 0 && connect(pair[0], (struct sockaddr *)&address, length) == 0);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0 && close(listener) == 0);
    expect_linger(pair[1], listener_timeout != 0, listener_timeout);
}

static void check_graceful_close(void) {
    int pair[2];
    tcp_pair(pair, 2);
    check_options(pair[0]);
    int copy = dup(pair[1]);
    assert(copy >= 0 && close(pair[1]) == 0);
    expect_linger(copy, 1, 2);
    assert(write(copy, "g", 1) == 1 && close(copy) == 0);
    char byte;
    assert(read(pair[0], &byte, 1) == 1 && byte == 'g');
    assert(read(pair[0], &byte, 1) == 0 && close(pair[0]) == 0);
}

static void check_reset_after_last_close(void) {
    int pair[2], sync[2];
    tcp_pair(pair, 0);
    assert(pipe(sync) == 0);
    set_linger(pair[0], 1, 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(close(pair[1]) == 0 && close(sync[1]) == 0);
        expect_linger(pair[0], 1, 0);
        char byte;
        assert(read(sync[0], &byte, 1) == 1 && byte == 'r');
        assert(close(pair[0]) == 0);
        _exit(0);
    }
    assert(close(pair[0]) == 0 && close(sync[0]) == 0);
    struct pollfd peer = {.fd = pair[1], .events = POLLIN};
    assert(poll(&peer, 1, 30) == 0);
    assert(write(sync[1], "r", 1) == 1 && close(sync[1]) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(poll(&peer, 1, 2000) == 1);
    char byte;
    assert(read(pair[1], &byte, 1) == -1 && errno == ECONNRESET);
    assert(close(pair[1]) == 0);
}

int main(void) {
    int udp = socket(AF_INET, SOCK_DGRAM, 0), unix_pair[2];
    assert(udp >= 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, unix_pair) == 0);
    check_options(udp);
    check_options(unix_pair[0]);
    assert(close(udp) == 0 && close(unix_pair[0]) == 0 && close(unix_pair[1]) == 0);
    check_graceful_close();
    check_reset_after_last_close();
    puts("Socket linger preserves Linux options and acts on the final TCP close");
    return 0;
}
