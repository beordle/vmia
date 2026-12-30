// TCP and UDP over the instance's loopback as Linux behaves (refactor/38-loopback.md): run by
// tests/linux/run.sh natively first, the oracle, then under the worker. Over 127.0.0.1 and ::1,
// between threads and between processes:
//
//   inet_local all         connect and refuse, accept, names, data both ways under backpressure,
//                          half-close, close and reset, MSG_PEEK and MSG_WAITALL (what a waiting
//                          one took kept when its time runs out or a signal ends it), FIONREAD,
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
//   inet_local all native  the same, on the host's own kernel: what that kernel may refuse for
//                          want of room (test_time_wait) is said, not a failure
//   inet_local only TEST   one of them (the names in `tests`)
//   inet_local hold SECONDS  processes with listeners and connections in every state between them,
//                          then "ready" and SECONDS of sleep, then everything goes on from there: a
//                          snapshot taken at "ready" keeps all of it (refactor/11-snapshot.md)
//   inet_local bulk MB     MB mebibytes through one connection between two processes; prints
//                          the time (for the throughput measurement, refactor/38-loopback.md)
//   inet_local pingpong N  N round trips of a 64-byte UDP datagram between two processes; prints
//                          the time (the UDP measurement, the same section)
//
// Natively it shares the host's loopback with every other program there, at any load, so no check
// waits for a time and hopes: each waits for the event it needs (readiness, a signal, the other
// process asleep in its call, a connection's state), without a time limit (run.sh reports a hang).
// A check that needs a port nobody else holds takes one the test owns (hold_port).
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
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
static int native; // on the host's own kernel, whose limits other programs use up too
static const char *who = ""; // "child ": a forked child's CHECK says so

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf("FAIL %s%s:%d: %s (errno %d)\n", who, __FILE__, __LINE__, #condition, errno);   \
            fflush(stdout);                                                                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

// fork for a test's child: it counts its own failures (its exit status is them, not its parent's
// before the fork) and prints its failing lines as a child's.
static pid_t fork_child(void) {
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) failures = 0, who = "child ";
    return pid;
}

// Waits without a time limit until `fd` has one of `events`, or an error or a hang-up (which poll
// reports always: events 0 waits for those alone). A signal's handler may run meanwhile. Returns
// what poll said.
static short wait_for(int fd, short events) {
    struct pollfd entry = {.fd = fd, .events = events};
    for (;;) {
        int ready = poll(&entry, 1, -1);
        if (ready == 1) return entry.revents;
        if (ready == -1 && errno == EINTR) continue;
        printf("FAIL %s%s:%d: poll (errno %d)\n", who, __FILE__, __LINE__, errno);
        failures++;
        return 0;
    }
}

// Waits until process `pid` sleeps (S in /proc/PID/stat): it is blocked in the call it was about
// to make, so what comes next reaches it there.
static void wait_asleep(pid_t pid) {
    char path[64], text[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    for (;;) {
        int fd = open(path, O_RDONLY);
        ssize_t got = fd >= 0 ? read(fd, text, sizeof(text) - 1) : -1;
        if (fd >= 0) close(fd);
        if (got <= 0) {
            printf("FAIL %s%s:%d: no %s (errno %d)\n", who, __FILE__, __LINE__, path, errno);
            failures++;
            return;
        }
        text[got] = 0;
        char *end = strrchr(text, ')');
        if (end && end[1] == ' ' && end[2] == 'S') return;
        sched_yield();
    }
}

// Waits until the handler of `signal_number` has counted past `seen`: the signal is the event.
static void wait_signal(volatile sig_atomic_t *count, int seen, int signal_number) {
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, signal_number);
    sigprocmask(SIG_BLOCK, &block, &old);
    while (*count <= seen) sigsuspend(&old);
    sigprocmask(SIG_SETMASK, &old, NULL);
}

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

// IPv4 at `host` (host order).
static Address ipv4_address(uint32_t host, int port) {
    Address address = {0};
    struct sockaddr_in *in = (struct sockaddr_in *)&address.storage;
    in->sin_family = AF_INET;
    in->sin_port = htons((uint16_t)port);
    in->sin_addr.s_addr = htonl(host);
    address.length = sizeof(*in);
    return address;
}

// A loopback address no other program uses, where a holder (hold_port) leaves the test's address
// free: 127.0.73.73.
static Address elsewhere(void) { return ipv4_address(0x7f004949, 0); }

static void set_port(Address *address, int port) {
    if (address->storage.ss_family == AF_INET6) ((struct sockaddr_in6 *)&address->storage)->sin6_port = htons((uint16_t)port);
    else ((struct sockaddr_in *)&address->storage)->sin_port = htons((uint16_t)port);
}

static int port_of(const struct sockaddr_storage *storage) {
    return ntohs(storage->ss_family == AF_INET6 ? ((const struct sockaddr_in6 *)storage)->sin6_port
                                                : ((const struct sockaddr_in *)storage)->sin_port);
}

static int tcp(void) { return socket(ipv6 ? AF_INET6 : AF_INET, SOCK_STREAM, 0); }

static short poll_events(int fd, short events);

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

