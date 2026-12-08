// TCP over the instance's loopback as Linux behaves (refactor/38-loopback.md): run by
// tests/linux/run.sh natively first, the oracle, then under the worker. Over 127.0.0.1 and ::1,
// between threads and between processes:
//
//   inet_local all         connect and refuse, accept, names, data both ways under backpressure,
//                          half-close, close and reset, MSG_PEEK and MSG_WAITALL, FIONREAD,
//                          nonblocking with epoll, a connection closed before its accept, bind
//                          conflicts and SO_REUSEADDR, IPV6_V6ONLY, a signal during accept, a
//                          socket forked before it listens
//   inet_local bulk MB     MB mebibytes through one connection between two processes; prints
//                          the time (for the throughput measurement, refactor/38-loopback.md)
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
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

static int all(void) {
    for (ipv6 = 0; ipv6 < 2; ++ipv6) {
        int probe = tcp();
        if (probe < 0 && errno == EAFNOSUPPORT) { // a host without IPv6; the instance always has ::1
            printf("tcp6 skipped\n");
            continue;
        }
        close(probe);
        test_refuse();
        test_accept_and_names();
        test_data_threads();
        test_data_processes();
        test_peek_waitall_fionread();
        test_reset();
        test_closed_before_accept();
        test_epoll();
        test_bind_conflicts();
        test_v6only();
        test_signal_during_accept();
        test_forked_before_listen();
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

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "all")) return all();
    if (argc > 2 && !strcmp(argv[1], "bulk")) return bulk((size_t)strtoul(argv[2], NULL, 10));
    fprintf(stderr, "usage: inet_local all | bulk MB\n");
    return 2;
}
