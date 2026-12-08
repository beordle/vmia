// TCP and UDP over the instance's loopback as Linux behaves (refactor/38-loopback.md): run by
// tests/linux/run.sh natively first, the oracle, then under the worker. Over 127.0.0.1 and ::1,
// between threads and between processes:
//
//   inet_local all         connect and refuse, accept, names, data both ways under backpressure,
//                          half-close, close and reset, MSG_PEEK and MSG_WAITALL, FIONREAD,
//                          nonblocking with epoll, a connection closed before its accept, bind
//                          conflicts and SO_REUSEADDR, IPV6_V6ONLY, a signal during accept, a
//                          socket forked before it listens; shutdown both ways with POLLRDHUP,
//                          POLLHUP, EPIPE and SIGPIPE; the first write after the peer closed; the
//                          reset of SO_LINGER {1, 0}; nonblocking connects (waiting for room in the
//                          backlog, refused); a listener's close; urgent data (SIGURG, POLLPRI,
//                          SIOCATMARK, SO_OOBINLINE); buffer sizes, TCP_MAXSEG, TCP_INFO and other
//                          options; partial writes; O_ASYNC; TIME_WAIT; MSG_TRUNC and SO_RCVLOWAT;
//                          UDP: datagram boundaries, MSG_TRUNC, connected and disconnected
//                          sockets, ECONNREFUSED, SO_RCVBUF drops, wildcards, processes, broadcast
//   inet_local only TEST   one of them (the names in `tests`)
//   inet_local bulk MB     MB mebibytes through one connection between two processes; prints
//                          the time (for the throughput measurement, refactor/38-loopback.md)
//   inet_local pingpong N  N round trips of a 64-byte UDP datagram between two processes; prints
//                          the time (the UDP measurement, the same section)
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf("FAIL %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #condition, errno);          \
            fflush(stdout);                                                                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

typedef struct {
    struct sockaddr_storage storage;
    socklen_t length;
} Address;

static int ipv6;

static Address address_of(int port) {
    Address address = {0};
    if (ipv6) {
        struct sockaddr_in6 *in6 = (struct sockaddr_in6 *)&address.storage;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons((uint16_t)port);
        in6->sin6_addr = in6addr_loopback;
        address.length = sizeof(*in6);
    } else {
        struct sockaddr_in *in = (struct sockaddr_in *)&address.storage;
        in->sin_family = AF_INET;
        in->sin_port = htons((uint16_t)port);
        in->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.length = sizeof(*in);
    }
    return address;
}

static int port_of(const struct sockaddr_storage *storage) {
    return ntohs(storage->ss_family == AF_INET6 ? ((const struct sockaddr_in6 *)storage)->sin6_port
                                                : ((const struct sockaddr_in *)storage)->sin_port);
}

static int tcp(void) { return socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0); }

// A listener on the loopback address at a port the system picks; *port is it.
static int listener(int backlog, int *port) {
    int fd = tcp();
    Address address = address_of(0);
    CHECK(fd >= 0);
    CHECK(bind(fd, (struct sockaddr *)&address.storage, address.length) == 0);
    CHECK(listen(fd, backlog) == 0);
    struct sockaddr_storage bound;
    socklen_t length = sizeof(bound);
    CHECK(getsockname(fd, (struct sockaddr *)&bound, &length) == 0);
    *port = port_of(&bound);
    return fd;
}

static int connect_to(int port) {
    int fd = tcp();
    Address address = address_of(port);
    CHECK(connect(fd, (struct sockaddr *)&address.storage, address.length) == 0);
    return fd;
}

static void names_match(int client, int server) {
    struct sockaddr_storage a, b;
    socklen_t la = sizeof(a), lb = sizeof(b);
    CHECK(getsockname(client, (struct sockaddr *)&a, &la) == 0);
    CHECK(getpeername(server, (struct sockaddr *)&b, &lb) == 0);
    CHECK(la == lb && !memcmp(&a, &b, la));
    la = sizeof(a), lb = sizeof(b);
    CHECK(getpeername(client, (struct sockaddr *)&a, &la) == 0);
    CHECK(getsockname(server, (struct sockaddr *)&b, &lb) == 0);
    CHECK(la == lb && !memcmp(&a, &b, la));
}

static int unused_port(void) {
    int port, fd = listener(1, &port);
    close(fd);
    return port;
}

static void test_refuse(void) {
    int fd = tcp();
    Address address = address_of(unused_port());
    CHECK(connect(fd, (struct sockaddr *)&address.storage, address.length) == -1 && errno == ECONNREFUSED);
    close(fd);
}

static void test_accept_and_names(void) {
    int port, server = listener(4, &port);
    int client = connect_to(port);
    struct sockaddr_storage peer;
    socklen_t length = sizeof(peer);
    int accepted = accept(server, (struct sockaddr *)&peer, &length);
    CHECK(accepted >= 0);
    struct sockaddr_storage local;
    socklen_t local_length = sizeof(local);
    CHECK(getsockname(client, (struct sockaddr *)&local, &local_length) == 0);
    CHECK(length == local_length && !memcmp(&peer, &local, length));
    names_match(client, accepted);
    // A listener has no peer; a second connect of a connected socket is EISCONN.
    length = sizeof(peer);
    CHECK(getpeername(server, (struct sockaddr *)&peer, &length) == -1 && errno == ENOTCONN);
    Address address = address_of(port);
    CHECK(connect(client, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EISCONN);
    int value = 0;
    socklen_t size = sizeof(value);
    CHECK(getsockopt(server, SOL_SOCKET, SO_ACCEPTCONN, &value, &size) == 0 && value == 1);
    close(client);
    close(accepted);
    close(server);
}

typedef struct {
    int fd;
    size_t bytes;
    uint32_t sum;
} Stream;

static void *send_stream(void *argument) {
    Stream *stream = argument;
    char buffer[65536];
    size_t sent = 0;
    uint32_t sum = 0;
    while (sent < stream->bytes) {
        size_t chunk = stream->bytes - sent < sizeof(buffer) ? stream->bytes - sent : sizeof(buffer);
        for (size_t index = 0; index < chunk; ++index) buffer[index] = (char)((sent + index) * 7 + 3);
        ssize_t written = write(stream->fd, buffer, chunk);
        if (written <= 0) break;
        for (ssize_t index = 0; index < written; ++index) sum = sum * 31 + (unsigned char)buffer[index];
        sent += (size_t)written;
    }
    stream->sum = sum;
    shutdown(stream->fd, SHUT_WR);
    return NULL;
}

static uint32_t receive_stream(int fd, size_t *bytes) {
    char buffer[50000];
    uint32_t sum = 0;
    *bytes = 0;
    for (;;) {
        ssize_t got = read(fd, buffer, sizeof(buffer));
        if (got <= 0) break;
        for (ssize_t index = 0; index < got; ++index) sum = sum * 31 + (unsigned char)buffer[index];
        *bytes += (size_t)got;
    }
    return sum;
}

static void test_data_threads(void) {
    int port, server = listener(4, &port);
    int client = connect_to(port);
    int accepted = accept(server, NULL, NULL);
    CHECK(accepted >= 0);
    Stream stream = {.fd = client, .bytes = 8u << 20};
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, send_stream, &stream) == 0);
    usleep(100000); // let the sender meet backpressure first
    size_t bytes;
    uint32_t sum = receive_stream(accepted, &bytes);
    pthread_join(thread, NULL);
    CHECK(bytes == stream.bytes);
    CHECK(sum == stream.sum);
    // Half-closed: the other way still works.
    CHECK(write(accepted, "back", 4) == 4);
    char reply[8] = {0};
    CHECK(read(client, reply, sizeof(reply)) == 4 && !memcmp(reply, "back", 4));
    close(accepted);
    CHECK(read(client, reply, sizeof(reply)) == 0);
    close(client);
    close(server);
}

