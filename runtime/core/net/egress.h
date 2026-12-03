#ifndef ELF_RUNTIME_CORE_NET_EGRESS_H
#define ELF_RUNTIME_CORE_NET_EGRESS_H

// Where the guest's network traffic goes (refactor/10-network.md). There is no network stack of
// the guest's own: a guest AF_INET or AF_INET6 socket is a host socket (core/socket.c), and the
// instance's egress handler is asked at the system calls that pick a destination: connect of a
// TCP socket, and sendto, sendmsg and connect of a UDP socket. For each destination it answers
// direct (the plain host socket, as without a handler), through a proxy (a SOCKS5 server,
// core/net/socks5.h), or refused. Loopback destinations and AF_UNIX sockets never reach it.
//
// The handler belongs to the instance (core/instance.h, Instance.egress): every process of an
// instance sees the same one, and the launcher configures it. What it holds (a proxy's
// credentials) never reaches the guest: it is not in the guest's environment, files or memory.
//
// Pure: no host calls. The host socket calls stay in core/socket.c.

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

typedef struct {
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

// A SOCKS5 server (RFC 1928): its address (an IPv4 or IPv6 address, never a name), and the
// username and password of RFC 1929; an empty username offers no authentication.
typedef struct {
    KernelNetEndpoint server;
    char username[256];
    char password[256];
} KernelSocksProxy;

typedef struct {
    KernelEgressAction action;
    int error;                     // REFUSE: a positive Linux errno
    const KernelSocksProxy *proxy; // PROXY; lives as long as the handler
} KernelEgressRoute;

// The handler. Both functions are called from system calls, with the process locks held, and must
// not block.
typedef struct KernelEgress KernelEgress;
struct KernelEgress {
    // Decides where traffic to `destination` goes. The handler may rewrite *destination: a proxied
    // connection then asks the proxy for the rewritten one (an address mapped back to the name it
    // stands for, say), while the guest goes on seeing its own (getpeername, recvfrom).
    void (*route)(const KernelEgress *egress, KernelEgressTransport transport, KernelNetEndpoint *destination,
                  KernelEgressRoute *route);
    // The DNS hook. A UDP datagram the guest sends to port 53 (`server` is where it was sent: the
    // resolv.conf name server, or any other) comes here first, before it is routed. Returns the
    // length of a reply written to `answer`, which the socket then receives as if `server` sent
    // it; 0 when the handler leaves the query alone and it is routed as any other datagram; or a
    // negative Linux errno, which the send fails with. NULL: no DNS interception. A TCP query
    // (connect to port 53) is routed by `route` like any connection.
    int64_t (*dns_query)(const KernelEgress *egress, const KernelNetEndpoint *server, const uint8_t *query,
                         size_t size, uint8_t *answer, size_t capacity);
};

// ---- The configured handler -----------------------------------------------------------------------

// The handler a launcher configures with one text setting: one action for every destination that
// is not local.
typedef struct {
    KernelEgress egress;       // route and dns_query of this handler (dns_query NULL)
    KernelEgressAction action;
    int error;                 // REFUSE
    KernelSocksProxy proxy;    // PROXY
} KernelEgressConfig;

// Reads `spec`:
//   direct                                  every destination directly (no handler)
//   deny                                    every destination refused with ENETUNREACH, as a
//                                           host with no route outside (Docker's --network none)
//   socks5://[USER[:PASSWORD]@]HOST:PORT    every destination through this SOCKS5 server; HOST
//                                           is an IPv4 address or a bracketed IPv6 address; USER
//                                           and PASSWORD may use %XX escapes
// Returns NULL, or a message saying what is wrong with it.
const char *kernel_egress_parse(const char *spec, KernelEgressConfig *config);

// The handler of `config` for Instance.egress: NULL when it sends every destination directly.
const KernelEgress *kernel_egress_of(const KernelEgressConfig *config);

#endif
