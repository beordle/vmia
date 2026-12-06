#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static int bind_loopback(struct sockaddr_in *address) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(*address);
    assert(bind(fd, (struct sockaddr *)address, size) == 0);
    assert(getsockname(fd, (struct sockaddr *)address, &size) == 0);
    return fd;
}

static void connect_pair(int pair[2]) {
    struct sockaddr_in addresses[2];
    pair[0] = bind_loopback(&addresses[0]);
    pair[1] = bind_loopback(&addresses[1]);
    assert(connect(pair[0], (struct sockaddr *)&addresses[1], sizeof(addresses[1])) == 0);
    assert(connect(pair[1], (struct sockaddr *)&addresses[0], sizeof(addresses[0])) == 0);
}

static void expect_queued(int fd, int size) {
    int value = -1;
    assert(ioctl(fd, FIONREAD, &value) == 0 && value == size);
}

static void queue_survives_shutdown(void) {
    int pair[2];
    connect_pair(pair);
    struct pollfd readable = {.fd = pair[0], .events = POLLIN | POLLRDHUP};
    assert(send(pair[1], "data", 4, 0) == 4);
    assert(poll(&readable, 1, 2000) == 1 && readable.revents == POLLIN);
    int alias = dup(pair[0]);
    assert(alias >= 0 && shutdown(alias, SHUT_RD) == 0);
    expect_queued(alias, 4);
    char data[8];
    assert(recv(pair[0], data, sizeof(data), 0) == 4 && !memcmp(data, "data", 4));
    expect_queued(alias, 0);
    assert(recv(alias, data, sizeof(data), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    assert(recv(alias, data, sizeof(data), 0) == 0);
    assert(poll(&readable, 1, 0) == 1 && readable.revents == (POLLIN | POLLRDHUP));

    assert(send(pair[1], "new", 3, 0) == 3);
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        int size = -1;
        assert(ioctl(pair[0], FIONREAD, &size) == 0);
        if (size == 3) break;
        assert(size == 0);
        usleep(10000);
    }
    expect_queued(pair[0], 3);
    assert(recv(alias, data, sizeof(data), MSG_DONTWAIT) == 3 && !memcmp(data, "new", 3));
    assert(shutdown(pair[0], SHUT_WR) == 0);
    assert(send(alias, "", 0, 0) == -1 && errno == EPIPE);
    assert(poll(&readable, 1, 0) == 1 && readable.revents == (POLLIN | POLLRDHUP | POLLHUP));
    assert(close(alias) == 0 && close(pair[0]) == 0 && close(pair[1]) == 0);
}

struct Reader {
    int fd;
    int ready;
};

static void *blocked_read(void *context) {
    const struct Reader *reader = context;
    assert(write(reader->ready, "r", 1) == 1);
    char value = 'x';
    struct sockaddr_in address;
    socklen_t size = sizeof(address);
    assert(recvfrom(reader->fd, &value, 1, 0, (struct sockaddr *)&address, &size) == 0);
    assert(value == 'x' && size == 0);
    struct iovec vector = {.iov_base = &value, .iov_len = 1};
    struct msghdr message = {.msg_name = &address, .msg_namelen = sizeof(address), .msg_iov = &vector, .msg_iovlen = 1};
    assert(recvmsg(reader->fd, &message, 0) == 0);
    assert(value == 'x' && message.msg_namelen == 0);
    return NULL;
}

static void *blocked_poll(void *context) {
    const struct Reader *reader = context;
    assert(write(reader->ready, "p", 1) == 1);
    struct pollfd watched = {.fd = reader->fd, .events = POLLIN | POLLRDHUP};
    assert(poll(&watched, 1, 3000) == 1 && watched.revents == (POLLIN | POLLRDHUP));
    return NULL;
}

static void shutdown_wakes_waiters(void) {
    int pair[2], ready[2];
    connect_pair(pair);
    assert(pipe(ready) == 0);
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLRDHUP | EPOLLET, .data.u64 = 29};
    assert(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, pair[0], &event) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(ready[0]) == 0 && close(pair[0]) == 0 && close(pair[1]) == 0);
        assert(write(ready[1], "e", 1) == 1);
        assert(epoll_wait(ep, &event, 1, 3000) == 1);
        assert(event.events == (EPOLLIN | EPOLLRDHUP) && event.data.u64 == 29);
        assert(epoll_wait(ep, &event, 1, 0) == 0);
        _exit(0);
    }

    const struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    pthread_t read_thread, poll_thread;
    struct Reader reader = {.fd = pair[0], .ready = ready[1]};
    assert(pthread_create(&read_thread, NULL, blocked_read, &reader) == 0);
    assert(pthread_create(&poll_thread, NULL, blocked_poll, &reader) == 0);
    char signal;
    for (unsigned i = 0; i < 3; ++i) assert(read(ready[0], &signal, 1) == 1);
    usleep(50000);
    assert(shutdown(pair[0], SHUT_RD) == 0);
    assert(pthread_join(read_thread, NULL) == 0 && pthread_join(poll_thread, NULL) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(close(ready[0]) == 0 && close(ready[1]) == 0);
    assert(close(ep) == 0 && close(pair[0]) == 0 && close(pair[1]) == 0);
}

int main(void) {
    queue_survives_shutdown();
    shutdown_wakes_waiters();
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    char byte;
    const struct timeval timeout = {.tv_usec = 80000};
    assert(fd >= 0 && setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(read(fd, &byte, 1) == -1 && errno == EAGAIN);
    assert(shutdown(fd, SHUT_RD) == -1 && errno == ENOTCONN);
    assert(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    assert(recv(fd, &byte, 1, 0) == 0 && close(fd) == 0);
    puts("UDP shutdown preserves datagrams and wakes shared description waiters");
    return 0;
}
