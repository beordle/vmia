// The egress handler's configuration (core/net/egress.c) and the SOCKS5 client state machine and
// datagram header codec (core/net/socks5.c).

#include "check.h"

#include "core/errno_map.h"
#include "core/net/egress.h"
#include "core/net/socks5.h"

#include <string.h>

static KernelNetEndpoint inet(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
    return (KernelNetEndpoint){.family = KERNEL_NET_INET, .port = port, .address = {a, b, c, d}};
}

static void test_parse(void) {
    KernelEgressConfig config;
    CHECK(!kernel_egress_parse(NULL, &config));
    CHECK(!kernel_egress_of(&config));
    CHECK(!kernel_egress_parse("direct", &config));
    CHECK(!kernel_egress_of(&config));

    CHECK(!kernel_egress_parse("deny", &config));
    const KernelEgress *egress = kernel_egress_of(&config);
    CHECK(egress != NULL);
    KernelNetEndpoint destination = inet(192, 0, 2, 1, 80);
    KernelEgressRoute route;
    egress->route(egress, KERNEL_EGRESS_STREAM, &destination, &route);
    CHECK_EQ(route.action, KERNEL_EGRESS_REFUSE);
    CHECK_EQ(route.error, LINUX_ENETUNREACH);

    CHECK(!kernel_egress_parse("socks5://127.0.0.1:1080", &config));
    egress = kernel_egress_of(&config);
    egress->route(egress, KERNEL_EGRESS_DATAGRAM, &destination, &route);
    CHECK_EQ(route.action, KERNEL_EGRESS_PROXY);
    CHECK_EQ(route.proxy->server.family, KERNEL_NET_INET);
    CHECK_EQ(route.proxy->server.port, 1080);
    CHECK(!memcmp(route.proxy->server.address, "\x7f\0\0\1", 4));
    CHECK_EQ(route.proxy->username[0], 0);

    // Credentials with escapes; the last "@" ends them.
    CHECK(!kernel_egress_parse("socks5://us%20er:p@ss%3a@[2001:db8::1]:9050", &config));
    CHECK(!strcmp(config.proxy.username, "us er"));
    CHECK(!strcmp(config.proxy.password, "p@ss:"));
    CHECK_EQ(config.proxy.server.family, KERNEL_NET_INET6);
    CHECK_EQ(config.proxy.server.port, 9050);
    static const uint8_t v6[16] = {0x20, 0x01, 0x0d, 0xb8, [15] = 1};
    CHECK(!memcmp(config.proxy.server.address, v6, 16));
    CHECK(!kernel_egress_parse("socks5://user@[::1]:1", &config));
    CHECK(!strcmp(config.proxy.username, "user") && !config.proxy.password[0]);
    static const uint8_t loopback6[16] = {[15] = 1};
    CHECK(!memcmp(config.proxy.server.address, loopback6, 16));

    // Malformed settings say so.
    CHECK(kernel_egress_parse("socks4://127.0.0.1:1080", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://proxy.example:1080", &config) != NULL); // names are not resolved
    CHECK(kernel_egress_parse("socks5://127.0.0.1", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://127.0.0.1:0", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://127.0.0.1:65536", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://1.2.3:80", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://[1::2::3]:80", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://u%2:p@127.0.0.1:1", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://:p@127.0.0.1:1", &config) != NULL);
    CHECK(kernel_egress_parse("socks5://u%00:p@127.0.0.1:1", &config) != NULL);
}

static void test_local(void) {
    KernelNetEndpoint endpoint = inet(127, 1, 2, 3, 80);
    CHECK(kernel_net_is_local(&endpoint));
    endpoint = inet(0, 0, 0, 0, 80);
    CHECK(kernel_net_is_local(&endpoint));
    endpoint = inet(10, 0, 0, 1, 80);
    CHECK(!kernel_net_is_local(&endpoint));
    endpoint = (KernelNetEndpoint){.family = KERNEL_NET_INET6, .address = {[15] = 1}};
    CHECK(kernel_net_is_local(&endpoint));
    endpoint = (KernelNetEndpoint){.family = KERNEL_NET_INET6, .address = {[10] = 0xff, [11] = 0xff, [12] = 127, [15] = 1}};
    CHECK(kernel_net_is_local(&endpoint));
    endpoint = (KernelNetEndpoint){.family = KERNEL_NET_INET6, .address = {0x20, 0x01, [15] = 1}};
    CHECK(!kernel_net_is_local(&endpoint));
    endpoint = (KernelNetEndpoint){.family = KERNEL_NET_NAME, .name = "localhost"};
    CHECK(!kernel_net_is_local(&endpoint)); // a name is the handler's to judge

    char text[64];
    endpoint = (KernelNetEndpoint){.family = KERNEL_NET_INET6, .port = 53, .address = {0x20, 0x01, 0x0d, 0xb8, [15] = 1}};
    kernel_net_format(&endpoint, text, sizeof(text));
    CHECK(!strcmp(text, "[2001:db8:0:0:0:0:0:1]:53"));
    endpoint = inet(192, 0, 2, 1, 80);
    kernel_net_format(&endpoint, text, sizeof(text));
    CHECK(!strcmp(text, "192.0.2.1:80"));
}

// Takes what the machine has to send, which must be `expected`, in pieces of at most `piece`.
static int take_output(KernelSocks5 *socks, const void *expected, size_t size, size_t piece) {
    size_t at = 0;
    while (socks->want == KERNEL_SOCKS5_WRITE) {
        size_t available;
        const uint8_t *bytes = kernel_socks5_output(socks, &available);
        size_t count = available < piece ? available : piece;
        if (at + count > size || memcmp(bytes, (const uint8_t *)expected + at, count)) return 0;
        kernel_socks5_sent(socks, count);
        at += count;
    }
    return at == size;
}

// Gives the machine `size` bytes of replies, in pieces of at most `piece`, never more than it
// asks for. Returns how many it took.
static size_t give_input(KernelSocks5 *socks, const void *bytes, size_t size, size_t piece) {
    size_t at = 0;
    while (socks->want == KERNEL_SOCKS5_READ && at < size) {
        size_t wanted;
        uint8_t *into = kernel_socks5_input(socks, &wanted);
        size_t count = wanted < piece ? wanted : piece;
        if (count > size - at) count = size - at;
        memcpy(into, (const uint8_t *)bytes + at, count);
        kernel_socks5_received(socks, count);
        at += count;
    }
    return at;
}

static void test_connect_without_auth(void) {
    KernelSocksProxy proxy = {.server = inet(127, 0, 0, 1, 1080)};
    KernelNetEndpoint destination = inet(192, 0, 2, 10, 80);
    KernelSocks5 socks;
    for (size_t piece = 1; piece <= 64; piece *= 4) {
        kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_CONNECT, &destination);
        CHECK(take_output(&socks, "\x05\x01\x00", 3, piece));
        CHECK_EQ(give_input(&socks, "\x05\x00", 2, piece), 2);
        CHECK(take_output(&socks, "\x05\x01\x00\x01\xc0\x00\x02\x0a\x00\x50", 10, piece));
        // The reply and then data of the connection: only the reply is taken.
        static const uint8_t reply[] = {5, 0, 0, 1, 10, 0, 0, 1, 0x12, 0x34, 'H', 'T', 'T', 'P'};
        CHECK_EQ(give_input(&socks, reply, sizeof(reply), piece), 10);
        CHECK_EQ(socks.want, KERNEL_SOCKS5_DONE);
        CHECK_EQ(socks.bound.family, KERNEL_NET_INET);
        CHECK_EQ(socks.bound.port, 0x1234);
    }
}

static void test_connect_with_auth(void) {
    KernelSocksProxy proxy = {.server = inet(127, 0, 0, 1, 1080), .username = "user", .password = "pw"};
    KernelNetEndpoint destination = {.family = KERNEL_NET_NAME, .port = 443, .name = "example.test"};
    KernelSocks5 socks;
    kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_CONNECT, &destination);
    CHECK(take_output(&socks, "\x05\x02\x00\x02", 4, 100));
    give_input(&socks, "\x05\x02", 2, 100);
    CHECK(take_output(&socks, "\x01\x04user\x02pw", 9, 100));
    give_input(&socks, "\x01\x00", 2, 100);
    CHECK(take_output(&socks, "\x05\x01\x00\x03\x0c" "example.test\x01\xbb", 19, 100));
    // A reply with a name and an IPv6 one.
    give_input(&socks, "\x05\x00\x00\x03\x03" "abc\x00\x35", 10, 100);
    CHECK_EQ(socks.want, KERNEL_SOCKS5_DONE);
    CHECK_EQ(socks.bound.family, KERNEL_NET_NAME);
    CHECK(!strcmp(socks.bound.name, "abc"));
    CHECK_EQ(socks.bound.port, 53);

    destination = (KernelNetEndpoint){.family = KERNEL_NET_INET6, .port = 80, .address = {0x20, 0x01, [15] = 7}};
    kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_CONNECT, &destination);
    take_output(&socks, "\x05\x02\x00\x02", 4, 100);
    give_input(&socks, "\x05\x00", 2, 100); // the server needs no authentication after all
    static const uint8_t request[] = {5, 1, 0, 4, 0x20, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7, 0, 80};
    CHECK(take_output(&socks, request, sizeof(request), 100));
    static const uint8_t reply[] = {5, 0, 0, 4, 0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 1};
    CHECK_EQ(give_input(&socks, reply, sizeof(reply), 3), sizeof(reply));
    CHECK_EQ(socks.want, KERNEL_SOCKS5_DONE);
    CHECK_EQ(socks.bound.family, KERNEL_NET_INET6);
    CHECK_EQ(socks.bound.address[0], 0xfe);
}

// Runs a handshake to the server's answer `answer` to the request and returns its errno.
static int request_fails_with(const void *answer, size_t size) {
    KernelSocksProxy proxy = {.server = inet(127, 0, 0, 1, 1080)};
    KernelNetEndpoint destination = inet(192, 0, 2, 10, 80);
    KernelSocks5 socks;
    kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_CONNECT, &destination);
    take_output(&socks, "\x05\x01\x00", 3, 100);
    give_input(&socks, "\x05\x00", 2, 100);
    take_output(&socks, "\x05\x01\x00\x01\xc0\x00\x02\x0a\x00\x50", 10, 100);
    give_input(&socks, answer, size, 100);
    return socks.want == KERNEL_SOCKS5_FAILED ? socks.error : 0;
}

