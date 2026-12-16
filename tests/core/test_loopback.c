// The instance's loopback network table (core/net/loopback.h; refactor/10-network.md, "Loopback").

#include "check.h"
#include "linux_errno.h"
#include "net/loopback.h"

#include <stdlib.h>
#include <string.h>

static KernelLoopbackTable *table;

static KernelNetSockaddr ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
    const uint8_t ip[4] = {a, b, c, d};
    return (KernelNetSockaddr){kernel_net_ipv4(ip), port};
}

static KernelNetSockaddr ipv6_any(uint16_t port) { return (KernelNetSockaddr){{{0}}, port}; }

static int64_t apply(KernelLoopbackOperation operation, KernelLoopbackName *name, KernelLoopbackName *other) {
    KernelLoopbackName ignored;
    return kernel_loopback_apply(table, operation, name, other ? other : &ignored);
}

// Binds `guest` and returns the name.
static KernelLoopbackName bind_name(int protocol, KernelNetSockaddr guest, uint8_t flags, int64_t *result) {
    static uint32_t descriptions;
    KernelLoopbackName name = {.protocol = (uint8_t)protocol, .flags = flags, .guest = guest,
                               .description = {.index = ++descriptions, .generation = 1}};
    *result = apply(KERNEL_LOOPBACK_BIND, &name, NULL);
    return name;
}

static void reset(void) {
    memset(table, 0, sizeof(*table));
    kernel_loopback_init(table);
}

// Bind takes the port asked for, or an ephemeral one, and a port is the protocol's own.
static void check_bind(void) {
    reset();
    int64_t result;
    KernelLoopbackName first = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 8080), 0, &result);
    CHECK_EQ(result, 0);
    CHECK(first.id != 0);
    CHECK_EQ(first.guest.port, 8080);
    KernelLoopbackName ephemeral = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 0), 0, &result);
    CHECK_EQ(result, 0);
    CHECK(ephemeral.guest.port >= KERNEL_LOOPBACK_EPHEMERAL_LOW && ephemeral.guest.port <= KERNEL_LOOPBACK_EPHEMERAL_HIGH);
    KernelLoopbackName next = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 0), 0, &result);
    CHECK(next.guest.port != ephemeral.guest.port);
    // UDP has ports of its own.
    bind_name(KERNEL_LOOPBACK_UDP, ipv4(127, 0, 0, 1, 8080), 0, &result);
    CHECK_EQ(result, 0);
    // Another address of 127/8 is another name.
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 2, 8080), 0, &result);
    CHECK_EQ(result, 0);
}

// EADDRINUSE, the wildcard covering an address, and SO_REUSEADDR and SO_REUSEPORT.
static void check_in_use(void) {
    reset();
    int64_t result;
    KernelLoopbackName first = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 80), 0, &result);
    KernelLoopbackName other;
    KernelLoopbackName second = {.protocol = KERNEL_LOOPBACK_TCP, .guest = ipv4(127, 0, 0, 1, 80)};
    CHECK_EQ(apply(KERNEL_LOOPBACK_BIND, &second, &other), -LINUX_EADDRINUSE);
    CHECK_EQ(other.id, first.id);
    // The wildcard overlaps every address; the IPv6 one the IPv4 ones too, unless IPv6-only.
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(0, 0, 0, 0, 80), 0, &result);
    CHECK_EQ(result, -LINUX_EADDRINUSE);
    bind_name(KERNEL_LOOPBACK_TCP, ipv6_any(80), 0, &result);
    CHECK_EQ(result, -LINUX_EADDRINUSE);
    bind_name(KERNEL_LOOPBACK_TCP, ipv6_any(80), KERNEL_LOOPBACK_V6ONLY, &result);
    CHECK_EQ(result, 0);
    // SO_REUSEADDR on both: TCP shares while neither listens.
    reset();
    KernelLoopbackName a = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 81), KERNEL_LOOPBACK_REUSEADDR, &result);
    KernelLoopbackName b = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 81), KERNEL_LOOPBACK_REUSEADDR, &result);
    CHECK_EQ(result, 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_LISTEN, &a, NULL), 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_LISTEN, &b, &other), -LINUX_EADDRINUSE);
    CHECK_EQ(other.id, a.id);
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 81), KERNEL_LOOPBACK_REUSEADDR, &result);
    CHECK_EQ(result, -LINUX_EADDRINUSE); // not past a listener
    // SO_REUSEPORT on both: two listeners.
    KernelLoopbackName c = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 82), KERNEL_LOOPBACK_REUSEPORT, &result);
    KernelLoopbackName d = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 82), KERNEL_LOOPBACK_REUSEPORT, &result);
    CHECK_EQ(apply(KERNEL_LOOPBACK_LISTEN, &c, NULL), 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_LISTEN, &d, NULL), 0);
    // UDP with SO_REUSEADDR on both shares.
    bind_name(KERNEL_LOOPBACK_UDP, ipv4(127, 0, 0, 1, 53), KERNEL_LOOPBACK_REUSEADDR, &result);
    bind_name(KERNEL_LOOPBACK_UDP, ipv4(127, 0, 0, 1, 53), KERNEL_LOOPBACK_REUSEADDR, &result);
    CHECK_EQ(result, 0);
    // Unbound, a port is free.
    CHECK_EQ(apply(KERNEL_LOOPBACK_UNBIND, &a, NULL), 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_UNBIND, &b, NULL), 0);
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 81), 0, &result);
    CHECK_EQ(result, 0);
}

