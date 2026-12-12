// Exercise the address change as separate ioctl and rtnetlink clients. No host configuration.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)

static int change(int fd, unsigned type, unsigned flags, unsigned prefix, int expected) {
    struct {
        struct nlmsghdr header;
        struct ifaddrmsg msg;
        struct rtattr local;
        uint32_t address;
        struct rtattr broadcast;
        uint32_t subnet;
    } req = {
        .header = {.nlmsg_len = sizeof(req), .nlmsg_type = type, .nlmsg_seq = 13,
                   .nlmsg_flags = NLM_F_ACK | NLM_F_REQUEST | flags},
        .msg = {.ifa_family = AF_INET, .ifa_prefixlen = prefix, .ifa_index = 2},
        .local = {RTA_LENGTH(4), IFA_LOCAL}, .address = inet_addr("10.0.2.15"),
        .broadcast = {RTA_LENGTH(4), IFA_BROADCAST}, .subnet = inet_addr("10.0.2.255"),
    };
    CHECK(send(fd, &req, sizeof(req), 0) == sizeof(req));
    struct { struct nlmsghdr header; struct nlmsgerr body; } response;
    CHECK(recv(fd, &response, sizeof(response), 0) == sizeof(response));
    CHECK(response.header.nlmsg_seq == 13 && response.header.nlmsg_type == NLMSG_ERROR);
    CHECK(response.body.msg.nlmsg_type == type && response.body.error == -expected);
    return 0;
}

static int event(int fd, unsigned type) {
    struct sockaddr_nl from = {0};
    socklen_t size = sizeof(from);
    _Alignas(8) unsigned char buf[512];
    int n = recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT, (void *)&from, &size);
    CHECK(n > 0 && !from.nl_pid && from.nl_groups == RTMGRP_IPV4_IFADDR);
    struct nlmsghdr *h = (void *)buf;
    CHECK(NLMSG_OK(h, (unsigned)n) && h->nlmsg_type == type && !h->nlmsg_seq && !h->nlmsg_flags);
    struct ifaddrmsg *msg = NLMSG_DATA(h);
    CHECK(msg->ifa_index == 2 && msg->ifa_family == AF_INET && msg->ifa_prefixlen == 24);
    return 0;
}

static int visible(int fd, int assigned) {
    struct ifreq ifr = {.ifr_name = "eth0"};
    int result = ioctl(fd, SIOCGIFADDR, &ifr);
    if (!assigned) CHECK(result == -1 && errno == EADDRNOTAVAIL);
    else CHECK(!result && ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr == inet_addr("10.0.2.15"));
    struct ifreq list[4];
    struct ifconf conf = {.ifc_len = sizeof(list), .ifc_req = list};
    CHECK(!ioctl(fd, SIOCGIFCONF, &conf));
    CHECK(conf.ifc_len == (int)sizeof(*list) * (1 + assigned));
    FILE *routes = fopen("/proc/net/route", "r");
    char line[512];
    CHECK(routes && fgets(line, sizeof(line), routes));
    CHECK(!!fgets(line, sizeof(line), routes) == assigned);
    fclose(routes);
    return 0;
}

#define CONF "/proc/sys/net/ipv6/conf/eth0/"
static int sysctl(const char *name, const char *value, const char *expected, int error) {
    int fd = open(name, O_RDWR);
    CHECK(fd >= 0);
    size_t n = strlen(value);
    ssize_t written = write(fd, value, n);
    if (error) CHECK(written == -1 && errno == error);
    else CHECK(written == (ssize_t)n);
    close(fd);
    fd = open(name, O_RDONLY);
    char text[32] = {0};
    CHECK(fd >= 0 && read(fd, text, sizeof(text)) == (ssize_t)strlen(expected) && !strcmp(text, expected));
    close(fd);
    return 0;
}