static void test_failures(void) {
    CHECK_EQ(request_fails_with("\x05\x05\x00\x01\0\0\0\0\0\0", 10), LINUX_ECONNREFUSED);
    CHECK_EQ(request_fails_with("\x05\x01\x00\x01\0\0\0\0\0\0", 10), LINUX_ECONNREFUSED);
    CHECK_EQ(request_fails_with("\x05\x02\x00\x01\0\0\0\0\0\0", 10), LINUX_EACCES);
    CHECK_EQ(request_fails_with("\x05\x03\x00\x01\0\0\0\0\0\0", 10), LINUX_ENETUNREACH);
    CHECK_EQ(request_fails_with("\x05\x04\x00\x01\0\0\0\0\0\0", 10), LINUX_EHOSTUNREACH);
    CHECK_EQ(request_fails_with("\x05\x06\x00\x01\0\0\0\0\0\0", 10), LINUX_ETIMEDOUT);
    CHECK_EQ(request_fails_with("\x05\x07\x00\x01\0\0\0\0\0\0", 10), LINUX_EOPNOTSUPP);
    CHECK_EQ(request_fails_with("\x05\x08\x00\x01\0\0\0\0\0\0", 10), LINUX_EAFNOSUPPORT);
    CHECK_EQ(request_fails_with("\x04\x00\x00\x01\0\0\0\0\0\0", 10), LINUX_EPROTO); // not SOCKS5
    CHECK_EQ(request_fails_with("\x05\x00\x00\x09\0\0\0\0\0\0", 10), LINUX_EPROTO); // unknown ATYP
    CHECK_EQ(request_fails_with("\x05\x00", 2), 0);                                // still reading
    CHECK_EQ(request_fails_with("", 0), 0);

    // The server closes the connection.
    KernelSocksProxy proxy = {.server = inet(127, 0, 0, 1, 1080), .username = "u", .password = "p"};
    KernelNetEndpoint destination = inet(192, 0, 2, 10, 80);
    KernelSocks5 socks;
    kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_CONNECT, &destination);
    take_output(&socks, "\x05\x02\x00\x02", 4, 100);
    kernel_socks5_received(&socks, 0);
    CHECK_EQ(socks.want, KERNEL_SOCKS5_FAILED);
    CHECK_EQ(socks.error, LINUX_ECONNRESET);

    // No acceptable method; credentials refused; a method that was not offered.
    kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_CONNECT, &destination);
    take_output(&socks, "\x05\x02\x00\x02", 4, 100);
    give_input(&socks, "\x05\xff", 2, 100);
    CHECK_EQ(socks.error, LINUX_EACCES);
    kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_CONNECT, &destination);
    take_output(&socks, "\x05\x02\x00\x02", 4, 100);
    give_input(&socks, "\x05\x02", 2, 100);
    CHECK(take_output(&socks, "\x01\x01u\x01p", 5, 100));
    give_input(&socks, "\x01\x01", 2, 100);
    CHECK_EQ(socks.want, KERNEL_SOCKS5_FAILED);
    CHECK_EQ(socks.error, LINUX_EACCES);
    KernelSocksProxy anonymous = {.server = proxy.server};
    kernel_socks5_start(&socks, &anonymous, KERNEL_SOCKS5_CONNECT, &destination);
    take_output(&socks, "\x05\x01\x00", 3, 100);
    give_input(&socks, "\x05\x02", 2, 100);
    CHECK_EQ(socks.error, LINUX_EPROTO);

    kernel_socks5_fail(&socks, LINUX_ETIMEDOUT);
    CHECK_EQ(socks.want, KERNEL_SOCKS5_FAILED);
    CHECK_EQ(socks.error, LINUX_ETIMEDOUT);
}

