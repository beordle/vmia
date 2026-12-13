// Guest sockets through the instance's egress handler (runtime/core/net/egress.h), against the
// SOCKS5 server and fixtures of tests/net/socks5_server.py: the addresses below are test
// addresses that no host route reaches, which the server maps to its own HTTP and UDP echo
// servers.
//
//   net tcp            blocking connect, an HTTP exchange, getpeername
//   net tcp-fork       the child uses an established SOCKS connection after the parent closes it
//   net udp-scm        a receiver takes over a UDP association and a queued synthetic DNS reply
//   net many-epoll     twenty connections in progress at once in one epoll all become writable
//   net tcp-scm ADDRESS PORT [RELEASE]
//                      a TCP connection still in progress goes to another process (SCM_RIGHTS),
//                      which sees it made and talks HTTP over it; with RELEASE, the server at
//                      ADDRESS:PORT holds the connection back until a request for /release to
//                      the gateway's port RELEASE (socks5_server.py, its slow listener)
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
//   net denied         every destination refused: ENETUNREACH (--egress deny), and binding to one
//                      EADDRNOTAVAIL; the loopback still is the instance's own: a TCP server and
//                      its client, and UDP, over 127.0.0.1 (natively: a network namespace whose
//                      only interface is lo)
//   net auth-denied    the server refuses the credentials: EACCES
//   net environment    the egress setting is not in the guest's environment
//   net fake-ip        DNS rules "blocked.test nxdomain; .test fake-ip": getaddrinfo gives a name
//                      an address of 198.18.0.0/15, the same each time, and a connection to it
//                      reaches the name through the proxy; blocked.test does not exist; a query
//                      over TCP to the name server gets the same answers
//   net resolved       DNS rules that send queries to the fixture name server (remote, direct):
//                      example.test is 192.0.2.10, example.invalid does not exist
//   net resolved-again N
//                      example.test resolved by this process, then by a child, then N times more
//                      by this process: each the address the first lookup got (the run counts the
//                      queries the name server saw: one with the instance's answer cache); prints
//                      "lookup-us U", the mean microseconds of the N lookups
//   net options        socket options as Linux has them on the instance's loopback (the defaults,
//                      the ranges, what reads back), SO_RCVTIMEO ending waits, TCP_INFO, sendmsg
//                      and recvmsg of TCP, sendmmsg and recvmmsg
//
// Prints "ok NAME" for each check and exits 1 after the first failure.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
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

static void tcp_fork(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = inet("192.0.2.10", 80), peer;
    check(fd >= 0 && connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0, "tcp-fork-connect");
    pid_t child = fork();
    check(child >= 0, "tcp-fork-spawn");
    if (child == 0) {
        socklen_t size = sizeof(peer);
        check(getpeername(fd, (struct sockaddr *)&peer, &size) == 0 && size == sizeof(peer) &&
                  peer.sin_addr.s_addr == to.sin_addr.s_addr && peer.sin_port == to.sin_port,
              "tcp-fork-getpeername");
        check(http_exchange(fd), "tcp-fork-http");
        _exit(0);
    }
    close(fd);
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "tcp-fork-child");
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
    check(epoll_wait(queue, &ready, 1, 5000) == 1 && ready.events == EPOLLOUT, "nonblock-writable");
    check(socket_error(fd) == 0, "nonblock-so-error");
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0, "nonblock-connect-completed");
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EISCONN, "nonblock-connected");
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

static struct sockaddr_in udp_echo_address(void) { return inet("192.0.2.10", 7); }

static int udp_echo_write(int fd, const char *message) {
    struct sockaddr_in to = udp_echo_address();
    return sendto(fd, message, strlen(message), 0, (struct sockaddr *)&to, sizeof(to)) == (ssize_t)strlen(message);
}

static int udp_echo_read(int fd, const char *expected) {
    struct pollfd readable = {.fd = fd, .events = POLLIN};
    struct sockaddr_in source, to = udp_echo_address();
    socklen_t length = sizeof(source);
    char reply[32];
    return poll(&readable, 1, 4000) == 1 &&
           recvfrom(fd, reply, sizeof(reply), MSG_DONTWAIT, (struct sockaddr *)&source, &length) ==
               (ssize_t)strlen(expected) &&
           !memcmp(reply, expected, strlen(expected)) && length == sizeof(source) &&
           source.sin_addr.s_addr == to.sin_addr.s_addr && source.sin_port == to.sin_port;
}

