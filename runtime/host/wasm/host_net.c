// The WebAssembly host's sockets (core/net/host_net.h): none yet. A page has no sockets of its own;
// its network is a relay reached over a WebSocket (refactor/34-wasm.md, section 8.3, M4), which is
// not written. Until then this backend lets a guest make TCP and UDP sockets and set their options,
// and refuses whatever would leave the instance, as a machine whose only interface is loopback
// would: a connection or a datagram to another address is -ENETUNREACH, and bind to one is
// -EADDRNOTAVAIL. A socket binds to loopback or the wildcard and listens there, but nothing connects
// to it (a connection to loopback is -ECONNREFUSED): the guest's loopback is to be core's own, in
// memory (core/net/loopback.h), not the host's. AF_UNIX sockets and socketpair's kernel sockets are
// core's already and do not come here.
//
// The sockets are numbers. Each keeps its options, which read back as they were set.

#include "core/net/host_net.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

enum { SOCKETS = 1024, OPTIONS = 16 };

typedef struct {
    int used;
    unsigned family, type;
    struct { int level, name, value; } options[OPTIONS];
    unsigned option_count;
    int bound, listening;
    KernelSockaddr address; // what it is bound to
} NullSocket;

static NullSocket sockets[SOCKETS];

static NullSocket *socket_of(KernelHostSocket socket) {
    return socket < SOCKETS && sockets[socket].used ? &sockets[socket] : NULL;
}

static int net_open(unsigned family, unsigned type, KernelHostSocket *out) {
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -LINUX_EAFNOSUPPORT;
    for (KernelHostSocket index = 0; index < SOCKETS; ++index)
        if (!sockets[index].used) {
            sockets[index] = (NullSocket){.used = 1, .family = family, .type = type};
            *out = index;
            return 0;
        }
    return -LINUX_EMFILE;
}

static int net_configure(KernelHostSocket socket) { return socket_of(socket) ? 0 : -LINUX_EBADF; }

static void net_close(KernelHostSocket socket) {
    NullSocket *s = socket_of(socket);
    if (s) *s = (NullSocket){0};
}

static int net_pair(KernelHostSocket out[2]) {
    (void)out;
    return -LINUX_EOPNOTSUPP; // core makes socketpair's sockets itself
}

// Whether `address` is the wildcard (`any`) or loopback: 127.0.0.0/8, ::1, ::ffff:127.0.0.0/104.
static int local(const KernelSockaddr *address, uint32_t size, int any) {
    static const uint8_t zero[16], mapped[12] = {[10] = 0xff, [11] = 0xff};
    if (address->family == LINUX_AF_INET && size >= KERNEL_SOCKADDR_IN_SIZE)
        return address->in.address[0] == 127 || (any && !memcmp(address->in.address, zero, 4));
    if (address->family != LINUX_AF_INET6 || size < KERNEL_SOCKADDR_IN6_SIZE) return 0;
    const uint8_t *a = address->in6.address;
    if (!memcmp(a, zero, 15)) return a[15] == 1 || (any && a[15] == 0);
    return !memcmp(a, mapped, 12) && a[12] == 127;
}

static int net_bind(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (s->bound) return -LINUX_EINVAL;
    if (!local(address, size, 1)) return -LINUX_EADDRNOTAVAIL;
    s->bound = 1;
    memcpy(&s->address, address, size < sizeof(s->address) ? size : sizeof(s->address));
    return 0;
}

static int net_connect(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    if (!socket_of(socket)) return -LINUX_EBADF;
    return local(address, size, 0) ? -LINUX_ECONNREFUSED : -LINUX_ENETUNREACH;
}

static int net_disconnect(KernelHostSocket socket) { return socket_of(socket) ? 0 : -LINUX_EBADF; }

static int net_listen(KernelHostSocket socket, int backlog) {
    (void)backlog;
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (s->type != LINUX_STREAM) return -LINUX_EOPNOTSUPP;
    s->listening = 1; // on its address, or the wildcard's port 0 as Linux's autobind
    return 0;
}

// Nothing ever connects: no connection waits.
static int net_accept(KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size, KernelHostSocket *out) {
    (void)peer, (void)size, (void)out;
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    return s->listening ? -LINUX_EAGAIN : -LINUX_EINVAL;
}

// What it is bound to, else the wildcard of its family, port 0, as Linux's; no peer.
static int net_name(KernelHostSocket socket, int peer, unsigned family, KernelSockaddr *out, uint32_t *size) {
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (peer) return -LINUX_ENOTCONN;
    if (s->bound) {
        *out = s->address;
        *size = out->family == LINUX_AF_INET6 ? KERNEL_SOCKADDR_IN6_SIZE : KERNEL_SOCKADDR_IN_SIZE;
        return 0;
    }
    memset(out, 0, sizeof(*out));
    out->family = (uint16_t)family;
    *size = family == LINUX_AF_INET6 ? KERNEL_SOCKADDR_IN6_SIZE : KERNEL_SOCKADDR_IN_SIZE;
    return 0;
}

