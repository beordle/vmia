#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void expect_option(int fd, int option, int value) {
    int options[2] = {-1, -1};
    socklen_t length = sizeof(options);
    assert(getsockopt(fd, SOL_SOCKET, option, options, &length) == 0);
    assert(length == sizeof(value) && options[0] == value && options[1] == -1);
}

static void expect_identity(int fd, int family, int protocol) {
    assert(fd >= 0);
    expect_option(fd, SO_DOMAIN, family);
    expect_option(fd, SO_PROTOCOL, protocol);
}

static void check_boundaries(int fd, int option, int value) {
    unsigned char bytes[2] = {0xff, 0xff};
    socklen_t length = 1;
    assert(getsockopt(fd, SOL_SOCKET, option, bytes, &length) == 0);
    assert(length == 1 && bytes[0] == ((const unsigned char *)&value)[0] && bytes[1] == 0xff);
    length = 0;
    assert(getsockopt(fd, SOL_SOCKET, option, NULL, &length) == 0 && length == 0);
    length = (socklen_t)-1;
    assert(getsockopt(fd, SOL_SOCKET, option, bytes, &length) == -1 && errno == EINVAL);

    int replacement = 123;
    assert(setsockopt(fd, SOL_SOCKET, option, &replacement, 1) == -1 && errno == EINVAL);
    assert(setsockopt(fd, SOL_SOCKET, option, &replacement, (socklen_t)-1) == -1 && errno == EINVAL);
    assert(setsockopt(fd, SOL_SOCKET, option, NULL, sizeof(replacement)) == -1 && errno == EFAULT);
    assert(setsockopt(fd, SOL_SOCKET, option, &replacement, sizeof(replacement)) == -1 && errno == ENOPROTOOPT);
    expect_option(fd, option, value);
}

static void check_inet(void) {
    int v6_tcp = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int v6_udp = socket(AF_INET6, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP);
    expect_identity(v6_tcp, AF_INET6, IPPROTO_TCP);
    expect_identity(v6_udp, AF_INET6, IPPROTO_UDP);
    assert(close(v6_tcp) == 0 && close(v6_udp) == 0);

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int datagram = socket(AF_INET, SOCK_DGRAM, 0);
    expect_identity(listener, AF_INET, IPPROTO_TCP);
    expect_identity(client, AF_INET, IPPROTO_TCP);
    expect_identity(datagram, AF_INET, IPPROTO_UDP);

    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    assert(bind(listener, (const struct sockaddr *)&address, length) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    assert(connect(client, (const struct sockaddr *)&address, length) == 0);
    int accepted = accept(listener, NULL, NULL);
    expect_identity(accepted, AF_INET, IPPROTO_TCP);
    assert(close(listener) == 0);
    int alias = dup(accepted);
    expect_identity(alias, AF_INET, IPPROTO_TCP);
    assert(close(accepted) == 0);

    check_boundaries(alias, SO_DOMAIN, AF_INET);
    check_boundaries(datagram, SO_PROTOCOL, IPPROTO_UDP);

    int sync[2];
    assert(pipe(sync) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        char byte;
        assert(close(sync[1]) == 0 && read(sync[0], &byte, 1) == 1 && byte == 'r');
        expect_identity(alias, AF_INET, IPPROTO_TCP);
        expect_identity(datagram, AF_INET, IPPROTO_UDP);
        _exit(0);
    }
    assert(close(alias) == 0 && close(datagram) == 0 && close(sync[0]) == 0);
    assert(write(sync[1], "r", 1) == 1 && close(sync[1]) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(close(client) == 0);
}

int main(void) {
    check_inet();
    int local = socket(AF_UNIX, SOCK_STREAM, 0);
    int pair[2];
    expect_identity(local, AF_UNIX, 0);
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    expect_identity(pair[0], AF_UNIX, 0);
    expect_identity(pair[1], AF_UNIX, 0);
    assert(close(local) == 0 && close(pair[0]) == 0 && close(pair[1]) == 0);

    int route = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    int uevent = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_KOBJECT_UEVENT);
    expect_identity(route, AF_NETLINK, NETLINK_ROUTE);
    expect_identity(uevent, AF_NETLINK, NETLINK_KOBJECT_UEVENT);
    check_boundaries(uevent, SO_PROTOCOL, NETLINK_KOBJECT_UEVENT);
    assert(close(route) == 0 && close(uevent) == 0);
    puts("Socket identity survives accept, dup and fork and reports the guest ABI");
    return 0;
}