// Connect finds a listener (its endpoint), the exact address before the wildcard, or is refused.
static void check_connect(void) {
    reset();
    int64_t result;
    KernelLoopbackName wildcard = bind_name(KERNEL_LOOPBACK_TCP, ipv4(0, 0, 0, 0, 90), KERNEL_LOOPBACK_REUSEPORT, &result);
    KernelLoopbackName exact = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 90), KERNEL_LOOPBACK_REUSEPORT, &result);
    KernelLoopbackName to = {.protocol = KERNEL_LOOPBACK_TCP, .guest = ipv4(127, 0, 0, 1, 90)}, found;
    CHECK_EQ(apply(KERNEL_LOOPBACK_CONNECT, &to, &found), -LINUX_ECONNREFUSED); // nothing listens yet
    wildcard.endpoint = 1;
    apply(KERNEL_LOOPBACK_LISTEN, &wildcard, NULL);
    CHECK_EQ(apply(KERNEL_LOOPBACK_CONNECT, &to, &found), 0);
    CHECK_EQ(found.id, wildcard.id);
    exact.endpoint = 2;
    apply(KERNEL_LOOPBACK_LISTEN, &exact, NULL);
    CHECK_EQ(apply(KERNEL_LOOPBACK_CONNECT, &to, &found), 0);
    CHECK_EQ(found.id, exact.id);
    // The wildcard serves the guest's other addresses, eth0's among them.
    to.guest = ipv4(10, 0, 2, 15, 90);
    CHECK_EQ(apply(KERNEL_LOOPBACK_CONNECT, &to, &found), 0);
    CHECK_EQ(found.id, wildcard.id);
    to.guest = ipv4(127, 0, 0, 1, 91);
    CHECK_EQ(apply(KERNEL_LOOPBACK_CONNECT, &to, &found), -LINUX_ECONNREFUSED);
    // UDP needs no listener.
    KernelLoopbackName udp = bind_name(KERNEL_LOOPBACK_UDP, ipv4(127, 0, 0, 1, 91), 0, &result);
    to.protocol = KERNEL_LOOPBACK_UDP;
    CHECK_EQ(apply(KERNEL_LOOPBACK_CONNECT, &to, &found), 0);
    CHECK_EQ(found.id, udp.id);
    // NEXT walks every name.
    int count = 0;
    KernelLoopbackName cursor = {0};
    while (!apply(KERNEL_LOOPBACK_NEXT, &cursor, &found)) {
        cursor = found;
        ++count;
    }
    CHECK_EQ(count, 3);
}

