// The WebAssembly host's sockets (core/net/host_net.h). A page has no sockets of its own: its only
// way out is a Wisp relay (refactor/40-wisp.md), TCP streams of one WebSocket, which the embedder
// speaks (runtime/embed/wisp/client.mjs, wired by runtime/embed/js/net.mjs) and this backend
// reaches through the module's imports "vmia" "net_*". Core decides everything else: whether a
// destination goes out at all and as what (the egress handler, core/net/egress.h: an address, or
// the name a fake-ip address stands for), and Linux's semantics of the socket (core/net/socket.c).
// Here a connection through the relay is opened (connect_relay) and its bytes and states are
// moved; nothing of the protocol is.
//
// Every other socket leaves nothing: a connection or a datagram to another address is
// -ENETUNREACH, and bind to one is -EADDRNOTAVAIL, as on a machine whose only interface is
// loopback. A socket binds to loopback or the wildcard and listens there, but nothing connects to
// it through the host (a connection to loopback is -ECONNREFUSED): the guest's loopback is core's
// own, in memory (core/net/loopback.h). AF_UNIX sockets and socketpair's kernel sockets are core's
// already and do not come here.
//
// The sockets are numbers, which also name a relayed one's stream to the embedder. Each keeps its
// options, which read back as they were set. A parked call that waits on one is a native of the
// scheduler's (KernelSchedNative): the worker looks at them between two steps (wasm_net_look), the
// embedder having stepped the module again when a stream moved.

#include "host/wasm/net_look.h"

#include "core/net/host_net.h"
#include "core/linux_errno.h"
#include "core/net/identity.h"
#include "core/net/socket.h"

#include <stdlib.h>
#include <string.h>

enum { SOCKETS = 1024, OPTIONS = 16, LOCAL_PORT_BASE = 40000 };

// The embedder's side of a relayed socket (runtime/embed/js/net.mjs). `id` is the socket's number;
// the embedder forgets it at net_close, and may meet it again for another socket after that.
#if defined(__wasm__)
#define NET_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
// Opens a stream of the relay at url[0..url_size) to host[0..host_size) (a name, or an address as
// text) and `port`: 0, or a negative Linux errno (-ENETUNREACH when the embedder has no relay).
NET_IMPORT("net_open")
int32_t net_import_open(uint32_t id, const char *url, uint32_t url_size, const char *host, uint32_t host_size,
                        uint32_t port);
// Sends: how many bytes the stream took (fewer when its buffer is full), -EAGAIN when none, or
// the error the stream failed with (-EPIPE once it is closed).
NET_IMPORT("net_send") int32_t net_import_send(uint32_t id, const void *data, uint32_t size);
// Receives (`peek`: leaves the bytes queued): how many, 0 at the end of the stream, -EAGAIN while
// nothing came, or the error the stream failed with, which a receive takes once.
NET_IMPORT("net_receive") int32_t net_import_receive(uint32_t id, void *data, uint32_t size, uint32_t peek);
// The stream's state: NET_* below.
NET_IMPORT("net_state") uint32_t net_import_state(uint32_t id);
// The bytes it holds for the guest.
NET_IMPORT("net_queued") uint32_t net_import_queued(uint32_t id);
// The error the stream failed with (positive Linux errno), 0 when none; `take`: reported once.
NET_IMPORT("net_error") int32_t net_import_error(uint32_t id, uint32_t take);
// Lets go of the stream: what was sent goes out first, then the relay is told it ended.
NET_IMPORT("net_close") void net_import_close(uint32_t id);
#else
// Built natively (a check that compiles it), there is no embedder: no relay.
static int32_t net_import_open(uint32_t id, const char *url, uint32_t url_size, const char *host, uint32_t host_size,
                               uint32_t port) {
    (void)id, (void)url, (void)url_size, (void)host, (void)host_size, (void)port;
    return -LINUX_ENETUNREACH;
}
static int32_t net_import_send(uint32_t id, const void *data, uint32_t size) { return (void)id, (void)data, (void)size, -LINUX_EPIPE; }
static int32_t net_import_receive(uint32_t id, void *data, uint32_t size, uint32_t peek) {
    return (void)id, (void)data, (void)size, (void)peek, 0;
}
static uint32_t net_import_state(uint32_t id) { return (void)id, 0; }
static uint32_t net_import_queued(uint32_t id) { return (void)id, 0; }
static int32_t net_import_error(uint32_t id, uint32_t take) { return (void)id, (void)take, 0; }
static void net_import_close(uint32_t id) { (void)id; }
#endif