static void test_data_processes(void) {
    int port, server = listener(4, &port);
    pid_t child = fork();
    if (!child) {
        close(server);
        Stream stream = {.fd = connect_to(port), .bytes = 3u << 20};
        send_stream(&stream);
        char sum[16];
        int length = snprintf(sum, sizeof(sum), "%08x", stream.sum);
        // The sum after the data's end: the server reads it on a second connection.
        int second = connect_to(port);
        CHECK(write(second, sum, (size_t)length) == length);
        close(second);
        close(stream.fd);
        _exit(failures ? 1 : 0);
    }
    int accepted = accept(server, NULL, NULL);
    CHECK(accepted >= 0);
    size_t bytes;
    uint32_t sum = receive_stream(accepted, &bytes);
    int second = accept(server, NULL, NULL);
    char text[16] = {0};
    CHECK(read(second, text, sizeof(text) - 1) == 8);
    CHECK(bytes == (3u << 20));
    CHECK(strtoul(text, NULL, 16) == sum);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(second);
    close(accepted);
    close(server);
}

static void test_peek_waitall_fionread(void) {
    int port, server = listener(4, &port);
    int client = connect_to(port);
    int accepted = accept(server, NULL, NULL);
    CHECK(write(client, "hello", 5) == 5);
    usleep(20000);
    int queued = -1;
    CHECK(ioctl(accepted, FIONREAD, &queued) == 0 && queued == 5);
    char buffer[16] = {0};
    CHECK(recv(accepted, buffer, sizeof(buffer), MSG_PEEK) == 5 && !memcmp(buffer, "hello", 5));
    pid_t child = fork();
    if (!child) {
        usleep(50000);
        CHECK(write(client, " world", 6) == 6);
        _exit(failures ? 1 : 0);
    }
    memset(buffer, 0, sizeof(buffer));
    CHECK(recv(accepted, buffer, 11, MSG_WAITALL) == 11 && !memcmp(buffer, "hello world", 11));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(client);
    close(accepted);
    close(server);
}

static void test_reset(void) {
    int port, server = listener(4, &port);
    int client = connect_to(port);
    int accepted = accept(server, NULL, NULL);
    CHECK(write(client, "unread", 6) == 6);
    usleep(20000);
    close(accepted); // with unread data: a reset
    char buffer[8];
    CHECK(read(client, buffer, sizeof(buffer)) == -1 && errno == ECONNRESET);
    close(client);
    // An orderly close: end of file, and writes end in EPIPE.
    client = connect_to(port);
    accepted = accept(server, NULL, NULL);
    close(accepted);
    CHECK(read(client, buffer, sizeof(buffer)) == 0);
    int pipe_seen = 0;
    for (int attempt = 0; attempt < 4 && !pipe_seen; ++attempt) {
        if (send(client, "x", 1, MSG_NOSIGNAL) == -1) pipe_seen = errno == EPIPE || errno == ECONNRESET;
        usleep(10000);
    }
    CHECK(pipe_seen);
    close(client);
    close(server);
}

static void test_closed_before_accept(void) {
    int port, server = listener(4, &port);
    int client = connect_to(port);
    CHECK(write(client, "x", 1) == 1);
    close(client);
    usleep(20000);
    int accepted = accept(server, NULL, NULL);
    CHECK(accepted >= 0);
    char buffer[4];
    CHECK(read(accepted, buffer, sizeof(buffer)) == 1 && buffer[0] == 'x');
    CHECK(read(accepted, buffer, sizeof(buffer)) == 0);
    close(accepted);
    close(server);
}

static void test_epoll(void) {
    int port, server = listener(4, &port);
    CHECK(fcntl(server, F_SETFL, O_NONBLOCK) == 0);
    CHECK(accept(server, NULL, NULL) == -1 && errno == EAGAIN);
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = server}, out[4];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, server, &event) == 0);
    CHECK(epoll_wait(ep, out, 4, 0) == 0);
    int client = connect_to(port);
    CHECK(epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.fd == server);
    int accepted = accept4(server, NULL, NULL, SOCK_NONBLOCK);
    CHECK(accepted >= 0);
    char buffer[8];
    CHECK(read(accepted, buffer, sizeof(buffer)) == -1 && errno == EAGAIN);
    event = (struct epoll_event){.events = EPOLLIN | EPOLLRDHUP | EPOLLET, .data.fd = accepted};
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, accepted, &event) == 0);
    pid_t child = fork();
    if (!child) {
        usleep(50000);
        CHECK(write(client, "hi", 2) == 2);
        usleep(50000);
        shutdown(client, SHUT_WR);
        _exit(failures ? 1 : 0);
    }
    CHECK(epoll_wait(ep, out, 4, 2000) == 1 && out[0].data.fd == accepted && (out[0].events & EPOLLIN));
    CHECK(read(accepted, buffer, sizeof(buffer)) == 2);
    CHECK(epoll_wait(ep, out, 4, 2000) == 1 && (out[0].events & EPOLLRDHUP));
    CHECK(read(accepted, buffer, sizeof(buffer)) == 0);
    struct pollfd poll_writable = {.fd = accepted, .events = POLLOUT};
    CHECK(poll(&poll_writable, 1, 0) == 1 && (poll_writable.revents & POLLOUT));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(ep);
    close(client);
    close(accepted);
    close(server);
}