static void child_exited(pid_t child, const char *test) {
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, test);
}

// Exercise both creation before fork and creation by one of the existing holders.
static void udp_fork(int late) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0), gate[2];
    check(fd >= 0 && pipe(gate) == 0, "udp-fork-open");
    check(late || udp_echo_write(fd, "queued"), "udp-fork-initial");
    pid_t child = fork();
    if (child == 0) {
        close(gate[1]);
        char go;
        int ready = read(gate[0], &go, 1) == 1;
        _exit(!(ready && (late ? udp_echo_write(fd, "queued")
                               : udp_echo_read(fd, "echo:queued") && udp_echo_write(fd, "child") &&
                                 udp_echo_read(fd, "echo:child"))));
    }
    check(child > 0, "udp-fork-spawn");
    close(gate[0]);
    if (!late) close(fd);
    check(write(gate[1], "g", 1) == 1, "udp-fork-release");
    close(gate[1]);
    child_exited(child, "udp-fork-child");
    if (late) {
        check(udp_echo_read(fd, "echo:queued") && udp_echo_write(fd, "parent") && udp_echo_read(fd, "echo:parent"),
              "udp-fork-late-parent");
        close(fd);
    }
}

static int send_blocked_dns(int fd, unsigned char id) {
    const unsigned char query[] = {0x42, id, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0,
                                  7, 'b', 'l', 'o', 'c', 'k', 'e', 'd', 4, 't', 'e', 's', 't', 0, 0, 1, 0, 1};
    struct sockaddr_in endpoint = inet("8.8.8.8", 53);
    return sendto(fd, query, sizeof(query), 0, (struct sockaddr *)&endpoint, sizeof(endpoint)) == sizeof(query);
}

static int read_blocked_dns(int fd, unsigned char id, int peek) {
    struct sockaddr_in source, endpoint = inet("8.8.8.8", 53);
    socklen_t length = sizeof(source);
    unsigned char reply[64];
    ssize_t count = recvfrom(fd, reply, peek ? 4 : sizeof(reply), MSG_DONTWAIT | (peek ? MSG_PEEK | MSG_TRUNC : 0),
                             (struct sockaddr *)&source, &length);
    return count >= 12 && reply[0] == 0x42 && reply[1] == id && (reply[2] & 0x80) && (reply[3] & 15) == 3 &&
           length == sizeof(source) && source.sin_addr.s_addr == endpoint.sin_addr.s_addr &&
           source.sin_port == endpoint.sin_port;
}

static void dns_fork(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0), sync[2];
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 17};
    check(fd >= 0 && epoll >= 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, sync) == 0 &&
          epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event) == 0 && send_blocked_dns(fd, 1) && send_blocked_dns(fd, 2),
          "dns-fork-queue");
    pid_t child = fork();
    char signal;
    if (child == 0) {
        close(sync[0]);
        int ok = epoll_wait(epoll, &event, 1, 4000) == 1 && event.data.u64 == 17 && (event.events & EPOLLIN) &&
                 read_blocked_dns(fd, 1, 1) && read_blocked_dns(fd, 1, 0) && write(sync[1], "r", 1) == 1 &&
                 read(sync[1], &signal, 1) == 1;
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        ok = ok && poll(&ready, 1, 4000) == 1 && read_blocked_dns(fd, 3, 0) && write(sync[1], "p", 1) == 1;
        ok = ok && epoll_wait(epoll, &event, 1, 4000) == 1 && event.data.u64 == 17 &&
             (event.events & EPOLLIN) && read_blocked_dns(fd, 4, 0);
        _exit(!ok);
    }
    close(sync[1]);
    struct pollfd ready = {.fd = sync[0], .events = POLLIN};
    check(child > 0 && poll(&ready, 1, 4000) == 1 && read(sync[0], &signal, 1) == 1 &&
          read_blocked_dns(fd, 2, 0) && write(sync[0], "g", 1) == 1, "dns-fork-shared-fifo");
    usleep(30000);
    check(send_blocked_dns(fd, 3) && poll(&ready, 1, 4000) == 1 && read(sync[0], &signal, 1) == 1,
          "dns-fork-poll-wake");
    usleep(30000);
    check(send_blocked_dns(fd, 4), "dns-fork-epoll-wake");
    close(sync[0]);
    child_exited(child, "dns-fork-child");
    close(epoll);
    close(fd);
}