// A port of `type` that the test owns, its socket at `at` (the port is set) returned to hold it:
// bound with SO_REUSEADDR and not listening, it closes when the test is done with the port.
//
// The port is the system's pick for a wildcard bind (dual-stack on IPv6) with SO_REUSEADDR, which
// for TCP is one no socket on the host has (the pick does not share), for UDP one no socket has
// without SO_REUSEADDR. The holder is bound before the wildcard closes: the wildcard binds of
// other programs, and the ports their connects pick (not one bound by bind), stay off the port.
// At the test's own address (address_of) a TCP connect there is refused and nobody else binds
// there; at elsewhere(), the test's address is free for the test to bind without SO_REUSEADDR.
static int hold_port(int type, Address at, int *port) {
    int one = 1, zero = 0;
    int pick = socket(ipv6 ? AF_INET6 : AF_INET, type, 0);
    CHECK(pick >= 0 && setsockopt(pick, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    if (ipv6) CHECK(setsockopt(pick, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero)) == 0);
    struct sockaddr_storage any = {0};
    socklen_t length = ipv6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
    any.ss_family = ipv6 ? AF_INET6 : AF_INET;
    CHECK(bind(pick, (struct sockaddr *)&any, length) == 0);
    length = sizeof(any);
    CHECK(getsockname(pick, (struct sockaddr *)&any, &length) == 0);
    *port = port_of(&any);
    int holder = socket(at.storage.ss_family, type, 0);
    CHECK(holder >= 0 && setsockopt(holder, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    set_port(&at, *port);
    CHECK(bind(holder, (struct sockaddr *)&at.storage, at.length) == 0);
    close(pick);
    return holder;
}

// A port of `type` at the test's address that refuses what comes, and nobody else may take: the
// holder's. For TCP it does not listen; for UDP it is connected elsewhere, so it takes datagrams
// from there alone.
static int refusing_port(int type, int *holder) {
    int port;
    *holder = hold_port(type, address_of(0), &port);
    if (type == SOCK_DGRAM) {
        // Of the holder's own family: 127.0.0.73 on IPv4, and on IPv6 the loopback's discard port
        // (::1 is IPv6's one loopback address), which sends nothing.
        Address there = ipv6 ? address_of(9) : elsewhere();
        set_port(&there, 9);
        CHECK(connect(*holder, (struct sockaddr *)&there.storage, there.length) == 0);
    }
    return port;
}

static void test_refuse(void) {
    int fd = tcp(), holder;
    Address address = address_of(refusing_port(SOCK_STREAM, &holder));
    CHECK(connect(fd, (struct sockaddr *)&address.storage, address.length) == -1 && errno == ECONNREFUSED);
    close(fd);
    close(holder);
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
    int done; // set (atomically) once every byte is written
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
    __atomic_store_n(&stream->done, 1, __ATOMIC_RELEASE);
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
    // Let the sender meet backpressure first: its socket full, or (with buffers grown to hold it
    // all) every byte written.
    while (!__atomic_load_n(&stream.done, __ATOMIC_ACQUIRE) && (poll_events(client, POLLOUT) & POLLOUT)) sched_yield();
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
    pid_t child = fork_child();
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
    wait_for(accepted, POLLIN);
    int queued = -1;
    CHECK(ioctl(accepted, FIONREAD, &queued) == 0 && queued == 5);
    char buffer[16] = {0};
    CHECK(recv(accepted, buffer, sizeof(buffer), MSG_PEEK) == 5 && !memcmp(buffer, "hello", 5));
    pid_t child = fork_child();
    if (!child) {
        wait_asleep(getppid()); // in its MSG_WAITALL, with "hello" read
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

static volatile sig_atomic_t usr1s;
static void on_usr1(int signal_number) { (void)signal_number, usr1s++; }

// A MSG_WAITALL receive that took some and waits for the rest keeps what it took (tcp_recvmsg
// returns `copied`): when its SO_RCVTIMEO runs out, and when a caught signal ends it. Another
// process's end (a SIGCHLD the process ignores) does not end it: the rest arrives after it.
static void test_waitall_kept(void) {
    int client, accepted, server;
    {
        int port;
        server = listener(4, &port);
        client = connect_to(port);
        accepted = accept(server, NULL, NULL);
    }
    char buffer[16] = {0};
    struct timeval timeout = {.tv_usec = 20000};
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    CHECK(write(client, "hello", 5) == 5);
    wait_for(accepted, POLLIN);
    CHECK(recv(accepted, buffer, 11, MSG_WAITALL) == 5 && !memcmp(buffer, "hello", 5));
    timeout = (struct timeval){0};
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    // A caught signal, without SA_RESTART.
    struct sigaction action = {.sa_handler = on_usr1}, previous;
    sigaction(SIGUSR1, &action, &previous);
    CHECK(write(client, "hello", 5) == 5);
    wait_for(accepted, POLLIN);
    int seen = usr1s;
    pid_t child = fork_child();
    if (!child) {
        wait_asleep(getppid()); // in its MSG_WAITALL, with "hello" read
        CHECK(kill(getppid(), SIGUSR1) == 0);
        _exit(failures ? 1 : 0);
    }
    memset(buffer, 0, sizeof(buffer));
    CHECK(recv(accepted, buffer, 11, MSG_WAITALL) == 5 && !memcmp(buffer, "hello", 5));
    CHECK(usr1s == seen + 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    sigaction(SIGUSR1, &previous, NULL);

    // A child's end while it waits: the first child ends once the parent sleeps in its receive;
    // the second sees it gone (the end of the pipe the first held) and then sends the rest.
    CHECK(write(client, "hello", 5) == 5);
    wait_for(accepted, POLLIN);
    int gone[2];
    CHECK(pipe(gone) == 0);
    pid_t sender = fork_child();
    if (!sender) {
        close(gone[1]);
        char byte;
        while (read(gone[0], &byte, 1) > 0) {}
        wait_asleep(getppid()); // in its MSG_WAITALL still
        CHECK(write(client, " world", 6) == 6);
        _exit(failures ? 1 : 0);
    }
    pid_t ender = fork_child();
    if (!ender) {
        close(gone[0]);
        wait_asleep(getppid()); // in its MSG_WAITALL, with "hello" read
        _exit(0);
    }
    close(gone[0]);
    close(gone[1]);
    memset(buffer, 0, sizeof(buffer));
    CHECK(recv(accepted, buffer, 11, MSG_WAITALL) == 11 && !memcmp(buffer, "hello world", 11));
    CHECK(waitpid(ender, &status, 0) == ender && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(waitpid(sender, &status, 0) == sender && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(client);
    close(accepted);
    close(server);
}

static void test_reset(void) {
    int port, server = listener(4, &port);
    int client = connect_to(port);
    int accepted = accept(server, NULL, NULL);
    CHECK(write(client, "unread", 6) == 6);
    wait_for(accepted, POLLIN);
    close(accepted); // with unread data: a reset
    char buffer[8];
    CHECK(read(client, buffer, sizeof(buffer)) == -1 && errno == ECONNRESET);
    close(client);
    // An orderly close: end of file, and writes end in EPIPE.
    client = connect_to(port);
    accepted = accept(server, NULL, NULL);
    close(accepted);
    CHECK(read(client, buffer, sizeof(buffer)) == 0);
    // The first send may go (the peer answers it with a reset); once the reset came, sends fail.
    int pipe_seen = 0;
    if (send(client, "x", 1, MSG_NOSIGNAL) == -1) pipe_seen = errno == EPIPE || errno == ECONNRESET;
    else {
        wait_for(client, 0);
        pipe_seen = send(client, "x", 1, MSG_NOSIGNAL) == -1 && (errno == EPIPE || errno == ECONNRESET);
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
    CHECK(epoll_wait(ep, out, 4, -1) == 1 && out[0].data.fd == server);
    int accepted = accept4(server, NULL, NULL, SOCK_NONBLOCK);
    CHECK(accepted >= 0);
    char buffer[8];
    CHECK(read(accepted, buffer, sizeof(buffer)) == -1 && errno == EAGAIN);
    event = (struct epoll_event){.events = EPOLLIN | EPOLLRDHUP | EPOLLET, .data.fd = accepted};
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, accepted, &event) == 0);
    // The bytes and the end come as two edges: the child shuts down once the parent read the bytes.
    int ordered[2];
    CHECK(pipe(ordered) == 0);
    pid_t child = fork_child();
    if (!child) {
        close(ordered[1]);
        wait_asleep(getppid()); // in epoll_wait
        CHECK(write(client, "hi", 2) == 2);
        char byte;
        CHECK(read(ordered[0], &byte, 1) == 1);
        wait_asleep(getppid()); // in the next epoll_wait
        shutdown(client, SHUT_WR);
        _exit(failures ? 1 : 0);
    }
    close(ordered[0]);
    CHECK(epoll_wait(ep, out, 4, -1) == 1 && out[0].data.fd == accepted && (out[0].events & EPOLLIN));
    CHECK(read(accepted, buffer, sizeof(buffer)) == 2);
    CHECK(write(ordered[1], "r", 1) == 1);
    close(ordered[1]);
    CHECK(epoll_wait(ep, out, 4, -1) == 1 && (out[0].events & EPOLLRDHUP));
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
    int port, holder = hold_port(SOCK_STREAM, elsewhere(), &port);
    Address address = address_of(port);
    int server = tcp();
    CHECK(bind(server, (struct sockaddr *)&address.storage, address.length) == 0);
    CHECK(listen(server, 4) == 0);
    int other = tcp();
    CHECK(bind(other, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EADDRINUSE);
    close(other);
    close(server);
    // The port is free again once its listener closed.
    other = tcp();
    int one = 1;
    CHECK(setsockopt(other, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    CHECK(bind(other, (struct sockaddr *)&address.storage, address.length) == 0);
    close(other);
    close(holder);
}

static void test_v6only(void) {
    if (!ipv6) return;
    for (int only = 0; only < 2; ++only) {
        // IPv6 alone: a port that nothing takes on 127.0.0.1, where the IPv4 connect is refused.
        int port = 0, holder = only ? hold_port(SOCK_STREAM, ipv4_address(INADDR_LOOPBACK, 0), &port) : -1;
        int server = socket(AF_INET6, SOCK_STREAM, 0);
        CHECK(setsockopt(server, IPPROTO_IPV6, IPV6_V6ONLY, &only, sizeof(only)) == 0);
        struct sockaddr_in6 any = {.sin6_family = AF_INET6, .sin6_addr = in6addr_any, .sin6_port = htons((uint16_t)port)};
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
        if (holder >= 0) close(holder);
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
    pid_t child = fork_child();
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
    wait_for(client, POLLRDHUP); // its FIN came
    char buffer[8];
    CHECK(send(client, "x", 1, 0) == 1);
    wait_for(client, 0); // the reset that answers the byte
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
    wait_for(client, 0); // the reset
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
    wait_for(server, POLLIN); // the first in the accept queue, which it fills
    CHECK(connect(second, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EINPROGRESS);
    CHECK(connect(second, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EALREADY);
    CHECK(poll_events(second, POLLIN | POLLOUT) == 0);
    int accepted = accept(server, NULL, NULL);
    CHECK(accepted >= 0);
    CHECK(wait_for(second, POLLOUT) == POLLOUT);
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
    int fd = tcp(), holder;
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    address = address_of(refusing_port(SOCK_STREAM, &holder));
    result = connect(fd, (struct sockaddr *)&address.storage, address.length);
    CHECK(result == -1 && errno == EINPROGRESS);
    CHECK(wait_for(fd, POLLIN | POLLOUT | POLLRDHUP) == (POLLIN | POLLOUT | POLLRDHUP | POLLHUP | POLLERR));
    CHECK(socket_error(fd) == ECONNREFUSED);
    CHECK(socket_error(fd) == 0);
    CHECK(connect(fd, (struct sockaddr *)&address.storage, address.length) == -1 && errno == ECONNABORTED);
    close(fd);
    close(holder);
}

// A listener's queue: listen(0) takes one connection; the ones beyond wait for room. When the
// listener closes, its accept queue's connections are reset and the waiting ones refused.
static void test_backlog_and_listener_close(void) {
    int port, server = listener(0, &port);
    Address address = address_of(port);
    int first = connect_to(port);
    wait_for(server, POLLIN); // in the accept queue, which it fills
    int waiting = tcp();
    CHECK(fcntl(waiting, F_SETFL, O_NONBLOCK) == 0);
    CHECK(connect(waiting, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EINPROGRESS);
    close(server);
    // The waiting connection asks again (natively a second later), and nobody may listen there by
    // then: the port is held from the listener's close on.
    int holder = tcp(), one = 1;
    CHECK(setsockopt(holder, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    CHECK(bind(holder, (struct sockaddr *)&address.storage, address.length) == 0);
    char buffer[4];
    CHECK(read(first, buffer, sizeof(buffer)) == -1 && errno == ECONNRESET);
    CHECK(wait_for(waiting, POLLOUT) & (POLLERR | POLLHUP));
    CHECK(socket_error(waiting) == ECONNREFUSED);
    close(holder);
    close(first);
    close(waiting);
    // listen again with a bigger backlog lets waiting connections in.
    server = listener(0, &port);
    address = address_of(port);
    first = connect_to(port);
    wait_for(server, POLLIN);
    waiting = tcp();
    CHECK(fcntl(waiting, F_SETFL, O_NONBLOCK) == 0);
    CHECK(connect(waiting, (struct sockaddr *)&address.storage, address.length) == -1 && errno == EINPROGRESS);
    CHECK(listen(server, 8) == 0);
    CHECK(wait_for(waiting, POLLOUT) == POLLOUT);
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
    wait_for(accepted, POLLPRI); // SIGURG comes before the urgent byte shows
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
    wait_for(accepted, POLLIN);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 2 && !memcmp(buffer, "de", 2));
    // Read past by the stream before MSG_OOB: the reader skips it, and it is gone.
    CHECK(send(client, "f", 1, MSG_OOB) == 1);
    CHECK(write(client, "gh", 2) == 2);
    wait_for(accepted, POLLIN); // "gh", after the urgent byte
    CHECK(ioctl(accepted, SIOCATMARK, &mark) == 0 && mark == 1);
    CHECK(read(accepted, buffer, sizeof(buffer)) == 2 && !memcmp(buffer, "gh", 2));
    CHECK(recv(accepted, &byte, 1, MSG_OOB) == -1 && errno == EINVAL);
    // SO_OOBINLINE: the byte stays in the stream, and MSG_OOB is EINVAL.
    int one = 1;
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_OOBINLINE, &one, sizeof(one)) == 0);
    CHECK(send(client, "ij", 2, MSG_OOB) == 2);
    wait_for(accepted, POLLPRI);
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

// A number from /proc/sys (the host's natively, the instance's under vmia), or -1.
static int sysctl_number(const char *path) {
    FILE *file = fopen(path, "r");
    int value = -1;
    if (file) {
        if (fscanf(file, "%d", &value) != 1) value = -1;
        fclose(file);
    }
    CHECK(value > 0);
    return value;
}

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
    // Twice net.core.wmem_max: the host's natively, the instance's under vmia.
    CHECK(option(fd, SOL_SOCKET, SO_SNDBUF) == 2 * sysctl_number("/proc/sys/net/core/wmem_max"));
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
    wait_for(accepted, POLLIN);
    CHECK(ioctl(accepted, FIONREAD, &queued) == 0 && queued == 5);
    CHECK(ioctl(client, TIOCOUTQ, &queued) == 0 && queued == 0);
    char buffer[8];
    CHECK(read(accepted, buffer, sizeof(buffer)) == 5);
    shutdown(client, SHUT_WR);
    wait_for(accepted, POLLRDHUP); // the FIN came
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
    CHECK(wait_for(client, POLLOUT) & POLLOUT);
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
    wait_signal(&ios, 0, SIGIO);
    int seen = ios;
    shutdown(client, SHUT_WR);
    wait_signal(&ios, seen, SIGIO);
    close(client);
    close(accepted);
    close(server);
}

// TIME_WAIT: the side that closed first holds its port; a bind of it with SO_REUSEADDR on both
// gets it, without it EADDRINUSE. The side that closed second, and a reset, hold nothing. The
// ports are the test's own (hold_port), bound by bind: nobody else may have them when they are free.
static int tcp_state(int fd) {
    struct tcp_info info;
    socklen_t size = sizeof(info);
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &size) == 0);
    return info.tcpi_state;
}

// Whether the kernel has a connection of local port `port` in TIME_WAIT (/proc/net/tcp).
static int in_time_wait(int port) {
    FILE *file = fopen(ipv6 ? "/proc/net/tcp6" : "/proc/net/tcp", "re");
    CHECK(file != NULL);
    if (!file) return 1;
    char line[512];
    int found = 0;
    while (!found && fgets(line, sizeof(line), file)) {
        unsigned local, state;
        found = sscanf(line, " %*u: %*[0-9A-Fa-f]:%x %*[0-9A-Fa-f]:%*x %x", &local, &state) == 2 &&
                local == (unsigned)port && state == TCP_TIME_WAIT;
    }
    fclose(file);
    return found;
}

static void test_time_wait(void) {
    int one = 1, server_port, client_port;
    int server_holder = hold_port(SOCK_STREAM, elsewhere(), &server_port);
    int client_holder = hold_port(SOCK_STREAM, elsewhere(), &client_port);
    Address address = address_of(server_port), name = address_of(client_port);
    int server = tcp();
    CHECK(bind(server, (struct sockaddr *)&address.storage, address.length) == 0);
    CHECK(listen(server, 4) == 0);
    int client = tcp();
    CHECK(setsockopt(client, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    CHECK(bind(client, (struct sockaddr *)&name.storage, name.length) == 0);
    CHECK(connect(client, (struct sockaddr *)&address.storage, address.length) == 0);
    int accepted = accept(server, NULL, NULL);
    close(client); // first: TIME_WAIT once the other side's FIN comes
    wait_for(accepted, POLLRDHUP);
    close(accepted);
    int again = tcp();
    int refused = bind(again, (struct sockaddr *)&name.storage, name.length) == -1 && errno == EADDRINUSE;
    // Linux keeps at most net.ipv4.tcp_max_tw_buckets connections in TIME_WAIT, every program's
    // together, and closes the next at once: then there is none here to hold the port.
    if (!refused && native && !in_time_wait(client_port))
        printf("%s time-wait: skipped its EADDRINUSE: this host kept no TIME_WAIT\n", ipv6 ? "tcp6" : "tcp");
    else CHECK(refused);
    close(again);
    again = tcp();
    CHECK(setsockopt(again, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);
    CHECK(bind(again, (struct sockaddr *)&name.storage, name.length) == 0);
    close(again);
    close(client_holder);
    // The connection on the listener's port closed second, and the listener is gone: the port is
    // free at once, once the last acknowledgement came (LAST_ACK, then CLOSE).
    client = connect_to(server_port);
    accepted = accept(server, NULL, NULL);
    close(server);
    shutdown(client, SHUT_WR);
    wait_for(accepted, POLLRDHUP);
    shutdown(accepted, SHUT_WR);
    char byte;
    CHECK(read(client, &byte, 1) == 0); // its FIN came, and the client acknowledges it
    while (tcp_state(accepted) != TCP_CLOSE) sched_yield();
    close(accepted);
    close(client);
    again = tcp();
    CHECK(bind(again, (struct sockaddr *)&address.storage, address.length) == 0);
    close(again);
    close(server_holder);
    // A reset leaves no TIME_WAIT.
    int port;
    server = listener(4, &port);
    address = address_of(port);
    client_holder = hold_port(SOCK_STREAM, elsewhere(), &client_port);
    name = address_of(client_port);
    client = tcp();
    CHECK(bind(client, (struct sockaddr *)&name.storage, name.length) == 0);
    CHECK(connect(client, (struct sockaddr *)&address.storage, address.length) == 0);
    accepted = accept(server, NULL, NULL);
    struct linger linger = {1, 0};
    CHECK(setsockopt(client, SOL_SOCKET, SO_LINGER, &linger, sizeof(linger)) == 0);
    close(client);
    close(accepted);
    again = tcp();
    CHECK(bind(again, (struct sockaddr *)&name.storage, name.length) == 0);
    close(again);
    close(client_holder);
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
    wait_for(accepted, POLLIN);
    CHECK(recv(accepted, buffer, 2, MSG_PEEK) == 2 && !memcmp(buffer, "ab", 2));
    CHECK(recv(accepted, buffer, 2, MSG_TRUNC) == 2);
    CHECK(recv(accepted, buffer, 2, 0) == 2 && !memcmp(buffer, "cd", 2));
    int low = 4;
    CHECK(setsockopt(accepted, SOL_SOCKET, SO_RCVLOWAT, &low, sizeof(low)) == 0);
    CHECK(!(poll_events(accepted, POLLIN) & POLLIN));
    CHECK(write(client, "gh", 2) == 2);
    CHECK(wait_for(accepted, POLLIN) & POLLIN); // ready only at SO_RCVLOWAT's 4 bytes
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

// Waits until `fd` has a datagram: whether it has (not an error instead).
static int readable(int fd) { return (wait_for(fd, POLLIN) & POLLIN) != 0; }

// Datagrams keep their boundaries: two sends are two receives; a short buffer takes the start and
// the rest goes (MSG_TRUNC in msg_flags; the flag on recv returns the whole length); a peek leaves
// it; an empty datagram is one. The source is the sender's name, which the send gave it.
static void test_udp_datagrams(void) {
    int port, receiver = udp_bound(&port);
    int sender = udp();
    CHECK(send_to(sender, "abc", 3, port) == 3);
    CHECK(send_to(sender, "defgh", 5, port) == 5);
    CHECK(readable(receiver));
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
    CHECK(readable(receiver));
    struct iovec vector = {buffer, 4};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    CHECK(recvmsg(receiver, &message, 0) == 4 && (message.msg_flags & MSG_TRUNC) && !memcmp(buffer, "0123", 4));
    CHECK(recv(receiver, buffer, 2, MSG_TRUNC) == 4 && !memcmp(buffer, "ne", 2));
    // Empty.
    CHECK(send_to(sender, "", 0, port) == 0);
    CHECK(readable(receiver));
    CHECK(recv(receiver, buffer, sizeof(buffer), 0) == 0);
    CHECK(recv(receiver, buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(ioctl(sender, TIOCOUTQ, &queued) == 0 && queued == 0);
    CHECK(poll_events(sender, POLLIN | POLLOUT) == POLLOUT);
    // The largest datagram, and one byte more.
    static char large[65536];
    size_t most = ipv6 ? 65527 : 65507;
    CHECK(send_to(sender, large, most, port) == (ssize_t)most);
    CHECK(send_to(sender, large, most + 1, port) == -1 && errno == EMSGSIZE);
    CHECK(readable(receiver));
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
    CHECK(readable(a));
    CHECK(recv(a, buffer, sizeof(buffer), 0) == 6 && !memcmp(buffer, "from b", 6));
    CHECK(recv(a, buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(send(a, "to b", 4, 0) == 4);
    CHECK(send_to(a, "to c", 4, port_c) == 4);
    CHECK(readable(b) && recv(b, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "to b", 4));
    CHECK(readable(c) && recv(c, buffer, sizeof(buffer), 0) == 4 && !memcmp(buffer, "to c", 4));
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
    CHECK(readable(c));
    CHECK(recvfrom(c, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 5);
    CHECK(port_of(&from) == port_of(&name));
    close(a);
    close(b);
    close(c);
}

// A connected socket's datagram that no socket takes: the send succeeds and the next call reports
// ECONNREFUSED once (send, recv or SO_ERROR); an unconnected one hears nothing.
// The refusal comes back as an ICMP message: each check waits for the error it brings (POLLERR).
static void test_udp_refused(void) {
    int holder, port = refusing_port(SOCK_DGRAM, &holder);
    int fd = udp();
    Address address = address_of(port);
    CHECK(connect(fd, (struct sockaddr *)&address.storage, address.length) == 0);
    CHECK(send(fd, "x", 1, 0) == 1);
    CHECK(wait_for(fd, 0) & POLLERR);
    CHECK(send(fd, "x", 1, 0) == -1 && errno == ECONNREFUSED);
    CHECK(send(fd, "x", 1, 0) == 1);
    char byte;
    CHECK(wait_for(fd, 0) & POLLERR);
    CHECK(poll_events(fd, POLLIN | POLLOUT) & POLLERR);
    CHECK(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == ECONNREFUSED);
    CHECK(send(fd, "x", 1, 0) == 1);
    CHECK(wait_for(fd, 0) & POLLERR);
    CHECK(socket_error(fd) == ECONNREFUSED);
    CHECK(socket_error(fd) == 0);
    CHECK(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(fd);
    fd = udp();
    for (int attempt = 0; attempt < 3; ++attempt) CHECK(send_to(fd, "x", 1, port) == 1);
    CHECK(socket_error(fd) == 0);
    close(fd);
    close(holder);
}

// SO_RCVBUF bounds what waits to be read: datagrams beyond it are dropped, the sends succeed.
static void test_udp_receive_buffer(void) {
    int fd = udp();
    // net.core.rmem_default and wmem_default: the host's natively (212992 unless it was tuned, as
    // some CI machines are), the instance's under vmia.
    CHECK(option(fd, SOL_SOCKET, SO_RCVBUF) == sysctl_number("/proc/sys/net/core/rmem_default"));
    CHECK(option(fd, SOL_SOCKET, SO_SNDBUF) == sysctl_number("/proc/sys/net/core/wmem_default"));
    close(fd);
    int port, receiver = udp_bound(&port);
    int value = 4096;
    CHECK(setsockopt(receiver, SOL_SOCKET, SO_RCVBUF, &value, sizeof(value)) == 0);
    CHECK(option(receiver, SOL_SOCKET, SO_RCVBUF) == 8192);
    int sender = udp();
    char buffer[1000] = {0};
    int sent = 0, got = 0;
    // Every datagram taken or dropped before the count: loopback delivers each on the CPU that sent
    // it, in order (no RPS on lo), so from one CPU a datagram to `marker` after the 100 shows that.
    int marker_port, marker = udp_bound(&marker_port);
    cpu_set_t old, one;
    CHECK(sched_getaffinity(0, sizeof(old), &old) == 0);
    CPU_ZERO(&one);
    CPU_SET(sched_getcpu(), &one);
    CHECK(sched_setaffinity(0, sizeof(one), &one) == 0);
    for (int index = 0; index < 100; ++index) sent += send_to(sender, buffer, sizeof(buffer), port) == sizeof(buffer);
    CHECK(send_to(sender, "m", 1, marker_port) == 1);
    CHECK(sched_setaffinity(0, sizeof(old), &old) == 0);
    CHECK(readable(marker));
    close(marker);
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
    CHECK(readable(receiver) && recv(receiver, buffer, sizeof(buffer), 0) == 2);
    struct sockaddr_storage name;
    length = sizeof(name);
    CHECK(getsockname(sender, (struct sockaddr *)&name, &length) == 0 && port_of(&name) != 0);
    if (!ipv6) {
        struct sockaddr_in other = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                                    .sin_addr.s_addr = htonl(0x7f000002)};
        CHECK(sendto(sender, "two", 3, 0, (struct sockaddr *)&other, sizeof(other)) == 3);
        struct sockaddr_in from;
        socklen_t from_length = sizeof(from);
        CHECK(readable(receiver));
        CHECK(recvfrom(receiver, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 3);
        CHECK(from.sin_addr.s_addr == htonl(0x7f000001)); // the route's source: 127.0.0.1
        int bound = udp();
        struct sockaddr_in five = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000005)};
        CHECK(bind(bound, (struct sockaddr *)&five, sizeof(five)) == 0);
        CHECK(send_to(bound, "five", 4, port) == 4);
        from_length = sizeof(from);
        CHECK(readable(receiver));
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
    int ordered[2];
    CHECK(pipe(ordered) == 0);
    pid_t child = fork_child();
    if (!child) {
        close(ordered[1]);
        int sender = udp();
        wait_asleep(getppid()); // in recv
        CHECK(send_to(sender, "one", 3, port) == 3);
        char byte;
        CHECK(read(ordered[0], &byte, 1) == 1); // it has the first
        wait_asleep(getppid()); // in epoll_wait
        CHECK(send_to(sender, "two", 3, port) == 3);
        _exit(failures ? 1 : 0);
    }
    close(ordered[0]);
    char buffer[8];
    CHECK(recv(receiver, buffer, sizeof(buffer), 0) == 3 && !memcmp(buffer, "one", 3));
    CHECK(write(ordered[1], "r", 1) == 1);
    close(ordered[1]);
    CHECK(epoll_wait(ep, out, 2, -1) == 1 && (out[0].events & EPOLLIN));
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
    CHECK(readable(receiver) && recv(receiver, &byte, 1, 0) == 1 && byte == 'b');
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
    {"waitall-kept", test_waitall_kept},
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
// ---- Through a snapshot ---------------------------------------------------------------------------

enum { HOLD_BYTES = 300000 }; // more than a transport message holds, less than the peers' buffers

static unsigned char hold_byte(size_t at) { return (unsigned char)(at * 7 + (at >> 8)); }

static void hold_send(int fd) {
    static unsigned char bytes[HOLD_BYTES];
    for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = hold_byte(i);
    CHECK(send(fd, bytes, sizeof(bytes), 0) == (ssize_t)sizeof(bytes));
}

static void hold_receive(int fd) {
    static unsigned char bytes[HOLD_BYTES];
    CHECK(recv(fd, bytes, sizeof(bytes), MSG_WAITALL) == (ssize_t)sizeof(bytes));
    size_t wrong = 0;
    for (size_t i = 0; i < sizeof(bytes); ++i) wrong += bytes[i] != hold_byte(i);
    CHECK(wrong == 0);
}

static int says(int fd, const char *want) {
    char got[64] = "";
    size_t size = strlen(want);
    return recv(fd, got, size, MSG_WAITALL) == (ssize_t)size && !memcmp(got, want, size);
}

// Another process's `fd` closes when the word is given; it waits for that in read.
static void held(const int word[2]) {
    char byte;
    close(word[1]);
    CHECK(read(word[0], &byte, 1) == 0);
}

static int hold(unsigned seconds) {
    int word[2], port, small_port, server_port, plain_port;
    CHECK(pipe(word) == 0);
    int listening = listener(8, &port), small = listener(0, &small_port), serving = listener(4, &server_port);

    // Both processes hold both ends of this one.
    int shared_client = connect_to(port), shared_server = accept(listening, NULL, NULL);
    CHECK(shared_client >= 0 && shared_server >= 0);
    // One end in each: much unread both ways.
    int far = connect_to(port), near = accept(listening, NULL, NULL);
    // The client has said its last word.
    int half = connect_to(port), half_server = accept(listening, NULL, NULL);
    CHECK(send(half, "last words", 10, 0) == 10 && shutdown(half, SHUT_WR) == 0);
    // The client is gone, what it wrote is not read.
    int gone = connect_to(port), gone_server = accept(listening, NULL, NULL);
    CHECK(send(gone, "left behind", 11, 0) == 11 && close(gone) == 0);
    // Reset, and nobody asked yet.
    int broken = connect_to(port), broken_server = accept(listening, NULL, NULL);
    struct linger at_once = {1, 0};
    CHECK(setsockopt(broken, SOL_SOCKET, SO_LINGER, &at_once, sizeof(at_once)) == 0 && close(broken) == 0);

    // A process that waits in accept, and serves what it gets.
    pid_t server = fork_child();
    if (!server) {
        close(word[0]), close(word[1]), close(listening), close(small);
        int client = accept(serving, NULL, NULL);
        CHECK(client >= 0 && says(client, "who is there") && send(client, "a server", 8, 0) == 8);
        CHECK(says(client, "") && recv(client, word, 1, 0) == 0);
        _exit(failures != 0);
    }
    pid_t child = fork_child();
    if (!child) {
        close(listening), close(small), close(serving), close(near), close(half_server), close(gone_server),
            close(broken_server);
        hold_send(far);
        held(word);
        hold_receive(far);
        CHECK(send(far, "read it all", 11, 0) == 11);
        names_match(shared_client, shared_server);
        CHECK(send(shared_client, "from the child", 14, 0) == 14);
        CHECK(says(half, "heard you"));
        char byte;
        CHECK(recv(half, &byte, 1, 0) == 0);
        _exit(failures != 0);
    }
    close(word[0]), close(far), close(half);
    hold_send(near);

    // Connected, not accepted; with bytes that came before the accept.
    int early = connect_to(port);
    CHECK(send(early, "early", 5, 0) == 5);
    // A backlog of 0 takes one connection; the next one waits for room.
    int first = connect_to(small_port), second = tcp();
    Address small_address = address_of(small_port);
    CHECK(fcntl(second, F_SETFL, O_NONBLOCK) == 0);
    CHECK(connect(second, (struct sockaddr *)&small_address.storage, small_address.length) == -1 && errno == EINPROGRESS);
    CHECK(poll_events(second, POLLOUT) == 0);
    // Bound and no more, and not even bound; with options.
    int plain = tcp(), fresh = tcp(), one = 1;
    Address plain_address = address_of(0);
    CHECK(bind(plain, (struct sockaddr *)&plain_address.storage, plain_address.length) == 0);
    socklen_t length = sizeof(plain_address.storage);
    CHECK(getsockname(plain, (struct sockaddr *)&plain_address.storage, &length) == 0);
    plain_port = port_of(&plain_address.storage);
    CHECK(setsockopt(near, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0);
    CHECK(setsockopt(fresh, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one)) == 0);
    struct timeval patience = {.tv_sec = 7};
    CHECK(setsockopt(near, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience)) == 0);
    int alias = dup(near), poller = epoll_create1(0);
    CHECK(epoll_ctl(poller, EPOLL_CTL_ADD, small, &(struct epoll_event){.events = EPOLLIN | EPOLLET, .data.fd = small}) == 0);
    struct epoll_event event = {0};
    CHECK(epoll_wait(poller, &event, 1, -1) == 1 && epoll_wait(poller, &event, 1, 0) == 0);
    wait_asleep(server), wait_asleep(child);

    printf("ready\n");
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_sec += seconds;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) == EINTR) continue;

    // The names are taken as they were, and no others.
    int other = tcp();
    Address taken = address_of(port);
    CHECK(bind(other, (struct sockaddr *)&taken.storage, taken.length) == -1 && errno == EADDRINUSE);
    CHECK(bind(other, (struct sockaddr *)&plain_address.storage, plain_address.length) == -1 && errno == EADDRINUSE);
    CHECK(close(other) == 0);
    printf("names kept\n");

    CHECK(option(near, IPPROTO_TCP, TCP_NODELAY) == 1 && option(fresh, SOL_SOCKET, SO_KEEPALIVE) == 1);
    CHECK(option(listening, SOL_SOCKET, SO_ACCEPTCONN) == 1 && option(plain, SOL_SOCKET, SO_ACCEPTCONN) == 0);
    memset(&patience, 0, sizeof(patience));
    length = sizeof(patience);
    CHECK(getsockopt(alias, SOL_SOCKET, SO_RCVTIMEO, &patience, &length) == 0 && patience.tv_sec == 7);
    CHECK(tcp_state(near) == TCP_ESTABLISHED && tcp_state(half_server) == TCP_CLOSE_WAIT && tcp_state(plain) == TCP_CLOSE);
    printf("options kept\n");

    close(word[1]); // the child goes on
    hold_receive(near);
    CHECK(says(alias, "read it all"));
    printf("unread bytes kept\n");
    CHECK(says(shared_server, "from the child"));
    CHECK(says(half_server, "last words") && recv(half_server, word, 1, 0) == 0);
    CHECK(send(half_server, "heard you", 9, 0) == 9 && close(half_server) == 0);
    CHECK(says(gone_server, "left behind") && recv(gone_server, word, 1, 0) == 0);
    CHECK(recv(broken_server, word, 1, 0) == -1 && errno == ECONNRESET && recv(broken_server, word, 1, 0) == 0);
    printf("connections kept\n");

    int accepted = accept(listening, NULL, NULL);
    CHECK(accepted >= 0 && says(accepted, "early"));
    names_match(early, accepted);
    CHECK(close(early) == 0 && recv(accepted, word, 1, 0) == 0);
    int first_server = accept(small, NULL, NULL);
    names_match(first, first_server);
    CHECK((wait_for(second, POLLOUT) & (POLLOUT | POLLERR | POLLHUP)) == POLLOUT && socket_error(second) == 0);
    CHECK(epoll_wait(poller, &event, 1, -1) == 1 && event.data.fd == small);
    int second_server = accept(small, NULL, NULL);
    names_match(second, second_server);
    printf("accept queues kept\n");

    // New connections, to the old listeners and to one made of the socket that was only bound.
    int client = connect_to(server_port);
    CHECK(send(client, "who is there", 12, 0) == 12 && says(client, "a server") && close(client) == 0);
    CHECK(listen(plain, 1) == 0);
    Address plain_at = address_of(plain_port);
    CHECK(connect(fresh, (struct sockaddr *)&plain_at.storage, plain_at.length) == 0);
    int plain_server = accept(plain, NULL, NULL);
    names_match(fresh, plain_server);
    CHECK(send(fresh, "x", 1, 0) == 1 && says(plain_server, "x"));
    CHECK(close(listening) == 0);
    other = tcp();
    CHECK(connect(other, (struct sockaddr *)&taken.storage, taken.length) == -1 && errno == ECONNREFUSED);
    printf("listeners serve\n");

    int status = -1;
    CHECK(waitpid(server, &status, 0) == server && status == 0);
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    printf(failures ? "%d failures\n" : "done\n", failures);
    return failures != 0;
}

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
    native = argc > 2 && !strcmp(argv[1], "all") && !strcmp(argv[2], "native");
    if (argc > 1 && !strcmp(argv[1], "all")) return all(NULL);
    if (argc > 2 && !strcmp(argv[1], "only")) return all(argv[2]);
    if (argc > 2 && !strcmp(argv[1], "hold")) return hold((unsigned)strtoul(argv[2], NULL, 10));
    if (argc > 2 && !strcmp(argv[1], "bulk")) return bulk((size_t)strtoul(argv[2], NULL, 10));
    if (argc > 2 && !strcmp(argv[1], "pingpong")) return pingpong((unsigned)strtoul(argv[2], NULL, 10));
    fprintf(stderr, "usage: inet_local all | only TEST | hold SECONDS | bulk MB | pingpong N\n");
    return 2;
}