// net_state's bits.
enum {
    NET_OPEN = 1 << 0,     // the relay made the connection (or is taken to have: refactor/40-wisp.md)
    NET_DATA = 1 << 1,     // bytes wait for the guest
    NET_END = 1 << 2,      // the destination ended the stream (a FIN): after the bytes, end of file
    NET_FAILED = 1 << 3,   // it failed (net_error says how): refused before it was open, reset after
    NET_WRITABLE = 1 << 4, // a send takes bytes now
    NET_CLOSED = 1 << 5,   // the stream is over: nothing more is sent on it
};

typedef struct {
    int used;
    unsigned family, type;
    struct { int level, name, value; } options[OPTIONS];
    unsigned option_count;
    int bound, listening;
    int relayed;           // a stream of the relay (connect_relay)
    int read_shut, write_shut; // shutdown's, which a Wisp stream cannot tell the relay
    KernelSockaddr address; // what it is bound to
} WasmSocket;

static WasmSocket sockets[SOCKETS];

static WasmSocket *socket_of(KernelHostSocket socket) {
    return socket < SOCKETS && sockets[socket].used ? &sockets[socket] : NULL;
}

static int net_open(unsigned family, unsigned type, KernelHostSocket *out) {
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -LINUX_EAFNOSUPPORT;
    for (KernelHostSocket index = 0; index < SOCKETS; ++index)
        if (!sockets[index].used) {
            sockets[index] = (WasmSocket){.used = 1, .family = family, .type = type};
            *out = index;
            return 0;
        }
    return -LINUX_EMFILE;
}

static int net_configure(KernelHostSocket socket) { return socket_of(socket) ? 0 : -LINUX_EBADF; }

static void net_close(KernelHostSocket socket) {
    WasmSocket *s = socket_of(socket);
    if (!s) return;
    if (s->relayed) net_import_close((uint32_t)socket);
    *s = (WasmSocket){0};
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
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (s->bound || s->relayed) return -LINUX_EINVAL;
    if (!local(address, size, 1)) return -LINUX_EADDRNOTAVAIL;
    s->bound = 1;
    memcpy(&s->address, address, size < sizeof(s->address) ? size : sizeof(s->address));
    return 0;
}

static int net_connect(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (s->relayed) return net_import_state((uint32_t)socket) & NET_OPEN ? -LINUX_EISCONN : -LINUX_EALREADY;
    return local(address, size, 0) ? -LINUX_ECONNREFUSED : -LINUX_ENETUNREACH;
}

// The destination as text, as the relay is asked for it: a name, or an address in the form its
// resolver reads (a dotted quad; IPv6 groups, without brackets).
static size_t destination_text(const KernelNetEndpoint *destination, char *out, size_t capacity) {
    if (destination->family == KERNEL_NET_NAME) {
        size_t length = strnlen(destination->name, sizeof(destination->name));
        if (length >= capacity) return 0;
        memcpy(out, destination->name, length);
        return length;
    }
    KernelNetEndpoint bare = *destination;
    size_t length = kernel_net_format(&bare, out, capacity);
    // "1.2.3.4:80" or "[2001:db8::1]:80": the port goes separately.
    char *colon = length ? strrchr(out, ':') : NULL;
    if (!colon) return 0;
    length = (size_t)(colon - out);
    if (destination->family == KERNEL_NET_INET6) {
        memmove(out, out + 1, length - 2);
        length -= 2;
    }
    return length;
}

static int net_connect_relay(KernelHostSocket socket, const KernelEgressProxy *proxy,
                             const KernelNetEndpoint *destination) {
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (s->type != LINUX_STREAM) return -LINUX_ENETUNREACH; // UDP streams are not opened (40-wisp.md)
    if (s->relayed) return -LINUX_EISCONN;
    char host[300];
    size_t length = destination_text(destination, host, sizeof(host));
    if (!length) return -LINUX_EINVAL;
    int32_t error = net_import_open((uint32_t)socket, proxy->relay, (uint32_t)strlen(proxy->relay), host,
                                    (uint32_t)length, destination->port);
    if (error) return error;
    s->relayed = 1;
    return -LINUX_EINPROGRESS;
}

static int net_disconnect(KernelHostSocket socket) { return socket_of(socket) ? 0 : -LINUX_EBADF; }

static int net_listen(KernelHostSocket socket, int backlog) {
    (void)backlog;
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (s->type != LINUX_STREAM || s->relayed) return -LINUX_EOPNOTSUPP;
    s->listening = 1; // on its address, or the wildcard's port 0 as Linux's autobind
    return 0;
}

