// The broker's dials through the proxy (dialer.h).

#include "core/net/dialer.h"
#include "core/linux_errno.h"
#include "core/instance/broker.h"

#include <string.h>

void kernel_dialer_init(KernelDialer *dialer, const KernelDialerHost *host, void *context,
                        const KernelEgressProxy *proxy) {
    memset(dialer, 0, sizeof(*dialer));
    dialer->host = host;
    dialer->context = context;
    dialer->proxy = proxy;
}

static KernelDial *find_description(KernelDialer *dialer, KernelObjectId description) {
    for (size_t i = 0; i < KERNEL_DIALS; ++i)
        if (dialer->dials[i].used && kernel_object_same(dialer->dials[i].description, description))
            return &dialer->dials[i];
    return NULL;
}

static void discard(KernelDialer *dialer, KernelDial *dial) {
    dialer->host->close(dialer->context, dial->socket);
    dial->used = 0;
}

// Ends `dial`: its socket goes to the host (error 0) or is closed.
static void finish(KernelDialer *dialer, KernelDial *dial, int error) {
    KernelDialEnd end = {.description = dial->description, .serial = dial->serial, .command = dial->command,
                         .socket = dial->socket, .error = error};
    if (!error && dial->command == KERNEL_SOCKS5_UDP_ASSOCIATE) {
        // An unspecified relay address means the server's own address.
        static const uint8_t unspecified[16];
        end.relay = *kernel_tunnel_bound(&dial->tunnel);
        if (end.relay.family != KERNEL_NET_NAME &&
            !memcmp(end.relay.address, unspecified, end.relay.family == KERNEL_NET_INET ? 4 : 16)) {
            uint16_t port = end.relay.port;
            end.relay = dialer->proxy->server;
            end.relay.port = port;
        }
    }
    dial->used = 0;
    if (error) dialer->host->close(dialer->context, end.socket);
    dialer->host->done(dialer->context, &end);
}

// As far as `dial` goes without waiting.
static void advance(KernelDialer *dialer, KernelDial *dial) {
    const KernelDialerHost *host = dialer->host;
    KernelTunnel *tunnel = &dial->tunnel;
    if (dial->connecting) {
        int error = host->error(dialer->context, dial->socket);
        if (error == -LINUX_EINPROGRESS || error == -LINUX_EAGAIN) return;
        dial->connecting = 0;
        if (error) kernel_tunnel_fail(tunnel, -error);
    }
    KernelTunnelWant want;
    while ((want = kernel_tunnel_want(tunnel)) == KERNEL_TUNNEL_WRITE || want == KERNEL_TUNNEL_READ) {
        size_t size;
        int64_t count;
        if (want == KERNEL_TUNNEL_WRITE) {
            const uint8_t *bytes = kernel_tunnel_output(tunnel, &size);
            count = host->send(dialer->context, dial->socket, bytes, size);
        } else {
            uint8_t *bytes = kernel_tunnel_input(tunnel, &size);
            count = host->recv(dialer->context, dial->socket, bytes, size);
        }
        if (count == -LINUX_EAGAIN || count == -LINUX_EINTR) return;
        if (count < 0) kernel_tunnel_fail(tunnel, (int)-count);
        else if (want == KERNEL_TUNNEL_WRITE) kernel_tunnel_sent(tunnel, (size_t)count);
        else kernel_tunnel_received(tunnel, (size_t)count);
    }
    finish(dialer, dial, want == KERNEL_TUNNEL_DONE ? 0 : -kernel_tunnel_error(tunnel));
}

int kernel_dialer_start(KernelDialer *dialer, KernelObjectId description, uint32_t serial, unsigned command,
                        unsigned family, const KernelNetEndpoint *destination) {
    KernelDial *dial = find_description(dialer, description);
    if (dial) discard(dialer, dial); // the description starts over
    if (!dialer->proxy) return -LINUX_ENOSYS; // this broker does not dial (dialer.h)
    if (command == KERNEL_SOCKS5_UDP_ASSOCIATE && dialer->proxy->kind != KERNEL_PROXY_SOCKS5) return -LINUX_ENETUNREACH;
    for (size_t i = 0; i < KERNEL_DIALS && !dial; ++i)
        if (!dialer->dials[i].used) dial = &dialer->dials[i];
    if (!dial) return -LINUX_EAGAIN;
    const KernelDialerHost *host = dialer->host;
    uintptr_t socket;
    int error = host->open(dialer->context, family, &socket);
    if (error) return error;
    *dial = (KernelDial){.description = description, .serial = serial, .command = (uint8_t)command, .used = 1,
                         .socket = socket};
    kernel_tunnel_start(&dial->tunnel, dialer->proxy, (KernelSocks5Command)command, destination);
    error = host->connect(dialer->context, socket, family, &dialer->proxy->server);
    if (error && error != -LINUX_EINPROGRESS && error != -LINUX_EAGAIN) {
        dial->used = 0;
        host->close(dialer->context, socket);
        return error;
    }
    dial->connecting = error != 0;
    advance(dialer, dial);
    return 0;
}

