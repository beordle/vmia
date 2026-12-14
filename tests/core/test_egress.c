// The egress handler's configuration (core/net/egress.c), the SOCKS5 client state machine and
// datagram header codec (core/net/socks5.c), and the HTTP CONNECT client (core/net/http_connect.c).

#include "check.h"

#include "core/linux_errno.h"
#include "core/net/egress.h"
#include "core/net/http_connect.h"
#include "core/net/tunnel.h"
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
    CHECK(kernel_egress_parse("http://proxy.example:3128", &config) != NULL);
    CHECK(kernel_egress_parse("https://127.0.0.1:3128", &config) != NULL);
}

// An HTTP proxy carries connections and refuses datagrams; its setting may end in "/", as a URL.
static void test_parse_http(void) {
    KernelEgressConfig config;
    CHECK(!kernel_egress_parse("http://127.0.0.1:42533/", &config));
    CHECK_EQ(config.proxy.kind, KERNEL_PROXY_HTTP);
    CHECK_EQ(config.proxy.server.port, 42533);
    const KernelEgress *egress = kernel_egress_of(&config);
    KernelNetEndpoint destination = inet(192, 0, 2, 1, 443);
    KernelEgressRoute route;
    egress->route(egress, KERNEL_EGRESS_STREAM, &destination, &route);
    CHECK_EQ(route.action, KERNEL_EGRESS_PROXY);
    CHECK_EQ(route.proxy->kind, KERNEL_PROXY_HTTP);
    egress->route(egress, KERNEL_EGRESS_DATAGRAM, &destination, &route);
    CHECK_EQ(route.action, KERNEL_EGRESS_REFUSE);
    CHECK_EQ(route.error, LINUX_ENETUNREACH);
    CHECK(!kernel_egress_parse("http://a%3ab:c@[::1]:8080", &config));
    CHECK(!strcmp(config.proxy.username, "a:b") && !strcmp(config.proxy.password, "c"));
}

// A member keeps no credentials where the broker makes the connections.
static void test_forget_credentials(void) {
    char spec[] = "socks5://us%20er:p@ss@127.0.0.1:1080";
    kernel_egress_strip_credentials(spec);
    CHECK(!strcmp(spec, "socks5://127.0.0.1:1080"));
    char plain[] = "http://127.0.0.1:3128";
    kernel_egress_strip_credentials(plain);
    CHECK(!strcmp(plain, "http://127.0.0.1:3128"));
    kernel_egress_strip_credentials(NULL);
    KernelEgressConfig config;
    CHECK(!kernel_egress_parse("http://user:secret@127.0.0.1:3128", &config));
    kernel_egress_forget_credentials(&config);
    CHECK(!config.proxy.username[0] && !config.proxy.password[0]);
    CHECK_EQ(config.action, KERNEL_EGRESS_PROXY);
    CHECK_EQ(config.proxy.server.port, 3128);
}

// The setting alone says whether the guest has a network, and what becomes of its DNS by default:
// directly, nothing is intercepted; through a proxy, fake-ip answers, which the proxy resolves; "",
// nothing either way. remote needs a SOCKS5 proxy, which carries its queries.
static void test_defaults(void) {
    KernelEgressConfig config;
    unsigned line;
    CHECK(!kernel_egress_parse(NULL, &config));
    CHECK(kernel_egress_reaches_outside(&config));
    CHECK(!kernel_egress_set_dns(&config, NULL, &line));
    CHECK(!config.dns && !kernel_egress_of(&config));
    CHECK(!kernel_egress_parse("deny", &config));
    CHECK(!kernel_egress_reaches_outside(&config));
    CHECK(!kernel_egress_set_dns(&config, NULL, &line));
    CHECK(!config.dns);

    static const char *const proxies[] = {"socks5://127.0.0.1:1080", "http://127.0.0.1:3128"};
    for (size_t i = 0; i < 2; ++i) {
        CHECK(!kernel_egress_parse(proxies[i], &config));
        CHECK(kernel_egress_reaches_outside(&config));
        CHECK(!kernel_egress_set_dns(&config, NULL, &line));
        CHECK(config.dns != NULL);
        kernel_egress_release(&config);
        CHECK(!kernel_egress_set_dns(&config, "", &line));
        CHECK(!config.dns);
    }
    CHECK(!kernel_egress_parse("http://127.0.0.1:3128", &config));
    CHECK(kernel_egress_set_dns(&config, "remote:192.0.2.53", &line) != NULL);
}

