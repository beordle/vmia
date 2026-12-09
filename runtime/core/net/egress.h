#ifndef ELF_RUNTIME_CORE_NET_EGRESS_H
#define ELF_RUNTIME_CORE_NET_EGRESS_H

// Where the guest's network traffic goes (refactor/10-network.md). There is no network stack of
// the guest's own: a guest AF_INET or AF_INET6 socket is a host socket (core/net/socket.c), and the
// instance's egress handler is asked at the system calls that pick a destination: connect of a
// TCP socket, and sendto, sendmsg and connect of a UDP socket. For each destination it answers
// direct (the plain host socket, as without a handler), through a proxy (a SOCKS5 server,
// core/net/socks5.h, or an HTTP proxy's CONNECT, core/net/http_connect.h), or refused. Loopback destinations and AF_UNIX sockets never reach it. It
// also sees every DNS query on its way to a name server first (dns_query), which the configured
// handler gives its DNS strategies (core/net/dns.h).
//
// The handler belongs to the instance (core/instance/instance.h, Instance.egress): every process of an
// instance sees the same one, and the launcher configures it. What it holds (a proxy's
// credentials) never reaches the guest: it is not in the guest's environment, files or memory.
//
// Pure: no host calls. The host socket calls stay in core/net/socket.c.

#include "identity.h"

#include <stddef.h>
#include <stdint.h>

// A destination: an IPv4 or IPv6 address, or a domain name (however the handler learned it), and
// a port.
typedef enum {
    KERNEL_NET_INET = 1,  // address[0..3]
    KERNEL_NET_INET6,     // address[0..15]
    KERNEL_NET_NAME,      // name, 1..255 bytes
} KernelNetFamily;

typedef struct KernelNetEndpoint {
    uint16_t family; // KernelNetFamily
    uint16_t port;   // host byte order
    uint8_t address[16];
    char name[256];  // NUL-terminated
} KernelNetEndpoint;

// True for the destinations that stay in the guest and never go through a handler: those
// kernel_net_classify (core/net/identity.h) does not call outside. 127.0.0.0/8, ::1,
// ::ffff:127.0.0.0/104, the unspecified addresses (which Linux connects to loopback), the guest's
// own eth0 address, and the gateway, which is the host.
int kernel_net_is_local(const KernelNetEndpoint *endpoint);

// The address of an IPv4 or IPv6 endpoint (all zero for a name), and an endpoint at an address.
KernelNetAddress kernel_net_endpoint_address(const KernelNetEndpoint *endpoint);
KernelNetEndpoint kernel_net_endpoint_at(const KernelNetAddress *address, uint16_t port);

// Writes `endpoint` as text ("1.2.3.4:80", "[::1]:53", "example.com:443"). Returns its length.
size_t kernel_net_format(const KernelNetEndpoint *endpoint, char *out, size_t capacity);

typedef enum {
    KERNEL_EGRESS_STREAM,   // a TCP connection (connect)
    KERNEL_EGRESS_DATAGRAM, // UDP datagrams (sendto, sendmsg, connect of a UDP socket)
} KernelEgressTransport;

typedef enum {
    KERNEL_EGRESS_DIRECT, // the plain host socket
    KERNEL_EGRESS_PROXY,  // through route.proxy
    KERNEL_EGRESS_REFUSE, // the call fails with route.error
} KernelEgressAction;

// What a proxy speaks: SOCKS5 (RFC 1928; core/net/socks5.h), which carries TCP connections and UDP
// datagrams, or HTTP's CONNECT (RFC 9110, section 9.3.6; core/net/http_connect.h), which carries
// TCP connections only. Or a Wisp relay (refactor/40-wisp.md): TCP connections as streams of one
// WebSocket, which the host opens itself (KernelHostNet.connect_relay, core/net/host_net.h), so that
// core speaks no byte of it: what the guest asks for (an address, or the name a fake-ip address
// stands for) is what the host's stream is opened to. Only a host that has such streams takes it
// (RunHost.relay_egress): the WebAssembly host, whose embedder speaks Wisp.
typedef enum {
    KERNEL_PROXY_SOCKS5 = 0,
    KERNEL_PROXY_HTTP = 1,
    KERNEL_PROXY_WISP = 2,
} KernelProxyKind;

enum { KERNEL_EGRESS_RELAY_MAX = 1024 };