static void test_bind_conflicts(void) {
    int port, server = listener(4, &port);
    int other = tcp();
    Address address = address_of(port);
    CHECK(bind(other, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EADDRINUSE);
    close(other);
    close(server);
    // The port is free again once its listener closed.
    other = tcp();
    int one = 1;
    CHECK(setsockopt(other, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    CHECK(bind(other, (struct sockaddr *)&address.storage, address.length) == 0);
    close(other);
}

static void test_v6only(void) {
    if (!ipv6) return;
    for (int only = 0; only < 2; ++only) {
        int server = socket(AF_INET6, SOCK_STREAM, 0);
        CHECK(setsockopt(server, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)) == 0);
        struct sockaddr_in6 any = {.sin6_family = AF_INET6, .sin6_addr = in6addr_any};
        CHECK(bind(server, (struct sockaddr *)&any, sizeof(any)) == 0);
        CHECK(listen(server, 4) == 0);
        socklen_t length = sizeof(any);
        CHECK(getsockname(server, (struct sockaddr *)&any, &length) == 0);
        int client = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = any.sin6_port,
                                 .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        int result = connect(client, (struct sockaddr *)&to, sizeof(to));
        if (only) CHECK(result == -1 && errno == ECONNREFUSED);
        else {
            CHECK(result == 0);
            struct sockaddr_in6 peer;
            length = sizeof(peer);
            int accepted = accept(server, (struct sockaddr *)&peer, &length);
            CHECK(accepted >= 0 && peer.sin6_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&peer.sin6_addr));
            close(accepted);
        }
        close(client);
        close(server);
    }
}

static void on_alarm(int signal_number) { (void)signal_number; }

static void test_signal_during_accept(void) {
    int port, server = listener(4, &port);
    struct sigaction action = {.sa_handler = on_alarm};
    sigaction(SIGALRM, &action, NULL);
    struct itimerval timer = {.it_value = {.tv_usec = 50000}};
    setitimer(ITIMER_REAL, &timer, NULL);
    CHECK(accept(server, NULL, NULL) == -1 && errno == EINTR);
    close(server);
}

static void test_forked_before_listen(void) {
    // The parent's socket, bound, then forked: the child listens on it after the parent closed
    // its copy, and the parent connects.
    int fd = tcp();
    Address address = address_of(0);
    CHECK(bind(fd, (struct sockaddr *)&address.storage, address.length) == 0);
    struct sockaddr_storage bound;
    socklen_t length = sizeof(bound);
    CHECK(getsockname(fd, (struct sockaddr *)&bound, &length) == 0);
    int port = port_of(&bound);
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t child = fork();
    if (!child) {
        close(ready[0]);
        CHECK(listen(fd, 4) == 0);
        CHECK(write(ready[1], "l", 1) == 1);
        int accepted = accept(fd, NULL, NULL);
        CHECK(accepted >= 0);
        CHECK(write(accepted, "ok", 2) == 2);
        close(accepted);
        _exit(failures ? 1 : 0);
    }
    close(fd);
    close(ready[1]);
    char byte;
    CHECK(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    int client = connect_to(port);
    char buffer[4] = {0};
    CHECK(read(client, buffer, sizeof(buffer)) == 2 && !memcmp(buffer, "ok", 2));
    close(client);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// ---- The connection's states and its errors ----

// A connected pair through a listener: *client connected to *accepted. Returns the listener.
static int connected_pair(int *client, int *accepted) {
    int port, server = listener(4, &port);
    *client = connect_to(port);
    *accepted = accept(server, NULL, NULL);
    CHECK(*accepted >= 0);
    return server;
}

static volatile sig_atomic_t pipes, urgents, ios;

static void on_signal(int signal_number) {
    if (signal_number == SIGPIPE) pipes++;
    if (signal_number == SIGURG) urgents++;
    if (signal_number == SIGIO) ios++;
}

static void catch_signal(int signal_number) {
    struct sigaction action = {.sa_handler = on_signal};
    sigaction(signal_number, &action, NULL);
}

static int socket_error(int fd) {
    int value = -1;
    socklen_t size = sizeof(value);
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &value, &size) == 0);
    return value;
}

static short poll_events(int fd, short events) {
    struct pollfd entry = {.fd = fd, .events = events};
    CHECK(poll(&entry, 1, 0) >= 0);
    return entry.revents;
}

// shutdown: SHUT_WR is the peer's end of file, and the other way works on; sending after it is
// EPIPE with SIGPIPE (none with MSG_NOSIGNAL); SHUT_RD reads the end at once; RDHUP and HUP.
static void test_half_close(void) {
    int client, accepted, server = connected_pair(&client, &accepted);
    catch_signal(SIGPIPE);
    pipes = 0;
    CHECK(shutdown(client, SHUT_WR) == 0);
    char buffer[8];
    CHECK(read(accepted, buffer, sizeof(buffer)) == 0);
    CHECK(poll_events(accepted, POLLIN | POLLOUT | POLLRDHUP) == (POLLIN | POLLOUT | POLLRDHUP));
    CHECK(poll_events(client, POLLIN | POLLOUT | POLLRDHUP) == POLLOUT);
    CHECK(write(client, "x", 1) == -1 && errno == EPIPE && pipes == 1);
    CHECK(send(client, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE && pipes == 1);
    CHECK(write(accepted, "back", 4) == 4);
    CHECK(read(client, buffer, sizeof(buffer)) == 4);
    CHECK(shutdown(accepted, SHUT_WR) == 0);
    usleep(20000);
    CHECK(read(client, buffer, sizeof(buffer)) == 0);
    CHECK(poll_events(client, POLLIN | POLLOUT | POLLRDHUP) == (POLLIN | POLLOUT | POLLRDHUP | POLLHUP));
    close(client);
    close(accepted);
    // SHUT_RD: reads end at once, poll says so; the peer still sends.
    int port;
    close(server);
    server = listener(4, &port);
    client = connect_to(port);
    accepted = accept(server, NULL, NULL);
    CHECK(shutdown(accepted, SHUT_RD) == 0);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 0);
    CHECK(poll_events(accepted, POLLIN | POLLRDHUP) == (POLLIN | POLLRDHUP));
    CHECK(write(client, "x", 1) == 1);
    CHECK(shutdown(server, SHUT_RDWR) == 0 || errno == ENOTCONN);
    int unconnected = tcp();
    CHECK(shutdown(unconnected, SHUT_RDWR) == -1 && errno == ENOTCONN);
    close(unconnected);
    close(client);
    close(accepted);
    close(server);
}

// The peer closed: the first write still succeeds (its answer is a reset), the next ones fail
// with EPIPE and SIGPIPE; a reset of a connection whose peer's FIN came reads EPIPE, one in the
// middle of it ECONNRESET, then end of file.
static void test_write_after_close(void) {
    int client, accepted, server = connected_pair(&client, &accepted);
    catch_signal(SIGPIPE);
    pipes = 0;
    close(accepted);
    usleep(20000);
    char buffer[8];
    CHECK(send(client, "x", 1, 0) == 1);
    usleep(20000);
    CHECK(send(client, "x", 1, 0) == -1 && errno == EPIPE && pipes == 1);
    CHECK(socket_error(client) == 0);
    CHECK(read(client, buffer, sizeof(buffer)) == 0);
    CHECK(poll_events(client, POLLIN | POLLOUT | POLLRDHUP) == (POLLIN | POLLOUT | POLLRDHUP | POLLHUP));
    close(client);
    // Reset while established: ECONNRESET once (read or SO_ERROR), then the end.
    close(server);
    int port;
    server = listener(4, &port);
    client = connect_to(port);
    accepted = accept(server, NULL, NULL);
    struct linger linger = {1, 0};
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)) == 0);
    close(accepted);
    usleep(20000);
    CHECK(poll_events(client, POLLIN | POLLOUT | POLLRDHUP) == (POLLIN | POLLOUT | POLLRDHUP | POLLHUP | POLLERR));
    CHECK(socket_error(client) == ECONNRESET);
    CHECK(read(client, buffer, sizeof(buffer)) == 0);
    CHECK(send(client, "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    close(client);
    close(server);
}

// A nonblocking connect: done at once to a listener with room; to a listener with none it waits
// (EINPROGRESS, then EALREADY) until accept makes room; refused, it says so later through SO_ERROR
// and poll, and the connect after that is ECONNABORTED.
static void test_nonblocking_connect(void) {
    int port, server = listener(0, &port);
    Address address = address_of(port);
    int first = tcp(), second = tcp();
    CHECK(fcntl(first, F_SETFL, O_NONBLOCK) == 0 && fcntl(second, F_SETFL, O_NONBLOCK) == 0);
    int result = connect(first, (struct sockaddr *)&address.storage, address.length);
    CHECK(result == 0 || (result == -1 && errno == EINPROGRESS));
    usleep(20000);
    CHECK(connect(second, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EINPROGRESS);
    CHECK(connect(second, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EALREADY);
    CHECK(poll_events(second, POLLIN | POLLOUT) == 0);
    int accepted = accept(server, NULL, NULL);
    CHECK(accepted >= 0);
    struct pollfd entry = {.fd = second, .events = POLLOUT};
    CHECK(poll(&entry, 1, 3000) == 1 && entry.revents == POLLOUT);
    CHECK(socket_error(second) == 0);
    CHECK(connect(second, (struct sockaddr *)&address.storage, address.length) == 0);
    CHECK(connect(second, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EISCONN);
    int other = accept(server, NULL, NULL);
    CHECK(other >= 0);
    CHECK(write(second, "y", 1) == 1);
    char byte;
    CHECK(read(other, &byte, 1) == 1 && byte == 'y');
    close(other);
    close(accepted);
    close(first);
    close(second);
    close(server);
    // Refused.
    int fd = tcp();
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    address = address_of(unused_port());
    result = connect(fd, (struct sockaddr *)&address.storage, address.length);
    CHECK(result == -1 && errno == EINPROGRESS);
    entry = (struct pollfd){.fd = fd, .events = POLLIN | POLLOUT | POLLRDHUP};
    CHECK(poll(&entry, 1, 3000) == 1);
    CHECK(entry.revents == (POLLIN | POLLOUT | POLLRDHUP | POLLHUP | POLLERR));
    CHECK(socket_error(fd) == ECONNREFUSED);
    CHECK(socket_error(fd) == 0);
    CHECK(connect(fd, (struct sockaddr *)&address.storage, address.length) == -1 && errno == ECONNABORTED);
    close(fd);
}

// A listener's queue: listen(0) takes one connection; the ones beyond wait for room. When the
// listener closes, its accept queue's connections are reset and the waiting ones refused.
static void test_backlog_and_listener_close(void) {
    int port, server = listener(0, &port);
    Address address = address_of(port);
    int first = connect_to(port);
    int waiting = tcp();
    CHECK(fcntl(waiting, F_SETFL, O_NONBLOCK) == 0);
    CHECK(connect(waiting, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EINPROGRESS);
    close(server);
    usleep(20000);
    char buffer[4];
    CHECK(read(first, buffer, sizeof(buffer)) == -1 && errno == ECONNRESET);
    struct pollfd entry = {.fd = waiting, .events = POLLOUT};
    CHECK(poll(&entry, 1, 3000) == 1 && (entry.revents & (POLLERR | POLLHUP)));
    CHECK(socket_error(waiting) == ECONNREFUSED);
    close(first);
    close(waiting);
    // listen again with a bigger backlog lets waiting connections in.
    server = listener(0, &port);
    address = address_of(port);
    first = connect_to(port);
    waiting = tcp();
    CHECK(fcntl(waiting, F_SETFL, O_NONBLOCK) == 0);
    CHECK(connect(waiting, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EINPROGRESS);
    CHECK(listen(server, 8) == 0);
    entry = (struct pollfd){.fd = waiting, .events = POLLOUT};
    CHECK(poll(&entry, 1, 3000) == 1 && entry.revents == POLLOUT);
    close(first);
    close(waiting);
    close(server);
}

// ---- Urgent data ----

// send(MSG_OOB): its last byte is urgent. Reading stops at the mark, SIOCATMARK says when it is
// there, MSG_OOB reads the byte (EINVAL with none, or once it was read past), the owner of the
// receiving socket gets SIGURG and poll POLLPRI; with SO_OOBINLINE it stays in the stream.
static void test_urgent(void) {
    int client, accepted, server = connected_pair(&client, &accepted);
    catch_signal(SIGURG);
    urgents = 0;
    CHECK(fcntl(accepted, F_SETOWN, getpid()) == 0);
    char buffer[16] = {0}, byte = 0;
    CHECK(recv(accepted, &byte, 1, MSG_OOB | MSG_DONTWAIT) == -1 && errno == EINVAL);
    CHECK(send(client, "abc", 3, MSG_OOB) == 3);
    usleep(20000);
    CHECK(urgents == 1);
    CHECK(poll_events(accepted, POLLIN | POLLPRI) == (POLLIN | POLLPRI));
    int mark = -1, queued = -1;
    CHECK(ioctl(accepted, SIOCATMARK, &mark) == 0 && mark == 0);
    CHECK(ioctl(accepted, FIONREAD, &queued) == 0 && queued == 2);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 2 && !memcmp(buffer, "ab", 2));
    CHECK(ioctl(accepted, SIOCATMARK, &mark) == 0 && mark == 1);
    CHECK(recv(accepted, &byte, 1, MSG_OOB | MSG_PEEK) == 1 && byte == 'c');
    CHECK(recv(accepted, &byte, 1, MSG_OOB) == 1 && byte == 'c');
    CHECK(recv(accepted, &byte, 1, MSG_OOB) == -1 && errno == EINVAL);
    CHECK(poll_events(accepted, POLLIN | POLLPRI) == 0);
    // The urgent byte is out of the stream: the next bytes follow "ab".
    CHECK(write(client, "de", 2) == 2);
    usleep(20000);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 2 && !memcmp(buffer, "de", 2));
    // Read past by the stream before MSG_OOB: the reader skips it, and it is gone.
    CHECK(send(client, "f", 1, MSG_OOB) == 1);
    CHECK(write(client, "gh", 2) == 2);
    usleep(20000);
    CHECK(ioctl(accepted, SIOCATMARK, &mark) == 0 && mark == 1);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 2 && !memcmp(buffer, "gh", 2));
    CHECK(recv(accepted, &byte, 1, MSG_OOB) == -1 && errno == EINVAL);
    // SO_OOBINLINE: the byte stays in the stream, and MSG_OOB is EINVAL.
    int one = 1;
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_OOBINLINE, &one, sizeof(one)) == 0);
    CHECK(send(client, "ij", 2, MSG_OOB) == 2);
    usleep(20000);
    CHECK(recv(accepted, &byte, 1, MSG_OOB) == -1 && errno == EINVAL);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 1 && buffer[0] == 'i');
    CHECK(ioctl(accepted, SIOCATMARK, &mark) == 0 && mark == 1);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 1 && buffer[0] == 'j');
    CHECK(urgents == 3);
    close(client);
    close(accepted);
    close(server);
}