// A published port: a guest bind on the guest's own address binds the published host address.
static void check_publish(void) {
    reset();
    KernelLoopbackName rule;
    CHECK_EQ(kernel_loopback_parse_publish("8080:80", &rule), 0);
    CHECK_EQ(rule.protocol, KERNEL_LOOPBACK_TCP);
    CHECK_EQ(rule.guest.port, 80);
    CHECK_EQ(rule.host.port, 8080);
    CHECK(kernel_net_sockaddr_equal(&rule.host, &(KernelNetSockaddr){ipv4(0, 0, 0, 0, 8080).address, 8080}));
    CHECK_EQ(kernel_loopback_parse_publish("127.0.0.1:5353:53/udp", &rule), 0);
    CHECK_EQ(rule.protocol, KERNEL_LOOPBACK_UDP);
    CHECK(kernel_net_sockaddr_equal(&rule.host, &(KernelNetSockaddr){ipv4(127, 0, 0, 1, 5353).address, 5353}));
    CHECK_EQ(kernel_loopback_parse_publish("80", &rule), -LINUX_EINVAL);
    CHECK_EQ(kernel_loopback_parse_publish("8080:80/sctp", &rule), -LINUX_EINVAL);
    CHECK_EQ(kernel_loopback_parse_publish("x:8080:80", &rule), -LINUX_EINVAL);
    CHECK_EQ(kernel_loopback_parse_publish("70000:80", &rule), -LINUX_EINVAL);

    CHECK_EQ(kernel_loopback_parse_publish("8080:80", &rule), 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_PUBLISH, &rule, NULL), 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_PUBLISH, &rule, NULL), -LINUX_EEXIST);
    int64_t result;
    // 127.0.0.1 is not the address the host reaches.
    KernelLoopbackName local = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 80), 0, &result);
    CHECK_EQ(result, 0);
    CHECK(!(local.flags & KERNEL_LOOPBACK_PUBLISHED));
    apply(KERNEL_LOOPBACK_UNBIND, &local, NULL);
    KernelLoopbackName published = bind_name(KERNEL_LOOPBACK_TCP, ipv4(0, 0, 0, 0, 80), 0, &result);
    CHECK_EQ(result, 0);
    CHECK(published.flags & KERNEL_LOOPBACK_PUBLISHED);
    CHECK_EQ(published.host.port, 8080);
    // Another protocol's port 80 is not published.
    KernelLoopbackName udp = bind_name(KERNEL_LOOPBACK_UDP, ipv4(0, 0, 0, 0, 80), 0, &result);
    CHECK(!(udp.flags & KERNEL_LOOPBACK_PUBLISHED));

    // Explicit guest IP in -p ([HOST_IP:]HOST_PORT:GUEST_IP:GUEST_PORT) matches binds covering it.
    CHECK_EQ(kernel_loopback_parse_publish("127.0.0.1:1455:127.0.0.1:1455", &rule), 0);
    CHECK(kernel_net_sockaddr_equal(&rule.host, &(KernelNetSockaddr){ipv4(127, 0, 0, 1, 1455).address, 1455}));
    CHECK(kernel_net_sockaddr_equal(&rule.guest, &(KernelNetSockaddr){ipv4(127, 0, 0, 1, 1455).address, 1455}));
    CHECK_EQ(apply(KERNEL_LOOPBACK_PUBLISH, &rule, NULL), 0);
    KernelLoopbackName lo1455 = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 1455), 0, &result);
    CHECK_EQ(result, 0);
    CHECK(lo1455.flags & KERNEL_LOOPBACK_PUBLISHED);
    CHECK_EQ(lo1455.host.port, 1455);
    apply(KERNEL_LOOPBACK_UNBIND, &lo1455, NULL);
}

static int64_t next(void *context, KernelLoopbackName *cursor, KernelLoopbackName *out) {
    (void)context;
    return apply(KERNEL_LOOPBACK_NEXT, cursor, out);
}

