// Run inside a disposable network namespace with CAP_NET_ADMIN.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/fib_rules.h>
#include <linux/rtnetlink.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)

static int request(int fd, unsigned type, unsigned flags, const void *body, size_t len, int expected) {
    struct nlmsghdr h = {.nlmsg_len = NLMSG_LENGTH(len), .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags,
                         .nlmsg_type = type, .nlmsg_seq = 73};
    struct iovec iov[] = {{&h, sizeof(h)}, {(void *)body, len}};
    CHECK(writev(fd, iov, 2) == (ssize_t)h.nlmsg_len);
    struct { struct nlmsghdr header; struct nlmsgerr ack; } reply;
    CHECK(recv(fd, &reply, sizeof(reply), 0) == sizeof(reply));
    CHECK(reply.header.nlmsg_type == NLMSG_ERROR && reply.header.nlmsg_seq == 73);
    CHECK(reply.ack.msg.nlmsg_type == type && reply.ack.error == -expected);
    return 0;
}

struct u32attr { struct rtattr r; uint32_t value; };
#define ATTR(t, x) {{8, t}, x}

static int event(int fd, unsigned type, unsigned group) {
    _Alignas(8) unsigned char buf[512];
    struct sockaddr_nl from = {0};
    socklen_t len = sizeof(from);
    int n = recvfrom(fd, buf, sizeof(buf), MSG_DONTWAIT, (void *)&from, &len);
    struct nlmsghdr *h = (void *)buf;
    CHECK(n > 0 && NLMSG_OK(h, (unsigned)n) && h->nlmsg_type == type && !(h->nlmsg_flags & NLM_F_MULTI));
    CHECK(!from.nl_pid && from.nl_groups == group);
    struct rtmsg *rt = NLMSG_DATA(h);
    unsigned left = RTM_PAYLOAD(h);
    for (struct rtattr *a = RTM_RTA(rt); RTA_OK(a, left); a = RTA_NEXT(a, left)) {
        if (a->rta_type != RTA_TABLE) continue;
        uint32_t table;
        CHECK(RTA_PAYLOAD(a) == sizeof(table));
        memcpy(&table, RTA_DATA(a), sizeof(table));
        CHECK(table == 100002);
        return 0;
    }
    return 1;
}

static int probe(unsigned mark, const char *address, int expected) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(s >= 0 && !setsockopt(s, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = inet_addr(address)};
    int rc = connect(s, (void *)&to, sizeof(to));
    CHECK(expected ? rc == -1 && errno == expected : !rc);
    close(s);
    return 0;
}