// A proxy server: what it speaks, its address (an IPv4 or IPv6 address, never a name), and a
// username and password (RFC 1929's, or HTTP's Basic scheme); an empty username offers none. A
// Wisp relay has no address of its own here: `relay` is its WebSocket URL, which only the host
// opens (any token the relay wants is in its query), and `server` is empty.
typedef struct {
    uint8_t kind; // KernelProxyKind
    KernelNetEndpoint server;
    char username[256];
    char password[256];
    char relay[KERNEL_EGRESS_RELAY_MAX]; // KERNEL_PROXY_WISP: "ws://..." or "wss://...", NUL-terminated
} KernelEgressProxy;

typedef struct {
    KernelEgressAction action;
    int error;                     // REFUSE: a positive Linux errno
    const KernelEgressProxy *proxy; // PROXY; lives as long as the handler
} KernelEgressRoute;

// What the DNS hook makes of one query (KernelEgress.dns_query).
typedef enum {
    // Not the handler's: a UDP query is routed as any datagram (route); a query over TCP goes to
    // the name server the guest connected to, as route says for a connection there.
    KERNEL_EGRESS_DNS_PASS,
    KERNEL_EGRESS_DNS_ANSWER,  // the reply is answer[0..size)
    KERNEL_EGRESS_DNS_FORWARD, // the query goes to `server`, along `route`, over `transport`
    KERNEL_EGRESS_DNS_DROP,    // nothing is sent and nothing comes back
} KernelEgressDnsVerdict;

typedef struct {
    // In: how the guest sent the query (DATAGRAM: a UDP datagram; STREAM: one message of a TCP
    // connection, without its length prefix). FORWARD: how it goes on.
    KernelEgressTransport transport;
    // In: the name server the guest sent it to (the resolv.conf one, or any other). FORWARD: where
    // it goes; the guest still receives the reply from its own server.
    KernelNetEndpoint server;
    KernelEgressRoute route; // FORWARD
    uint8_t *answer;         // in: room for a reply, `capacity` bytes
    size_t capacity;
    size_t size; // ANSWER: the reply's length
    // The instance's answer cache (core/net/dns_cache.h). In: the monotonic clock (ns); `retry`:
    // asked again after waiting for another's exchange (not audited again); `alone`: the caller will
    // not wait (again), so nothing is claimed for it. Out: what the cache made of the query
    // (KernelEgressDnsCache).
    int64_t now;
    uint8_t retry, alone;
    uint8_t cache;
} KernelEgressDns;

typedef enum {
    KERNEL_EGRESS_DNS_UNCACHED, // nothing: report no reply (dns_reply may still be told; it ignores it)
    KERNEL_EGRESS_DNS_CACHE_HIT, // ANSWER from the cache
    // FORWARD or PASS: the query is the instance's pending one; report the reply with dns_reply
    // (a failed exchange too), which wakes waiters when it returns 1.
    KERNEL_EGRESS_DNS_CACHE_CLAIMED,
    // FORWARD or PASS over TCP: an identical exchange is in flight. The caller may wait for the
    // instance's DNS wake point (Instance.dns_settled) and ask again (`retry`), or ask again
    // `alone`.
    KERNEL_EGRESS_DNS_CACHE_BUSY,
} KernelEgressDnsCache;

// The handler. Its functions are called from system calls, with the process locks held, and must
// not block.
typedef struct KernelEgress KernelEgress;
struct KernelEgress {
    // Decides where traffic to `destination` goes. The handler may rewrite *destination: a proxied
    // connection then asks the proxy for the rewritten one (an address mapped back to the name it
    // stands for, say), while the guest goes on seeing its own (getpeername, recvfrom).
    void (*route)(const KernelEgress *egress, KernelEgressTransport transport, KernelNetEndpoint *destination,
                  KernelEgressRoute *route);
    // The DNS hook: every query the guest sends to port 53 comes here first, before it is routed:
    // each UDP datagram (also one to a loopback name server), and each message of a TCP connection
    // to a name server outside, which the socket frames (core/net/socket.c). Returns a
    // KernelEgressDnsVerdict, or a negative Linux errno that the send fails with. NULL: no DNS
    // interception, and port 53 is routed like any other.
    int (*dns_query)(const KernelEgress *egress, const uint8_t *query, size_t size, KernelEgressDns *dns);
    // The reply to a query the hook passed on or forwarded, for its answer cache: `query` is the
    // query of an exchange of the kernel's own (over TCP) along dns->route to dns->server, and
    // reply[0..size) its reply, size 0 when the exchange failed; or `query` is NULL and the reply is
    // a UDP datagram that came from dns->server's port 53, kept only when the instance sent a query
    // it answers. dns->now is the monotonic clock. Returns 1 when waiters of the instance's DNS wake
    // point should look again, else 0. NULL: no cache. Must not block.
    int (*dns_reply)(const KernelEgress *egress, const uint8_t *query, size_t query_size, const KernelEgressDns *dns,
                     const uint8_t *reply, size_t size);
};

