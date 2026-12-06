#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void socket_addresses(int fd, struct sockaddr_in *name) {
    socklen_t size = sizeof(*name);
    assert(getsockname(fd, (struct sockaddr *)name, &size) == 0 && size == sizeof(*name));
}

static void connected_pair(int pair[2]) {
    pair[0] = socket(AF_INET, SOCK_DGRAM, 0);
    pair[1] = socket(AF_INET, SOCK_DGRAM, 0);
    assert(pair[0] >= 0 && pair[1] >= 0);
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(pair[1], (struct sockaddr *)&peer, sizeof(peer)) == 0);
    socket_addresses(pair[1], &peer);
    assert(connect(pair[0], (struct sockaddr *)&peer, sizeof(peer)) == 0);
}

static short poll_ready(int fd, short events, int deadline_ms) {
    struct pollfd pfd = {.fd = fd, .events = events};
    int count = poll(&pfd, 1, deadline_ms);
    assert(count >= 0 && count == !!pfd.revents);
    return pfd.revents;
}

static void expect_error(int fd, int expected) {
    int result = -1;
    socklen_t length = sizeof(result);
    assert(getsockopt(fd, SOL_SOCKET, SO_ERROR, &result, &length) == 0);
    assert(length == sizeof(result) && result == expected);
}

static void cross_process_epoll(void) {
    int pair[2], sync_pipe[2];
    connected_pair(pair);
    assert(pipe(sync_pipe) == 0);
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLET, .data.u64 = 17};
    assert(epoll >= 0 && epoll_ctl(epoll, EPOLL_CTL_ADD, pair[0], &event) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(pair[0]) == 0 && close(pair[1]) == 0 && close(sync_pipe[0]) == 0);
        assert(write(sync_pipe[1], "r", 1) == 1);
        assert(epoll_wait(epoll, &event, 1, 3000) == 1);
        assert(event.events == EPOLLERR && event.data.u64 == 17);
        assert(epoll_wait(epoll, &event, 1, 0) == 0);
        assert(write(sync_pipe[1], "e", 1) == 1);
        _exit(0);
    }
    assert(close(sync_pipe[1]) == 0);
    char phase;
    assert(read(sync_pipe[0], &phase, 1) == 1 && phase == 'r');
    assert(close(pair[1]) == 0 && send(pair[0], "x", 1, 0) == 1);
    assert(read(sync_pipe[0], &phase, 1) == 1 && phase == 'e');
    assert(poll_ready(pair[0], POLLIN, 0) == POLLERR);
    int size = -1;
    assert(ioctl(pair[0], FIONREAD, &size) == 0 && size == 0);
    expect_error(pair[0], ECONNREFUSED);
    expect_error(pair[0], 0);
    assert(poll_ready(pair[0], POLLIN, 0) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    assert(send(pair[0], "x", 1, 0) == 1);
    assert(poll_ready(pair[0], 0, 2000) == POLLERR);
    assert(recv(pair[0], &phase, 1, MSG_DONTWAIT) == -1 && errno == ECONNREFUSED);
    expect_error(pair[0], 0);
    assert(send(pair[0], "x", 1, 0) == 1);
    assert(poll_ready(pair[0], 0, 2000) == POLLERR);
    assert(send(pair[0], "y", 1, 0) == -1 && errno == ECONNREFUSED);
    expect_error(pair[0], 0);
    assert(close(sync_pipe[0]) == 0 && close(epoll) == 0 && close(pair[0]) == 0);
}

static void error_and_empty_datagram(void) {
    int pair[2];
    connected_pair(pair);
    struct sockaddr_in client;
    socket_addresses(pair[0], &client);
    assert(sendto(pair[1], "", 0, 0, (struct sockaddr *)&client, sizeof(client)) == 0);
    assert(poll_ready(pair[0], POLLIN, 2000) == POLLIN);
    assert(poll_ready(pair[0], 0, 0) == 0);
    assert(close(pair[1]) == 0 && send(pair[0], "x", 1, 0) == 1);
    assert(poll_ready(pair[0], 0, 2000) == POLLERR);
    assert(poll_ready(pair[0], POLLIN, 0) == (POLLERR | POLLIN));
    char byte = 'z';
    assert(recv(pair[0], &byte, 1, MSG_DONTWAIT) == -1 && errno == ECONNREFUSED);
    assert(poll_ready(pair[0], POLLIN, 0) == POLLIN);
    ssize_t received = recv(pair[0], &byte, 1, MSG_DONTWAIT);
    if (received < 0) perror("receive queued empty datagram after sender close");
    assert(received == 0 && byte == 'z');

    assert(close(pair[0]) == 0);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "queued")) {
        error_and_empty_datagram();
        puts("A UDP error leaves an empty datagram queued after its sender closes");
    } else {
        assert(argc == 1);
        cross_process_epoll();
        puts("UDP errors notify FD-less epoll holders and are consumed once");
    }
    return 0;
}
