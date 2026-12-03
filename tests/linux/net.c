// Guest sockets through the instance's egress handler (runtime/core/net/egress.h), against the
// SOCKS5 server and fixtures of tests/net/socks5_server.py: the addresses below are test
// addresses that no host route reaches, which the server maps to its own HTTP and UDP echo
// servers.
//
//   net tcp            blocking connect, an HTTP exchange, getpeername
//   net tcp6           the same over IPv6
//   net nonblock       nonblocking connect: EINPROGRESS, not writable while the server holds its
//                      reply back, then writable with SO_ERROR 0; select sees the same
//   net refused        a refused CONNECT: ECONNREFUSED from connect, and from SO_ERROR after a
//                      nonblocking connect; a disallowed one: EACCES
//   net udp            datagrams through UDP ASSOCIATE: sendto and recvfrom with the real source,
//                      then connect, send, recv and getpeername
//   net loopback PORT  the guest's loopback is the instance's own: 127.0.0.1:PORT, where a host
//                      server listens, is refused; the gateway 10.0.2.2:PORT reaches it, directly,
//                      never through the handler
//   net denied         every destination refused: ENETUNREACH (ELFRUN_EGRESS=deny)
//   net auth-denied    the server refuses the credentials: EACCES
//   net environment    the egress setting is not in the guest's environment
//
// Prints "ok NAME" for each check and exits 1 after the first failure.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

static void fail(const char *what) {
    printf("FAILED %s: %s\n", what, strerror(errno));
    exit(1);
}

static void check(int ok, const char *what) {
    if (!ok) fail(what);
    printf("ok %s\n", what);
}

static struct sockaddr_in inet(const char *address, int port) {
    struct sockaddr_in out = {.sin_family = AF_INET, .sin_port = htons(port)};
    inet_pton(AF_INET, address, &out.sin_addr);
    return out;
}

// Sends an HTTP request on `fd` and reads the whole answer; returns whether it is the fixture's.
static int http_exchange(int fd) {
    static const char request[] = "GET / HTTP/1.0\r\n\r\n";
    if (write(fd, request, sizeof(request) - 1) != (ssize_t)sizeof(request) - 1) return 0;
    char answer[256];
    size_t size = 0;
    for (;;) {
        ssize_t count = read(fd, answer + size, sizeof(answer) - 1 - size);
        if (count < 0 && errno == EAGAIN) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(fd, &readable);
            select(fd + 1, &readable, NULL, NULL, NULL);
            continue;
        }
        if (count <= 0) break;
        size += (size_t)count;
    }
    answer[size] = 0;
    return !strncmp(answer, "HTTP/1.0 200 OK", 15) && strstr(answer, "\r\n\r\nproxied");
}

static void tcp(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = inet("192.0.2.10", 80), peer;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0, "tcp-connect");
    socklen_t size = sizeof(peer);
    check(getpeername(fd, (struct sockaddr *)&peer, &size) == 0 && size == sizeof(peer) &&
              peer.sin_addr.s_addr == to.sin_addr.s_addr && peer.sin_port == to.sin_port,
          "tcp-getpeername");
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EISCONN, "tcp-connect-again");
    check(http_exchange(fd), "tcp-http");
    close(fd);
}

static void tcp6(void) {
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 to = {.sin6_family = AF_INET6, .sin6_port = htons(80)}, peer;
    inet_pton(AF_INET6, "2001:db8::10", &to.sin6_addr);
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0, "tcp6-connect");
    socklen_t size = sizeof(peer);
    check(getpeername(fd, (struct sockaddr *)&peer, &size) == 0 && !memcmp(&peer.sin6_addr, &to.sin6_addr, 16),
          "tcp6-getpeername");
    check(http_exchange(fd), "tcp6-http");
    close(fd);
}

static int socket_error(int fd) {
    int error = -1;
    socklen_t size = sizeof(error);
    return getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) ? -1 : error;
}

static void nonblock(void) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in to = inet("192.0.2.11", 80); // the server holds its reply back 300 ms
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EINPROGRESS, "nonblock-einprogress");
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EALREADY, "nonblock-ealready");
    int queue = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLOUT | EPOLLIN, .data.fd = fd}, ready;
    check(epoll_ctl(queue, EPOLL_CTL_ADD, fd, &event) == 0, "nonblock-epoll-add");
    check(epoll_wait(queue, &ready, 1, 100) == 0, "nonblock-not-writable-yet");
    check(socket_error(fd) == 0, "nonblock-so-error-pending");
    char byte;
    errno = 0;
    check(read(fd, &byte, 1) == -1 && errno == EAGAIN, "nonblock-read-eagain");
    check(epoll_wait(queue, &ready, 1, 5000) == 1 && (ready.events & EPOLLOUT) && !(ready.events & EPOLLERR),
          "nonblock-writable");
    check(socket_error(fd) == 0, "nonblock-so-error");
    struct sockaddr_in peer;
    socklen_t size = sizeof(peer);
    check(getpeername(fd, (struct sockaddr *)&peer, &size) == 0 && peer.sin_addr.s_addr == to.sin_addr.s_addr,
          "nonblock-getpeername");
    check(http_exchange(fd), "nonblock-http");
    close(fd);
    close(queue);

    // select sees the same: not writable while the handshake goes on.
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EINPROGRESS, "select-einprogress");
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(fd, &writable);
    struct timeval brief = {0, 100000};
    check(select(fd + 1, NULL, &writable, NULL, &brief) == 0, "select-not-writable-yet");
    FD_SET(fd, &writable);
    check(select(fd + 1, NULL, &writable, NULL, NULL) == 1 && socket_error(fd) == 0, "select-writable");
    close(fd);
}