// Runs the request side of `http` and checks it is `expected`.
static void check_request(KernelHttpConnect *http, const char *expected) {
    size_t size;
    const uint8_t *bytes = kernel_http_connect_output(http, &size);
    CHECK_EQ(size, strlen(expected));
    CHECK(!memcmp(bytes, expected, size));
    kernel_http_connect_sent(http, size / 2); // a short send leaves the rest
    bytes = kernel_http_connect_output(http, &size);
    CHECK_EQ(size, strlen(expected) - strlen(expected) / 2);
    CHECK(!memcmp(bytes, expected + strlen(expected) / 2, size));
    kernel_http_connect_sent(http, size);
    CHECK_EQ(http->want, KERNEL_HTTP_CONNECT_READ);
}

// Gives `reply` a byte at a time, as the header is read; returns how many bytes it took.
static size_t give_reply(KernelHttpConnect *http, const char *reply) {
    size_t taken = 0;
    for (; reply[taken] && http->want == KERNEL_HTTP_CONNECT_READ; ++taken) {
        size_t size;
        uint8_t *slot = kernel_http_connect_input(http, &size);
        CHECK_EQ(size, 1u);
        *slot = (uint8_t)reply[taken];
        kernel_http_connect_received(http, 1);
    }
    return taken;
}

static void test_http_connect(void) {
    KernelEgressConfig config;
    CHECK(!kernel_egress_parse("http://127.0.0.1:3128", &config));
    KernelHttpConnect http;
    KernelNetEndpoint name = {.family = KERNEL_NET_NAME, .port = 443};
    strcpy(name.name, "example.com");
    kernel_http_connect_start(&http, &config.proxy, &name);
    check_request(&http, "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n");
    // The header ends the exchange; the destination's first bytes after it stay in the tunnel.
    static const char reply[] = "HTTP/1.1 200 Connection established\r\nVia: proxy\r\n\r\nSSH-2.0";
    CHECK_EQ(give_reply(&http, reply), sizeof(reply) - 1 - 7);
    CHECK_EQ(http.want, KERNEL_HTTP_CONNECT_DONE);
    CHECK_EQ(http.status, 200);

    // Basic credentials; an IPv6 destination in brackets.
    CHECK(!kernel_egress_parse("http://Aladdin:open%20sesame@127.0.0.1:3128", &config));
    KernelNetEndpoint v6 = {.family = KERNEL_NET_INET6, .port = 8443, .address = {0x20, 0x01, 0x0d, 0xb8, [15] = 1}};
    kernel_http_connect_start(&http, &config.proxy, &v6);
    check_request(&http, "CONNECT [2001:db8:0:0:0:0:0:1]:8443 HTTP/1.1\r\nHost: [2001:db8:0:0:0:0:0:1]:8443\r\n"
                         "Proxy-Authorization: Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ==\r\n\r\n");
    give_reply(&http, "HTTP/1.0 200 OK\r\n\r\n");
    CHECK_EQ(http.want, KERNEL_HTTP_CONNECT_DONE);

    // Failures: the status says which errno; a reply that is not HTTP, or the proxy hanging up.
    static const struct {
        const char *reply;
        int error;
    } failures[] = {
        {"HTTP/1.1 403 Forbidden\r\n\r\n", LINUX_EACCES},
        {"HTTP/1.1 407 Proxy Authentication Required\r\n\r\n", LINUX_EACCES},
        {"HTTP/1.1 502 Bad Gateway\r\n\r\n", LINUX_ECONNREFUSED},
        {"HTTP/1.1 504 Gateway Timeout\r\n\r\n", LINUX_ETIMEDOUT},
        {"SSH-2.0-OpenSSH\r\n\r\n", LINUX_EPROTO},
    };
    KernelNetEndpoint address = inet(192, 0, 2, 7, 80);
    for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
        kernel_http_connect_start(&http, &config.proxy, &address);
        size_t size;
        kernel_http_connect_output(&http, &size);
        kernel_http_connect_sent(&http, size);
        give_reply(&http, failures[i].reply);
        CHECK_EQ(http.want, KERNEL_HTTP_CONNECT_FAILED);
        CHECK_EQ(http.error, failures[i].error);
    }
    kernel_http_connect_start(&http, &config.proxy, &address);
    size_t size;
    kernel_http_connect_output(&http, &size);
    kernel_http_connect_sent(&http, size);
    give_reply(&http, "HTTP/1.1 200");
    kernel_http_connect_received(&http, 0);
    CHECK_EQ(http.error, LINUX_ECONNRESET);
}