static void test_udp_associate(void) {
    KernelSocksProxy proxy = {.server = inet(127, 0, 0, 1, 1080)};
    KernelNetEndpoint any = {.family = KERNEL_NET_INET};
    KernelSocks5 socks;
    kernel_socks5_start(&socks, &proxy, KERNEL_SOCKS5_UDP_ASSOCIATE, &any);
    take_output(&socks, "\x05\x01\x00", 3, 100);
    give_input(&socks, "\x05\x00", 2, 100);
    CHECK(take_output(&socks, "\x05\x03\x00\x01\0\0\0\0\0\0", 10, 100));
    give_input(&socks, "\x05\x00\x00\x01\x7f\x00\x00\x01\x9c\x40", 10, 100);
    CHECK_EQ(socks.want, KERNEL_SOCKS5_DONE);
    CHECK_EQ(socks.bound.port, 40000);
}

static void test_udp_header(void) {
    uint8_t datagram[KERNEL_SOCKS5_UDP_HEADER_MAX + 4];
    KernelNetEndpoint destination = inet(192, 0, 2, 10, 7), source;
    size_t header = kernel_socks5_udp_header(&destination, datagram);
    CHECK_EQ(header, 10);
    CHECK(!memcmp(datagram, "\0\0\0\x01\xc0\x00\x02\x0a\x00\x07", 10));
    memcpy(datagram + header, "data", 4);
    CHECK_EQ(kernel_socks5_udp_parse(datagram, header + 4, &source), 10);
    CHECK_EQ(source.family, KERNEL_NET_INET);
    CHECK_EQ(source.port, 7);
    CHECK(!memcmp(source.address, destination.address, 4));

    destination = (KernelNetEndpoint){.family = KERNEL_NET_NAME, .port = 53, .name = "dns.test"};
    header = kernel_socks5_udp_header(&destination, datagram);
    CHECK_EQ(header, 3 + 1 + 1 + 8 + 2);
    CHECK_EQ(kernel_socks5_udp_parse(datagram, header, &source), header);
    CHECK(!strcmp(source.name, "dns.test"));

    destination = (KernelNetEndpoint){.family = KERNEL_NET_INET6, .port = 1, .address = {1, [15] = 2}};
    header = kernel_socks5_udp_header(&destination, datagram);
    CHECK_EQ(header, 3 + 1 + 16 + 2);
    CHECK_EQ(kernel_socks5_udp_parse(datagram, header, &source), header);
    CHECK_EQ(source.family, KERNEL_NET_INET6);

    // Fragments, short and malformed datagrams are dropped.
    destination = inet(1, 2, 3, 4, 5);
    header = kernel_socks5_udp_header(&destination, datagram);
    datagram[2] = 1; // FRAG
    CHECK_EQ(kernel_socks5_udp_parse(datagram, header, &source), 0);
    datagram[2] = 0;
    datagram[0] = 1; // RSV
    CHECK_EQ(kernel_socks5_udp_parse(datagram, header, &source), 0);
    datagram[0] = 0;
    CHECK_EQ(kernel_socks5_udp_parse(datagram, header - 1, &source), 0);
    CHECK_EQ(kernel_socks5_udp_parse(datagram, 3, &source), 0);
    datagram[3] = 9; // ATYP
    CHECK_EQ(kernel_socks5_udp_parse(datagram, header, &source), 0);
    static const uint8_t empty_name[] = {0, 0, 0, 3, 0, 0, 53};
    CHECK_EQ(kernel_socks5_udp_parse(empty_name, sizeof(empty_name), &source), 0);
}

int main(void) {
    test_parse();
    test_local();
    test_connect_without_auth();
    test_connect_with_auth();
    test_failures();
    test_udp_associate();
    test_udp_header();
    return check_result();
}