// Sends `fd` on `channel` (send_right), or receives one there and returns it (-1: none).
static int pass_right(int channel, int fd, int send_right) {
    char byte = 'u';
    struct iovec data = {&byte, 1};
    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(fd))];
    } control = {0};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.bytes,
                             .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *right = CMSG_FIRSTHDR(&message);
    if (send_right) {
        right->cmsg_level = SOL_SOCKET;
        right->cmsg_type = SCM_RIGHTS;
        right->cmsg_len = CMSG_LEN(sizeof(fd));
        memcpy(CMSG_DATA(right), &fd, sizeof(fd));
        return sendmsg(channel, &message, MSG_NOSIGNAL) == 1;
    }
    struct pollfd ready = {channel, POLLIN, 0};
    if (poll(&ready, 1, 4000) != 1 || recvmsg(channel, &message, 0) != 1 || byte != 'u' ||
        (message.msg_flags & MSG_CTRUNC)) return -1;
    right = CMSG_FIRSTHDR(&message);
    if (!right || right->cmsg_level != SOL_SOCKET || right->cmsg_type != SCM_RIGHTS ||
        right->cmsg_len != CMSG_LEN(sizeof(fd))) return -1;
    memcpy(&fd, CMSG_DATA(right), sizeof(fd));
    return fd;
}

static void udp_scm(void) {
    int channel[2], gate[2];
    check(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) == 0 && pipe(gate) == 0, "udp-scm-channel");
    pid_t child = fork();
    if (child == 0) {
        close(channel[0]);
        close(gate[1]);
        struct pollfd ready = {gate[0], POLLIN, 0};
        char go;
        int fd = poll(&ready, 1, 4000) == 1 && read(gate[0], &go, 1) == 1
                     ? pass_right(channel[1], -1, 0) : -1;
        _exit(!(fd >= 0 && read_blocked_dns(fd, 9, 1) && read_blocked_dns(fd, 9, 0) &&
                udp_echo_read(fd, "echo:queued") && udp_echo_write(fd, "receiver") &&
                udp_echo_read(fd, "echo:receiver")));
    }
    close(channel[1]);
    close(gate[0]);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    check(child > 0 && fd >= 0 && udp_echo_write(fd, "queued") && send_blocked_dns(fd, 9) &&
          pass_right(channel[0], fd, 1), "udp-scm-send");
    close(fd);
    check(write(gate[1], "g", 1) == 1, "udp-scm-release");
    close(gate[1]);
    close(channel[0]);
    child_exited(child, "udp-scm-queues-and-association");
}

static void tcp_scm(const char *address, int port, int release) {
    int channel[2];
    check(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, channel) == 0, "tcp-scm-channel");
    pid_t child = fork();
    if (child == 0) {
        close(channel[0]);
        int fd = pass_right(channel[1], -1, 0);
        struct pollfd ready = {fd, POLLOUT, 0};
        _exit(!(fd >= 0 && poll(&ready, 1, 10000) == 1 && (ready.revents & POLLOUT) && socket_error(fd) == 0 &&
                http_exchange(fd)));
    }
    close(channel[1]);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in to = inet(address, port), peer;
    socklen_t size = sizeof(peer);
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EINPROGRESS, "tcp-scm-einprogress");
    errno = 0;
    check(getpeername(fd, (struct sockaddr *)&peer, &size) == -1 && errno == ENOTCONN, "tcp-scm-in-progress");
    check(pass_right(channel[0], fd, 1), "tcp-scm-send");
    close(fd);
    close(channel[0]);
    if (release) {
        int gateway = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in server = inet("10.0.2.2", release);
        static const char request[] = "GET /release HTTP/1.0\r\n\r\n";
        char answer[64];
        check(connect(gateway, (struct sockaddr *)&server, sizeof(server)) == 0 &&
                  write(gateway, request, sizeof(request) - 1) == (ssize_t)sizeof(request) - 1 &&
                  read(gateway, answer, sizeof(answer)) > 0, "tcp-scm-release");
        close(gateway);
    }
    child_exited(child, "tcp-scm-child-connected");
}