// ---- Options, ioctls and signals ----

static int option(int fd, int level, int name) {
    int value = -1;
    socklen_t size = sizeof(value);
    CHECK(getsockopt(fd, level, name, &value, &size) == 0);
    return value;
}

static void test_options(void) {
    int fd = tcp();
    CHECK(option(fd, SOL_SOCKET, SO_SNDBUF) == 16384);
    CHECK(option(fd, SOL_SOCKET, SO_RCVBUF) == 131072);
    CHECK(option(fd, IPPROTO_TCP, TCP_MAXSEG) == 536);
    int value = 10000;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &value, sizeof(value)) == 0);
    CHECK(option(fd, SOL_SOCKET, SO_SNDBUF) == 20000);
    value = 1;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &value, sizeof(value)) == 0);
    CHECK(option(fd, SOL_SOCKET, SO_RCVBUF) == 2304);
    value = 1 << 30;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &value, sizeof(value)) == 0);
    // Twice net.core.wmem_max, which the host sets (212992 by default: the instance's).
    CHECK(option(fd, SOL_SOCKET, SO_SNDBUF) >= 425984);
    value = 1;
    CHECK(setsockopt(fd, IPPROTO_TCP, TCP_MAXSEG, &value, sizeof(value)) == -1 && errno == EINVAL);
    value = 1000;
    CHECK(setsockopt(fd, IPPROTO_TCP, TCP_MAXSEG, &value, sizeof(value)) == 0);
    for (int name = 0; name < 3; ++name) {
        int level = name < 2 ? IPPROTO_TCP : SOL_SOCKET;
        int which = name == 0 ? TCP_NODELAY : name == 1 ? TCP_CORK : SO_KEEPALIVE;
        CHECK(option(fd, level, which) == 0);
        value = 1;
        CHECK(setsockopt(fd, level, which, &value, sizeof(value)) == 0);
        CHECK(option(fd, level, which) == 1);
    }
    int queued;
    CHECK(ioctl(fd, FIONREAD, &queued) == 0 && queued == 0);
    close(fd);

    int client, accepted, server = connected_pair(&client, &accepted);
    CHECK(ioctl(server, FIONREAD, &queued) == -1 && errno == EINVAL);
    CHECK(option(client, IPPROTO_TCP, TCP_MAXSEG) > 536); // the loopback's MTU less the headers
    CHECK(option(accepted, SOL_SOCKET, SO_ACCEPTCONN) == 0);
    struct tcp_info info;
    socklen_t size = sizeof(info);
    CHECK(getsockopt(client, IPPROTO_TCP, TCP_INFO, &info, &size) == 0 && info.tcpi_state == TCP_ESTABLISHED);
    CHECK(write(client, "12345", 5) == 5);
    usleep(20000);
    CHECK(ioctl(accepted, FIONREAD, &queued) == 0 && queued == 5);
    CHECK(ioctl(client, TIOCOUTQ, &queued) == 0 && queued == 0);
    char buffer[8];
    CHECK(read(accepted, buffer, sizeof(buffer)) == 5);
    shutdown(client, SHUT_WR);
    usleep(20000);
    size = sizeof(info);
    // FIN_WAIT1 until its FIN is acknowledged, which Linux may delay.
    CHECK(getsockopt(client, IPPROTO_TCP, TCP_INFO, &info, &size) == 0 &&
          (info.tcpi_state == TCP_FIN_WAIT1 || info.tcpi_state == TCP_FIN_WAIT2));
    size = sizeof(info);
    CHECK(getsockopt(accepted, IPPROTO_TCP, TCP_INFO, &info, &size) == 0 && info.tcpi_state == TCP_CLOSE_WAIT);
    size = sizeof(info);
    CHECK(getsockopt(server, IPPROTO_TCP, TCP_INFO, &info, &size) == 0 && info.tcpi_state == TCP_LISTEN);
    close(client);
    close(accepted);
    close(server);
}

