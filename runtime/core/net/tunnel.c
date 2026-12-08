// The proxy handshake, whichever the proxy speaks (tunnel.h).

#include "tunnel.h"
#include "../linux_errno.h"

// The two machines' wants are in the same order as the tunnel's.
_Static_assert(KERNEL_SOCKS5_WRITE == (int)KERNEL_TUNNEL_WRITE && KERNEL_SOCKS5_READ == (int)KERNEL_TUNNEL_READ &&
                   KERNEL_SOCKS5_DONE == (int)KERNEL_TUNNEL_DONE && KERNEL_SOCKS5_FAILED == (int)KERNEL_TUNNEL_FAILED,
               "SOCKS5 wants");
_Static_assert(KERNEL_HTTP_CONNECT_WRITE == (int)KERNEL_TUNNEL_WRITE &&
                   KERNEL_HTTP_CONNECT_READ == (int)KERNEL_TUNNEL_READ &&
                   KERNEL_HTTP_CONNECT_DONE == (int)KERNEL_TUNNEL_DONE &&
                   KERNEL_HTTP_CONNECT_FAILED == (int)KERNEL_TUNNEL_FAILED,
               "HTTP CONNECT wants");

// HTTP's machine, and a Wisp relay's, which has no bytes of its own: the host opened the stream to
// the destination (KernelHostNet.connect_relay), so it starts done, and fails only when told.
static int is_http(const KernelTunnel *tunnel) { return tunnel->kind != KERNEL_PROXY_SOCKS5; }

void kernel_tunnel_start(KernelTunnel *tunnel, const KernelEgressProxy *proxy, KernelSocks5Command command,
                         const KernelNetEndpoint *destination) {
    tunnel->kind = proxy->kind;
    if (!is_http(tunnel)) {
        kernel_socks5_start(&tunnel->socks, proxy, command, destination);
    } else if (command == KERNEL_SOCKS5_CONNECT && proxy->kind == KERNEL_PROXY_WISP) {
        tunnel->http = (KernelHttpConnect){.want = KERNEL_HTTP_CONNECT_DONE};
    } else if (command == KERNEL_SOCKS5_CONNECT) {
        kernel_http_connect_start(&tunnel->http, proxy, destination);
    } else {
        tunnel->http = (KernelHttpConnect){0};
        kernel_http_connect_fail(&tunnel->http, LINUX_ENETUNREACH);
    }
}

KernelTunnelWant kernel_tunnel_want(const KernelTunnel *tunnel) {
    return (KernelTunnelWant)(is_http(tunnel) ? tunnel->http.want : tunnel->socks.want);
}

int kernel_tunnel_error(const KernelTunnel *tunnel) { return is_http(tunnel) ? tunnel->http.error : tunnel->socks.error; }

const KernelNetEndpoint *kernel_tunnel_bound(const KernelTunnel *tunnel) {
    static const KernelNetEndpoint none;
    return is_http(tunnel) ? &none : &tunnel->socks.bound;
}

const uint8_t *kernel_tunnel_output(const KernelTunnel *tunnel, size_t *size) {
    return is_http(tunnel) ? kernel_http_connect_output(&tunnel->http, size) : kernel_socks5_output(&tunnel->socks, size);
}

void kernel_tunnel_sent(KernelTunnel *tunnel, size_t count) {
    if (is_http(tunnel)) kernel_http_connect_sent(&tunnel->http, count);
    else kernel_socks5_sent(&tunnel->socks, count);
}

uint8_t *kernel_tunnel_input(KernelTunnel *tunnel, size_t *size) {
    return is_http(tunnel) ? kernel_http_connect_input(&tunnel->http, size) : kernel_socks5_input(&tunnel->socks, size);
}

void kernel_tunnel_received(KernelTunnel *tunnel, size_t count) {
    if (is_http(tunnel)) kernel_http_connect_received(&tunnel->http, count);
    else kernel_socks5_received(&tunnel->socks, count);
}

void kernel_tunnel_fail(KernelTunnel *tunnel, int error) {
    if (is_http(tunnel)) kernel_http_connect_fail(&tunnel->http, error);
    else kernel_socks5_fail(&tunnel->socks, error);
}