int main(void) {
    int fd = socket(AF_NETLINK, SOCK_DGRAM, NETLINK_ROUTE);
    struct sockaddr_nl peer = {.nl_family = AF_NETLINK};
    CHECK(fd >= 0 && !connect(fd, (void *)&peer, sizeof(peer)));
    socklen_t n = sizeof(peer);
    CHECK(!getsockname(fd, (void *)&peer, &n) && peer.nl_pid);
    int observer = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    struct sockaddr_nl groups = {.nl_family = AF_NETLINK, .nl_groups = RTMGRP_IPV4_RULE | RTMGRP_IPV4_ROUTE};
    CHECK(observer >= 0 && !bind(observer, (void *)&groups, sizeof(groups)));
    unsigned create = NLM_F_CREATE | NLM_F_EXCL;
    struct {
        struct fib_rule_hdr msg;
        struct u32attr pref, table, mark, mask;
        struct rtattr iif;
        char name[4];
        struct rtattr range;
        struct fib_rule_uid_range uid;
    } rule = {
        { .family = AF_INET, .action = FR_ACT_TO_TBL },
        ATTR(FRA_PRIORITY, 127), ATTR(FRA_TABLE, 100002), ATTR(FRA_FWMARK, 42), ATTR(FRA_FWMASK, 255),
        {7, FRA_IIFNAME}, "lo", {12, FRA_UID_RANGE}, {getuid(), getuid()}
    };
    struct {
        struct rtmsg msg;
        struct u32attr table, dst, metric;
    } route = {
        {.rtm_family = AF_INET, .rtm_type = RTN_PROHIBIT, .rtm_protocol = RTPROT_STATIC, .rtm_dst_len = 24},
        ATTR(RTA_TABLE, 100002), ATTR(RTA_DST, inet_addr("192.0.2.0")), ATTR(RTA_PRIORITY, 40)
    };
    CHECK(!request(fd, RTM_NEWRULE, create, &rule, sizeof(rule), 0));
    CHECK(!request(fd, RTM_NEWRULE, create, &rule, sizeof(rule), EEXIST));
    CHECK(!probe(42, "192.0.2.1", 0));
    CHECK(!request(fd, RTM_NEWROUTE, create, &route, sizeof(route), 0));
    CHECK(!request(fd, RTM_NEWROUTE, create, &route, sizeof(route), EEXIST));
    CHECK(!event(observer, RTM_NEWRULE, RTMGRP_IPV4_RULE));
    CHECK(!event(observer, RTM_NEWROUTE, RTMGRP_IPV4_ROUTE));
    unsigned char byte;
    CHECK(recv(observer, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(observer);
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in dst = {.sin_family = AF_INET, .sin_addr.s_addr = inet_addr("192.0.2.1")};
    struct sockaddr_in local;
    n = sizeof(local);
    CHECK(udp >= 0 && !connect(udp, (void *)&dst, sizeof(dst)));
    CHECK(!getsockname(udp, (void *)&local, &n) && local.sin_port && local.sin_addr.s_addr != INADDR_ANY);
    CHECK(getpeername(udp, (void *)&local, &n) == -1 && errno == ENOTCONN);
    unsigned mark = 42;
    CHECK(!setsockopt(udp, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    CHECK(connect(udp, (void *)&dst, sizeof(dst)) == -1 && errno == EACCES);
    // The socket UID belongs to the shared socket inode. Routing uses sk_uid.
    int alias = dup(udp);
    struct stat st;
    CHECK(alias >= 0 && !fchown(alias, getuid() + 1, 1234));
    CHECK(!fstat(udp, &st) && st.st_uid == getuid() + 1 && st.st_gid == 1234);
    CHECK(!connect(udp, (void *)&dst, sizeof(dst)));
    CHECK(!fchown(udp, getuid(), (gid_t)-1));
    CHECK(!fstat(alias, &st) && st.st_uid == getuid() && st.st_gid == 1234);
    CHECK(connect(alias, (void *)&dst, sizeof(dst)) == -1 && errno == EACCES);
    close(alias);
    close(udp);
    int tcp = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    CHECK(tcp >= 0 && !setsockopt(tcp, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    dst.sin_port = htons(443);
    CHECK(connect(tcp, (void *)&dst, sizeof(dst)) == -1 && errno == EACCES);
    close(tcp);
    CHECK(!probe(298, "192.0.2.1", EACCES));
    CHECK(!probe(41, "192.0.2.1", 0));
    CHECK(!probe(42, "192.0.3.1", 0));
    route.msg.rtm_type = RTN_THROW;
    // The lower metric wins at equal prefix length, even when inserted second.
    route.metric.value = 10;
    CHECK(!request(fd, RTM_NEWROUTE, create, &route, sizeof(route), 0));
    CHECK(!probe(42, "192.0.2.1", 0));
    CHECK(!request(fd, RTM_DELROUTE, 0, &route, sizeof(route), 0));
    CHECK(!probe(42, "192.0.2.1", EACCES));
    route.metric.value = 40;
    route.msg.rtm_dst_len = 32;
    route.dst.value = inet_addr("192.0.2.1");
    CHECK(!request(fd, RTM_NEWROUTE, create, &route, sizeof(route), 0));
    CHECK(!probe(42, "192.0.2.1", 0));
    route.msg.rtm_type = RTN_UNREACHABLE;
    CHECK(!request(fd, RTM_NEWROUTE, NLM_F_REPLACE, &route, sizeof(route), 0));
    CHECK(!probe(42, "192.0.2.1", EHOSTUNREACH));
    CHECK(!request(fd, RTM_DELROUTE, 0, &route, sizeof(route), 0));
    CHECK(!request(fd, RTM_DELROUTE, 0, &route, sizeof(route), ESRCH));
    CHECK(!probe(42, "192.0.2.1", EACCES));
    CHECK(!request(fd, RTM_DELRULE, 0, &rule, sizeof(rule), 0));
    CHECK(!request(fd, RTM_DELRULE, 0, &rule, sizeof(rule), ENOENT));
    CHECK(!probe(42, "192.0.2.1", 0));
    // Match an IPv6 rule only on an explicitly selected output interface.
    struct {
        struct fib_rule_hdr msg;
        struct u32attr pref;
        struct rtattr oif;
        char name[8];
    } v6 = {
        {.family = AF_INET6, .action = FR_ACT_PROHIBIT}, ATTR(FRA_PRIORITY, 128), {9, FRA_OIFNAME}, "eth0"
    };
    CHECK(!request(fd, RTM_NEWRULE, create, &v6, sizeof(v6), 0));
    int s = socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(s >= 0 && !setsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, "eth0", 5));
    char dev[16];
    n = sizeof(dev);
    CHECK(!getsockopt(s, SOL_SOCKET, SO_BINDTODEVICE, dev, &n) && n == 5 && !strcmp(dev, "eth0"));
    struct sockaddr_in6 addr6 = {.sin6_family = AF_INET6, .sin6_port = htons(53)};
    CHECK(inet_pton(AF_INET6, "2001:db8::1", &addr6.sin6_addr) == 1);
    CHECK(connect(s, (void *)&addr6, sizeof(addr6)) == -1 && errno == EACCES);
    close(s);
    CHECK(!request(fd, RTM_DELRULE, 0, &v6, sizeof(v6), 0));
    rule.range.rta_len = 7;
    CHECK(!request(fd, RTM_NEWRULE, create, &rule, sizeof(rule), EINVAL));
    rule.range.rta_len = 12;
    CHECK(!setuid(10001));
    CHECK(!request(fd, RTM_NEWRULE, create, &rule, sizeof(rule), EPERM));
    close(fd);
    puts("policy routing passed");
    return 0;
}
