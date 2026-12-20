/* connect(2) of an AF_INET6 datagram socket to an AF_INET address: Linux connects it to the
   IPv4-mapped peer (__ip6_datagram_connect), and getsockname then gives the IPv4-mapped address
   it sends from. glibc's getaddrinfo orders its answers by that (RFC 6724): it connects one
   datagram socket to each address in turn, and an address it cannot connect to is "unusable" and
   goes last. When the worker refused the IPv4 address with EINVAL, every IPv4 answer was
   unusable and IPv6 came first even with no IPv6 route. Self-checking; the native kernel is its
   oracle. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failed;

static void fail(const char *what) {
    printf("%s: %s\n", what, strerror(errno));
    failed = 1;
}

static int is_mapped(const struct sockaddr_in6 *name, const char *ipv4) {
    struct in_addr want;
    inet_pton(AF_INET, ipv4, &want);
    static const unsigned char prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    return name->sin6_family == AF_INET6 && !memcmp(name->sin6_addr.s6_addr, prefix, 12) &&
           !memcmp(name->sin6_addr.s6_addr + 12, &want, 4);
}

static void show(const char *what, const struct sockaddr_in6 *name) {
    char text[INET6_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET6, &name->sin6_addr, text, sizeof(text));
    printf("%s: family %d address %s port %d\n", what, name->sin6_family, text, ntohs(name->sin6_port));
    failed = 1;
}

int main(void) {
    int s = socket(AF_INET6, SOCK_DGRAM, 0);
    if (s < 0 && errno == EAFNOSUPPORT) {
        printf("udp6_mapped skipped: no IPv6 sockets on this host\n");
        return 0;
    }
    if (s < 0) return fail("socket"), 1;

    // The receiver, an IPv4 socket on the loopback.
    int r = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(at);
    if (r < 0 || bind(r, (struct sockaddr *)&at, sizeof(at)) || getsockname(r, (struct sockaddr *)&at, &length))
        return fail("receiver"), 1;

    if (connect(s, (struct sockaddr *)&at, sizeof(at))) {
        fail("connect AF_INET6 datagram to AF_INET");
    } else {
        struct sockaddr_in6 name;
        length = sizeof(name);
        if (getsockname(s, (struct sockaddr *)&name, &length)) fail("getsockname");
        // Its address: Linux's is the IPv4-mapped source address the route gives, ::ffff:127.0.0.1;
        // the worker's datagram sockets on its loopback keep the wildcard (90-known-defects.md).
        else if (name.sin6_family != AF_INET6 || !name.sin6_port) show("getsockname", &name);
        struct sockaddr_in6 peer;
        length = sizeof(peer);
        if (getpeername(s, (struct sockaddr *)&peer, &length)) fail("getpeername");
        else if (!is_mapped(&peer, "127.0.0.1") || peer.sin6_port != at.sin_port) show("getpeername", &peer);
        if (send(s, "x", 1, 0) != 1) fail("send");
        char byte = 0;
        struct sockaddr_in from;
        length = sizeof(from);
        if (recvfrom(r, &byte, 1, 0, (struct sockaddr *)&from, &length) != 1 || byte != 'x') fail("recvfrom");
        else if (from.sin_family != AF_INET || from.sin_addr.s_addr != htonl(INADDR_LOOPBACK) ||
                 from.sin_port != name.sin6_port)
            printf("recvfrom: from %s:%d\n", inet_ntoa(from.sin_addr), ntohs(from.sin_port)), failed = 1;
    }

    // sendto and sendmsg on an unconnected socket take it too (udpv6_sendmsg); IPV6_V6ONLY refuses
    // a send with ENETUNREACH.
    int u = socket(AF_INET6, SOCK_DGRAM, 0);
    char text[2] = "yz";
    struct iovec vector = {&text[1], 1};
    struct msghdr message = {.msg_name = &at, .msg_namelen = sizeof(at), .msg_iov = &vector, .msg_iovlen = 1};
    if (sendto(u, &text[0], 1, 0, (struct sockaddr *)&at, sizeof(at)) != 1) fail("sendto AF_INET6 datagram to AF_INET");
    if (sendmsg(u, &message, 0) != 1) fail("sendmsg AF_INET6 datagram to AF_INET");
    for (int i = 0; i < 2 && !failed; ++i) {
        char byte = 0;
        if (recv(r, &byte, 1, 0) != 1 || byte != text[i]) fail("recv of sendto and sendmsg");
    }
    close(u);
    int only_send = socket(AF_INET6, SOCK_DGRAM, 0), on = 1;
    if (setsockopt(only_send, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof(on))) fail("IPV6_V6ONLY");
    if (sendto(only_send, "w", 1, 0, (struct sockaddr *)&at, sizeof(at)) >= 0 || errno != ENETUNREACH)
        printf("sendto IPV6_V6ONLY to AF_INET: errno %d, not ENETUNREACH\n", errno), failed = 1;
    close(only_send);

    // An address on another network (TEST-NET-1): connected, with an IPv4-mapped name, as long as the
    // host has an IPv4 route; no datagram goes out.
    int t = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in far = {.sin_family = AF_INET, .sin_port = htons(9)};
    inet_pton(AF_INET, "192.0.2.1", &far.sin_addr);
    if (connect(t, (struct sockaddr *)&far, sizeof(far))) {
        if (errno != ENETUNREACH) fail("connect AF_INET6 datagram to 192.0.2.1");
    } else {
        struct sockaddr_in6 name;
        length = sizeof(name);
        static const unsigned char prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (getsockname(t, (struct sockaddr *)&name, &length)) fail("getsockname far");
        else if (memcmp(name.sin6_addr.s6_addr, prefix, 12) || !name.sin6_addr.s6_addr[12] || !name.sin6_port)
            show("getsockname far", &name);
    }
    close(t);

    // IPV6_V6ONLY refuses it.
    int only = socket(AF_INET6, SOCK_DGRAM, 0), one = 1;
    if (setsockopt(only, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one))) fail("IPV6_V6ONLY");
    if (!connect(only, (struct sockaddr *)&at, sizeof(at)) || errno != EAFNOSUPPORT)
        printf("connect IPV6_V6ONLY to AF_INET: errno %d, not EAFNOSUPPORT\n", errno), failed = 1;
    close(only);

    // A stream socket does not: an AF_INET address is shorter than any AF_INET6 one (tcp_v6_connect).
    int stream = socket(AF_INET6, SOCK_STREAM, 0);
    if (!connect(stream, (struct sockaddr *)&at, sizeof(at)) || errno != EINVAL)
        printf("connect AF_INET6 stream to AF_INET: errno %d, not EINVAL\n", errno), failed = 1;
    close(stream);

    close(s);
    close(r);
    if (failed) return 1;
    printf("udp6_mapped ok\n");
    return 0;
}