// A receiver that does not read: the sender's nonblocking writes fill what the two buffers hold,
// a write that does not fit whole sends a part, then EAGAIN; poll says when there is room again.
static void test_backpressure(void) {
    int client, accepted, server = connected_pair(&client, &accepted);
    CHECK(fcntl(client, F_SETFL, O_NONBLOCK) == 0);
    static char buffer[100000];
    size_t sent = 0;
    int partial = 0;
    for (;;) {
        ssize_t written = write(client, buffer, sizeof(buffer));
        if (written < 0) {
            CHECK(errno == EAGAIN);
            break;
        }
        if ((size_t)written < sizeof(buffer)) partial = 1;
        sent += (size_t)written;
        CHECK(sent < (64u << 20));
        if (sent >= (64u << 20)) break;
    }
    CHECK(partial);
    CHECK(sent > 100000);
    CHECK(!(poll_events(client, POLLOUT) & POLLOUT));
    int outq = -1;
    CHECK(ioctl(client, TIOCOUTQ, &outq) == 0 && outq > 0);
    size_t got = 0;
    while (got < sent) {
        ssize_t n = read(accepted, buffer, sizeof(buffer));
        if (n <= 0) break;
        got += (size_t)n;
    }
    CHECK(got == sent);
    struct pollfd entry = {.fd = client, .events = POLLOUT};
    CHECK(poll(&entry, 1, 3000) == 1 && (entry.revents & POLLOUT));
    close(client);
    close(accepted);
    close(server);
}

// O_ASYNC with F_SETOWN: SIGIO when bytes come, and when the connection is shut.
static void test_async(void) {
    int client, accepted, server = connected_pair(&client, &accepted);
    catch_signal(SIGIO);
    ios = 0;
    CHECK(fcntl(accepted, F_SETOWN, getpid()) == 0);
    CHECK(fcntl(accepted, F_SETFL, fcntl(accepted, F_GETFL) | O_ASYNC) == 0);
    CHECK(write(client, "x", 1) == 1);
    usleep(20000);
    CHECK(ios >= 1);
    int seen = ios;
    shutdown(client, SHUT_WR);
    usleep(20000);
    CHECK(ios > seen);
    close(client);
    close(accepted);
    close(server);
}

