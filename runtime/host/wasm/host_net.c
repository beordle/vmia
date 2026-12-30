// The WebAssembly host's sockets (core/net/host_net.h). A page has no sockets of its own: its only
// way out is a Wisp relay (refactor/40-wisp.md), TCP streams of one WebSocket, which the embedder
// speaks (runtime/embed/wisp/client.mjs, wired by runtime/embed/js/net.mjs) and this backend
// reaches through the module's imports "vmia" "net_*". Core decides everything else: whether a
// destination goes out at all and as what (the egress handler, core/net/egress.h: an address, or
// the name a fake-ip address stands for), and Linux's semantics of the socket (core/net/socket.c).
// Here a connection through the relay is opened (connect_relay) and its bytes and states are
// moved; nothing of the protocol is.
//
// Every other socket leaves nothing: it is a socket of a host with no network
// (host/common/offline_net.h), shared with the POSIX host's --egress deny, whose table this one
// is, numbered from 0. A relayed socket is one of its sockets too, with the relay's state beside
// it (WasmRelay). AF_UNIX sockets and socketpair's kernel sockets are core's already and do not
// come here.
//
// The embedder's side is the first worker's alone (host/wasm/home.h): the worker makes the calls
// that open a stream and move its bytes there (wasm_net_needs_home). What is only asked of it, for a
// poll above all, is answered on every worker, from what the first saw last.
//
// The sockets' numbers also name a relayed one's stream to the embedder. A parked call that waits
// on one is a native of the scheduler's (KernelSchedNative): the worker looks at them between two
// steps (wasm_net_look), the embedder having stepped the module again when a stream moved.

#include "host/wasm/net_look.h"

#include "host/common/offline_net.h"
#include "host/wasm/home.h"

#include "core/net/host_net.h"
#include "core/linux_errno.h"
#include "core/net/identity.h"
#include "core/net/socket.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum { LOCAL_PORT_BASE = 40000 };

// The embedder's side of a relayed socket (runtime/embed/js/net.mjs). `id` is the socket's number;
// the embedder forgets it at net_close, and may meet it again for another socket after that.
#if defined(__wasm__)
#define NET_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
// Opens a TCP stream of the relay at url[0..url_size) to host[0..host_size) and `port`: 0, or -errno.
NET_IMPORT("net_open")
int32_t net_import_open(uint32_t id, const char *url, uint32_t url_size, const char *host, uint32_t host_size,
                        uint32_t port);