// Nothing connects from outside: no connection waits.
static int net_accept(KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size, KernelHostSocket *out) {
    (void)peer, (void)size, (void)out;
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    return s->listening ? -LINUX_EAGAIN : -LINUX_EINVAL;
}

// What it is bound to, else the wildcard of its family, port 0, as Linux's. A relayed stream's
// own end is the guest's eth0 address at a port of its own; its peer is what the guest asked for,
// which core keeps (the routed peer): here only whether it has one.
static int net_name(KernelHostSocket socket, int peer, unsigned family, KernelSockaddr *out, uint32_t *size) {
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    memset(out, 0, sizeof(*out));
    out->family = (uint16_t)family;
    *size = family == LINUX_AF_INET6 ? KERNEL_SOCKADDR_IN6_SIZE : KERNEL_SOCKADDR_IN_SIZE;
    uint32_t state = s->relayed ? net_import_state((uint32_t)socket) : 0;
    if (peer) return state & NET_OPEN ? 0 : -LINUX_ENOTCONN;
    if (s->relayed) {
        KernelNetAddress guest = kernel_net_guest_address();
        if (family == LINUX_AF_INET) memcpy(out->in.address, guest.bytes + 12, 4);
        else memcpy(out->in6.address, guest.bytes, 16);
        kernel_sockaddr_set_port(out, (uint16_t)(LOCAL_PORT_BASE + socket));
        return 0;
    }
    if (s->bound) {
        *out = s->address;
        *size = out->family == LINUX_AF_INET6 ? KERNEL_SOCKADDR_IN6_SIZE : KERNEL_SOCKADDR_IN_SIZE;
    }
    return 0;
}

// A Wisp stream has no half close: shutdown is the socket's alone. SHUT_WR's FIN never reaches
// the destination (refactor/40-wisp.md); the stream ends when the socket is closed.
static int net_shutdown(KernelHostSocket socket, int how) {
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (!s->relayed || !(net_import_state((uint32_t)socket) & NET_OPEN)) return -LINUX_ENOTCONN;
    if (how != 1) s->read_shut = 1;
    if (how != 0) s->write_shut = 1;
    return 0;
}

static int64_t net_send(KernelHostSocket socket, const void *data, size_t size, unsigned flags,
                        const KernelSockaddr *to, uint32_t to_size) {
    (void)to_size;
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (!s->relayed) return to ? -LINUX_ENETUNREACH : s->type == LINUX_STREAM ? -LINUX_EPIPE : -LINUX_EDESTADDRREQ;
    if (flags & LINUX_MSG_OOB) return -LINUX_EOPNOTSUPP;
    if (s->write_shut) return -LINUX_EPIPE;
    if (!size) return 0;
    return net_import_send((uint32_t)socket, data, size > INT32_MAX ? INT32_MAX : (uint32_t)size);
}

static int64_t net_receive(KernelHostSocket socket, void *data, size_t size, unsigned flags, KernelSockaddr *from,
                           uint32_t *from_size, KernelTimespec *timestamp) {
    (void)from, (void)from_size, (void)timestamp;
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    if (!s->relayed) return s->type == LINUX_STREAM ? -LINUX_ENOTCONN : -LINUX_EAGAIN;
    if (flags & LINUX_MSG_OOB) return -LINUX_EINVAL;
    if (s->read_shut && !(net_import_state((uint32_t)socket) & NET_DATA)) return 0;
    return net_import_receive((uint32_t)socket, data, size > INT32_MAX ? INT32_MAX : (uint32_t)size,
                              (flags & LINUX_MSG_PEEK) != 0);
}