static long long now_ms(void);

// Many connections in progress at once in one epoll, as a server's event loop has them (Wine's
// wineserver makes its clients' connections so): each becomes writable when it is made, whichever
// order they are made in.
static void many_epoll(void) {
    enum { COUNT = 20 };
    int queue = epoll_create1(EPOLL_CLOEXEC), fds[COUNT], made = 0;
    for (int i = 0; i < COUNT; ++i) {
        fds[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        struct sockaddr_in to = inet(i % 2 ? "192.0.2.11" : "192.0.2.10", 80); // half of them held back 300 ms
        connect(fds[i], (struct sockaddr *)&to, sizeof(to));
        struct epoll_event event = {.events = EPOLLOUT, .data.u32 = (uint32_t)i};
        epoll_ctl(queue, EPOLL_CTL_ADD, fds[i], &event);
    }
    long long deadline = now_ms() + 5000;
    while (made < COUNT && now_ms() < deadline) {
        struct epoll_event ready[COUNT];
        int n = epoll_wait(queue, ready, COUNT, 100);
        for (int i = 0; i < n; ++i) {
            if (!(ready[i].events & EPOLLOUT) || socket_error(fds[ready[i].data.u32])) continue;
            epoll_ctl(queue, EPOLL_CTL_DEL, fds[ready[i].data.u32], NULL);
            ++made;
        }
    }
    check(made == COUNT, "many-epoll-all-made");
    for (int i = 0; i < COUNT; ++i) close(fds[i]);
    close(queue);
}

static void udp_exec_receiver(int fd, int gate) {
    char go;
    check(read(gate, &go, 1) == 1 && read_blocked_dns(fd, 7, 0) && udp_echo_read(fd, "echo:queued") &&
          udp_echo_write(fd, "exec") && udp_echo_read(fd, "echo:exec"), "udp-exec-inherited-queues");
}

static void udp_exec(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0), gate[2];
    check(fd >= 0 && pipe(gate) == 0 && fcntl(gate[1], F_SETFD, FD_CLOEXEC) == 0 &&
          udp_echo_write(fd, "queued") && send_blocked_dns(fd, 7), "udp-exec-queue");
    char number[16], reader[16];
    snprintf(number, sizeof(number), "%d", fd);
    snprintf(reader, sizeof(reader), "%d", gate[0]);
    pid_t child = vfork();
    if (child == 0) {
        execl("/proc/self/exe", "net", "udp-exec-receiver", number, reader, (char *)NULL);
        _exit(127);
    }
    close(gate[0]);
    close(fd);
    check(child > 0 && write(gate[1], "g", 1) == 1, "udp-exec-release");
    close(gate[1]);
    child_exited(child, "udp-exec-child");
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
    check(fd >= 0, "denied-socket");
    struct sockaddr_in to = inet("192.0.2.10", 80);
    errno = 0;
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == ENETUNREACH, "denied-tcp");
    close(fd);
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    check(fd >= 0, "denied-udp-socket");
    errno = 0;
    check(sendto(fd, "x", 1, 0, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == ENETUNREACH, "denied-udp");
    // No address but loopback's is the guest's to bind.
    errno = 0;
    check(bind(fd, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == EADDRNOTAVAIL, "denied-bind-outside");
    close(fd);

    // The loopback is the instance's own, and stays: a TCP server and its client in this process.
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in local = inet("127.0.0.1", 0), peer;
    socklen_t size = sizeof(local);
    check(listener >= 0 && bind(listener, (struct sockaddr *)&local, sizeof(local)) == 0 &&
              listen(listener, 4) == 0 && getsockname(listener, (struct sockaddr *)&local, &size) == 0 &&
              local.sin_port != 0,
          "denied-loopback-listen");
    int client = socket(AF_INET, SOCK_STREAM, 0);
    check(connect(client, (struct sockaddr *)&local, sizeof(local)) == 0, "denied-loopback-connect");
    size = sizeof(peer);
    int server = accept(listener, (struct sockaddr *)&peer, &size);
    check(server >= 0 && peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK), "denied-loopback-accept");
    char byte = 0;
    check(write(client, "y", 1) == 1 && read(server, &byte, 1) == 1 && byte == 'y', "denied-loopback-tcp");
    close(server);
    close(client);
    close(listener);

    // And UDP to itself.
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    local = inet("127.0.0.1", 0);
    size = sizeof(local);
    check(fd >= 0 && bind(fd, (struct sockaddr *)&local, sizeof(local)) == 0 &&
              getsockname(fd, (struct sockaddr *)&local, &size) == 0,
          "denied-loopback-udp-bind");
    byte = 0;
    check(sendto(fd, "z", 1, 0, (struct sockaddr *)&local, sizeof(local)) == 1 && recv(fd, &byte, 1, 0) == 1 &&
              byte == 'z',
          "denied-loopback-udp");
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

// What a proxy setting gives without DNS rules (kernel_egress_set_dns's default): names the proxy
// resolves, as fake-ip addresses, and localhost the guest's own.
static void default_names(void) {
    in_addr_t address = lookup("example.test");
    check(address && in_fake_pool(address), "default-fake-ip");
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(80), .sin_addr.s_addr = address};
    check(connect(fd, (struct sockaddr *)&to, sizeof(to)) == 0 && http_exchange(fd), "default-http");
    close(fd);
    check(lookup("localhost") == htonl(INADDR_LOOPBACK), "default-localhost");
}