// /proc/net/tcp lists listeners by their guest names; udp every bound socket.
static void check_proc(void) {
    reset();
    int64_t result;
    KernelLoopbackName server = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 4242), 0, &result);
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 4243), 0, &result);
    apply(KERNEL_LOOPBACK_LISTEN, &server, NULL);
    bind_name(KERNEL_LOOPBACK_UDP, ipv4(0, 0, 0, 0, 53), 0, &result);
    size_t length;
    char *tcp = kernel_loopback_render_proc(KERNEL_LOOPBACK_TCP, 0, next, NULL, &length);
    CHECK(tcp && strstr(tcp, "   0: 0100007F:1092 00000000:0000 0A "));
    CHECK(tcp && !strstr(tcp, ":1093"));
    CHECK(tcp && !strstr(tcp, "9C41")); // no host port
    char *udp = kernel_loopback_render_proc(KERNEL_LOOPBACK_UDP, 0, next, NULL, &length);
    CHECK(udp && strstr(udp, "   0: 00000000:0035 00000000:0000 07 "));
    char *tcp6 = kernel_loopback_render_proc(KERNEL_LOOPBACK_TCP, 1, next, NULL, &length);
    CHECK(tcp6 && !strstr(tcp6, "   0:"));
    free(tcp);
    free(udp);
    free(tcp6);
}

// TIME_WAIT: a closed connection's name stays taken for a bind but one with SO_REUSEADDR as it had,
// until it expires; a connect does not reach it; a connection with no name gets one.
static void check_time_wait(void) {
    reset();
    int64_t result, later = INT64_MAX;
    KernelLoopbackName closed = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 70), KERNEL_LOOPBACK_REUSEADDR, &result);
    closed.expires = later;
    CHECK_EQ(apply(KERNEL_LOOPBACK_TIME_WAIT, &closed, NULL), 0);
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 70), 0, &result);
    CHECK_EQ(result, -LINUX_EADDRINUSE);
    KernelLoopbackName again = bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 70), KERNEL_LOOPBACK_REUSEADDR, &result);
    CHECK_EQ(result, 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_LISTEN, &again, NULL), 0);
    CHECK_EQ(apply(KERNEL_LOOPBACK_UNBIND, &again, NULL), 0);
    KernelLoopbackName to = {.protocol = KERNEL_LOOPBACK_TCP, .guest = ipv4(127, 0, 0, 1, 70)}, found;
    CHECK_EQ(apply(KERNEL_LOOPBACK_CONNECT, &to, &found), -LINUX_ECONNREFUSED);
    // Without SO_REUSEADDR when it closed: no bind gets it.
    KernelLoopbackName accepted = {.guest = ipv4(127, 0, 0, 1, 71), .expires = later};
    CHECK_EQ(apply(KERNEL_LOOPBACK_TIME_WAIT, &accepted, NULL), 0);
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 71), KERNEL_LOOPBACK_REUSEADDR, &result);
    CHECK_EQ(result, -LINUX_EADDRINUSE);
    // Expired: free.
    KernelLoopbackName old = {.guest = ipv4(127, 0, 0, 1, 72), .expires = 0};
    CHECK_EQ(apply(KERNEL_LOOPBACK_TIME_WAIT, &old, NULL), 0);
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 72), 0, &result);
    CHECK_EQ(result, 0);
    // A full table: the oldest TIME_WAIT name gives way to a bind.
    reset();
    for (int index = 0; index < KERNEL_LOOPBACK_NAMES; ++index) {
        KernelLoopbackName name = {.guest = ipv4(127, 0, 1, 1, (uint16_t)(1000 + index)), .expires = later - KERNEL_LOOPBACK_NAMES + index};
        CHECK_EQ(apply(KERNEL_LOOPBACK_TIME_WAIT, &name, NULL), 0);
    }
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 0, 1, 73), 0, &result);
    CHECK_EQ(result, 0);
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 1, 1, 1000), 0, &result);
    CHECK_EQ(result, 0); // the oldest went
    bind_name(KERNEL_LOOPBACK_TCP, ipv4(127, 0, 1, 1, 1002), 0, &result);
    CHECK_EQ(result, -LINUX_EADDRINUSE);
}

int main(void) {
    table = malloc(sizeof(*table));
    if (!table) return 1;
    check_bind();
    check_in_use();
    check_connect();
    check_publish();
    check_proc();
    check_time_wait();
    free(table);
    return check_result();
}
