// Netlink sockets (core/net/netlink.c), in the instance's table of socket records. A route dump
// answers on the socket's queue, ports are autobound once and unique per protocol, and closed
// sockets give their records and replies back. tests/linux/scope.c (--netlink) checks the table
// across processes.

#include "check.h"
#include "instance.h"
#include "linux_errno.h"
#include "core/net/netlink.h"

#include <sys/socket.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <string.h>

static GuestFdTable files;

static const GuestFdResource *at(int fd) { return guest_fd_get(&files, fd); }

static uint32_t port_of(int fd) {
    struct sockaddr_nl address;
    uint32_t length = sizeof(address);
    CHECK_EQ(at(fd)->ops->getsockname(at(fd)->metadata, &address, &length), 0);
    return address.nl_pid;
}

static int bind_port(int fd, uint32_t port) {
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_pid = port};
    return at(fd)->ops->bind(at(fd)->metadata, &address, sizeof(address));
}

static int dump_links(int fd) {
    struct {
        struct nlmsghdr header;
        struct rtgenmsg body;
    } request = {.header = {.nlmsg_len = sizeof(request), .nlmsg_type = RTM_GETLINK,
                            .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP, .nlmsg_seq = 3},
                 .body = {.rtgen_family = AF_UNSPEC}};
    return at(fd)->ops->sendto(at(fd)->metadata, &request, sizeof(request), 0, NULL, 0);
}

// The messages of the replies, through NLMSG_DONE; -1 for one that is not a link's.
static int read_dump(int fd) {
    int count = 0;
    for (;;) {
        char buffer[8192];
        int64_t length = at(fd)->ops->read(at(fd)->metadata, buffer, sizeof(buffer), 0);
        if (length <= 0) return -1;
        struct nlmsghdr *header = (struct nlmsghdr *)buffer;
        CHECK(NLMSG_OK(header, (size_t)length));
        CHECK_EQ(header->nlmsg_seq, 3u);
        ++count;
        if (header->nlmsg_type == NLMSG_DONE) return count;
        if (header->nlmsg_type != RTM_NEWLINK) return -1;
    }
}

int main(void) {
    static TestInstance instance;
    test_instance_start(&instance, 1);
    guest_fd_table_init(&files);
    int route = kernel_netlink_create(&files, 0 /* NETLINK_ROUTE */, 0);
    CHECK(route >= 0);
    CHECK_EQ(port_of(route), 0u); // no port until it binds or sends
    CHECK_EQ(kernel_netlink_create(&files, 99, 0), -LINUX_EPROTONOSUPPORT);

    // A dump answers on the socket's queue, and the send autobinds it.
    CHECK(dump_links(route) > 0);
    uint32_t first = port_of(route);
    CHECK(first != 0);
    int messages = read_dump(route);
    CHECK(messages >= 2);
    char byte;
    CHECK_EQ(at(route)->ops->read(at(route)->metadata, &byte, 1, 0), -LINUX_EAGAIN);

    // Ports are unique per protocol: a second socket gets another; a taken one is refused; a bound
    // socket keeps its port.
    int other = kernel_netlink_create(&files, 0, 0);
    CHECK(other >= 0);
    CHECK_EQ(bind_port(other, 0), 0);
    CHECK(port_of(other) != first && port_of(other) != 0);
    int third = kernel_netlink_create(&files, 0, 0);
    CHECK_EQ(bind_port(third, first), -LINUX_EADDRINUSE);
    CHECK_EQ(bind_port(other, first + 12345), -LINUX_EINVAL);
    int uevent = kernel_netlink_create(&files, 15 /* NETLINK_KOBJECT_UEVENT */, 0);
    CHECK_EQ(bind_port(uevent, first), 0); // another protocol's ports are its own

    // Closed sockets give their records and their queued replies back: a hundred dumps later the
    // pool still answers.
    for (int round = 0; round < 100; ++round) {
        int fd = kernel_netlink_create(&files, 0, 0);
        CHECK(fd >= 0);
        CHECK(dump_links(fd) > 0);
        guest_fd_close(&files, fd);
    }
    CHECK(dump_links(other) > 0);
    CHECK_EQ(read_dump(other), messages);

    // A socket's flags are its record's.
    CHECK_EQ(at(route)->ops->set_flags(at(route)->metadata, KOPEN_NONBLOCK), 0);
    CHECK(at(route)->ops->get_flags(at(route)->metadata) & KOPEN_NONBLOCK);

    guest_fd_close(&files, route);
    guest_fd_close(&files, other);
    guest_fd_close(&files, third);
    guest_fd_close(&files, uevent);
    return check_result();
}