// An HTTP proxy carries no datagrams: they have no route.
static void udp_unreachable(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = inet("192.0.2.10", 7);
    errno = 0;
    check(sendto(fd, "x", 1, 0, (struct sockaddr *)&to, sizeof(to)) == -1 && errno == ENETUNREACH, "udp-unreachable");
    close(fd);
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

static void resolved_again(int count) {
    in_addr_t first = lookup("example.test");
    check(first == inet("192.0.2.10", 0).sin_addr.s_addr, "again-first");
    pid_t child = fork();
    if (!child) _exit(lookup("example.test") == first ? 0 : 1);
    int status = -1;
    check(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "again-child");
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    int same = 1;
    for (int i = 0; i < count; ++i) same &= lookup("example.test") == first;
    clock_gettime(CLOCK_MONOTONIC, &end);
    check(same, "again-same");
    long long us = ((end.tv_sec - start.tv_sec) * 1000000000LL + (end.tv_nsec - start.tv_nsec)) / 1000;
    printf("lookup-us %lld\n", count ? us / count : 0);
}

static void environment(void) {
    check(!getenv("ELFRUN_EGRESS"), "environment-getenv");
    int fd = open("/proc/self/environ", O_RDONLY);
    char buffer[65536];
    ssize_t size = fd < 0 ? -1 : read(fd, buffer, sizeof(buffer));
    check(size >= 0 && !memmem(buffer, (size_t)size, "socks5", 6), "environment-proc");
}

static int int_option(int fd, int level, int option) {
    int value = -12345;
    socklen_t size = sizeof(value);
    return getsockopt(fd, level, option, &value, &size) ? -errno : value;
}

static int set_int(int fd, int level, int option, int value) {
    return setsockopt(fd, level, option, &value, sizeof(value)) ? -errno : 0;
}

static long long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// A connected TCP pair on the instance's loopback: *client, *server. The listener's SO_RCVTIMEO
// passes to the connection it accepts.
static void tcp_pair(int *client, int *server) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = inet("127.0.0.1", 0);
    socklen_t size = sizeof(address);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&address, &size))
        fail("options-listener");
    struct timeval wait = {.tv_sec = 7};
    if (setsockopt(listener, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait))) fail("options-listener-timeout");
    *client = socket(AF_INET, SOCK_STREAM, 0);
    if (*client < 0 || connect(*client, (struct sockaddr *)&address, sizeof(address))) fail("options-connect");
    *server = accept(listener, NULL, NULL);
    if (*server < 0) fail("options-accept");
    struct timeval inherited = {0};
    socklen_t length = sizeof(inherited);
    check(!getsockopt(*server, SOL_SOCKET, SO_RCVTIMEO, &inherited, &length) && inherited.tv_sec == 7,
          "options-accept-inherits");
    close(listener);
}

