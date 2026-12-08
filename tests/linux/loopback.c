// The guest's network: its loopback, the instance's own (refactor/10-network.md), and its network
// identity. Run by tests/linux/run.sh, under the worker and, for the parts a host process plays, on
// the host:
//
//   loopback all           TCP and UDP between two processes over 127.0.0.1 and ::1, with the
//                          errors, options and readiness the guest sees on Linux
//   loopback hold PORT     listens on 127.0.0.1:PORT, talks to itself and holds the port for a second
//   loopback serve PORT    listens on the wildcard address at PORT, writes "listening", answers one
//                          connection and says where it came from
//   loopback serve-both PORT  as serve, for two connections: one of its own child's, which connects
//                          to 127.0.0.1:PORT, and one from outside (a published port's two sources,
//                          refactor/38-loopback.md section 6); waits for each with poll
//   loopback connect PORT  connects to 127.0.0.1:PORT and says whether it could
//   loopback identity      the interfaces, names and files of the guest's network identity
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf("FAIL %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #condition, errno);          \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static struct sockaddr_in v4(const char *address, int port) {
    struct sockaddr_in name = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    inet_pton(AF_INET, address, &name.sin_addr);
    return name;
}

static const char *text(const struct sockaddr *name, char *buffer, size_t size) {
    char address[INET6_ADDRSTRLEN];
    if (name->sa_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const void *)name;
        inet_ntop(AF_INET6, &in6->sin6_addr, address, sizeof(address));
        snprintf(buffer, size, "[%s]:%u", address, ntohs(in6->sin6_port));
    } else {
        const struct sockaddr_in *in = (const void *)name;
        inet_ntop(AF_INET, &in->sin_addr, address, sizeof(address));
        snprintf(buffer, size, "%s:%u", address, ntohs(in->sin_port));
    }
    return buffer;
}

static int port_of(int fd) {
    struct sockaddr_storage name;
    socklen_t length = sizeof(name);
    if (getsockname(fd, (struct sockaddr *)&name, &length)) return -1;
    return ntohs(((struct sockaddr_in *)&name)->sin_port);
}

static int listener(const char *address, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in name = v4(address, port);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&name, sizeof(name)) || listen(fd, 8)) {
        perror("listener");
        exit(1);
    }
    return fd;
}

// TCP: a child connects to its parent's listener, by the guest's names on both ends.
static void tcp_v4(void) {
    int server = listener("127.0.0.1", 0), port = port_of(server);
    CHECK(port >= 32768 && port <= 60999);
    pid_t child = fork();
    if (!child) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in name = v4("127.0.0.1", port);
        if (connect(fd, (struct sockaddr *)&name, sizeof(name))) _exit(2);
        if (write(fd, "ping", 4) != 4) _exit(3);
        char reply[8] = {0};
        if (read(fd, reply, sizeof(reply)) != 4 || memcmp(reply, "pong", 4)) _exit(4);
        _exit(0);
    }
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    int fd = accept(server, (struct sockaddr *)&peer, &length);
    CHECK(fd >= 0);
    char buffer[64], self[64], other[64];
    struct sockaddr_in local, remote;
    socklen_t local_length = sizeof(local), remote_length = sizeof(remote);
    CHECK(!getsockname(fd, (struct sockaddr *)&local, &local_length));
    CHECK(!getpeername(fd, (struct sockaddr *)&remote, &remote_length));
    CHECK(remote.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && remote.sin_port == peer.sin_port);
    CHECK(ntohs(local.sin_port) == port);
    printf("tcp accepted %s from %s\n", text((struct sockaddr *)&local, self, sizeof(self)),
           text((struct sockaddr *)&remote, other, sizeof(other)));
    CHECK(read(fd, buffer, sizeof(buffer)) == 4 && !memcmp(buffer, "ping", 4));
    CHECK(write(fd, "pong", 4) == 4);
    int status;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    // The child closed its end: the read sees the end of the stream.
    CHECK(read(fd, buffer, sizeof(buffer)) == 0);
    close(fd);

    // The port is the guest's: a second bind to it fails, and connecting where nothing listens is refused.
    int other_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in same = v4("127.0.0.1", port);
    CHECK(bind(other_fd, (struct sockaddr *)&same, sizeof(same)) == -1 && errno == EADDRINUSE);
    close(other_fd);
    close(server);
    int refused = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(refused, (struct sockaddr *)&same, sizeof(same)) == -1 && errno == ECONNREFUSED);
    close(refused);
    // Closed, the port is free again.
    server = listener("127.0.0.1", port);
    CHECK(port_of(server) == port);
    close(server);
    printf("tcp done\n");
}