// TIME_WAIT: the side that closed first holds its port; a bind of it with SO_REUSEADDR on both
// gets it, without it EADDRINUSE. The side that closed second, and a reset, hold nothing.
static void test_time_wait(void) {
    int port, server = listener(4, &port);
    int one = 1;
    int client = tcp();
    CHECK(setsockopt(client, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    Address address = address_of(port);
    CHECK(connect(client, (struct sockaddr *)&address.storage, address.length) == 0);
    int accepted = accept(server, NULL, NULL);
    struct sockaddr_storage name;
    socklen_t length = sizeof(name);
    CHECK(getsockname(client, (struct sockaddr *)&name, &length) == 0);
    close(client); // first: TIME_WAIT
    usleep(20000);
    close(accepted);
    usleep(20000);
    int again = tcp();
    CHECK(bind(again, (struct sockaddr *)&name, length) == -1 && errno == EADDRINUSE);
    close(again);
    again = tcp();
    CHECK(setsockopt(again, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    CHECK(bind(again, (struct sockaddr *)&name, length) == 0);
    close(again);
    // The connection on the listener's port closed second, and the listener is gone: the port is
    // free at once.
    client = connect_to(port);
    accepted = accept(server, NULL, NULL);
    close(server);
    shutdown(client, SHUT_WR);
    usleep(20000);
    close(accepted);
    usleep(20000);
    close(client);
    again = tcp();
    CHECK(bind(again, (struct sockaddr *)&address.storage, address.length) == 0);
    close(again);
    // A reset leaves no TIME_WAIT.
    server = listener(4, &port);
    client = tcp();
    address = address_of(port);
    CHECK(connect(client, (struct sockaddr *)&address.storage, address.length) == 0);
    accepted = accept(server, NULL, NULL);
    length = sizeof(name);
    CHECK(getsockname(client, (struct sockaddr *)&name, &length) == 0);
    struct linger linger = {1, 0};
    CHECK(setsockopt(client, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)) == 0);
    close(client);
    usleep(20000);
    close(accepted);
    again = tcp();
    CHECK(bind(again, (struct sockaddr *)&name, length) == 0);
    close(again);
    close(server);
}

// MSG_DONTWAIT and SO_RCVTIMEO with nothing to read; a peek reads from the start; MSG_TRUNC
// discards; SO_RCVLOWAT holds readiness and the read back until that many bytes are there.
static void test_receive_flags(void) {
    int client, accepted, server = connected_pair(&client, &accepted);
    char buffer[16] = {0};
    CHECK(recv(accepted, buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    struct timeval timeout = {.tv_usec = 50000};
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    CHECK(recv(accepted, buffer, sizeof(buffer), 0) == -1 && errno == EAGAIN);
    CHECK(write(client, "abcdef", 6) == 6);
    usleep(20000);
    CHECK(recv(accepted, buffer, 2, MSG_PEEK) == 2 && !memcmp(buffer, "ab", 2));
    CHECK(recv(accepted, buffer, 2, MSG_TRUNC) == 2);
    CHECK(recv(accepted, buffer, 2, 0) == 2 && !memcmp(buffer, "cd", 2));
    int low = 4;
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_RCVLOWAT, &low, sizeof(low)) == 0);
    CHECK(!(poll_events(accepted, POLLIN) & POLLIN));
    CHECK(write(client, "gh", 2) == 2);
    usleep(20000);
    CHECK(poll_events(accepted, POLLIN) & POLLIN);
    CHECK(recv(accepted, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "efgh", 4));
    close(client);
    close(accepted);
    close(server);
}

// ---- UDP ----

static int udp(void) { return socket(ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0); }

// A UDP socket bound to the loopback address at a port the system picks; *port is it.
static int udp_bound(int *port) {
    int fd = udp();
    Address address = address_of(0);
    CHECK(fd >= 0);
    CHECK(bind(fd, (struct sockaddr *)&address.storage, address.length) == 0);
    struct sockaddr_storage bound;
    socklen_t length = sizeof(bound);
    CHECK(getsockname(fd, (struct sockaddr *)&bound, &length) == 0);
    *port = port_of(&bound);
    return fd;
}

static ssize_t send_to(int fd, const void *bytes, size_t size, int port) {
    Address address = address_of(port);
    return sendto(fd, bytes, size, 0, (struct sockaddr *)&address.storage, address.length);
}

// Whether `fd` has a datagram within `ms` milliseconds.
static int readable_within(int fd, int ms) {
    struct pollfd entry = {.fd = fd, .events = POLLIN};
    return poll(&entry, 1, ms) == 1 && (entry.revents & POLLIN);
}

// Datagrams keep their boundaries: two sends are two receives; a short buffer takes the start and
// the rest goes (MSG_TRUNC in msg_flags; the flag on recv returns the whole length); a peek leaves
// it; an empty datagram is one. The source is the sender's name, which the send gave it.
static void test_udp_datagrams(void) {
    int port, receiver = udp_bound(&port);
    int sender = udp();
    CHECK(send_to(sender, "abc", 3, port) == 3);
    CHECK(send_to(sender, "defgh", 5, port) == 5);
    CHECK(readable_within(receiver, 1000));
    int queued = -1;
    CHECK(ioctl(receiver, FIONREAD, &queued) == 0 && queued == 3); // the first datagram's size
    char buffer[16] = {0};
    struct sockaddr_storage from, name;
    socklen_t from_length = sizeof(from), name_length = sizeof(name);
    CHECK(recvfrom(receiver, buffer, sizeof(buffer), MSG_PEEK, (struct sockaddr *)&from, &from_length) == 3);
    CHECK(recvfrom(receiver, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 3 &&
          !memcmp(buffer, "abc", 3));
    CHECK(getsockname(sender, (struct sockaddr *)&name, &name_length) == 0);
    CHECK(port_of(&from) == port_of(&name) && port_of(&name) != 0);
    Address loopback = address_of(port_of(&name));
    CHECK(from_length == loopback.length && !memcmp(&from, &loopback.storage, from_length));
    CHECK(recv(receiver, buffer, sizeof(buffer), 0) == 5 && !memcmp(buffer, "defgh", 5));
    CHECK(recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(ioctl(receiver, FIONREAD, &queued) == 0 && queued == 0);
    // Truncated.
    CHECK(send_to(sender, "0123456789", 10, port) == 10);
    CHECK(send_to(sender, "next", 4, port) == 4);
    CHECK(readable_within(receiver, 1000));
    struct iovec vector = {buffer, 4};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    CHECK(recvmsg(receiver, &message, 0) == 4 && (message.msg_flags & MSG_TRUNC) && !memcmp(buffer, "0123", 4));
    CHECK(recv(receiver, buffer, 2, MSG_TRUNC) == 4 && !memcmp(buffer, "ne", 2));
    // Empty.
    CHECK(send_to(sender, "", 0, port) == 0);
    CHECK(readable_within(receiver, 1000));
    CHECK(recv(receiver, buffer, sizeof(buffer), 0) == 0);
    CHECK(recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(ioctl(sender, TIOCOUTQ, &queued) == 0 && queued == 0);
    CHECK(poll_events(sender, POLLIN | POLLOUT) == POLLOUT);
    // The largest datagram, and one byte more.
    static char large[65536];
    size_t most = ipv6 ? 65527 : 65507;
    CHECK(send_to(sender, large, most, port) == (ssize_t)most);
    CHECK(send_to(sender, large, most + 1, port) == -1 && errno == EMSGSIZE);
    CHECK(readable_within(receiver, 1000));
    CHECK(recv(receiver, large, sizeof(large), 0) == (ssize_t)most);
    close(sender);
    close(receiver);
}

// A connected socket takes datagrams from its peer only, sends without an address, and may still
// send to another; disconnected (AF_UNSPEC), it lets go of its peer and of a port it did not ask for.
static void test_udp_connected(void) {
    int port_a, a = udp_bound(&port_a);
    int port_b, b = udp_bound(&port_b);
    int port_c, c = udp_bound(&port_c);
    Address to_b = address_of(port_b);
    CHECK(connect(a, (struct sockaddr *)&to_b.storage, to_b.length) == 0);
    struct sockaddr_storage peer;
    socklen_t length = sizeof(peer);
    CHECK(getpeername(a, (struct sockaddr *)&peer, &length) == 0 && port_of(&peer) == port_b);
    CHECK(send_to(c, "from c", 6, port_a) == 6);
    CHECK(send_to(b, "from b", 6, port_a) == 6);
    char buffer[16] = {0};
    CHECK(readable_within(a, 1000));
    CHECK(recv(a, buffer, sizeof(buffer), 0) == 6 && !memcmp(buffer, "from b", 6));
    CHECK(recv(a, buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(send(a, "to b", 4, 0) == 4);
    CHECK(send_to(a, "to c", 4, port_c) == 4);
    CHECK(readable_within(b, 1000) && recv(b, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "to b", 4));
    CHECK(readable_within(c, 1000) && recv(c, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "to c", 4));
    struct sockaddr unspec = {.sa_family = AF_UNSPEC};
    CHECK(connect(a, &unspec, sizeof(unspec)) == 0);
    length = sizeof(peer);
    CHECK(getpeername(a, (struct sockaddr *)&peer, &length) == -1 && errno == ENOTCONN);
    // Its port was the system's pick (bind to port 0), which a disconnect lets go; its address
    // it keeps (udp_disconnect: SOCK_BINDPORT_LOCK, SOCK_BINDADDR_LOCK).
    struct sockaddr_storage name;
    length = sizeof(name);
    CHECK(getsockname(a, (struct sockaddr *)&name, &length) == 0 && port_of(&name) == 0);
    Address loopback = address_of(0);
    CHECK(length == loopback.length && !memcmp(&name, &loopback.storage, length));
    // A send takes a new port first (inet_autobind), even one that has nowhere to go.
    CHECK(send(a, "x", 1, 0) == -1 && errno == EDESTADDRREQ);
    length = sizeof(name);
    CHECK(getsockname(a, (struct sockaddr *)&name, &length) == 0 && port_of(&name) != 0);
    CHECK(send_to(a, "again", 5, port_c) == 5);
    struct sockaddr_storage from;
    socklen_t from_length = sizeof(from);
    CHECK(readable_within(c, 1000));
    CHECK(recvfrom(c, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 5);
    CHECK(port_of(&from) == port_of(&name));
    close(a);
    close(b);
    close(c);
}

// A connected socket's datagram that no socket takes: the send succeeds and the next call reports
// ECONNREFUSED once (send, recv or SO_ERROR); an unconnected one hears nothing.
static void test_udp_refused(void) {
    int port = unused_port();
    int fd = udp();
    Address address = address_of(port);
    CHECK(connect(fd, (struct sockaddr *)&address.storage, address.length) == 0);
    CHECK(send(fd, "x", 1, 0) == 1);
    CHECK(send(fd, "x", 1, 0) == -1 && errno == ECONNREFUSED);
    CHECK(send(fd, "x", 1, 0) == 1);
    char byte;
    CHECK(poll_events(fd, POLLIN | POLLOUT) & POLLERR);
    CHECK(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == ECONNREFUSED);
    CHECK(send(fd, "x", 1, 0) == 1);
    CHECK(socket_error(fd) == ECONNREFUSED);
    CHECK(socket_error(fd) == 0);
    CHECK(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(fd);
    fd = udp();
    for (int attempt = 0; attempt < 3; ++attempt) CHECK(send_to(fd, "x", 1, port) == 1);
    CHECK(socket_error(fd) == 0);
    close(fd);
}

// SO_RCVBUF bounds what waits to be read: datagrams beyond it are dropped, the sends succeed.
static void test_udp_receive_buffer(void) {
    int fd = udp();
    CHECK(option(fd, SOL_SOCKET, SO_RCVBUF) == 212992);
    CHECK(option(fd, SOL_SOCKET, SO_SNDBUF) == 212992);
    close(fd);
    int port, receiver = udp_bound(&port);
    int value = 4096;
    CHECK(setsockopt(receiver, SOL_SOCKET, SO_RCVBUF, &value, sizeof(value)) == 0);
    CHECK(option(receiver, SOL_SOCKET, SO_RCVBUF) == 8192);
    int sender = udp();
    char buffer[1000] = {0};
    int sent = 0, got = 0;
    for (int index = 0; index < 100; ++index) sent += send_to(sender, buffer, sizeof(buffer), port) == sizeof(buffer);
    usleep(20000);
    while (recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT) > 0) ++got;
    CHECK(sent == 100);
    CHECK(got >= 1 && got <= 8);
    close(sender);
    close(receiver);
}

// A socket on the wildcard takes datagrams to every loopback address (from 127.0.0.1 for a sender
// on the wildcard), and a sender bound to one sends from it.
static void test_udp_wildcard(void) {
    int receiver = udp();
    struct sockaddr_storage any = {0};
    socklen_t any_length;
    if (ipv6) {
        ((struct sockaddr_in6 *)&any)->sin6_family = AF_INET6;
        any_length = sizeof(struct sockaddr_in6);
    } else {
        ((struct sockaddr_in *)&any)->sin_family = AF_INET;
        any_length = sizeof(struct sockaddr_in);
    }
    CHECK(bind(receiver, (struct sockaddr *)&any, any_length) == 0);
    socklen_t length = sizeof(any);
    CHECK(getsockname(receiver, (struct sockaddr *)&any, &length) == 0);
    int port = port_of(&any);
    int sender = udp();
    char buffer[8];
    CHECK(send_to(sender, "lo", 2, port) == 2);
    CHECK(readable_within(receiver, 1000) && recv(receiver, buffer, sizeof(buffer), 0) == 2);
    struct sockaddr_storage name;
    length = sizeof(name);
    CHECK(getsockname(sender, (struct sockaddr *)&name, &length) == 0 && port_of(&name) != 0);
    if (!ipv6) {
        struct sockaddr_in other = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                                    .sin_addr.s_addr = htonl(0x7f000002)};
        CHECK(sendto(sender, "two", 3, 0, (struct sockaddr *)&other, sizeof(other)) == 3);
        struct sockaddr_in from;
        socklen_t from_length = sizeof(from);
        CHECK(readable_within(receiver, 1000));
        CHECK(recvfrom(receiver, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 3);
        CHECK(from.sin_addr.s_addr == htonl(0x7f000001)); // the route's source: 127.0.0.1
        int bound = udp();
        struct sockaddr_in five = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000005)};
        CHECK(bind(bound, (struct sockaddr *)&five, sizeof(five)) == 0);
        CHECK(send_to(bound, "five", 4, port) == 4);
        from_length = sizeof(from);
        CHECK(readable_within(receiver, 1000));
        CHECK(recvfrom(receiver, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 4);
        CHECK(from.sin_addr.s_addr == htonl(0x7f000005));
        close(bound);
    }
    close(sender);
    close(receiver);
}

// Between processes: a blocking receive is woken by the other's send; epoll sees the datagram.
static void test_udp_processes(void) {
    int port, receiver = udp_bound(&port);
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = receiver}, out[2];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, receiver, &event) == 0);
    CHECK(epoll_wait(ep, out, 2, 0) == 0);
    pid_t child = fork();
    if (!child) {
        int sender = udp();
        usleep(50000);
        CHECK(send_to(sender, "one", 3, port) == 3);
        usleep(50000);
        CHECK(send_to(sender, "two", 3, port) == 3);
        _exit(failures ? 1 : 0);
    }
    char buffer[8];
    CHECK(recv(receiver, buffer, sizeof(buffer), 0) == 3 && !memcmp(buffer, "one", 3));
    CHECK(epoll_wait(ep, out, 2, 2000) == 1 && (out[0].events & EPOLLIN));
    CHECK(recv(receiver, buffer, sizeof(buffer), 0) == 3 && !memcmp(buffer, "two", 3));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(ep);
    close(receiver);
}

// The limited broadcast needs SO_BROADCAST, and comes back to the sockets on the wildcard.
static void test_udp_broadcast(void) {
    if (ipv6) return;
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in any = {.sin_family = AF_INET};
    socklen_t length = sizeof(any);
    CHECK(bind(receiver, (struct sockaddr *)&any, sizeof(any)) == 0);
    CHECK(getsockname(receiver, (struct sockaddr *)&any, &length) == 0);
    int sender = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in all = {.sin_family = AF_INET, .sin_port = any.sin_port, .sin_addr.s_addr = INADDR_BROADCAST};
    CHECK(sendto(sender, "b", 1, 0, (struct sockaddr *)&all, sizeof(all)) == -1 && errno == EACCES);
    int one = 1;
    CHECK(setsockopt(sender, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) == 0);
    CHECK(sendto(sender, "b", 1, 0, (struct sockaddr *)&all, sizeof(all)) == 1);
    char byte;
    CHECK(readable_within(receiver, 1000) && recv(receiver, &byte, 1, 0) == 1 && byte == 'b');
    close(sender);
    close(receiver);
}

typedef struct {
    const char *name;
    void (*run)(void);
} Test;

static const Test tests[] = {
    {"refuse", test_refuse},
    {"accept-and-names", test_accept_and_names},
    {"data-threads", test_data_threads},
    {"data-processes", test_data_processes},
    {"peek-waitall-fionread", test_peek_waitall_fionread},
    {"reset", test_reset},
    {"closed-before-accept", test_closed_before_accept},
    {"epoll", test_epoll},
    {"bind-conflicts", test_bind_conflicts},
    {"v6only", test_v6only},
    {"signal-during-accept", test_signal_during_accept},
    {"forked-before-listen", test_forked_before_listen},
    {"half-close", test_half_close},
    {"write-after-close", test_write_after_close},
    {"nonblocking-connect", test_nonblocking_connect},
    {"backlog-and-listener-close", test_backlog_and_listener_close},
    {"urgent", test_urgent},
    {"options", test_options},
    {"backpressure", test_backpressure},
    {"async", test_async},
    {"time-wait", test_time_wait},
    {"receive-flags", test_receive_flags},
    {"udp-datagrams", test_udp_datagrams},
    {"udp-connected", test_udp_connected},
    {"udp-refused", test_udp_refused},
    {"udp-receive-buffer", test_udp_receive_buffer},
    {"udp-wildcard", test_udp_wildcard},
    {"udp-processes", test_udp_processes},
    {"udp-broadcast", test_udp_broadcast},
};

// Every test, or the one named, over IPv4 and IPv6.
static int all(const char *only) {
    for (ipv6 = 0; ipv6 < 2; ++ipv6) {
        int probe = tcp();
        if (probe < 0 && errno == EAFNOSUPPORT) { // a host without IPv6; the instance always has ::1
            printf("tcp6 skipped\n");
            continue;
        }
        close(probe);
        for (size_t index = 0; index < sizeof(tests) / sizeof(tests[0]); ++index) {
            if (only && strcmp(only, tests[index].name)) continue;
            int before = failures;
            tests[index].run();
            if (failures != before || only) printf("%s %s: %s\n", ipv6 ? "tcp6" : "tcp", tests[index].name,
                                                   failures != before ? "failed" : "ok");
        }
        printf("%s done\n", ipv6 ? "tcp6" : "tcp");
        fflush(stdout);
    }
    return failures ? 1 : 0;
}

// Bytes only, 128 KiB a call, nothing computed on them: what the transport moves.
static int bulk(size_t mebibytes) {
    int port, server = listener(4, &port);
    static char buffer[131072];
    size_t total = mebibytes << 20, bytes = 0;
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    pid_t child = fork();
    if (!child) {
        close(server);
        int fd = connect_to(port);
        for (size_t sent = 0; sent < total;) {
            ssize_t written = write(fd, buffer, sizeof(buffer));
            if (written <= 0) _exit(1);
            sent += (size_t)written;
        }
        close(fd);
        _exit(0);
    }
    int accepted = accept(server, NULL, NULL);
    for (ssize_t got; (got = read(accepted, buffer, sizeof(buffer))) > 0;) bytes += (size_t)got;
    waitpid(child, NULL, 0);
    clock_gettime(CLOCK_MONOTONIC, &end);
    double seconds = (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) / 1e9;
    printf("bulk %zu MiB in %.3f s: %.1f MiB/s\n", bytes >> 20, seconds, (double)(bytes >> 20) / seconds);
    close(accepted);
    close(server);
    return bytes >= total ? 0 : 1;
}

// A datagram and its answer, one after the other: what a send, a wake and a receive cost.
static int pingpong(unsigned rounds) {
    int port_a, a = udp_bound(&port_a);
    int port_b, b = udp_bound(&port_b);
    Address to_a = address_of(port_a), to_b = address_of(port_b);
    if (connect(a, (struct sockaddr *)&to_b.storage, to_b.length) || connect(b, (struct sockaddr *)&to_a.storage, to_a.length))
        return 1;
    char buffer[64] = {0};
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    pid_t child = fork();
    if (!child) {
        close(a);
        for (unsigned i = 0; i < rounds; ++i)
            if (recv(b, buffer, sizeof(buffer), 0) != sizeof(buffer) || send(b, buffer, sizeof(buffer), 0) != sizeof(buffer))
                _exit(1);
        _exit(0);
    }
    unsigned done = 0;
    for (; done < rounds; ++done)
        if (send(a, buffer, sizeof(buffer), 0) != sizeof(buffer) || recv(a, buffer, sizeof(buffer), 0) != sizeof(buffer))
            break;
    int status = 1;
    waitpid(child, &status, 0);
    clock_gettime(CLOCK_MONOTONIC, &end);
    double seconds = (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) / 1e9;
    printf("pingpong %u in %.3f s: %.1f us a round trip\n", done, seconds, seconds * 1e6 / (done ? done : 1));
    close(a);
    close(b);
    return done == rounds && WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "all")) return all(NULL);
    if (argc > 2 && !strcmp(argv[1], "only")) return all(argv[2]);
    if (argc > 2 && !strcmp(argv[1], "bulk")) return bulk((size_t)strtoul(argv[2], NULL, 10));
    if (argc > 2 && !strcmp(argv[1], "pingpong")) return pingpong((unsigned)strtoul(argv[2], NULL, 10));
    fprintf(stderr, "usage: inet_local all | only TEST | bulk MB | pingpong N\n");
    return 2;
}