static void options(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0 || udp < 0) fail("options-socket");

    struct linger linger = {0};
    socklen_t size = sizeof(linger);
    check(!getsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, &size) && size == sizeof(linger) && !linger.l_onoff,
          "options-linger-default");
    linger = (struct linger){.l_onoff = 1, .l_linger = 5};
    check(!setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)), "options-linger-set");
    linger = (struct linger){0};
    check(!getsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, &size) && linger.l_onoff == 1 && linger.l_linger == 5,
          "options-linger-get");
    linger = (struct linger){.l_onoff = 0, .l_linger = 9};
    setsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger));
    check(!getsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, &size) && !linger.l_onoff && linger.l_linger == 5,
          "options-linger-off-keeps-time");

    check(int_option(fd, SOL_TCP, TCP_KEEPIDLE) == 7200 && int_option(fd, SOL_TCP, TCP_KEEPINTVL) == 75 &&
              int_option(fd, SOL_TCP, TCP_KEEPCNT) == 9, "options-keepalive-defaults");
    check(set_int(fd, SOL_TCP, TCP_KEEPIDLE, 0) == -EINVAL && set_int(fd, SOL_TCP, TCP_KEEPCNT, 128) == -EINVAL,
          "options-keepalive-range");
    check(!set_int(fd, SOL_TCP, TCP_KEEPCNT, 4) && int_option(fd, SOL_TCP, TCP_KEEPCNT) == 4, "options-keepcnt");
    check(int_option(fd, SOL_TCP, TCP_LINGER2) == 60 && !set_int(fd, SOL_TCP, TCP_LINGER2, 500) &&
              int_option(fd, SOL_TCP, TCP_LINGER2) == 120 && !set_int(fd, SOL_TCP, TCP_LINGER2, -5) &&
              int_option(fd, SOL_TCP, TCP_LINGER2) == -1, "options-linger2");
    check(int_option(fd, SOL_TCP, TCP_USER_TIMEOUT) == 0 && set_int(fd, SOL_TCP, TCP_USER_TIMEOUT, -1) == -EINVAL &&
              !set_int(fd, SOL_TCP, TCP_USER_TIMEOUT, 3000) && int_option(fd, SOL_TCP, TCP_USER_TIMEOUT) == 3000,
          "options-user-timeout");
    check(int_option(fd, SOL_IP, IP_TTL) == 64 && set_int(fd, SOL_IP, IP_TTL, 0) == -EINVAL &&
              !set_int(fd, SOL_IP, IP_TTL, 10) && int_option(fd, SOL_IP, IP_TTL) == 10 &&
              !set_int(fd, SOL_IP, IP_TTL, -1) && int_option(fd, SOL_IP, IP_TTL) == 64, "options-ttl");
    check(set_int(fd, SOL_IP, IP_MULTICAST_TTL, 3) == -EINVAL && int_option(udp, SOL_IP, IP_MULTICAST_TTL) == 1 &&
              !set_int(udp, SOL_IP, IP_MULTICAST_TTL, 3) && int_option(udp, SOL_IP, IP_MULTICAST_TTL) == 3,
          "options-multicast-ttl");
    // IP_RECVERR, which glibc's resolver sets on its name server sockets: read back, and an empty
    // error queue.
    char none;
    check(int_option(udp, SOL_IP, IP_RECVERR) == 0 && !set_int(udp, SOL_IP, IP_RECVERR, 1) &&
              int_option(udp, SOL_IP, IP_RECVERR) == 1 && recv(udp, &none, 1, MSG_ERRQUEUE | MSG_DONTWAIT) == -1 &&
              errno == EAGAIN, "options-recverr");
    int udp6 = socket(AF_INET6, SOCK_DGRAM, 0);
    check(udp6 < 0 || (!set_int(udp6, SOL_IPV6, IPV6_RECVERR, 1) && int_option(udp6, SOL_IPV6, IPV6_RECVERR) == 1),
          "options-recverr6");
    if (udp6 >= 0) close(udp6);
    struct in_addr interface = {0};
    size = sizeof(interface);
    check(!getsockopt(udp, SOL_IP, IP_MULTICAST_IF, &interface, &size) && size == sizeof(interface) &&
              !interface.s_addr, "options-multicast-if");
    struct ip_mreqn request = {.imr_address.s_addr = htonl(INADDR_LOOPBACK)};
    inet_pton(AF_INET, "224.0.0.251", &request.imr_multiaddr);
    check(setsockopt(fd, SOL_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)) == -1 && errno == EPROTO,
          "options-membership-tcp");
    inet_pton(AF_INET, "10.1.2.3", &request.imr_multiaddr);
    check(setsockopt(udp, SOL_IP, IP_ADD_MEMBERSHIP, &request, sizeof(request)) == -1 && errno == EINVAL,
          "options-membership-unicast");
    check(int_option(udp, SOL_TCP, TCP_NODELAY) == -EOPNOTSUPP && set_int(udp, SOL_TCP, TCP_NODELAY, 1) == -ENOPROTOOPT &&
              int_option(fd, SOL_SOCKET, SO_SNDLOWAT) == 1 &&
              int_option(fd, SOL_SOCKET, SO_PROTOCOL) == IPPROTO_TCP, "options-levels");

    // Timeouts: they read back, a receive gives up with EAGAIN once one passes, and a negative one
    // does not wait at all.
    struct sockaddr_in address = inet("127.0.0.1", 0);
    socklen_t address_size = sizeof(address);
    if (bind(udp, (struct sockaddr *)&address, sizeof(address)) ||
        getsockname(udp, (struct sockaddr *)&address, &address_size))
        fail("options-udp-bind");
    struct timeval timeout = {.tv_sec = 0, .tv_usec = 300000}, read_back = {0};
    size = sizeof(read_back);
    check(!setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) &&
              !getsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &read_back, &size) && read_back.tv_usec == 300000,
          "options-rcvtimeo-get");
    char byte;
    long long start = now_ms();
    errno = 0;
    check(recv(udp, &byte, 1, 0) == -1 && errno == EAGAIN && now_ms() - start >= 250, "options-rcvtimeo-waits");
    timeout = (struct timeval){.tv_sec = -1};
    setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    start = now_ms();
    check(recv(udp, &byte, 1, 0) == -1 && errno == EAGAIN && now_ms() - start < 250, "options-rcvtimeo-negative");
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) fail("options-unix-pair");
    setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    start = now_ms();
    errno = 0;
    check(recv(pair[0], &byte, 1, 0) == -1 && errno == EAGAIN && now_ms() - start < 250, "options-unix-rcvtimeo-negative");
    close(pair[0]);
    close(pair[1]);
    timeout = (struct timeval){.tv_usec = 1000000};
    check(setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == -1 && errno == EDOM,
          "options-rcvtimeo-edom");

    // sendmmsg and recvmmsg, to itself.
    char payload[3][4] = {"one", "two", "six"}, received[5][8];
    struct iovec out[3], in[5];
    struct mmsghdr messages[5];
    memset(messages, 0, sizeof(messages));
    for (int index = 0; index < 3; ++index) {
        out[index] = (struct iovec){payload[index], 3};
        messages[index].msg_hdr = (struct msghdr){.msg_name = &address, .msg_namelen = sizeof(address),
                                                  .msg_iov = &out[index], .msg_iovlen = 1};
    }
    check(sendmmsg(udp, messages, 3, 0) == 3 && messages[2].msg_len == 3, "options-sendmmsg");
    memset(messages, 0, sizeof(messages));
    for (int index = 0; index < 5; ++index) {
        in[index] = (struct iovec){received[index], sizeof(received[index])};
        messages[index].msg_hdr = (struct msghdr){.msg_iov = &in[index], .msg_iovlen = 1};
    }
    timeout = (struct timeval){0};
    setsockopt(udp, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    check(recvmmsg(udp, messages, 5, MSG_WAITFORONE, NULL) == 3 && messages[1].msg_len == 3 &&
              !memcmp(received[2], "six", 3), "options-recvmmsg");
    struct timespec bad = {.tv_nsec = -1};
    check(recvmmsg(udp, messages, 5, 0, &bad) == -1 && errno == EINVAL, "options-recvmmsg-timeout");
    check(recvmmsg(udp, messages, 5, MSG_DONTWAIT, NULL) == -1 && errno == EAGAIN, "options-recvmmsg-empty");

    // TCP: TCP_INFO of a connection, sendmsg and recvmsg, SO_RCVTIMEO.
    int client, server;
    tcp_pair(&client, &server);
    struct tcp_info info = {0};
    size = sizeof(info);
    check(!getsockopt(client, SOL_TCP, TCP_INFO, &info, &size) && info.tcpi_state == 1 && info.tcpi_snd_mss > 0,
          "options-tcp-info");
    struct iovec pieces[2] = {{payload[0], 3}, {payload[1], 3}};
    struct msghdr message = {.msg_iov = pieces, .msg_iovlen = 2};
    check(sendmsg(client, &message, 0) == 6, "options-tcp-sendmsg");
    char text[8] = {0};
    struct iovec whole;
    ssize_t got = 0;
    while (got < 6) {
        whole = (struct iovec){text + got, sizeof(text) - (size_t)got};
        message = (struct msghdr){.msg_iov = &whole, .msg_iovlen = 1};
        ssize_t count = recvmsg(server, &message, 0);
        if (count <= 0) break;
        got += count;
    }
    check(got == 6 && !memcmp(text, "onetwo", 6), "options-tcp-recvmsg");
    timeout = (struct timeval){.tv_usec = 200000};
    setsockopt(server, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    start = now_ms();
    check(recv(server, &byte, 1, 0) == -1 && errno == EAGAIN && now_ms() - start >= 150, "options-tcp-rcvtimeo");
    close(client);
    close(server);
    close(fd);
    close(udp);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *test = argc > 1 ? argv[1] : "";
    if (!strcmp(test, "tcp")) tcp();
    else if (!strcmp(test, "tcp-fork")) tcp_fork();
    else if (!strcmp(test, "tcp6")) tcp6();
    else if (!strcmp(test, "nonblock")) nonblock();
    else if (!strcmp(test, "refused")) refused();
    else if (!strcmp(test, "udp")) udp();
    else if (!strcmp(test, "udp-fork")) udp_fork(0);
    else if (!strcmp(test, "udp-fork-late")) udp_fork(1);
    else if (!strcmp(test, "udp-exec")) udp_exec();
    else if (!strcmp(test, "udp-scm")) udp_scm();
    else if (!strcmp(test, "many-epoll")) many_epoll();
    else if (!strcmp(test, "tcp-scm") && argc >= 4) tcp_scm(argv[2], atoi(argv[3]), argc > 4 ? atoi(argv[4]) : 0);
    else if (!strcmp(test, "udp-exec-receiver") && argc == 4) udp_exec_receiver(atoi(argv[2]), atoi(argv[3]));
    else if (!strcmp(test, "dns-fork")) dns_fork();
    else if (!strcmp(test, "loopback") && argc > 2) loopback(atoi(argv[2]));
    else if (!strcmp(test, "denied")) denied();
    else if (!strcmp(test, "auth-denied")) auth_denied();
    else if (!strcmp(test, "environment")) environment();
    else if (!strcmp(test, "fake-ip")) fake_ip();
    else if (!strcmp(test, "resolved")) resolved();
    else if (!strcmp(test, "resolved-again") && argc > 2) resolved_again(atoi(argv[2]));
    else if (!strcmp(test, "default-names")) default_names();
    else if (!strcmp(test, "udp-unreachable")) udp_unreachable();
    else if (!strcmp(test, "options")) options();
    else {
        fprintf(stderr, "usage: net tcp|tcp-fork|tcp6|nonblock|refused|udp|udp-fork|udp-fork-late|udp-exec|udp-scm|"
                        "tcp-scm ADDRESS PORT [RELEASE]|dns-fork|"
                        "loopback PORT|denied|auth-denied|environment|fake-ip|resolved|resolved-again N|default-names|udp-unreachable|options\n");
        return 2;
    }
    printf("PASSED\n");
    return 0;
}