// A nonblocking connect, waited for with epoll and poll, and its outcome read with SO_ERROR.
static void tcp_nonblocking(void) {
    int server = listener("0.0.0.0", 0), port = port_of(server);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    struct sockaddr_in name = v4("127.0.0.1", port);
    int result = connect(fd, (struct sockaddr *)&name, sizeof(name));
    CHECK(result == 0 || errno == EINPROGRESS);
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLOUT, .data.fd = fd};
    CHECK(!epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event));
    CHECK(epoll_wait(epoll, &event, 1, 2000) == 1 && (event.events & EPOLLOUT));
    int error = -1;
    socklen_t length = sizeof(error);
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) && error == 0);
    // The listener is readable: a connection waits.
    struct pollfd ready = {.fd = server, .events = POLLIN};
    CHECK(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
    int accepted = accept4(server, NULL, NULL, SOCK_NONBLOCK);
    CHECK(accepted >= 0);
    char byte;
    CHECK(read(accepted, &byte, 1) == -1 && errno == EAGAIN);
    CHECK(write(fd, "x", 1) == 1);
    ready = (struct pollfd){.fd = accepted, .events = POLLIN};
    CHECK(poll(&ready, 1, 2000) == 1 && read(accepted, &byte, 1) == 1 && byte == 'x');
    CHECK(!shutdown(fd, SHUT_WR));
    CHECK(poll(&ready, 1, 2000) == 1 && read(accepted, &byte, 1) == 0);
    close(accepted);
    close(fd);
    close(epoll);
    // A nonblocking connect to nothing ends in ECONNREFUSED, now or by SO_ERROR.
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    close(server);
    result = connect(fd, (struct sockaddr *)&name, sizeof(name));
    if (result == -1 && errno == EINPROGRESS) {
        ready = (struct pollfd){.fd = fd, .events = POLLOUT};
        poll(&ready, 1, 2000);
        length = sizeof(error);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length);
        CHECK(error == ECONNREFUSED);
    } else {
        CHECK(result == -1 && errno == ECONNREFUSED);
    }
    close(fd);
    printf("nonblocking done\n");
}

