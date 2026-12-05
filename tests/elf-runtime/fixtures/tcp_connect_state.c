#define _GNU_SOURCE
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static void check_empty_receive(int fd, int error) {
    char byte = 42;
    struct iovec vector = {&byte, 0};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    int flags = MSG_DONTWAIT;
    assert(recv(fd, &byte, 0, flags) == (error ? -1 : 0) && (!error || errno == error));
    assert(recv(fd, &byte, 0, flags | MSG_TRUNC) == (error ? -1 : 0) && (!error || errno == error));
    assert(recvmsg(fd, &message, flags) == (error ? -1 : 0) && (!error || errno == error));
    assert(read(fd, &byte, 0) == 0 && readv(fd, &vector, 1) == 0);
    assert(byte == 42);
}

static void wait_ready(int fd, short events) {
    struct pollfd entry = {.fd = fd, .events = events};
    assert(poll(&entry, 1, 3000) == 1 && (entry.revents & events));
}

int main(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    check_empty_receive(listener, ENOTCONN);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (const struct sockaddr *)&local, sizeof(local)) == 0);
    assert(listen(listener, 1) == 0);
    check_empty_receive(listener, ENOTCONN);
    socklen_t length = sizeof(local);
    assert(getsockname(listener, (struct sockaddr *)&local, &length) == 0);

    int client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    assert(client >= 0);
    assert(connect(client, (const struct sockaddr *)&local, length) == -1 && errno == EINPROGRESS);
    int server = accept(listener, NULL, NULL);
    assert(server >= 0);
    wait_ready(client, POLLOUT);
    int error = -1;
    socklen_t error_length = sizeof(error);
    assert(getsockopt(client, SOL_SOCKET, SO_ERROR, &error, &error_length) == 0 && !error);
    int alias = dup(client);
    assert(alias >= 0);
    assert(connect(alias, (const struct sockaddr *)&local, length) == 0);
    assert(connect(client, (const struct sockaddr *)&local, length) == -1 && errno == EISCONN);
    assert(connect(server, (const struct sockaddr *)&local, length) == -1 && errno == EISCONN);

    check_empty_receive(alias, EAGAIN);
    assert(write(server, "x", 1) == 1);
    wait_ready(alias, POLLIN);
    check_empty_receive(alias, 0);
    char byte;
    assert(read(client, &byte, 1) == 1 && byte == 'x');
    assert(shutdown(server, SHUT_WR) == 0);
    wait_ready(alias, POLLIN);
    check_empty_receive(alias, 0);
    assert(read(client, &byte, 1) == 0);
    assert(close(alias) == 0 && close(client) == 0 && close(server) == 0 && close(listener) == 0);
    puts("TCP connect reports completion once and empty receives preserve readiness and data");
}