// ---- Audit --------------------------------------------------------------------------------------

typedef enum {
    KERNEL_EGRESS_AUDIT_DNS,   // a query, and what the DNS strategies made of it
    KERNEL_EGRESS_AUDIT_ROUTE, // a destination, and where it goes
} KernelEgressAuditKind;

// One decision of the configured handler. The pointers live as long as the call.
typedef struct {
    KernelEgressAuditKind kind;
    KernelEgressTransport transport;
    // DNS: the name asked. ROUTE: the name the destination's address stands for (fake-ip), or NULL.
    const char *name;
    uint16_t type; // DNS: the query type
    // DNS: the keyword of the strategy that decided ("fake-ip", "nxdomain", ...), "" when no rule
    // matched. ROUTE: "direct", "proxy" or "refuse".
    const char *decision;
    const KernelNetEndpoint *destination; // DNS: the guest's name server. ROUTE: as the guest gave it
    // DNS: the name server the query is sent to; NULL when it was answered or passed on as it is.
    // ROUTE: the destination as the proxy is asked for it.
    const KernelNetEndpoint *mapped;
    const KernelNetAddress *addresses; // DNS: the addresses answered
    size_t address_count;
    uint8_t cached; // DNS: answered from the instance's answer cache
} KernelEgressAuditEvent;

typedef struct {
    void (*record)(void *context, const KernelEgressAuditEvent *event); // NULL: no audit
    void *context;
} KernelEgressAudit;

// The sink that writes each decision to standard error when --trace has net
// (core/net/egress_trace.c); no sink otherwise. kernel_egress_attach sets it on every host when the
// launcher set none.
KernelEgressAudit kernel_egress_trace_audit(void);

// ---- The configured handler -----------------------------------------------------------------------

struct KernelDnsRules;
struct KernelDnsMapAccess;
struct KernelDnsCacheAccess;

// The handler a launcher configures: one action for every destination that is not local
// (kernel_egress_parse), and the DNS strategies (kernel_egress_set_dns, core/net/dns.h).
typedef struct {
    KernelEgress egress;       // route and dns_query of this handler
    KernelEgressAction action;
    int error;                 // REFUSE
    KernelEgressProxy proxy;    // PROXY
    // The DNS rules (owned); NULL: none, and every query is routed as any datagram. They are
    // replaced as a whole; what they gave out is in the instance's table, `dns_map`.
    struct KernelDnsRules *dns;
    const struct KernelDnsMapAccess *dns_map; // kernel_egress_attach
    // The instance's answer cache (kernel_egress_attach); NULL: none. Its size is the rules'.
    const struct KernelDnsCacheAccess *dns_cache;
    KernelEgressAudit audit;   // optional
} KernelEgressConfig;

// Reads `spec`:
//   direct                                  every destination directly (no handler)
//   deny                                    every destination refused with ENETUNREACH, as a
//                                           host with no route outside
//   socks5://[USER[:PASSWORD]@]HOST:PORT    every destination through this SOCKS5 server; HOST
//                                           is an IPv4 address or a bracketed IPv6 address; USER
//                                           and PASSWORD may use %XX escapes
//   http://[USER[:PASSWORD]@]HOST:PORT      every TCP destination through this HTTP proxy's
//                                           CONNECT, as HOST and USER above; UDP has no way
//                                           through it, and is refused with ENETUNREACH
//   ws://HOST[:PORT]/[PATH]                 every TCP destination as a stream of this Wisp relay
//   wss://HOST[:PORT]/[PATH]                (refactor/40-wisp.md), which the host opens; UDP
//                                           refused with ENETUNREACH, as through HTTP. The URL is
//                                           the host's to read (a name is fine); a token goes in
//                                           its query, as the relay wants it
// Returns NULL, or a message saying what is wrong with it. It starts `config` afresh, without DNS
// rules: set those after it.
const char *kernel_egress_parse(const char *spec, KernelEgressConfig *config);

