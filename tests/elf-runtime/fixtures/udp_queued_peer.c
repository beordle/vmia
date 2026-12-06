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

static int bind_udp(struct sockaddr_in *address) {
    int socket_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(socket_fd >= 0 && bind(socket_fd, (struct sockaddr *)address, sizeof(*address)) == 0);
    socklen_t length = sizeof(*address);
    assert(getsockname(socket_fd, (struct sockaddr *)address, &length) == 0);
    assert(length == sizeof(*address) && address->sin_port != 0);
    return socket_fd;
}

static void send_to(int fd, const void *data, size_t size, const struct sockaddr_in *destination) {
    assert(sendto(fd, data, size, 0, (const struct sockaddr *)destination, sizeof(*destination)) == (ssize_t)size);
}

static void expect_queued(int fd, int size) {
    int actual = -1;
    assert(ioctl(fd, FIONREAD, &actual) == 0 && actual == size);
}

static void wait_readable(int fd) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, 2000) == 1 && pfd.revents == POLLIN);
}

int main(void) {
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    struct sockaddr_in first_name = local, second_name = local;
    int receiver = bind_udp(&local);
    int first = bind_udp(&first_name);
    int second = bind_udp(&second_name);

    int sync_pipe[2];
    assert(pipe(sync_pipe) == 0);
    int ep = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN | EPOLLET, .data.u64 = 31};
    assert(ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, receiver, &event) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(receiver) == 0 && close(first) == 0 && close(second) == 0 && close(sync_pipe[0]) == 0);
        assert(write(sync_pipe[1], "r", 1) == 1 && close(sync_pipe[1]) == 0);
        assert(epoll_wait(ep, &event, 1, 3000) == 1);
        assert(event.events == EPOLLIN && event.data.u64 == 31);
        assert(epoll_wait(ep, &event, 1, 0) == 0);
        _exit(0);
    }

    char ready;
    assert(close(sync_pipe[1]) == 0 && read(sync_pipe[0], &ready, 1) == 1 && ready == 'r');
    assert(close(sync_pipe[0]) == 0);
    send_to(first, "first", 5, &local);
    assert(close(first) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(close(ep) == 0);

    assert(connect(receiver, (struct sockaddr *)&second_name, sizeof(second_name)) == 0);
    struct sockaddr_in reused = first_name;
    int replacement = bind_udp(&reused);
    assert(reused.sin_port == first_name.sin_port);
    send_to(replacement, "wrong", 5, &local);

    int send_buffer = 131072;
    assert(setsockopt(second, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer)) == 0);
    static char maximum[65507] = {'m'};
    send_to(second, maximum, sizeof(maximum), &local);
    expect_queued(receiver, 5);
    char bytes[5];
    struct sockaddr_in from;
    socklen_t address_size = sizeof(from);
    assert(recvfrom(receiver, bytes, sizeof(bytes), MSG_PEEK, (struct sockaddr *)&from, &address_size) == 5);
    assert(!memcmp(bytes, "first", 5) && from.sin_addr.s_addr == first_name.sin_addr.s_addr &&
           from.sin_port == first_name.sin_port);
    expect_queued(receiver, 5);
    assert(recv(receiver, bytes, sizeof(bytes), 0) == 5 && !memcmp(bytes, "first", 5));
    expect_queued(receiver, sizeof(maximum));
    address_size = sizeof(from);
    assert(recvfrom(receiver, bytes, sizeof(bytes), MSG_TRUNC, (struct sockaddr *)&from, &address_size) == sizeof(maximum));
    assert(bytes[0] == 'm' && from.sin_port == second_name.sin_port);
    assert(recv(receiver, bytes, sizeof(bytes), MSG_DONTWAIT) == -1 && errno == EAGAIN);

    send_to(second, "old", 3, &local);
    wait_readable(receiver);
    assert(close(receiver) == 0);
    receiver = bind_udp(&local);
    expect_queued(receiver, 0);
    send_to(second, "new", 3, &local);
    wait_readable(receiver);
    assert(recv(receiver, bytes, sizeof(bytes), 0) == 3 && !memcmp(bytes, "new", 3));
    assert(close(replacement) == 0 && close(second) == 0 && close(receiver) == 0);
    puts("Queued UDP datagrams preserve source identity and receive admission across socket changes");
    return 0;
}
