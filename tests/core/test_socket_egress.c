// Guest sockets and the instance's egress handler (core/net/socket.c, core/net/egress.h): the handler
// is asked for destinations that are not local, its refusals are the calls' errors, and the DNS
// hook's answers are received as datagrams from the name server, or as framed replies on a TCP
// connection to it (the stream answer path).

#include "check.h"

#include "linux_errno.h"
#include "host_events.h"
#include "core/instance/instance.h"
#include "net/egress.h"
#include "core/net/socket.h"
#include "core/task/task.h"

#include <arpa/inet.h>
#include <string.h>

static struct {
    unsigned char address[28];
    uint32_t address_length;
    char data[64];
} guest;

static GuestRegion region = {.size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
static GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096};
static GuestFdTable files;
static void no_lock(void) {}
static const GuestSockets sockets = {.memory = &memory, .files = &files, .unlock = no_lock, .lock = no_lock};
static const KernelBlockHooks no_hooks;

static int routed;          // destinations the handler was asked about
static int answered;        // queries the DNS hook answered
static KernelNetEndpoint last_server;
static KernelEgressTransport last_transport;

static void test_route(const KernelEgress *egress, KernelEgressTransport transport, KernelNetEndpoint *destination,
                       KernelEgressRoute *route) {
    (void)egress, (void)transport;
    ++routed;
    *route = (KernelEgressRoute){.action = KERNEL_EGRESS_REFUSE, .error = LINUX_EACCES};
    (void)destination;
}

// Answers a query that starts with 'Q', drops one that starts with 'D', passes any other on.
static int test_dns(const KernelEgress *egress, const uint8_t *query, size_t size, KernelEgressDns *dns) {
    (void)egress;
    if (size >= 1 && query[0] == 'D') return KERNEL_EGRESS_DNS_DROP;
    if (size < 1 || query[0] != 'Q') return KERNEL_EGRESS_DNS_PASS; // not ours: routed as any datagram
    last_server = dns->server;
    last_transport = dns->transport;
    ++answered;
    static const char reply[] = "answer";
    if (dns->capacity < sizeof(reply) - 1) return -LINUX_EMSGSIZE;
    memcpy(dns->answer, reply, sizeof(reply) - 1);
    dns->size = sizeof(reply) - 1;
    return KERNEL_EGRESS_DNS_ANSWER;
}

static const KernelEgress handler = {.route = test_route, .dns_query = test_dns};
static Instance instance = {.egress = &handler};
static KernelProcess process = {.instance = &instance};
static KernelTask task = {.process = &process};

static int64_t call(KernelSocketCall op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    const uint64_t args[6] = {a0, a1, a2, a3, a4, a5};
    return guest_socket_operation(&sockets, op, args);
}

static uint64_t at(const void *field) { return (uint64_t)(uintptr_t)field; }

// Puts the Linux sockaddr_in of address:port in guest.address.
static void put_inet(const char *address, uint16_t port) {
    memset(guest.address, 0, sizeof(guest.address));
    guest.address[0] = 2; // AF_INET
    uint16_t network = htons(port);
    memcpy(guest.address + 2, &network, 2);
    inet_pton(AF_INET, address, guest.address + 4);
}