size_t kernel_dialer_waits(const KernelDialer *dialer, KernelDialerWait *out, size_t capacity) {
    size_t count = 0;
    for (size_t i = 0; i < KERNEL_DIALS && count < capacity; ++i) {
        const KernelDial *dial = &dialer->dials[i];
        if (!dial->used) continue;
        int writing = dial->connecting || kernel_tunnel_want(&dial->tunnel) == KERNEL_TUNNEL_WRITE;
        out[count++] = (KernelDialerWait){.socket = dial->socket,
                                          .events = writing ? KERNEL_DIAL_WAIT_OUT : KERNEL_DIAL_WAIT_IN};
    }
    return count;
}

void kernel_dialer_step(KernelDialer *dialer, uintptr_t socket) {
    for (size_t i = 0; i < KERNEL_DIALS; ++i)
        if (dialer->dials[i].used && dialer->dials[i].socket == socket) {
            advance(dialer, &dialer->dials[i]);
            return;
        }
}

void kernel_dialer_cancel(KernelDialer *dialer, KernelObjectId description) {
    KernelDial *dial = find_description(dialer, description);
    if (dial) discard(dialer, dial);
}

void kernel_dialer_reap(KernelDialer *dialer, int (*live)(void *context, KernelObjectId description), void *context) {
    for (size_t i = 0; i < KERNEL_DIALS; ++i)
        if (dialer->dials[i].used && !live(context, dialer->dials[i].description)) discard(dialer, &dialer->dials[i]);
}

// ---- The request --------------------------------------------------------------------------------

enum { LINUX_AF_INET_ = 2, LINUX_AF_INET6_ = 10 };

void kernel_dial_request(KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                         const KernelNetEndpoint *destination, int64_t requester, void *message, size_t *size) {
    KernelBrokerRequest request =
        kernel_broker_request(KERNEL_BROKER_DIAL, requester, kernel_broker_socket_key(description));
    KernelDialRequest dial = {.serial = serial, .family = (uint16_t)family, .command = (uint16_t)command,
                              .destination = *destination};
    memcpy(message, &request, sizeof(request));
    memcpy((uint8_t *)message + sizeof(request), &dial, sizeof(dial));
    *size = sizeof(request) + sizeof(dial);
}

int kernel_dial_request_parse(const void *message, size_t size, int64_t requester, KernelObjectId *description,
                              KernelDialRequest *dial) {
    KernelBrokerRequest request;
    if (size < sizeof(request)) return 0;
    memcpy(&request, message, sizeof(request));
    if (request.operation != KERNEL_BROKER_DIAL) return 0;
    if (request.magic != KERNEL_BROKER_MAGIC || request.version != KERNEL_BROKER_VERSION || request.reserved ||
        size != sizeof(request) + sizeof(*dial))
        return -LINUX_EINVAL;
    if (requester <= 0 || request.process != requester) return -LINUX_EPERM;
    memcpy(dial, (const uint8_t *)message + sizeof(request), sizeof(*dial));
    *description = (KernelObjectId){(uint32_t)request.handle, (uint32_t)((uint64_t)request.handle >> 32)};
    const KernelNetEndpoint *to = &dial->destination;
    int named = to->family == KERNEL_NET_NAME;
    if (!description->index || description->index >= KERNEL_OBJECTS ||
        (dial->family != LINUX_AF_INET_ && dial->family != LINUX_AF_INET6_))
        return -LINUX_EINVAL;
    if (dial->command == KERNEL_SOCKS5_UDP_ASSOCIATE) {
        dial->destination = (KernelNetEndpoint){.family = KERNEL_NET_INET}; // where datagrams may come from: any
        return 1;
    }
    if (dial->command != KERNEL_SOCKS5_CONNECT || !to->port ||
        (to->family != KERNEL_NET_INET && to->family != KERNEL_NET_INET6 && !named) ||
        (named && (!to->name[0] || !memchr(to->name, 0, sizeof(to->name)))))
        return -LINUX_EINVAL;
    return 1;
}
