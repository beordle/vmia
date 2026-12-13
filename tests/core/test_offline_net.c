// The sockets of a host with no network (runtime/host/common/offline_net.h), which the WebAssembly
// host and the POSIX host's --egress deny use: numbers from the table's base, the errors of a
// machine whose only interface is loopback, options that read back, slots used again once closed.

#include "check.h"

#include "core/event/epoll.h"
#include "core/linux_errno.h"
#include "host/common/offline_net.h"

#include <stdlib.h>
#include <string.h>

static KernelSockaddr inet4(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
    KernelSockaddr out = {0};
    out.in.family = LINUX_AF_INET;
    out.in.address[0] = a, out.in.address[1] = b, out.in.address[2] = c, out.in.address[3] = d;
    kernel_sockaddr_set_port(&out, port);
    return out;
}

int main(void) {
    HostOfflineNet *net = calloc(1, sizeof(*net));
    CHECK(net != NULL);
    if (!net) return check_result();
    net->base = HOST_OFFLINE_NET_POSIX_BASE;

    // A descriptor is never one of the table's, and a cast of a number is no descriptor.
    CHECK(!host_offline_net_owns(net, 0));
    CHECK(!host_offline_net_owns(net, 1023));
    CHECK(!host_offline_net_owns(net, KERNEL_HOST_SOCKET_NONE));

    KernelHostSocket tcp = KERNEL_HOST_SOCKET_NONE, udp = KERNEL_HOST_SOCKET_NONE;
    CHECK_EQ(host_offline_net_open(net, LINUX_AF_UNIX, LINUX_STREAM, &tcp), -LINUX_EAFNOSUPPORT);
    CHECK_EQ(host_offline_net_open(net, LINUX_AF_INET, LINUX_STREAM, &tcp), 0);
    CHECK_EQ(host_offline_net_open(net, LINUX_AF_INET6, LINUX_DGRAM, &udp), 0);
    CHECK(host_offline_net_owns(net, tcp) && host_offline_net_owns(net, udp) && tcp != udp);
    CHECK((int)tcp < 0);
    unsigned family = 0, type = 0;
    KernelSocketLinger linger;
    CHECK_EQ(host_offline_net_describe(net, udp, &family, &type, &linger), 0);
    CHECK_EQ(family, LINUX_AF_INET6);
    CHECK_EQ(type, LINUX_DGRAM);

    // Nothing leaves: elsewhere is unreachable, loopback has nobody at the host.
    KernelSockaddr outside = inet4(192, 0, 2, 10, 80), loopback = inet4(127, 0, 0, 1, 80);
    CHECK_EQ(host_offline_net_connect(net, tcp, &outside, KERNEL_SOCKADDR_IN_SIZE), -LINUX_ENETUNREACH);
    CHECK_EQ(host_offline_net_connect(net, tcp, &loopback, KERNEL_SOCKADDR_IN_SIZE), -LINUX_ECONNREFUSED);
    CHECK_EQ(host_offline_net_send(net, udp, "x", 1, 0, &outside, KERNEL_SOCKADDR_IN_SIZE), -LINUX_ENETUNREACH);
    CHECK_EQ(host_offline_net_send(net, udp, "x", 1, 0, NULL, 0), -LINUX_EDESTADDRREQ);
    CHECK_EQ(host_offline_net_receive(net, udp, NULL, 0, 0, NULL, NULL, NULL), -LINUX_EAGAIN);

    // Binds only to loopback or the wildcard, once, and says so.
    CHECK_EQ(host_offline_net_bind(net, tcp, &outside, KERNEL_SOCKADDR_IN_SIZE), -LINUX_EADDRNOTAVAIL);
    KernelSockaddr name;
    uint32_t size = 0;
    CHECK_EQ(host_offline_net_name(net, tcp, 0, LINUX_AF_INET, &name, &size), 0);
    CHECK(size == KERNEL_SOCKADDR_IN_SIZE && name.family == LINUX_AF_INET && kernel_sockaddr_port(&name) == 0);
    CHECK_EQ(host_offline_net_bind(net, tcp, &loopback, KERNEL_SOCKADDR_IN_SIZE), 0);
    CHECK_EQ(host_offline_net_bind(net, tcp, &loopback, KERNEL_SOCKADDR_IN_SIZE), -LINUX_EINVAL);
    CHECK_EQ(host_offline_net_name(net, tcp, 0, LINUX_AF_INET, &name, &size), 0);
    CHECK(!memcmp(name.in.address, loopback.in.address, 4) && kernel_sockaddr_port(&name) == 80);
    CHECK_EQ(host_offline_net_name(net, tcp, 1, LINUX_AF_INET, &name, &size), -LINUX_ENOTCONN);

    // A listener has no connection waiting and is not ready; another socket may be written to.
    CHECK_EQ(host_offline_net_poll(net, tcp, GUEST_EVENT_IN | GUEST_EVENT_OUT), GUEST_EVENT_OUT);
    CHECK_EQ(host_offline_net_listen(net, udp, 1), -LINUX_EOPNOTSUPP);
    CHECK_EQ(host_offline_net_listen(net, tcp, 1), 0);
    KernelHostSocket accepted;
    CHECK_EQ(host_offline_net_accept(net, tcp, NULL, NULL, &accepted), -LINUX_EAGAIN);
    CHECK_EQ(host_offline_net_poll(net, tcp, GUEST_EVENT_IN | GUEST_EVENT_OUT), 0);

    // Options read back as they were set.
    int value = -1;
    CHECK_EQ(host_offline_net_get_option(net, tcp, LINUX_SOL_SOCKET, LINUX_SO_KEEPALIVE, &value), 0);
    CHECK_EQ(value, 0);
    CHECK_EQ(host_offline_net_set_option(net, tcp, LINUX_SOL_SOCKET, LINUX_SO_KEEPALIVE, 1), 0);
    CHECK_EQ(host_offline_net_get_option(net, tcp, LINUX_SOL_SOCKET, LINUX_SO_KEEPALIVE, &value), 0);
    CHECK_EQ(value, 1);

    // Closed, a number names nothing until it is given out again, afresh.
    host_offline_net_close(net, tcp);
    CHECK(host_offline_net_socket(net, tcp) == NULL);
    CHECK_EQ(host_offline_net_poll(net, tcp, GUEST_EVENT_OUT), KERNEL_NET_POLL_NVAL);
    CHECK_EQ(host_offline_net_bind(net, tcp, &loopback, KERNEL_SOCKADDR_IN_SIZE), -LINUX_EBADF);
    KernelHostSocket again;
    CHECK_EQ(host_offline_net_open(net, LINUX_AF_INET, LINUX_STREAM, &again), 0);
    CHECK_EQ(again, tcp);
    CHECK_EQ(host_offline_net_get_option(net, again, LINUX_SOL_SOCKET, LINUX_SO_KEEPALIVE, &value), 0);
    CHECK_EQ(value, 0);
    CHECK_EQ(host_offline_net_bind(net, again, &loopback, KERNEL_SOCKADDR_IN_SIZE), 0);
    host_offline_net_close(net, again);
    host_offline_net_close(net, udp);

    // The table's size is the limit.
    KernelHostSocket handle;
    for (int i = 0; i < HOST_OFFLINE_SOCKETS; ++i) CHECK_EQ(host_offline_net_open(net, LINUX_AF_INET, LINUX_DGRAM, &handle), 0);
    CHECK_EQ(host_offline_net_open(net, LINUX_AF_INET, LINUX_DGRAM, &handle), -LINUX_EMFILE);
    free(net);
    return check_result();
}