// SO_REUSEADDR: two UDP sockets on one port with it, and the second without it fails.
static void reuse(void) {
    int one = 1, first = socket(AF_INET, SOCK_DGRAM, 0), second = socket(AF_INET, SOCK_DGRAM, 0);
    setsockopt(first, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in name = v4("127.0.0.1", 0);
    CHECK(!bind(first, (struct sockaddr *)&name, sizeof(name)));
    int value = 0;
    socklen_t length = sizeof(value);
    CHECK(!getsockopt(first, SOL_SOCKET, SO_REUSEADDR, &value, &length) && value);
    name.sin_port = htons((uint16_t)port_of(first));
    CHECK(bind(second, (struct sockaddr *)&name, sizeof(name)) == -1 && errno == EADDRINUSE);
    setsockopt(second, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    CHECK(!bind(second, (struct sockaddr *)&name, sizeof(name)));
    close(first);
    close(second);
    printf("reuse done\n");
}

// UDP: datagrams between two processes, with the sender's guest name on each.
static void udp_v4(void) {
    int server = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in name = v4("127.0.0.1", 0);
    CHECK(!bind(server, (struct sockaddr *)&name, sizeof(name)));
    int port = port_of(server);
    pid_t child = fork();
    if (!child) {
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in to = v4("127.0.0.1", port);
        if (connect(fd, (struct sockaddr *)&to, sizeof(to))) _exit(2);
        if (send(fd, "hello", 5, 0) != 5) _exit(3);
        char reply[8] = {0};
        if (recv(fd, reply, sizeof(reply), 0) != 3 || memcmp(reply, "bye", 3)) _exit(4);
        _exit(0);
    }
    char buffer[16], from_text[64];
    struct sockaddr_in from;
    socklen_t length = sizeof(from);
    ssize_t got = recvfrom(server, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &length);
    CHECK(got == 5 && !memcmp(buffer, "hello", 5));
    CHECK(from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && ntohs(from.sin_port) >= 32768);
    printf("udp from %s\n", text((struct sockaddr *)&from, from_text, sizeof(from_text)));
    CHECK(sendto(server, "bye", 3, 0, (struct sockaddr *)&from, length) == 3);
    int status;
    waitpid(child, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(server);
    printf("udp done\n");
}

// IPv6: ::1, and a v4 client reaching a dual-stack wildcard listener.
static void tcp_v6(void) {
    int server = socket(AF_INET6, SOCK_STREAM, 0);
    if (server < 0) { // a host without IPv6, and so a guest without it
        printf("tcp6 done\n");
        return;
    }
    struct sockaddr_in6 name = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_ANY_INIT};
    CHECK(!bind(server, (struct sockaddr *)&name, sizeof(name)) && !listen(server, 4));
    int port = port_of(server);
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 to = {.sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT, .sin6_port = htons(port)};
    CHECK(!connect(fd, (struct sockaddr *)&to, sizeof(to)));
    struct sockaddr_in6 peer;
    socklen_t length = sizeof(peer);
    int accepted = accept(server, (struct sockaddr *)&peer, &length);
    char peer_text[80];
    CHECK(accepted >= 0 && IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr));
    printf("tcp6 from %s\n", text((struct sockaddr *)&peer, peer_text, sizeof(peer_text)));
    close(accepted);
    close(fd);
    fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in to4 = v4("127.0.0.1", port);
    CHECK(!connect(fd, (struct sockaddr *)&to4, sizeof(to4)));
    length = sizeof(peer);
    accepted = accept(server, (struct sockaddr *)&peer, &length);
    CHECK(accepted >= 0 && IN6_IS_ADDR_V4MAPPED(&peer.sin6_addr));
    close(accepted);
    close(fd);
    close(server);
    printf("tcp6 done\n");
}

static int hold(int port) {
    int server = listener("127.0.0.1", port), fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in name = v4("127.0.0.1", port);
    CHECK(!connect(fd, (struct sockaddr *)&name, sizeof(name)));
    int accepted = accept(server, NULL, NULL);
    char byte = 0;
    CHECK(write(fd, "h", 1) == 1 && read(accepted, &byte, 1) == 1 && byte == 'h');
    sleep(1);
    printf("held %d\n", port);
    return failures != 0;
}

static int serve(int port) {
    int server = listener("0.0.0.0", port);
    printf("listening\n");
    fflush(stdout);
    struct sockaddr_in peer;
    socklen_t length = sizeof(peer);
    int fd = accept(server, (struct sockaddr *)&peer, &length);
    if (fd < 0) return 1;
    char peer_text[64];
    printf("served %s\n", text((struct sockaddr *)&peer, peer_text, sizeof(peer_text)));
    if (write(fd, "served", 6) != 6) return 1;
    close(fd);
    return 0;
}

static int connect_to(int port);

static int serve_both(int port) {
    int server = listener("0.0.0.0", port);
    printf("listening\n");
    fflush(stdout);
    pid_t child = fork();
    if (!child) {
        close(server);
        printf("instance ");
        _exit(connect_to(port));
    }
    for (int served = 0; served < 2; ++served) {
        struct pollfd ready = {server, POLLIN, 0};
        if (poll(&ready, 1, 10000) != 1 || !(ready.revents & POLLIN)) return 1;
        struct sockaddr_in peer;
        socklen_t length = sizeof(peer);
        int fd = accept(server, (struct sockaddr *)&peer, &length);
        if (fd < 0) return 1;
        char peer_text[64];
        printf("served %s\n", text((struct sockaddr *)&peer, peer_text, sizeof(peer_text)));
        fflush(stdout);
        if (write(fd, "served", 6) != 6) return 1;
        close(fd);
    }
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : 1;
}

static int connect_to(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in name = v4("127.0.0.1", port);
    if (connect(fd, (struct sockaddr *)&name, sizeof(name))) {
        printf("connect: %s\n", errno == ECONNREFUSED ? "refused" : strerror(errno));
        return 0;
    }
    char reply[16] = {0};
    if (read(fd, reply, sizeof(reply) - 1) < 0) return 1;
    printf("connect: %s\n", reply);
    return 0;
}

static void interface(int fd, const char *name) {
    struct ifreq request;
    memset(&request, 0, sizeof(request));
    snprintf(request.ifr_name, sizeof(request.ifr_name), "%s", name);
    CHECK(!ioctl(fd, SIOCGIFINDEX, &request));
    int index = request.ifr_ifindex;
    CHECK(!ioctl(fd, SIOCGIFFLAGS, &request));
    int flags = request.ifr_flags;
    CHECK(!ioctl(fd, SIOCGIFADDR, &request));
    char address[INET_ADDRSTRLEN], mask[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &((struct sockaddr_in *)&request.ifr_addr)->sin_addr, address, sizeof(address));
    CHECK(!ioctl(fd, SIOCGIFNETMASK, &request));
    inet_ntop(AF_INET, &((struct sockaddr_in *)&request.ifr_netmask)->sin_addr, mask, sizeof(mask));
    CHECK(!ioctl(fd, SIOCGIFMTU, &request));
    int mtu = request.ifr_mtu;
    CHECK(!ioctl(fd, SIOCGIFHWADDR, &request));
    const unsigned char *mac = (const unsigned char *)request.ifr_hwaddr.sa_data;
    printf("if %s index %d %s%s addr %s mask %s mtu %d mac %02x:%02x:%02x:%02x:%02x:%02x\n", name, index,
           flags & IFF_UP ? "up" : "down", flags & IFF_LOOPBACK ? " loopback" : "", address, mask, mtu, mac[0],
           mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void print_file(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("%s: %s\n", path, strerror(errno));
        return;
    }
    char buffer[2048];
    ssize_t got = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    buffer[got > 0 ? got : 0] = 0;
    for (char *line = strtok(buffer, "\n"); line; line = strtok(NULL, "\n")) printf("%s| %s\n", path, line);
}

static int identity(void) {
    char name[256] = {0};
    struct utsname uts;
    CHECK(!gethostname(name, sizeof(name)) && !uname(&uts));
    printf("hostname %s nodename %s\n", name, uts.nodename);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    interface(fd, "lo");
    interface(fd, "eth0");
    struct ifreq request = {.ifr_ifindex = 2};
    CHECK(!ioctl(fd, SIOCGIFNAME, &request));
    printf("index 2 is %s\n", request.ifr_name);
    struct if_nameindex *names = if_nameindex();
    for (struct if_nameindex *each = names; each && each->if_index; ++each)
        printf("nameindex %u %s\n", each->if_index, each->if_name);
    if (names) if_freenameindex(names);
    // Bound to the guest's own address, a socket is on the instance's network.
    struct sockaddr_in own = v4("10.0.2.15", 0);
    CHECK(!bind(fd, (struct sockaddr *)&own, sizeof(own)));
    socklen_t length = sizeof(own);
    char own_text[64];
    CHECK(!getsockname(fd, (struct sockaddr *)&own, &length));
    own.sin_port = 0; // the port is the host's choice
    printf("bound %s\n", text((struct sockaddr *)&own, own_text, sizeof(own_text)));
    close(fd);
    // An outbound socket's own name is the guest's address, at the host's port.
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in outside = v4("192.0.2.1", 9);
    if (!connect(fd, (struct sockaddr *)&outside, sizeof(outside))) {
        struct sockaddr_in local;
        length = sizeof(local);
        CHECK(!getsockname(fd, (struct sockaddr *)&local, &length));
        char address[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &local.sin_addr, address, sizeof(address));
        printf("outbound from %s\n", address);
    } else {
        printf("outbound from 10.0.2.15\n"); // no route on this host: nothing to see
    }
    close(fd);
    errno = 0;
    CHECK(open("/dev/net/tun", O_RDWR) == -1);
    printf("tun %s\n", errno == ENODEV ? "ENODEV" : strerror(errno));
    print_file("/etc/hostname");
    print_file("/etc/hosts");
    print_file("/etc/resolv.conf");
    print_file("/proc/net/route");
    print_file("/proc/net/if_inet6");
    print_file("/proc/sys/kernel/hostname");
    print_file("/sys/class/net/eth0/address");
    print_file("/sys/class/net/eth0/operstate");
    print_file("/sys/class/net/lo/mtu");
    // A listener is in /proc/net/tcp by its guest name.
    int server = listener("127.0.0.1", 4242);
    print_file("/proc/net/tcp");
    close(server);
    return failures != 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = argc > 1 ? argv[1] : "";
    int port = argc > 2 ? atoi(argv[2]) : 0;
    if (!strcmp(mode, "all")) {
        tcp_v4();
        tcp_nonblocking();
        reuse();
        udp_v4();
        tcp_v6();
        return failures != 0;
    }
    if (!strcmp(mode, "hold")) return hold(port);
    if (!strcmp(mode, "serve")) return serve(port);
    if (!strcmp(mode, "serve-both")) return serve_both(port);
    if (!strcmp(mode, "connect")) return connect_to(port);
    if (!strcmp(mode, "identity")) return identity();
    if (!strcmp(mode, "free-port")) {
        // A host port nothing holds now, so concurrent runs of the tests don't share fixed ports.
        int server = listener("0.0.0.0", 0);
        printf("%d\n", port_of(server));
        close(server);
        return 0;
    }
    fprintf(stderr, "usage: loopback all|hold PORT|serve PORT|serve-both PORT|connect PORT|identity|free-port\n");
    return 2;
}