// Opens a UDP datagram stream (Wisp stream type 0x02) to host:port: 0, or -errno.
NET_IMPORT("net_open_udp")
int32_t net_import_open_udp(uint32_t id, const char *url, uint32_t url_size, const char *host, uint32_t host_size,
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
static int32_t net_import_open_udp(uint32_t id, const char *url, uint32_t url_size, const char *host, uint32_t host_size,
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

// What a socket of the table has of the relay's: whether it is a stream of it (connect_relay),
// and shutdown's, which a Wisp stream cannot tell the relay.
typedef struct {
    _Atomic int relayed;
    // What the embedder said last (relay_look), for the workers that cannot ask it.
    _Atomic uint32_t state, queued;
    _Atomic int32_t error;
    _Atomic int closing; // closed on another worker: the first lets go of it (wasm_net_settle)
    int is_udp;
    int read_shut, write_shut;
    char udp_host[300];
    uint16_t udp_port;
    KernelSockaddr peer_addr;
    uint32_t peer_len;
} WasmRelay;

static HostOfflineNet net; // base 0: a number is its index
static WasmRelay relays[HOST_OFFLINE_SOCKETS];
static _Atomic int relayed_count;

int wasm_net_has_relayed(void) { return atomic_load_explicit(&relayed_count, memory_order_acquire) > 0; }

// The relay state of the open socket `socket`, or NULL.
static WasmRelay *socket_of(KernelHostSocket socket) {
    return host_offline_net_socket(&net, socket) ? &relays[host_offline_net_index(&net, socket)] : NULL;
}

// A relayed stream's state, or NULL for any other socket.
static WasmRelay *relay_of(KernelHostSocket socket) {
    WasmRelay *r = socket_of(socket);
    return r && atomic_load_explicit(&r->relayed, memory_order_acquire) ? r : NULL;
}

int wasm_net_needs_home(const GuestFdResource *resource, int sends) {
    if (!guest_socket_resource(*resource)) return 0;
    KernelHostSocket socket = guest_socket_handle(*resource);
    return relay_of(socket) != NULL || (sends && socket_of(socket) != NULL);
}

// Asks the embedder where the stream `id` is; on the first worker.
static void relay_ask(uint32_t id, WasmRelay *r) {
    uint32_t state = net_import_state(id);
    atomic_store_explicit(&r->queued, net_import_queued(id), memory_order_relaxed);
    atomic_store_explicit(&r->error, state & NET_FAILED ? net_import_error(id, 0) : 0, memory_order_relaxed);
    atomic_store_explicit(&r->state, state, memory_order_release);
}

// Where it is now, or on another worker where the first last saw it: the call that waits is looked
// at there again (wasm_net_look), so nothing that came meanwhile is missed.
static uint32_t relay_state(KernelHostSocket socket, WasmRelay *r) {
    if (wasm_at_home()) relay_ask((uint32_t)socket, r);
    return atomic_load_explicit(&r->state, memory_order_acquire);
}

// After a call that moved bytes: what the other workers are told does not lag behind it.
static void relay_moved(KernelHostSocket socket, WasmRelay *r) {
#ifdef __wasm_atomics__
    relay_ask((uint32_t)socket, r);
#else
    (void)socket, (void)r;
#endif
}

static int net_open(unsigned family, unsigned type, KernelHostSocket *out) {
    int error = host_offline_net_open(&net, family, type, out);
    if (!error) relays[host_offline_net_index(&net, *out)] = (WasmRelay){0};
    return error;
}

static int net_configure(KernelHostSocket socket) { return host_offline_net_configure(&net, socket); }

static void net_close(KernelHostSocket socket) {
    WasmRelay *r = socket_of(socket);
    if (!r) return;
    if (atomic_load_explicit(&r->relayed, memory_order_acquire)) {
        if (!wasm_at_home()) { // its number stays taken until then
            atomic_store_explicit(&r->closing, 1, memory_order_release);
            wasm_home_wanted();
            return;
        }
        net_import_close((uint32_t)socket);
        atomic_fetch_sub_explicit(&relayed_count, 1, memory_order_acq_rel);
    }
    *r = (WasmRelay){0};
    host_offline_net_close(&net, socket);
}

void wasm_net_settle(void) {
    int left = atomic_load_explicit(&relayed_count, memory_order_acquire);
    for (KernelHostSocket socket = 0; left > 0 && socket < HOST_OFFLINE_SOCKETS; ++socket) {
        WasmRelay *r = relay_of(socket);
        if (!r) continue;
        --left;
        if (atomic_load_explicit(&r->closing, memory_order_acquire)) net_close(socket);
        else relay_ask((uint32_t)socket, r);
    }
}

static int net_pair(KernelHostSocket out[2]) {
    (void)out;
    return -LINUX_EOPNOTSUPP; // core makes socketpair's sockets itself
}

static int net_bind(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    if (relay_of(socket)) return -LINUX_EINVAL;
    return host_offline_net_bind(&net, socket, address, size);
}

static int net_connect(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    WasmRelay *r = relay_of(socket);
    if (r) return relay_state(socket, r) & NET_OPEN ? -LINUX_EISCONN : -LINUX_EALREADY;
    return host_offline_net_connect(&net, socket, address, size);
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

// Rejects broadcast/multicast UDP targets that Wisp unicast relays cannot carry.
static int is_unsupported_udp_destination(const KernelNetEndpoint *d) {
    if (d->family == KERNEL_NET_INET) {
        const uint8_t *a = d->address;
        if (a[0] == 255 && a[1] == 255 && a[2] == 255 && a[3] == 255) return 1; // limited broadcast
        if ((a[0] & 0xf0u) == 0xe0u) return 1;                                   // 224.0.0.0/4 multicast
    } else if (d->family == KERNEL_NET_INET6) {
        if (d->address[0] == 0xffu) return 1; // ff00::/8 multicast
    }
    return 0;
}

static int net_connect_relay(KernelHostSocket socket, const KernelEgressProxy *proxy,
                             const KernelNetEndpoint *destination) {
    HostOfflineSocket *s = host_offline_net_socket(&net, socket);
    if (!s) return -LINUX_EBADF;
    WasmRelay *r = socket_of(socket);
    char host[300];
    size_t length = destination_text(destination, host, sizeof(host));
    if (!length || length >= sizeof(host)) return -LINUX_EINVAL;
    host[length] = '\0';

    if (s->type == LINUX_DGRAM) {
        if (is_unsupported_udp_destination(destination)) return -LINUX_ENETUNREACH;
        if (r->relayed && r->is_udp && r->udp_port == destination->port && strcmp(r->udp_host, host) == 0)
            return 0;
        if (atomic_load_explicit(&r->relayed, memory_order_relaxed)) {
            net_import_close((uint32_t)socket);
            atomic_fetch_sub_explicit(&relayed_count, 1, memory_order_acq_rel);
            r->relayed = 0;
            r->is_udp = 0;
        }
        int32_t error = net_import_open_udp((uint32_t)socket, proxy->relay, (uint32_t)strlen(proxy->relay), host,
                                            (uint32_t)length, destination->port);
        if (error) return error;
        r->relayed = 1;
        r->is_udp = 1;
        memcpy(r->udp_host, host, length + 1);
        r->udp_port = destination->port;
        atomic_fetch_add_explicit(&relayed_count, 1, memory_order_release);
        return 0;
    }

    if (s->type != LINUX_STREAM) return -LINUX_ENETUNREACH;
    if (r->relayed) return -LINUX_EISCONN;
    int32_t error = net_import_open((uint32_t)socket, proxy->relay, (uint32_t)strlen(proxy->relay), host,
                                    (uint32_t)length, destination->port);
    if (error) return error;
    r->relayed = 1;
    r->is_udp = 0;
    atomic_fetch_add_explicit(&relayed_count, 1, memory_order_release);
    return -LINUX_EINPROGRESS;
}

static int net_disconnect(KernelHostSocket socket) { return host_offline_net_disconnect(&net, socket); }

static int net_listen(KernelHostSocket socket, int backlog) {
    if (relay_of(socket)) return -LINUX_EOPNOTSUPP;
    return host_offline_net_listen(&net, socket, backlog);
}

static int net_accept(KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size, KernelHostSocket *out) {
    return host_offline_net_accept(&net, socket, peer, size, out);
}

// A relayed stream's own end is the guest's eth0 address at a port of its own; its peer is what
// the guest asked for, which core keeps (the routed peer): here only whether it has one. Any other
// socket's are the table's.
static int net_name(KernelHostSocket socket, int peer, unsigned family, KernelSockaddr *out, uint32_t *size) {
    WasmRelay *r = relay_of(socket);
    if (!r) return host_offline_net_name(&net, socket, peer, family, out, size);
    memset(out, 0, sizeof(*out));
    out->family = (uint16_t)family;
    *size = family == LINUX_AF_INET6 ? KERNEL_SOCKADDR_IN6_SIZE : KERNEL_SOCKADDR_IN_SIZE;
    if (peer) return relay_state(socket, r) & NET_OPEN ? 0 : -LINUX_ENOTCONN;
    KernelNetAddress guest = kernel_net_guest_address();
    if (family == LINUX_AF_INET) memcpy(out->in.address, guest.bytes + 12, 4);
    else memcpy(out->in6.address, guest.bytes, 16);
    kernel_sockaddr_set_port(out, (uint16_t)(LOCAL_PORT_BASE + socket));
    return 0;
}

// A Wisp stream has no half close: shutdown is the socket's alone. SHUT_WR's FIN never reaches
// the destination (refactor/40-wisp.md); the stream ends when the socket is closed.
static int net_shutdown(KernelHostSocket socket, int how) {
    WasmRelay *r = relay_of(socket);
    if (!r) return host_offline_net_shutdown(&net, socket, how);
    if (!(relay_state(socket, r) & NET_OPEN)) return -LINUX_ENOTCONN;
    if (how != 1) r->read_shut = 1;
    if (how != 0) r->write_shut = 1;
    return 0;
}

static int64_t net_send(KernelHostSocket socket, const void *data, size_t size, unsigned flags,
                        const KernelSockaddr *to, uint32_t to_size) {
    WasmRelay *r = relay_of(socket);
    if (!r) return host_offline_net_send(&net, socket, data, size, flags, to, to_size);
    if (flags & LINUX_MSG_OOB) return -LINUX_EOPNOTSUPP;
    if (r->write_shut) return -LINUX_EPIPE;
    if (r->is_udp && to && to_size > 0 && to_size <= sizeof(r->peer_addr)) {
        r->peer_addr = *to;
        r->peer_len = to_size;
    }
    if (!size && !r->is_udp) return 0;
    int32_t n = net_import_send((uint32_t)socket, data, size > INT32_MAX ? INT32_MAX : (uint32_t)size);
    relay_moved(socket, r);
    return n;
}

static int64_t net_receive(KernelHostSocket socket, void *data, size_t size, unsigned flags, KernelSockaddr *from,
                           uint32_t *from_size, KernelTimespec *timestamp) {
    WasmRelay *r = relay_of(socket);
    if (!r) return host_offline_net_receive(&net, socket, data, size, flags, from, from_size, timestamp);
    if (flags & LINUX_MSG_OOB) return -LINUX_EINVAL;
    if (r->read_shut && !(relay_state(socket, r) & NET_DATA)) return 0;
    int32_t n = net_import_receive((uint32_t)socket, data, size > INT32_MAX ? INT32_MAX : (uint32_t)size,
                                   (flags & LINUX_MSG_PEEK) != 0);
    relay_moved(socket, r);
    if (n >= 0 && r->is_udp && from && from_size && r->peer_len > 0) {
        *from = r->peer_addr;
        *from_size = r->peer_len;
    }
    return n;
}

static int net_get_option(KernelHostSocket socket, int level, int name, int *value) {
    return host_offline_net_get_option(&net, socket, level, name, value);
}

static int net_set_option(KernelHostSocket socket, int level, int name, int value) {
    return host_offline_net_set_option(&net, socket, level, name, value);
}

static int net_apply(KernelHostSocket socket, const KernelSockApply *apply) {
    return host_offline_net_apply(&net, socket, apply);
}

static int net_take_error(KernelHostSocket socket) {
    WasmRelay *r = relay_of(socket);
    if (!r) return host_offline_net_take_error(&net, socket);
    return wasm_at_home() ? net_import_error((uint32_t)socket, 1) : atomic_load_explicit(&r->error, memory_order_relaxed);
}

static int net_describe(KernelHostSocket socket, unsigned *family, unsigned *type, KernelSocketLinger *linger) {
    return host_offline_net_describe(&net, socket, family, type, linger);
}

// A relayed stream as Linux's TCP socket polls: nothing while the relay makes the connection;
// then writable while the stream takes bytes, readable with bytes or at the end (RDHUP), and
// failed (refused, or reset) readable, writable, ERR and HUP. Any other socket: the table's.
static int64_t net_poll(KernelHostSocket socket, uint32_t events) {
    WasmRelay *s = relay_of(socket);
    if (!s) return host_offline_net_poll(&net, socket, events);
    uint32_t state = relay_state(socket, s), ready = 0;
    if (state & NET_FAILED) {
        ready = GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP;
        if (atomic_load_explicit(&s->error, memory_order_relaxed)) ready |= GUEST_EVENT_ERR;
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

static int64_t relay_queued(KernelHostSocket socket, WasmRelay *r) {
    (void)relay_state(socket, r);
    return atomic_load_explicit(&r->queued, memory_order_relaxed);
}

static int64_t net_stream_queued(KernelHostSocket socket) {
    WasmRelay *r = relay_of(socket);
    return r ? relay_queued(socket, r) : host_offline_net_stream_queued(&net, socket);
}

static int64_t net_datagram_queued(KernelHostSocket socket) {
    WasmRelay *r = relay_of(socket);
    if (r && r->is_udp) return relay_queued(socket, r);
    return host_offline_net_datagram_queued(&net, socket);
}

static int net_stream_fin(KernelHostSocket socket) {
    WasmRelay *r = relay_of(socket);
    return r && (relay_state(socket, r) & NET_END) != 0;
}

// A probe that consumes nothing: 1 for the destination's end, -ECONNRESET for a reset.
static int net_stream_end(KernelHostSocket socket) {
    WasmRelay *r = relay_of(socket);
    if (!r) return 0;
    uint32_t state = relay_state(socket, r);
    if (state & NET_FAILED) return atomic_load_explicit(&r->error, memory_order_relaxed) ? -LINUX_ECONNRESET : 1;
    return (state & NET_END) != 0;
}

static int net_receive_capacity(KernelHostSocket socket) { (void)socket; return 0; }

static int net_set_linger(KernelHostSocket socket, KernelSocketLinger linger) {
    return host_offline_net_set_linger(&net, socket, linger);
}

static int net_set_udp_receive_buffer(KernelHostSocket socket, int requested, int *budget) {
    return host_offline_net_set_udp_receive_buffer(&net, socket, requested, budget);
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
