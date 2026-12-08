#ifndef ELF_RUNTIME_CORE_NET_TUNNEL_H
#define ELF_RUNTIME_CORE_NET_TUNNEL_H

// The handshake of a connection through a proxy (core/net/egress.h, KernelEgressProxy), whichever
// the proxy speaks: SOCKS5 (core/net/socks5.h) or HTTP's CONNECT (core/net/http_connect.h); a Wisp
// relay's stream, which the host opens, has none (it starts done). One
// state machine over bytes, which core/net/socket.c drives the same way for both: what it waits
// for, the bytes to send, room for the bytes to receive, and how it ended.
//
// Pure: no host calls.

#include "http_connect.h"
#include "socks5.h"

typedef enum {
    KERNEL_TUNNEL_WRITE,
    KERNEL_TUNNEL_READ,
    KERNEL_TUNNEL_DONE,
    KERNEL_TUNNEL_FAILED, // kernel_tunnel_error says why
} KernelTunnelWant;

typedef struct {
    uint8_t kind; // KernelProxyKind
    union {
        KernelSocks5 socks;
        KernelHttpConnect http;
    };
} KernelTunnel;

// Starts the handshake for `command` to `destination` on a connection to proxy->server that the
// caller has just made. An HTTP proxy and a Wisp relay carry no UDP: KERNEL_SOCKS5_UDP_ASSOCIATE
// fails it at once (ENETUNREACH). `proxy` must outlive the tunnel.
void kernel_tunnel_start(KernelTunnel *tunnel, const KernelEgressProxy *proxy, KernelSocks5Command command,
                         const KernelNetEndpoint *destination);
KernelTunnelWant kernel_tunnel_want(const KernelTunnel *tunnel);
int kernel_tunnel_error(const KernelTunnel *tunnel); // FAILED: a positive Linux errno
// DONE: where a SOCKS5 server's relay is (UDP ASSOCIATE's BND.ADDR and BND.PORT).
const KernelNetEndpoint *kernel_tunnel_bound(const KernelTunnel *tunnel);
const uint8_t *kernel_tunnel_output(const KernelTunnel *tunnel, size_t *size);
void kernel_tunnel_sent(KernelTunnel *tunnel, size_t count);
uint8_t *kernel_tunnel_input(KernelTunnel *tunnel, size_t *size);
void kernel_tunnel_received(KernelTunnel *tunnel, size_t count);
void kernel_tunnel_fail(KernelTunnel *tunnel, int error);

#endif