int main(void) {
    CHECK(!sysctl("/proc/sys/net/ipv4/neigh/eth0/retrans_time_ms", "750", "750\n", 0));
    CHECK(!sysctl("/proc/sys/net/ipv6/neigh/eth0/retrans_time_ms", "500", "500\n", 0));
    CHECK(!sysctl("/proc/sys/net/ipv4/neigh/eth0/retrans_time_ms", "-1", "750\n", EINVAL));
    CHECK(!sysctl("/proc/sys/net/ipv4/neigh/eth0/ucast_solicit", "0", "0\n", 0));
    CHECK(!sysctl("/proc/sys/net/ipv6/neigh/eth0/ucast_solicit", "-1", "3\n", EINVAL));
    CHECK(!sysctl(CONF "use_tempaddr", "2", "2\n", 0));
    CHECK(!sysctl(CONF "use_tempaddr", "-1\n", "-1\n", 0));
    CHECK(!sysctl(CONF "disable_ipv6", "1", "1\n", 0));
    CHECK(!sysctl(CONF "disable_ipv6", "2", "1\n", EINVAL));
    int v6 = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 destination = {.sin6_family = AF_INET6, .sin6_port = htons(9000)};
    CHECK(v6 >= 0 && inet_pton(AF_INET6, "2001:db8::1", &destination.sin6_addr) == 1);
    CHECK(connect(v6, (void *)&destination, sizeof(destination)) < 0 && errno == ENETUNREACH);
    destination.sin6_addr = in6addr_loopback;
    CHECK(!connect(v6, (void *)&destination, sizeof(destination)));
    close(v6);
    CHECK(!sysctl(CONF "disable_ipv6", "0", "0\n", 0));
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int events = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_ROUTE);
    int control = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_ROUTE);
    struct sockaddr_nl sa = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_IPV4_IFADDR};
    CHECK(fd >= 0 && events >= 0 && control >= 0 && !bind(events, (void *)&sa, sizeof(sa)));
    CHECK(!visible(fd, 1));
    struct ifreq ifr = {.ifr_name = "eth0", .ifr_addr = {.sa_family = AF_INET}};
    CHECK(!ioctl(fd, SIOCSIFADDR, &ifr) && !event(events, RTM_DELADDR));
    CHECK(!visible(fd, 0));
    struct sockaddr_in gateway = {.sin_family = AF_INET, .sin_port = htons(9000), .sin_addr.s_addr = inet_addr("10.0.2.2")};
    CHECK(connect(fd, (void *)&gateway, sizeof(gateway)) < 0 && errno == ENETUNREACH);
    struct sockaddr_in ip = {.sin_family = AF_INET, .sin_addr.s_addr = inet_addr("10.0.2.15")};
    CHECK(bind(fd, (void *)&ip, sizeof(ip)) < 0 && errno == EADDRNOTAVAIL);
    CHECK(!change(control, RTM_NEWADDR, 0, 33, EINVAL));
    CHECK(!change(control, RTM_NEWADDR, 0, 25, EOPNOTSUPP));
    CHECK(!visible(fd, 0));
    CHECK(!change(control, RTM_NEWADDR, 0, 24, 0) && !event(events, RTM_NEWADDR));
    CHECK(!visible(fd, 1));
    CHECK(!change(control, RTM_NEWADDR, NLM_F_EXCL | NLM_F_CREATE, 24, EEXIST));
    CHECK(!change(control, RTM_DELADDR, 0, 24, 0) && !event(events, RTM_DELADDR));
    CHECK(!change(control, RTM_DELADDR, 0, 24, EADDRNOTAVAIL));
    memcpy(&ifr.ifr_addr, &ip, sizeof(ip));
    CHECK(!ioctl(fd, SIOCSIFADDR, &ifr) && !event(events, RTM_NEWADDR));
    CHECK(!bind(fd, (void *)&ip, sizeof(ip)));
    CHECK(!setuid(12345));
    CHECK(ioctl(fd, SIOCSIFADDR, &ifr) < 0 && errno == EPERM);
    CHECK(!change(control, RTM_DELADDR, 0, 24, EPERM));
    CHECK(!visible(fd, 1));
    CHECK(recv(events, &ifr, sizeof(ifr), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    puts("IPv4 uplink and IPv6 controls passed");
    return 0;
}