int main(void) {
    region.start = (GuestAddress){(uintptr_t)&guest};
    guest_fd_table_init(&files);
    host_events_init(&files, &no_hooks);
    kernel_current = &task;

    // A TCP connection the handler refuses fails with its errno; loopback never reaches it.
    int tcp = (int)call(KSOCK_SOCKET, 2, 1, 0, 0, 0, 0);
    CHECK(tcp >= 0);
    put_inet("192.0.2.1", 80);
    CHECK_EQ(call(KSOCK_CONNECT, (uint64_t)tcp, at(guest.address), 16, 0, 0, 0), -LINUX_EACCES);
    CHECK_EQ(routed, 1);
    put_inet("127.0.0.1", 9); // the discard port: refused, or reached, but directly
    int64_t result = call(KSOCK_CONNECT, (uint64_t)tcp, at(guest.address), 16, 0, 0, 0);
    CHECK(result == 0 || result == -LINUX_ECONNREFUSED);
    CHECK_EQ(routed, 1);

    // A query to a name server: the DNS hook answers it, before any route.
    int udp = (int)call(KSOCK_SOCKET, 2, 2 | GUEST_EVENT_NONBLOCK, 0, 0, 0, 0);
    CHECK(udp >= 0);
    put_inet("192.0.2.53", 53);
    memcpy(guest.data, "Query", 5);
    int64_t before_answer = kernel_clock_realtime_ns();
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)udp, at(guest.data), 5, 0, at(guest.address), 16), 5);
    int64_t after_answer = kernel_clock_realtime_ns();
    CHECK_EQ(answered, 1);
    CHECK_EQ(routed, 1);
    CHECK_EQ(last_server.family, KERNEL_NET_INET);
    CHECK_EQ(last_server.port, 53);
    CHECK(!memcmp(last_server.address, "\xc0\x00\x02\x35", 4));
    // The answer is there to read: the socket is readable, and the answer comes from the server.
    GuestPollFd poll_fd = {.fd = udp, .events = GUEST_EVENT_IN};
    int64_t no_wait = 0;
    CHECK_EQ(host_events.poll(host_events_registry()->files, &poll_fd, 1, &no_wait), 1);
    CHECK_EQ(poll_fd.revents, GUEST_EVENT_IN);
    const GuestFdResource *udp_resource = guest_fd_get(&files, udp);
    CHECK_EQ(udp_resource->ops->socket_error(udp_resource->metadata, LINUX_ECONNREFUSED), 0);
    int32_t queued = -1;
    CHECK_EQ(udp_resource->ops->ioctl(udp_resource->metadata, KERNEL_FIONREAD, &queued), 0);
    CHECK_EQ(queued, 6);
    KernelTimespec dns_arrival;
    CHECK_EQ(udp_resource->ops->ioctl(udp_resource->metadata, KERNEL_SIOCGSTAMPNS, &dns_arrival), -LINUX_ENOENT);
    CHECK_EQ(udp_resource->ops->socket_error(udp_resource->metadata, 0), LINUX_ECONNREFUSED);
    memset(&guest.address, 0, sizeof(guest.address));
    guest.address_length = sizeof(guest.address);
    memset(guest.data, 0, sizeof(guest.data));
    CHECK_EQ(call(KSOCK_RECVFROM, (uint64_t)udp, at(guest.data), sizeof(guest.data), 0, at(guest.address),
                  at(&guest.address_length)),
             6);
    CHECK(!memcmp(guest.data, "answer", 6));
    CHECK_EQ(guest.address_length, 16);
    CHECK(!memcmp(guest.address + 2, "\x00\x35\xc0\x00\x02\x35", 6));
    CHECK_EQ(udp_resource->ops->ioctl(udp_resource->metadata, KERNEL_SIOCGSTAMPNS, &dns_arrival), 0);
    int64_t arrival_ns = dns_arrival.sec * 1000000000 + dns_arrival.nsec;
    CHECK(arrival_ns >= before_answer && arrival_ns <= after_answer);
    // Nothing more: a nonblocking receive finds the queue empty.
    CHECK_EQ(call(KSOCK_RECVFROM, (uint64_t)udp, at(guest.data), sizeof(guest.data), 0, 0, 0), -LINUX_EAGAIN);
    CHECK_EQ(udp_resource->ops->ioctl(udp_resource->metadata, KERNEL_FIONREAD, &queued), 0);
    CHECK_EQ(queued, 0);

    // A datagram the hook leaves alone is routed: refused here.
    put_inet("192.0.2.53", 53);
    memcpy(guest.data, "other", 5);
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)udp, at(guest.data), 5, 0, at(guest.address), 16), -LINUX_EACCES);
    CHECK_EQ(routed, 2);
    // One the hook drops is sent, as far as the guest sees, and nothing comes back.
    memcpy(guest.data, "Drop", 4);
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)udp, at(guest.data), 4, 0, at(guest.address), 16), 4);
    CHECK_EQ(routed, 2);
    CHECK_EQ(call(KSOCK_RECVFROM, (uint64_t)udp, at(guest.data), sizeof(guest.data), 0, 0, 0), -LINUX_EAGAIN);
    // A UDP connect to a name server is not routed: each query the connected socket sends reaches
    // the hook, which decides where it goes; one it passes on is routed then.
    CHECK_EQ(call(KSOCK_CONNECT, (uint64_t)udp, at(guest.address), 16, 0, 0, 0), 0);
    CHECK_EQ(routed, 2);
    memcpy(guest.data, "Q2", 2);
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)udp, at(guest.data), 2, 0, 0, 0), 2);
    CHECK_EQ(answered, 2);
    CHECK_EQ(routed, 2);
    CHECK(!memcmp(last_server.address, "\xc0\x00\x02\x35", 4));
    guest.address_length = sizeof(guest.address);
    CHECK_EQ(call(KSOCK_GETPEERNAME, (uint64_t)udp, at(guest.address), at(&guest.address_length), 0, 0, 0), 0);
    CHECK(!memcmp(guest.address + 2, "\x00\x35\xc0\x00\x02\x35", 6));
    CHECK_EQ(call(KSOCK_RECVFROM, (uint64_t)udp, at(guest.data), sizeof(guest.data), 0, 0, 0), 6);
    memcpy(guest.data, "other", 5);
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)udp, at(guest.data), 5, 0, 0, 0), -LINUX_EACCES);
    CHECK_EQ(routed, 3);
    // Any other UDP connect is routed.
    put_inet("192.0.2.1", 123);
    CHECK_EQ(call(KSOCK_CONNECT, (uint64_t)udp, at(guest.address), 16, 0, 0, 0), -LINUX_EACCES);
    CHECK_EQ(routed, 4);

    // A TCP connection to a name server is answered by the kernel: connect succeeds without a
    // route, and each framed query written is answered by a framed reply to read.
    int dns_tcp = (int)call(KSOCK_SOCKET, 2, 1, 0, 0, 0, 0);
    CHECK(dns_tcp >= 0);
    put_inet("192.0.2.53", 53);
    CHECK_EQ(call(KSOCK_CONNECT, (uint64_t)dns_tcp, at(guest.address), 16, 0, 0, 0), 0);
    CHECK_EQ(routed, 4);
    CHECK_EQ(call(KSOCK_CONNECT, (uint64_t)dns_tcp, at(guest.address), 16, 0, 0, 0), -LINUX_EISCONN);
    // Two queries, the second split across writes: "\0\2Q3" "\0\3Q" "45".
    memcpy(guest.data, "\0\2Q3\0\3Q", 7);
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)dns_tcp, at(guest.data), 7, 0, 0, 0), 7);
    CHECK_EQ(answered, 3);
    CHECK_EQ(last_transport, KERNEL_EGRESS_STREAM);
    memcpy(guest.data, "45", 2);
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)dns_tcp, at(guest.data), 2, 0, 0, 0), 2);
    CHECK_EQ(answered, 4);
    memset(guest.data, 0, sizeof(guest.data));
    CHECK_EQ(call(KSOCK_RECVFROM, (uint64_t)dns_tcp, at(guest.data), 16, 0, 0, 0), 16);
    CHECK(!memcmp(guest.data, "\0\6answer\0\6answer", 16));
    guest.address_length = sizeof(guest.address);
    CHECK_EQ(call(KSOCK_GETPEERNAME, (uint64_t)dns_tcp, at(guest.address), at(&guest.address_length), 0, 0, 0), 0);
    CHECK(!memcmp(guest.address + 2, "\x00\x35\xc0\x00\x02\x35", 6));
    guest.address_length = sizeof(guest.address);
    CHECK_EQ(call(KSOCK_GETSOCKNAME, (uint64_t)dns_tcp, at(guest.address), at(&guest.address_length), 0, 0, 0), 0);
    CHECK_EQ(guest.address_length, 16);
    CHECK_EQ(guest.address[0], 2);
    // A query the hook passes on is exchanged along the route, which refuses it: SERVFAIL comes back.
    // "a" IN A, id 0x1234.
    static const char query[] = "\0\23" "\x12\x34\1\0\0\1\0\0\0\0\0\0" "\1" "a" "\0" "\0\1\0\1";
    memcpy(guest.data, query, sizeof(query) - 1);
    CHECK_EQ(call(KSOCK_SENDTO, (uint64_t)dns_tcp, at(guest.data), sizeof(query) - 1, 0, 0, 0), 21);
    CHECK_EQ(routed, 5);
    memset(guest.data, 0, sizeof(guest.data));
    CHECK_EQ(call(KSOCK_RECVFROM, (uint64_t)dns_tcp, at(guest.data), sizeof(guest.data), 0, 0, 0), 21);
    CHECK(!memcmp(guest.data, "\0\23\x12\x34", 4));
    CHECK_EQ(guest.data[4] & 0x80, 0x80); // a response
    CHECK_EQ(guest.data[5] & 0xf, 2);     // SERVFAIL
    guest_fd_close(&files, dns_tcp);

    guest_fd_close(&files, udp);
    guest_fd_close(&files, tcp);
    kernel_current = NULL;
    return check_result();
}