static int net_shutdown(KernelHostSocket socket, int how) {
    (void)how;
    return socket_of(socket) ? -LINUX_ENOTCONN : -LINUX_EBADF;
}

static int64_t net_send(KernelHostSocket socket, const void *data, size_t size, unsigned flags,
                        const KernelSockaddr *to, uint32_t to_size) {
    (void)data, (void)size, (void)flags, (void)to_size;
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    return to ? -LINUX_ENETUNREACH : s->type == LINUX_STREAM ? -LINUX_EPIPE : -LINUX_EDESTADDRREQ;
}

static int64_t net_receive(KernelHostSocket socket, void *data, size_t size, unsigned flags, KernelSockaddr *from,
                           uint32_t *from_size, KernelTimespec *timestamp) {
    (void)data, (void)size, (void)flags, (void)from, (void)from_size, (void)timestamp;
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    return s->type == LINUX_STREAM ? -LINUX_ENOTCONN : -LINUX_EAGAIN;
}

static int net_get_option(KernelHostSocket socket, int level, int name, int *value) {
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    for (unsigned i = 0; i < s->option_count; ++i)
        if (s->options[i].level == level && s->options[i].name == name) {
            *value = s->options[i].value;
            return 0;
        }
    *value = 0;
    return 0;
}

static int net_set_option(KernelHostSocket socket, int level, int name, int value) {
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    unsigned i = 0;
    while (i < s->option_count && !(s->options[i].level == level && s->options[i].name == name)) ++i;
    if (i == OPTIONS) return -LINUX_ENOBUFS;
    if (i == s->option_count) ++s->option_count;
    s->options[i].level = level, s->options[i].name = name, s->options[i].value = value;
    return 0;
}

static int net_apply(KernelHostSocket socket, const KernelSockApply *apply) {
    (void)apply;
    return socket_of(socket) ? 0 : -LINUX_EBADF;
}

static int net_take_error(KernelHostSocket socket) { return socket_of(socket) ? 0 : -LINUX_EBADF; }

static int net_peer_owner(KernelHostSocket socket, int *same_user, int *same_group) {
    (void)socket, (void)same_user, (void)same_group;
    return -LINUX_EOPNOTSUPP;
}

static int net_describe(KernelHostSocket socket, unsigned *family, unsigned *type, KernelSocketLinger *linger) {
    NullSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    *family = s->family, *type = s->type, *linger = (KernelSocketLinger){0};
    return 0;
}

// Nothing ever arrives, and a listening socket has no connection waiting; any other may be written
// to (and fails then), as Linux's.
static int64_t net_poll(KernelHostSocket socket, uint32_t events) {
    NullSocket *s = socket_of(socket);
    if (!s) return KERNEL_NET_POLL_NVAL;
    return s->listening ? 0 : events & GUEST_EVENT_OUT;
}

// A parked call never waits on these sockets (nothing becomes ready); out of the park window a
// wait would be a hang, which M:1 has no thread for.
static void net_wait(struct KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline_ns) {
    (void)waits, (void)count, (void)blocker, (void)deadline_ns;
}

static int64_t net_queued(KernelHostSocket socket) { return socket_of(socket) ? 0 : -LINUX_EBADF; }
static int net_no(KernelHostSocket socket) { (void)socket; return 0; }
static int net_receive_capacity(KernelHostSocket socket) { (void)socket; return 0; }

static int net_set_linger(KernelHostSocket socket, KernelSocketLinger linger) {
    (void)linger;
    return socket_of(socket) ? 0 : -LINUX_EBADF;
}

static int net_set_udp_receive_buffer(KernelHostSocket socket, int requested, int *budget) {
    (void)requested, (void)budget;
    return socket_of(socket) ? 0 : -LINUX_EBADF;
}

static int net_set_receive_timestamp(KernelHostSocket socket, int enabled, int datagram) {
    (void)socket, (void)enabled, (void)datagram;
    return -LINUX_ENOPROTOOPT;
}

const KernelHostNet kernel_host_net = {
    .quirks = 0,
    .open = net_open,
    .configure = net_configure,
    .close = net_close,
    .pair = net_pair,
    .bind = net_bind,
    .connect = net_connect,
    .disconnect = net_disconnect,
    .listen = net_listen,
    .accept = net_accept,
    .name = net_name,
    .shutdown = net_shutdown,
    .send = net_send,
    .receive = net_receive,
    .get_option = net_get_option,
    .set_option = net_set_option,
    .apply = net_apply,
    .take_error = net_take_error,
    .peer_owner = net_peer_owner,
    .describe = net_describe,
    .poll = net_poll,
    .wait = net_wait,
    .stream_queued = net_queued,
    .datagram_queued = net_queued,
    .stream_fin = net_no,
    .stream_received_fin = net_no,
    .stream_end = net_no,
    .receive_capacity = net_receive_capacity,
    .set_linger = net_set_linger,
    .set_udp_receive_buffer = net_set_udp_receive_buffer,
    .set_receive_timestamp = net_set_receive_timestamp,
};
