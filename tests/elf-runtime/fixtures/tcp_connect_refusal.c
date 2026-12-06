#define _GNU_SOURCE
#ifdef NDEBUG
#error "This fixture requires assertions"
#endif
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum Consumer { SOCKET_ERROR, READ, PEEK, CONNECT };

static int socket_error(int fd) {
    int error = -1;
    socklen_t length = sizeof(error);
    assert(getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && length == sizeof(error));
    return error;
}

static void check_refusal(const struct sockaddr_in *target, enum Consumer consumer) {
    socklen_t length = sizeof(*target);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    assert(fd >= 0);
    int alias = dup(fd);
    assert(alias >= 0);
    assert(connect(fd, (const struct sockaddr *)target, length) == -1 && errno == EINPROGRESS);

    struct pollfd poller = {.fd = alias};
    assert(poll(&poller, 1, 1500) == 1);
    assert(poller.revents == (POLLERR | POLLHUP));
    int ep = epoll_create1(EPOLL_CLOEXEC);
    assert(ep >= 0);
    struct epoll_event interest = {.events = EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLET, .data.u64 = 42};
    assert(epoll_ctl(ep, EPOLL_CTL_ADD, alias, &interest) == 0);
    struct epoll_event ready;
    assert(epoll_wait(ep, &ready, 1, 1000) == 1 && ready.data.u64 == 42);
    assert(ready.events == (EPOLLIN | EPOLLOUT | EPOLLRDHUP | EPOLLERR | EPOLLHUP));
    assert(epoll_wait(ep, &ready, 1, 0) == 0);
    assert(listen(fd, 1) == -1 && errno == EINVAL);

    char byte = 42;
    switch (consumer) {
    case SOCKET_ERROR: assert(socket_error(alias) == ECONNREFUSED); break;
    case READ: assert(read(alias, &byte, 1) == -1 && errno == ECONNREFUSED); break;
    case PEEK: assert(recv(alias, &byte, 1, MSG_PEEK) == -1 && errno == ECONNREFUSED); break;
    case CONNECT:
        assert(connect(alias, (const struct sockaddr *)target, length) == -1 && errno == ECONNREFUSED);
        assert(read(fd, &byte, 1) == -1 && errno == ENOTCONN);
        break;
    }
    assert(byte == 42 && socket_error(fd) == 0);

    if (consumer != CONNECT) {
        assert(poll(&poller, 1, 0) == 1 && poller.revents == POLLHUP);
        assert(read(fd, &byte, 1) == 0 && recv(fd, &byte, 1, MSG_PEEK) == 0);
        assert(send(fd, &byte, 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
        assert(connect(fd, (const struct sockaddr *)target, length) == -1 && errno == ECONNABORTED);
        assert(recv(alias, &byte, 1, 0) == -1 && errno == ENOTCONN);
    }

    assert(connect(fd, (const struct sockaddr *)target, length) == -1 && errno == EINPROGRESS);
    assert(poll(&poller, 1, 1500) == 1 && (poller.revents & POLLERR));
    assert(socket_error(alias) == ECONNREFUSED && socket_error(fd) == 0);
    assert(close(ep) == 0 && close(alias) == 0 && close(fd) == 0);
}

static int reserve_port(struct sockaddr_in *target) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(bind(fd, (const struct sockaddr *)target, sizeof(*target)) == 0);
    socklen_t length = sizeof(*target);
    assert(getsockname(fd, (struct sockaddr *)target, &length) == 0 && target->sin_port);
    return fd;
}

static int integer_option(int fd, int level, int option) {
    int value = -1;
    socklen_t length = sizeof(value);
    assert(getsockopt(fd, level, option, &value, &length) == 0 && length == sizeof(value));
    return value;
}

static void check_released_binding(int nonblocking) {
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int receiver = reserve_port(&target);
    struct sockaddr_in source = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int client = reserve_port(&source);
    int alias = dup(client);
    assert(alias >= 0);
    int enabled = 1, buffer = 32768;
    assert(setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) == 0);
    assert(setsockopt(client, SOL_SOCKET, SO_KEEPALIVE, &enabled, sizeof(enabled)) == 0);
    assert(setsockopt(client, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)) == 0);
    assert(setsockopt(client, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer)) == 0);
    int tx = integer_option(client, SOL_SOCKET, SO_SNDBUF);
    int rx = integer_option(client, SOL_SOCKET, SO_RCVBUF);
    if (nonblocking) {
        assert(fcntl(alias, F_SETFL, O_NONBLOCK) == 0);
        assert(connect(client, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == EINPROGRESS);
        struct pollfd poller = {.fd = client};
        assert(poll(&poller, 1, 1500) == 1 && (poller.revents & POLLERR));
        assert(socket_error(client) == ECONNREFUSED);
        assert(connect(alias, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == ECONNABORTED);
        assert(fcntl(client, F_GETFL) & O_NONBLOCK);
        assert(fcntl(alias, F_SETFL, 0) == 0);
    } else {
        assert(connect(client, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == ECONNREFUSED);
    }

    struct sockaddr_in reported;
    socklen_t length = sizeof(reported);
    assert(getsockname(alias, (struct sockaddr *)&reported, &length) == 0);
    assert(reported.sin_addr.s_addr == source.sin_addr.s_addr && reported.sin_port == source.sin_port);
    assert(socket_error(client) == 0);
    assert(integer_option(alias, IPPROTO_TCP, TCP_NODELAY) == 1);
    assert(integer_option(alias, SOL_SOCKET, SO_KEEPALIVE) == 1);
    assert(integer_option(alias, SOL_SOCKET, SO_SNDBUF) == tx);
    assert(integer_option(alias, SOL_SOCKET, SO_RCVBUF) == rx);
    char byte;
    assert(recv(alias, &byte, 1, MSG_DONTWAIT) == -1 && errno == ENOTCONN);
    int rebound = reserve_port(&source);
    assert(listen(receiver, 1) == 0);
    assert(connect(alias, (const struct sockaddr *)&target, sizeof(target)) == 0);
    assert(getsockname(client, (struct sockaddr *)&reported, &length) == 0);
    assert(reported.sin_port && reported.sin_port != source.sin_port);
    int accepted = accept(receiver, NULL, NULL);
    assert(accepted >= 0 && write(accepted, "r", 1) == 1);
    assert(read(client, &byte, 1) == 1 && byte == 'r');
    assert(close(accepted) == 0 && close(rebound) == 0 && close(alias) == 0 && close(client) == 0);
    assert(close(receiver) == 0);
}

static void check_reservation_lifecycle(void) {
    int ready[2], proceed[2];
    assert(pipe(ready) == 0 && pipe(proceed) == 0);
    pid_t child = fork();
    assert(child >= 0);
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    if (!child) {
        assert(close(ready[0]) == 0 && close(proceed[1]) == 0);
        int reservation = reserve_port(&target);
        int alias = dup(reservation);
        assert(alias >= 0 && close(reservation) == 0);
        assert(write(ready[1], &target, sizeof(target)) == sizeof(target));
        char command;
        assert(read(proceed[0], &command, 1) == 1 && command == 'l');
        // Reuse the port after the last alias closes. A stale reservation must
        // neither survive its generation nor shadow a later listener.
        assert(close(alias) == 0);
        int listener = reserve_port(&target);
        assert(listen(listener, 1) == 0 && write(ready[1], "l", 1) == 1);
        int peer = accept(listener, NULL, NULL);
        assert(peer >= 0 && write(peer, "a", 1) == 1);
        assert(close(peer) == 0 && close(listener) == 0);
        _exit(0);
    }
    assert(close(ready[1]) == 0 && close(proceed[0]) == 0);
    assert(read(ready[0], &target, sizeof(target)) == sizeof(target) && target.sin_port);
    check_refusal(&target, SOCKET_ERROR);
    assert(write(proceed[1], "l", 1) == 1);
    char byte;
    assert(read(ready[0], &byte, 1) == 1 && byte == 'l');
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0 && connect(fd, (const struct sockaddr *)&target, sizeof(target)) == 0);
    assert(read(fd, &byte, 1) == 1 && byte == 'a');
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(close(fd) == 0 && close(ready[0]) == 0 && close(proceed[1]) == 0);
    puts("TCP binding lifetime follows the open description across processes and releases the port for listen");
}

static void check_inherited_binding(void) {
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in source = target;
    int server = reserve_port(&target);
    int client = reserve_port(&source);
    int ready[2], proceed[2];
    assert(pipe(ready) == 0 && pipe(proceed) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(server) == 0 && close(ready[0]) == 0 && close(proceed[1]) == 0);
        struct sockaddr_in before;
        socklen_t length = sizeof(before);
        assert(getsockname(client, (struct sockaddr *)&before, &length) == 0 && before.sin_port == source.sin_port);
        assert(write(ready[1], "r", 1) == 1);
        char command;
        assert(read(proceed[0], &command, 1) == 1 && command == 'c');
        assert(connect(client, (const struct sockaddr *)&target, sizeof(target)) == 0);
        assert(write(client, "s", 1) == 1);
        assert(close(client) == 0);
        _exit(0);
    }
    assert(close(ready[1]) == 0 && close(proceed[0]) == 0);
    char byte;
    assert(read(ready[0], &byte, 1) == 1 && byte == 'r');
    assert(connect(client, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == ECONNREFUSED);
    assert(socket_error(client) == 0);
    struct sockaddr_in last;
    socklen_t length = sizeof(last);
    assert(getsockname(client, (struct sockaddr *)&last, &length) == 0 && last.sin_port == source.sin_port);
    int rebound = reserve_port(&source);
    assert(listen(server, 1) == 0 && write(proceed[1], "c", 1) == 1);
    struct sockaddr_in peer;
    length = sizeof(peer);
    int accepted = accept(server, (struct sockaddr *)&peer, &length);
    assert(accepted >= 0 && peer.sin_port && peer.sin_port != source.sin_port);
    assert(read(accepted, &byte, 1) == 1 && byte == 's');
    assert(getsockname(client, (struct sockaddr *)&last, &length) == 0 && last.sin_port == peer.sin_port);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(close(accepted) == 0 && close(rebound) == 0 && close(client) == 0 && close(server) == 0);
    assert(close(ready[0]) == 0 && close(proceed[1]) == 0);
    puts("TCP refusal releases an inherited bind while the shared description can still connect");
}

static void check_fork_before_bind(void) {
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int ready[2], proceed[2];
    assert(listener >= 0 && pipe(ready) == 0 && pipe(proceed) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(ready[0]) == 0 && close(proceed[1]) == 0);
        assert(bind(listener, (const struct sockaddr *)&target, sizeof(target)) == 0);
        socklen_t length = sizeof(target);
        int enabled = 1;
        assert(getsockname(listener, (struct sockaddr *)&target, &length) == 0 && target.sin_port);
        assert(setsockopt(listener, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) == 0);
        assert(write(ready[1], &target, sizeof(target)) == sizeof(target));
        char command;
        assert(read(proceed[0], &command, 1) == 1 && command == 'l');
        assert(listen(listener, 1) == 0 && write(ready[1], "l", 1) == 1);
        assert(close(listener) == 0);
        _exit(0);
    }
    assert(close(ready[1]) == 0 && close(proceed[0]) == 0);
    assert(read(ready[0], &target, sizeof(target)) == sizeof(target) && target.sin_port);
    struct sockaddr_in local;
    socklen_t length = sizeof(local);
    assert(getsockname(listener, (struct sockaddr *)&local, &length) == 0 && local.sin_port == target.sin_port);
    assert(integer_option(listener, IPPROTO_TCP, TCP_NODELAY) == 1);
    int queue = epoll_create1(0);
    struct epoll_event ready_event = {.events = EPOLLIN, .data.u64 = 7};
    assert(queue >= 0 && epoll_ctl(queue, EPOLL_CTL_ADD, listener, &ready_event) == 0);
    assert(write(proceed[1], "l", 1) == 1);
    char command;
    assert(read(ready[0], &command, 1) == 1 && command == 'l');
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    int peer = socket(AF_INET, SOCK_STREAM, 0);
    assert(peer >= 0 && connect(peer, (const struct sockaddr *)&target, sizeof(target)) == 0);
    assert(epoll_wait(queue, &ready_event, 1, 1500) == 1 &&
           (ready_event.events & EPOLLIN) && ready_event.data.u64 == 7);
    int accepted = accept(listener, NULL, NULL);
    assert(accepted >= 0 && write(accepted, "a", 1) == 1 && read(peer, &command, 1) == 1 && command == 'a');
    assert(close(accepted) == 0 && close(peer) == 0 && close(listener) == 0 && close(queue) == 0);
    assert(close(ready[0]) == 0 && close(proceed[1]) == 0);
}