// Where the broker makes the proxied connections (refactor/10-network.md, "Who makes a proxied
// connection"), a member routes by the setting but never speaks to the proxy: it keeps no
// credentials. kernel_egress_forget_credentials wipes them from a configuration;
// kernel_egress_strip_credentials removes "USER[:PASSWORD]@" from a setting's text in place, and
// wipes what it removed.
void kernel_egress_forget_credentials(KernelEgressConfig *config);
void kernel_egress_strip_credentials(char *spec);

// Reads the DNS setting: the rules of kernel_dns_rules_parse; "": none, and every query is routed
// as any datagram. NULL: the default of the egress action, the same on every host: none for direct
// and deny; through a SOCKS5 or HTTP proxy, "localhost answer:127.0.0.1,::1; fake-ip", so that the
// proxy resolves the guest's names; through a Wisp relay, "localhost answer:127.0.0.1,::1;
// remote:8.8.8.8/tcp", real answers over the relay's TCP (refactor/40-wisp.md, section 4). Checks
// the rules against the egress action: fake-ip needs a proxy, which resolves its names; remote
// needs a SOCKS5 server, or a Wisp relay with /tcp. Returns NULL, or what is wrong, with *line its
// statement's line.
const char *kernel_egress_set_dns(KernelEgressConfig *config, const char *rules, unsigned *line);

// Whether the instance's traffic reaches anything outside it: everything but deny. A host whose
// sandbox has a network permission of its own (the Windows AppContainer's network capabilities)
// grants it from this, so the egress setting alone says whether the guest has a network, on every
// host.
int kernel_egress_reaches_outside(const KernelEgressConfig *config);

// Gives the handler the instance's name table (Instance.dns_map; NULL where there is none), set to
// the pools of the rules' fake-ip, its answer cache (Instance.dns_cache; NULL: none), and the
// trace's audit sink (kernel_egress_trace_audit) when it has none. Returns NULL, or what is wrong:
// fake-ip without a table, or a table another setting set up.
const char *kernel_egress_attach(KernelEgressConfig *config, const struct KernelDnsMapAccess *map,
                                 const struct KernelDnsCacheAccess *cache);

// The handler of `config` for Instance.egress: NULL when it sends every destination directly and
// has no DNS rules and no audit.
const KernelEgress *kernel_egress_of(const KernelEgressConfig *config);

// Frees what the configuration owns (its DNS rules).
void kernel_egress_release(KernelEgressConfig *config);

// Reads an IPv4 address, or an IPv6 one in RFC 4291 text without an embedded IPv4 part, from
// text[0..length). 0 or -1.
int kernel_net_parse_address(const char *text, size_t length, KernelNetAddress *address);
// Reads "IPV4[:PORT]" or "[IPV6][:PORT]" from text[0..length); without a port, the port is
// `default_port`, which 0 makes required. The port is 1..65535. 0 or -1.
int kernel_net_parse_endpoint(const char *text, size_t length, uint16_t default_port, KernelNetEndpoint *endpoint);

// Parses `egress_spec` + `dns_rules`, attaches `dns_map` / `dns_cache`, and strips proxy
// credentials when `broker_dials` is non-zero. On failure sets `*failed_on_dns` (1 if DNS failed,
// 0 if egress failed) and `*error_line` (1-based line number if applicable) and returns the error.
static inline const char *kernel_egress_setup(KernelEgressConfig *config, const char *egress_spec,
                                              const char *dns_rules, const struct KernelDnsMapAccess *dns_map,
                                              const struct KernelDnsCacheAccess *dns_cache, int broker_dials,
                                              int *failed_on_dns, unsigned *error_line) {
    if (failed_on_dns) *failed_on_dns = 0;
    if (error_line) *error_line = 0;
    const char *error = kernel_egress_parse(egress_spec, config);
    if (error) return error;
    unsigned line = 0;
    error = kernel_egress_set_dns(config, dns_rules, &line);
    if (error) {
        if (failed_on_dns) *failed_on_dns = 1;
        if (error_line) *error_line = line;
        return error;
    }
    error = kernel_egress_attach(config, dns_map, dns_cache);
    if (error) {
        if (failed_on_dns) *failed_on_dns = 1;
        return error;
    }
    if (broker_dials) kernel_egress_forget_credentials(config);
    return NULL;
}

#endif