static void refused(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = inet("192.0.2.12", 80);
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == ECONNREFUSED, "refused-blocking");
    // A socket whose connection failed can connect again.
    struct sockaddr_in good = inet("192.0.2.10", 80);
    check(connect(fd, (struct sockaddr *)&good, sizeof(good)) == 0 && http_exchange(fd), "refused-then-connect");
    close(fd);

    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EINPROGRESS, "refused-einprogress");
    int queue = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLOUT, .data.fd = fd}, ready;
    epoll_ctl(queue, EPOLL_CTL_ADD, fd, &event);
    check(epoll_wait(queue, &ready, 1, 5000) == 1 && (ready.events & EPOLLERR) && (ready.events & EPOLLOUT),
          "refused-epollerr");
    check(socket_error(fd) == ECONNREFUSED, "refused-so-error");
    check(socket_error(fd) == 0, "refused-so-error-once");
    close(fd);
    close(queue);

    fd = socket(AF_INET, SOCK_STREAM, 0);
    to = inet("192.0.2.13", 80);
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EACCES, "not-allowed");
    close(fd);
}

static void udp(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = inet("192.0.2.10", 7), from;
    check(sendto(fd, "one", 3, 0, (struct sockaddr *)&to, sizeof(to)) == 3, "udp-sendto");
    char buffer[64];
    socklen_t size = sizeof(from);
    ssize_t count = recvfrom(fd, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &size);
    check(count == 8 && !memcmp(buffer, "echo:one", 8), "udp-recvfrom");
    check(size == sizeof(from) && from.sin_addr.s_addr == to.sin_addr.s_addr && from.sin_port == to.sin_port,
          "udp-source");
    // recvmsg reports the real source too.
    check(sendto(fd, "two", 3, 0, (struct sockaddr *)&to, sizeof(to)) == 3, "udp-sendto-again");
    struct iovec vector = {buffer, sizeof(buffer)};
    struct msghdr message = {.msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &vector, .msg_iovlen = 1};
    count = recvmsg(fd, &message, 0);
    check(count == 8 && !memcmp(buffer, "echo:two", 8) && from.sin_addr.s_addr == to.sin_addr.s_addr,
          "udp-recvmsg");

    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0, "udp-connect");
    size = sizeof(from);
    check(getpeername(fd, (struct sockaddr *)&from, &size) == 0 && from.sin_port == to.sin_port, "udp-getpeername");
    check(send(fd, "three", 5, 0) == 5, "udp-send");
    count = recv(fd, buffer, sizeof(buffer), 0);
    check(count == 10 && !memcmp(buffer, "echo:three", 10), "udp-recv");
    check(write(fd, "four", 4) == 4 && read(fd, buffer, sizeof(buffer)) == 9, "udp-write-read");
    close(fd);
}

static void loopback(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = inet("127.0.0.1", port), peer;
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == ECONNREFUSED, "loopback-isolated");
    close(fd);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    to = inet("10.0.2.2", port);
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0, "gateway-connect");
    socklen_t size = sizeof(peer);
    check(getpeername(fd, (struct sockaddr *)&peer, &size) == 0 && peer.sin_port == to.sin_port &&
              peer.sin_addr.s_addr == to.sin_addr.s_addr,
          "gateway-peer");
    size = sizeof(peer);
    check(getsockname(fd, (struct sockaddr *)&peer, &size) == 0 && peer.sin_addr.s_addr == inet("10.0.2.15", 0).sin_addr.s_addr,
          "gateway-local");
    check(http_exchange(fd), "gateway-http");
    close(fd);
}

static void denied(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = inet("192.0.2.10", 80);
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == ENETUNREACH, "denied-tcp");
    close(fd);
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    errno = 0;
    check(sendto(fd, "x", 1, 0, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == ENETUNREACH, "denied-udp");
    close(fd);
}

static void auth_denied(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = inet("192.0.2.10", 80);
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EACCES, "auth-denied");
    close(fd);
}

static void environment(void) {
    check(!getenv("ELFRUN_EGRESS"), "environment-getenv");
    int fd = open("/proc/self/environ", O_RDONLY);
    char buffer[65536];
    ssize_t size = fd < 0 ? -1 : read(fd, buffer, sizeof(buffer));
    check(size >= 0 && !memmem(buffer, (size_t)size, "socks5", 6), "environment-proc");
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *test = argc > 1 ? argv[1] : "";
    if (!strcmp(test, "tcp")) tcp();
    else if (!strcmp(test, "tcp6")) tcp6();
    else if (!strcmp(test, "nonblock")) nonblock();
    else if (!strcmp(test, "refused")) refused();
    else if (!strcmp(test, "udp")) udp();
    else if (!strcmp(test, "loopback") && argc > 2) loopback(atoi(argv[2]));
    else if (!strcmp(test, "denied")) denied();
    else if (!strcmp(test, "auth-denied")) auth_denied();
    else if (!strcmp(test, "environment")) environment();
    else {
        fprintf(stderr, "usage: net tcp|tcp6|nonblock|refused|udp|loopback PORT|denied|auth-denied|environment\n");
        return 2;
    }
    printf("PASSED\n");
    return 0;
}