// The tunnel speaks the proxy's protocol, and an HTTP proxy has no UDP association.
static void test_tunnel(void) {
    KernelEgressConfig config;
    CHECK(!kernel_egress_parse("http://127.0.0.1:3128", &config));
    KernelTunnel tunnel;
    KernelNetEndpoint address = inet(192, 0, 2, 7, 80);
    kernel_tunnel_start(&tunnel, &config.proxy, KERNEL_SOCKS5_UDP_ASSOCIATE, &address);
    CHECK_EQ(kernel_tunnel_want(&tunnel), KERNEL_TUNNEL_FAILED);
    CHECK_EQ(kernel_tunnel_error(&tunnel), LINUX_ENETUNREACH);
    kernel_tunnel_start(&tunnel, &config.proxy, KERNEL_SOCKS5_CONNECT, &address);
    size_t size;
    const uint8_t *bytes = kernel_tunnel_output(&tunnel, &size);
    CHECK(size > 8 && !memcmp(bytes, "CONNECT ", 8));
    CHECK(!kernel_egress_parse("socks5://127.0.0.1:1080", &config));
    kernel_tunnel_start(&tunnel, &config.proxy, KERNEL_SOCKS5_CONNECT, &address);
    bytes = kernel_tunnel_output(&tunnel, &size);
    CHECK(size >= 3 && bytes[0] == 5);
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
    KernelEgressProxy proxy = {.server = inet(127, 0, 0, 1, 1080)};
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
    KernelEgressProxy proxy = {.server = inet(127, 0, 0, 1, 1080), .username = "user", .password = "pw"};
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
    KernelEgressProxy proxy = {.server = inet(127, 0, 0, 1, 1080)};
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
    KernelEgressProxy proxy = {.server = inet(127, 0, 0, 1, 1080), .username = "u", .password = "p"};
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
    KernelEgressProxy anonymous = {.server = proxy.server};
    kernel_socks5_start(&socks, &anonymous, KERNEL_SOCKS5_CONNECT, &destination);
    take_output(&socks, "\x05\x01\x00", 3, 100);
    give_input(&socks, "\x05\x02", 2, 100);
    CHECK_EQ(socks.error, LINUX_EPROTO);

    kernel_socks5_fail(&socks, LINUX_ETIMEDOUT);
    CHECK_EQ(socks.want, KERNEL_SOCKS5_FAILED);
    CHECK_EQ(socks.error, LINUX_ETIMEDOUT);
}

static void test_udp_associate(void) {
    KernelEgressProxy proxy = {.server = inet(127, 0, 0, 1, 1080)};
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
    test_parse_http();
    test_defaults();
    test_forget_credentials();
    test_http_connect();
    test_tunnel();
    test_local();
    test_connect_without_auth();
    test_connect_with_auth();
    test_failures();
    test_udp_associate();
    test_udp_header();
    return check_result();
}
