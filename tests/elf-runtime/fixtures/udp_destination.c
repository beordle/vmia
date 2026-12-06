#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static struct sockaddr_in local_name(int fd) {
    struct sockaddr_in local;
    socklen_t length = sizeof(local);
    assert(getsockname(fd, (struct sockaddr *)&local, &length) == 0);
    assert(local.sin_family == AF_INET && length == sizeof(local));
    return local;
}

static void expect_error(int fd, int expected) {
    int error = -1;
    socklen_t length = sizeof(error);
    assert(getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0);
    assert(length == sizeof(error) && error == expected);
}

static int send_to(int fd, const struct sockaddr_in *destination) {
    return (int)sendto(fd, "a", 1, 0, (const struct sockaddr *)destination, sizeof(*destination));
}

static void wait_readiness(int fd, short events) {
    struct pollfd watched = {.fd = fd, .events = events};
    assert(poll(&watched, 1, 2000) == 1 && (watched.revents & events) == events);
}

static void failed_send_autobinds(void) {
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(receiver >= 0 && bind(receiver, (struct sockaddr *)&address, sizeof(address)) == 0);
    struct sockaddr_in receiver_name = local_name(receiver);
    assert(receiver_name.sin_port != 0);
    for (int explicit_zero = 0; explicit_zero < 2; ++explicit_zero) {
        int sender = socket(AF_INET, SOCK_DGRAM, 0);
        assert(sender >= 0);
        struct sockaddr_in unbound = local_name(sender);
        assert(unbound.sin_port == 0 && unbound.sin_addr.s_addr == htonl(INADDR_ANY));
        if (explicit_zero) assert(send_to(sender, &address) == -1 && errno == EINVAL);
        else assert(send(sender, "a", 1, 0) == -1 && errno == EDESTADDRREQ);
        struct sockaddr_in autobound = local_name(sender);
        assert(autobound.sin_port != 0 && autobound.sin_addr.s_addr == htonl(INADDR_ANY));
        assert(send_to(sender, &receiver_name) == 1);
        wait_readiness(receiver, POLLIN);
        struct sockaddr_in source;
        socklen_t length = sizeof(source);
        char byte;
        assert(recvfrom(receiver, &byte, 1, 0, (struct sockaddr *)&source, &length) == 1);
        assert(byte == 'a' && source.sin_port == autobound.sin_port && source.sin_addr.s_addr == htonl(INADDR_LOOPBACK));

        assert(connect(sender, (struct sockaddr *)&receiver_name, sizeof(receiver_name)) == 0);
        assert(send_to(sender, &receiver_name) == 1);
        wait_readiness(receiver, POLLIN);
        assert(recv(receiver, &byte, 1, 0) == 1 && byte == 'a');
        assert(connect(sender, (struct sockaddr *)&address, sizeof(address)) == 0);
        assert(local_name(sender).sin_port == autobound.sin_port);
        assert(close(sender) == 0);
    }
    assert(close(receiver) == 0);
}

static void zero_port_connect(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(fd >= 0 && connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0);
    struct sockaddr_in local = local_name(fd);
    assert(local.sin_port != 0 && local.sin_addr.s_addr == address.sin_addr.s_addr);
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    assert(getpeername(fd, (struct sockaddr *)&peer, &length) == -1 && errno == ENOTCONN);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(send(fd, "a", 1, 0) == 1 ? 0 : 1);
    wait_readiness(fd, POLLERR);
    assert(send_to(fd, &address) == -1 && errno == EINVAL);
    int size = -1;
    assert(ioctl(fd, FIONREAD, &size) == 0 && size == 0);
    expect_error(fd, ECONNREFUSED);
    expect_error(fd, 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);

    assert(send(fd, "a", 1, 0) == 1);
    wait_readiness(fd, POLLERR);
    assert(send(fd, "a", 1, 0) == -1 && errno == ECONNREFUSED);
    assert(send(fd, "a", 1, 0) == 1);
    wait_readiness(fd, POLLERR);
    char byte;
    assert(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == ECONNREFUSED);
    assert(shutdown(fd, SHUT_WR) == 0);
    assert(send_to(fd, &address) == -1 && errno == EINVAL);
    assert(send(fd, "a", 1, 0) == -1 && errno == EPIPE);
    assert(close(fd) == 0);
}

int main(void) {
    failed_send_autobinds();
    zero_port_connect();
    puts("UDP destination validation preserves autobind and shared connected errors");
    return 0;
}
