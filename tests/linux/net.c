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
//   net fake-ip        DNS rules "blocked.test nxdomain; .test fake-ip": getaddrinfo gives a name
//                      an address of 198.18.0.0/15, the same each time, and a connection to it
//                      reaches the name through the proxy; blocked.test does not exist; a query
//                      over TCP to the name server gets the same answers
//   net resolved       DNS rules that send queries to the fixture name server (remote, direct):
//                      example.test is 192.0.2.10, example.invalid does not exist
//
// Prints "ok NAME" for each check and exits 1 after the first failure.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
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

// The IPv4 address getaddrinfo gives `name` (port 80), or 0 with errno set from its error.
static int lookup_error;
static in_addr_t lookup(const char *name) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *list = NULL;
    lookup_error = getaddrinfo(name, "80", &hints, &list);
    in_addr_t found = 0;
    for (struct addrinfo *at = list; at && !found; at = at->ai_next)
        if (at->ai_family == AF_INET) found = ((struct sockaddr_in *)at->ai_addr)->sin_addr.s_addr;
    if (list) freeaddrinfo(list);
    return found;
}

static int in_fake_pool(in_addr_t address) { return (ntohl(address) & 0xfffe0000u) == 0xc6120000u; } // 198.18.0.0/15

// One query for `name` (type A) over a TCP connection to the name server 8.8.8.8: the reply's
// rcode, with *address its first A record (0: none); -1 when the exchange fails.
static int tcp_query(const char *name, in_addr_t *address) {
    unsigned char message[512] = {0, 0, 0x42, 0x42, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};
    size_t at = 14;
    for (const char *label = name; *label;) {
        size_t length = strcspn(label, ".");
        message[at++] = (unsigned char)length;
        memcpy(message + at, label, length);
        at += length;
        label += length + (label[length] == '.');
    }
    message[at++] = 0;
    memcpy(message + at, "\0\1\0\1", 4); // A, IN
    at += 4;
    message[0] = (unsigned char)((at - 2) >> 8);
    message[1] = (unsigned char)(at - 2);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server = inet("8.8.8.8", 53), local;
    if (connect(fd, (struct sockaddr *)&server, sizeof(server)) || write(fd, message, at) != (ssize_t)at) return -1;
    socklen_t size = sizeof(local);
    if (getsockname(fd, (struct sockaddr *)&local, &size) || local.sin_family != AF_INET) return -1;
    unsigned char reply[512];
    size_t got = 0, want = 2;
    while (got < want) {
        ssize_t count = read(fd, reply + got, want - got);
        if (count <= 0) return -1;
        got += (size_t)count;
        if (got == 2) want = 2 + (size_t)(reply[0] << 8 | reply[1]);
        if (want > sizeof(reply)) return -1;
    }
    close(fd);
    if (want < 14 || reply[2] != 0x42 || reply[3] != 0x42 || !(reply[4] & 0x80)) return -1;
    *address = 0;
    // After the length: id, flags (rcode in the low bits of reply[5]), QDCOUNT, ANCOUNT. The one
    // answer, an A record, ends the message.
    if ((reply[5] & 0xf) == 0 && (reply[8] << 8 | reply[9]) > 0) memcpy(address, reply + want - 4, 4);
    return reply[5] & 0xf;
}

// getaddrinfo answered from fake addresses: the connection asks the proxy for the name, which it
// resolves itself (the server logs "CONNECT example.test:80"); a blocked name does not exist; a
// TCP query to the name server is answered too.
static void fake_ip(void) {
    in_addr_t address = lookup("example.test");
    check(address && in_fake_pool(address), "fake-ip-lookup");
    check(lookup("EXAMPLE.test") == address, "fake-ip-same-address");
    in_addr_t other = lookup("other.example.test");
    check(other && in_fake_pool(other) && other != address, "fake-ip-other-name");
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(80), .sin_addr.s_addr = address}, peer;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0, "fake-ip-connect");
    socklen_t size = sizeof(peer);
    check(getpeername(fd, (struct sockaddr *)&peer, &size) == 0 && peer.sin_addr.s_addr == address, "fake-ip-peer");
    check(http_exchange(fd), "fake-ip-http");
    close(fd);
    check(!lookup("blocked.test") && lookup_error == EAI_NONAME, "blocked-nxdomain");
    in_addr_t streamed;
    check(tcp_query("example.test", &streamed) == 0 && streamed == address, "fake-ip-tcp-query");
    check(tcp_query("blocked.test", &streamed) == 3, "blocked-tcp-nxdomain");
}

// getaddrinfo answered by the fixture name server, wherever the rules send the queries: every
// name under .test is 192.0.2.10, which the proxy serves; any other name does not exist.
static void resolved(void) {
    in_addr_t address = lookup("example.test");
    check(address == inet("192.0.2.10", 0).sin_addr.s_addr, "resolved-lookup");
    check(!lookup("example.invalid") && lookup_error == EAI_NONAME, "resolved-nxdomain");
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = inet("192.0.2.10", 80);
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0 && http_exchange(fd), "resolved-http");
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
    else if (!strcmp(test, "fake-ip")) fake_ip();
    else if (!strcmp(test, "resolved")) resolved();
    else {
        fprintf(stderr, "usage: net tcp|tcp6|nonblock|refused|udp|loopback PORT|denied|auth-denied|environment|"
                        "fake-ip|resolved\n");
        return 2;
    }
    printf("PASSED\n");
    return 0;
}