static int net_get_option(KernelHostSocket socket, int level, int name, int *value) {
    WasmSocket *s = socket_of(socket);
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
    WasmSocket *s = socket_of(socket);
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

static int net_take_error(KernelHostSocket socket) {
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    return s->relayed ? net_import_error((uint32_t)socket, 1) : 0;
}

static int net_peer_owner(KernelHostSocket socket, int *same_user, int *same_group) {
    (void)socket, (void)same_user, (void)same_group;
    return -LINUX_EOPNOTSUPP;
}

static int net_describe(KernelHostSocket socket, unsigned *family, unsigned *type, KernelSocketLinger *linger) {
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    *family = s->family, *type = s->type, *linger = (KernelSocketLinger){0};
    return 0;
}

// A relayed stream as Linux's TCP socket polls: nothing while the relay makes the connection;
// then writable while the stream takes bytes, readable with bytes or at the end (RDHUP), and
// failed (refused, or reset) readable, writable, ERR and HUP. Any other socket: nothing ever
// arrives, and a listening one has no connection waiting; it may be written to (and fails then),
// as Linux's.
static int64_t net_poll(KernelHostSocket socket, uint32_t events) {
    WasmSocket *s = socket_of(socket);
    if (!s) return KERNEL_NET_POLL_NVAL;
    if (!s->relayed) return s->listening ? 0 : events & GUEST_EVENT_OUT;
    uint32_t state = net_import_state((uint32_t)socket), ready = 0;
    if (state & NET_FAILED) {
        ready = GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP;
        if (net_import_error((uint32_t)socket, 0)) ready |= GUEST_EVENT_ERR;
    } else if (state & NET_OPEN) {
        if (state & (NET_DATA | NET_END) || s->read_shut) ready |= GUEST_EVENT_IN;
        if (state & NET_END || s->read_shut) ready |= GUEST_EVENT_RDHUP;
        if (state & (NET_WRITABLE | NET_CLOSED) || s->write_shut) ready |= GUEST_EVENT_OUT;
        if ((state & NET_END && s->write_shut) || (s->read_shut && s->write_shut)) ready |= GUEST_EVENT_HUP;
    }
    return ready & (events | GUEST_EVENT_ERR | GUEST_EVENT_HUP);
}

// A wait never sleeps here: M:1 parks it, and the worker looks at what it waits for between steps
// (wasm_net_look).
static void net_wait(struct KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline_ns) {
    (void)waits, (void)count, (void)blocker, (void)deadline_ns;
}

size_t wasm_net_look(const KernelSchedNative *natives, size_t count) {
    size_t woken = 0;
    for (size_t i = 0; i < count; ++i)
        for (size_t j = 0; j < natives[i].count; ++j) {
            const KernelHostWait *wait = &natives[i].waits[j];
            uint32_t events = wait->events | GUEST_EVENT_ERR | GUEST_EVENT_HUP;
            if (!guest_socket_resource(wait->resource)) continue;
            // A socket's own wait names its host socket; poll's and epoll's name the guest's.
            KernelHostSocket handle = wait->resource.metadata ? guest_socket_handle(wait->resource) : wait->resource.handle;
            if (!socket_of(handle)) continue;
            int64_t ready = net_poll(handle, events);
            if (ready <= 0) continue;
            kernel_blocker_signal(natives[i].blocker, (uint32_t)ready);
            ++woken;
            break;
        }
    return woken;
}

static int64_t net_stream_queued(KernelHostSocket socket) {
    WasmSocket *s = socket_of(socket);
    if (!s) return -LINUX_EBADF;
    return s->relayed ? (int64_t)net_import_queued((uint32_t)socket) : 0;
}

static int64_t net_datagram_queued(KernelHostSocket socket) { return socket_of(socket) ? 0 : -LINUX_EBADF; }

static int net_stream_fin(KernelHostSocket socket) {
    WasmSocket *s = socket_of(socket);
    return s && s->relayed && (net_import_state((uint32_t)socket) & NET_END) != 0;
}

// A probe that consumes nothing: 1 for the destination's end, -ECONNRESET for a reset.
static int net_stream_end(KernelHostSocket socket) {
    WasmSocket *s = socket_of(socket);
    if (!s || !s->relayed) return 0;
    uint32_t state = net_import_state((uint32_t)socket);
    if (state & NET_FAILED) return net_import_error((uint32_t)socket, 0) ? -LINUX_ECONNRESET : 1;
    return (state & NET_END) != 0;
}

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
    // Poll says when a relayed stream ended (RDHUP), and a reset is told once (net_error's take).
    .quirks = KERNEL_NET_POLL_RDHUP | KERNEL_NET_RESET_TAKEN,
    .open = net_open,
    .configure = net_configure,
    .close = net_close,
    .pair = net_pair,
    .bind = net_bind,
    .connect = net_connect,
    .connect_relay = net_connect_relay,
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
    .stream_queued = net_stream_queued,
    .datagram_queued = net_datagram_queued,
    .stream_fin = net_stream_fin,
    .stream_received_fin = net_stream_fin,
    .stream_end = net_stream_end,
    .receive_capacity = net_receive_capacity,
    .set_linger = net_set_linger,
    .set_udp_receive_buffer = net_set_udp_receive_buffer,
    .set_receive_timestamp = net_set_receive_timestamp,
};