static void check_last_holder_death(int signal) {
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int reservation = reserve_port(&target);
    int ready[2], proceed[2];
    assert(pipe(ready) == 0 && pipe(proceed) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(ready[0]) == 0 && close(proceed[1]) == 0 && write(ready[1], "r", 1) == 1);
        char command;
        assert(read(proceed[0], &command, 1) == 1 && command == 'q');
        _exit(0); // Leave the reservation open until worker teardown.
    }
    assert(close(ready[1]) == 0 && close(proceed[0]) == 0 && close(reservation) == 0);
    char command;
    assert(read(ready[0], &command, 1) == 1 && command == 'r');
    int probe = socket(AF_INET, SOCK_STREAM, 0);
    assert(probe >= 0 && bind(probe, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == EADDRINUSE);
    if (signal) assert(kill(child, signal) == 0);
    else assert(write(proceed[1], "q", 1) == 1);
    int status;
    assert(waitpid(child, &status, 0) == child);
    if (signal) assert(WIFSIGNALED(status) && WTERMSIG(status) == signal);
    else assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(bind(probe, (const struct sockaddr *)&target, sizeof(target)) == 0);
    assert(close(probe) == 0 && close(ready[0]) == 0 && close(proceed[1]) == 0);
}

static void check_disconnect_refusal(int consumed, int read_error) {
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in source = target;
    int server = reserve_port(&target), client = reserve_port(&source);
    int alias = dup(client);
    assert(alias >= 0 && fcntl(alias, F_SETFL, O_NONBLOCK) == 0);
    assert(connect(client, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == EINPROGRESS);
    struct pollfd poller = {.fd = client, .events = POLLIN | POLLOUT | POLLRDHUP};
    assert(poll(&poller, 1, 1500) == 1 && (poller.revents & POLLERR));
    if (consumed) assert(socket_error(client) == ECONNREFUSED);

    struct sockaddr unspecified = {.sa_family = AF_UNSPEC};
    assert(connect(alias, &unspecified, sizeof(unspecified)) == 0);
    assert(connect(client, &unspecified, sizeof(unspecified)) == 0);
    assert(poll(&poller, 1, 0) == 1);
    assert(poller.revents == (POLLOUT | POLLHUP | (consumed ? 0 : POLLERR)));
    char byte;
    if (read_error) {
        if (!consumed) assert(recv(client, &byte, 1, MSG_PEEK) == -1 && errno == ECONNREFUSED);
        assert(recv(alias, &byte, 1, 0) == -1 && errno == ENOTCONN);
        assert(socket_error(client) == 0);
        assert(poll(&poller, 1, 0) == 1 && poller.revents == (POLLOUT | POLLHUP));
    }

    int rebound = reserve_port(&source);
    assert(listen(server, 1) == 0);
    assert(connect(alias, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == EINPROGRESS);
    int peer = accept(server, NULL, NULL);
    assert(peer >= 0 && poll(&poller, 1, 1500) == 1 && (poller.revents & POLLOUT));
    assert(socket_error(client) == 0);
    assert(connect(client, (const struct sockaddr *)&target, sizeof(target)) == 0);
    assert(connect(alias, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == EISCONN);
    assert(write(client, "n", 1) == 1 && read(peer, &byte, 1) == 1 && byte == 'n');
    assert(close(peer) == 0 && close(rebound) == 0 && close(alias) == 0 && close(client) == 0 && close(server) == 0);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "lifecycle")) {
        check_reservation_lifecycle();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "inherited")) {
        check_inherited_binding();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "inherited-listener")) {
        check_fork_before_bind();
        puts("TCP bind and listen after fork share the native transport and epoll readiness");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "inherited-death")) {
        check_last_holder_death(0);
        puts("TCP last-holder death releases the inherited port for immediate rebind");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "inherited-kill")) {
        check_last_holder_death(SIGKILL);
        puts("TCP last-holder SIGKILL releases the inherited port for immediate rebind");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "disconnect")) {
        check_disconnect_refusal(1, 1);
        check_disconnect_refusal(0, 1);
        check_disconnect_refusal(0, 0);
        puts("TCP AF_UNSPEC cancels a refused attempt, preserves unread errors, and permits reconnect");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "release")) {
        check_released_binding(0);
        check_released_binding(1);
        puts("TCP refusal releases the bind and preserves the reported address, aliases, and options");
        return 0;
    }
    assert(argc == 1);
    struct sockaddr_in target = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int reservation = reserve_port(&target);
    for (enum Consumer consumer = SOCKET_ERROR; consumer <= CONNECT; ++consumer) check_refusal(&target, consumer);
    int blocking = socket(AF_INET, SOCK_STREAM, 0);
    assert(blocking >= 0);
    assert(connect(blocking, (const struct sockaddr *)&target, sizeof(target)) == -1 && errno == ECONNREFUSED);
    assert(socket_error(blocking) == 0);
    assert(close(blocking) == 0 && close(reservation) == 0);
    puts("TCP refused connections publish readiness and report one shared error per attempt");
}
