// Guest sockets and the instance's egress handler (core/socket.c, core/net/egress.h): the handler
// is asked for destinations that are not local, its refusals are the calls' errors, and the DNS
// hook's answers are received as datagrams from the name server.

#include "check.h"

#include "errno_map.h"
#include "host_events.h"
#include "instance.h"
#include "net/egress.h"
#include "socket.h"
#include "task.h"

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

static void test_route(const KernelEgress *egress, KernelEgressTransport transport, KernelNetEndpoint *destination,
                       KernelEgressRoute *route) {
    (void)egress, (void)transport;
    ++routed;
    *route = (KernelEgressRoute){.action = KERNEL_EGRESS_REFUSE, .error = LINUX_EACCES};
    (void)destination;
}

static int64_t test_dns(const KernelEgress *egress, const KernelNetEndpoint *server, const uint8_t *query, size_t size,
                        uint8_t *answer, size_t capacity) {
    (void)egress;
    if (size < 1 || query[0] != 'Q') return 0; // not ours: routed as any datagram
    last_server = *server;
    ++answered;
    static const char reply[] = "answer";
    if (capacity < sizeof(reply) - 1) return -LINUX_EMSGSIZE;
    memcpy(answer, reply, sizeof(reply) - 1);
    return (int64_t)sizeof(reply) - 1;
}

static const KernelEgress handler = {.route = test_route, .dns_query = test_dns};
static Instance instance = {.egress = &handler};
static KernelProcess process = {.instance = &instance};
static KernelTask task = {.process = &process};

static int64_t call(GuestOperation op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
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
    int tcp = (int)call(GUEST_SOCKET, 2, 1, 0, 0, 0, 0);
    CHECK(tcp >= 0);
    put_inet("192.0.2.1", 80);
    CHECK_EQ(call(GUEST_CONNECT, (uint64_t)tcp, at(guest.address), 16, 0, 0, 0), -LINUX_EACCES);
    CHECK_EQ(routed, 1);
    put_inet("127.0.0.1", 9); // the discard port: refused, or reached, but directly
    int64_t result = call(GUEST_CONNECT, (uint64_t)tcp, at(guest.address), 16, 0, 0, 0);
    CHECK(result == 0 || result == -LINUX_ECONNREFUSED);
    CHECK_EQ(routed, 1);

    // A query to a name server: the DNS hook answers it, before any route.
    int udp = (int)call(GUEST_SOCKET, 2, 2 | GUEST_EVENT_NONBLOCK, 0, 0, 0, 0);
    CHECK(udp >= 0);
    put_inet("192.0.2.53", 53);
    memcpy(guest.data, "Query", 5);
    CHECK_EQ(call(GUEST_SENDTO, (uint64_t)udp, at(guest.data), 5, 0, at(guest.address), 16), 5);
    CHECK_EQ(answered, 1);
    CHECK_EQ(routed, 1);
    CHECK_EQ(last_server.family, KERNEL_NET_INET);
    CHECK_EQ(last_server.port, 53);
    CHECK(!memcmp(last_server.address, "\xc0\x00\x02\x35", 4));
    // The answer is there to read: the socket is readable, and the answer comes from the server.
    GuestPollFd poll_fd = {.fd = udp, .events = GUEST_EVENT_IN};
    int64_t no_wait = 0;
    CHECK_EQ(host_events.poll(&poll_fd, 1, &no_wait), 1);
    CHECK_EQ(poll_fd.revents, GUEST_EVENT_IN);
    memset(&guest.address, 0, sizeof(guest.address));
    guest.address_length = sizeof(guest.address);
    memset(guest.data, 0, sizeof(guest.data));
    CHECK_EQ(call(GUEST_RECVFROM, (uint64_t)udp, at(guest.data), sizeof(guest.data), 0, at(guest.address),
                  at(&guest.address_length)),
             6);
    CHECK(!memcmp(guest.data, "answer", 6));
    CHECK_EQ(guest.address_length, 16);
    CHECK(!memcmp(guest.address + 2, "\x00\x35\xc0\x00\x02\x35", 6));
    // Nothing more: a nonblocking receive finds the queue empty.
    CHECK_EQ(call(GUEST_RECVFROM, (uint64_t)udp, at(guest.data), sizeof(guest.data), 0, 0, 0), -LINUX_EAGAIN);

    // A datagram the hook leaves alone is routed: refused here.
    put_inet("192.0.2.53", 53);
    memcpy(guest.data, "other", 5);
    CHECK_EQ(call(GUEST_SENDTO, (uint64_t)udp, at(guest.data), 5, 0, at(guest.address), 16), -LINUX_EACCES);
    CHECK_EQ(routed, 2);
    // A UDP connect is routed too, and the connected peer's queries reach the hook.
    CHECK_EQ(call(GUEST_CONNECT, (uint64_t)udp, at(guest.address), 16, 0, 0, 0), -LINUX_EACCES);
    CHECK_EQ(routed, 3);
    put_inet("127.0.0.53", 53); // a local name server: not routed, but its queries reach the hook
    CHECK_EQ(call(GUEST_CONNECT, (uint64_t)udp, at(guest.address), 16, 0, 0, 0), 0);
    memcpy(guest.data, "Q2", 2);
    CHECK_EQ(call(GUEST_SENDTO, (uint64_t)udp, at(guest.data), 2, 0, 0, 0), 2);
    CHECK_EQ(answered, 2);
    CHECK_EQ(routed, 3);
    CHECK(!memcmp(last_server.address, "\x7f\x00\x00\x35", 4));
    guest.address_length = sizeof(guest.address);
    CHECK_EQ(call(GUEST_GETPEERNAME, (uint64_t)udp, at(guest.address), at(&guest.address_length), 0, 0, 0), 0);
    CHECK(!memcmp(guest.address + 2, "\x00\x35\x7f\x00\x00\x35", 6));

    guest_fd_close(&files, udp);
    guest_fd_close(&files, tcp);
    kernel_current = NULL;
    return check_result();
}
