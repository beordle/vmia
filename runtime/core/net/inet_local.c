// TCP on the instance's loopback network (inet_local.h; refactor/38-loopback.md, section 4).
//
// A connection is two endpoints of the transport, each the other's peer. What one sends goes to the
// end of its peer's receive queue as a byte stream; its peer's `received` counts those bytes,
// `visible` the ones in its receive window (what Linux has received, rcv_nxt) and `copied` the ones
// it read (copied_seq). Bytes beyond the window are still the sender's: they count against its
// SO_SNDBUF and are what SIOCOUTQ reports, until the reader makes room. A FIN goes after the bytes
// (FIN_PENDING until the window reaches it). An RST takes effect at once.
//
// A connect to a listener whose accept queue is full waits on the listener's queue of connecting
// endpoints (Linux's SYN queue, whose client sends its SYN again until there is room); an accept
// lets the first of them in.

#include "inet_local.h"
#include "../linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/snapshot/record_walk.h"
#include "core/task/clock.h"

#include <stdlib.h>
#include <string.h>

enum {
    INHERITED_FLAGS = KERNEL_INET_OOBINLINE | KERNEL_INET_TIMESTAMP | KERNEL_INET_SNDBUF_LOCK | KERNEL_INET_RCVBUF_LOCK,
};

typedef KernelTransportOp Op;
typedef KernelTransportEndpoint Endpoint;
typedef KernelTransportInet Inet;

enum {
    UNCONNECTED = KERNEL_TRANSPORT_UNCONNECTED,
    LISTENING = KERNEL_TRANSPORT_LISTENING,
    CONNECTED = KERNEL_TRANSPORT_CONNECTED,
    EMBRYO = KERNEL_TRANSPORT_EMBRYO,
    CONNECTING = KERNEL_TRANSPORT_CONNECTING,
    SHUT_RD = KERNEL_UNIX_SHUT_RD,
    SHUT_WR = KERNEL_UNIX_SHUT_WR,
    SHUT_BOTH = KERNEL_UNIX_SHUT_BOTH,
    INET_SOMAXCONN = 4096,
    // The loopback MSS and initial congestion window determine the send growth target.
    SNDBUF_ESTABLISHED = 2626560,
    // Linux's TCP states (TCP_INFO, the state Linux would show).
    TCP_ESTABLISHED = 1, TCP_SYN_SENT = 2, TCP_FIN_WAIT2 = 5, TCP_CLOSE = 7, TCP_CLOSE_WAIT = 8,
    TCP_LISTEN = 10,
};

static uint32_t ref_of(const Op *op, const Endpoint *endpoint) { return kernel_transport_ref(op, endpoint); }
static Endpoint *live(Op *op, uint32_t ref) { return kernel_transport_open(op, ref); }
static void wake_both(Op *op, const Endpoint *endpoint) {
    kernel_transport_wake_in(op, endpoint);
    kernel_transport_wake_out(op, endpoint);
}

static int established(const Endpoint *endpoint) {
    return (endpoint->state == CONNECTED || endpoint->state == EMBRYO) && !(endpoint->inet.flags & KERNEL_INET_RESET);
}

// Its peer, while the connection holds: the peer's peer is it.
static Endpoint *peer_of(Op *op, const Endpoint *self) {
    Endpoint *peer = live(op, self->peer);
    return peer && peer->domain == KERNEL_TRANSPORT_INET && peer->peer == ref_of(op, self) ? peer : NULL;
}

static const Endpoint *peer_seen(KernelTransportArea *area, const Endpoint *self) {
    const Endpoint *peer = kernel_transport_lookup(area, self->peer);
    if (!peer || peer->state == KERNEL_TRANSPORT_CLOSED || peer->domain != KERNEL_TRANSPORT_INET) return NULL;
    uint32_t ref = (uint32_t)self->generation << 16 | (uint32_t)(self - area->endpoints + 1);
    return peer->peer == ref ? peer : NULL;
}

static int take_error(Endpoint *self) {
    int error = self->error;
    self->error = 0;
    return error;
}

// ---- The byte stream ----------------------------------------------------------------------------

// The receive window: what Linux advertises of a receive buffer (tcp_adv_win_scale), at least a byte.
static uint32_t window_of(const Endpoint *receiver) {
    uint32_t window = receiver->rcvbuf - receiver->rcvbuf / 8;
    return window ? window : 1;
}
static uint32_t unread(const Inet *in) { return in->visible - in->copied; }
// Bytes the sender queued that the receiver has not taken in: still the sender's.
static uint32_t in_flight(const Inet *in) { return in->received - in->visible; }

static int writable_to(const Endpoint *self, const Endpoint *peer) {
    // sk_stream_is_writeable: a third of the buffer free.
    return !peer || (uint64_t)in_flight(&peer->inet) * 3 <= (uint64_t)self->sndbuf * 2;
}

// Copies `size` bytes of `self`'s stream, `skip` bytes after what it read, into `vectors`; with
// `consume` (skip 0) they go.
static size_t stream_copy(Op *op, Endpoint *self, uint32_t skip, const KernelTransportIovec *vectors, size_t count,
                          size_t size, int consume, KernelInetReading *reading) {
    KernelTransportCursor cursor = {0, 0};
    size_t done = 0;
    uint32_t index = self->head;
    while (done < size && index) {
        KernelTransportMessage *message = &op->area->messages[index - 1];
        if (!consume && skip >= message->length) {
            skip -= message->length;
            index = message->next;
            continue;
        }
        size_t piece = kernel_transport_copy_out(op, message, consume ? 0 : skip, vectors, count, &cursor, size - done,
                                                 consume);
        skip = 0;
        if (reading && piece) reading->arrival_ns = message->stream_arrival_ns;
        done += piece;
        if (!consume) {
            index = message->next;
            continue;
        }
        self->queue_bytes -= (uint32_t)piece;
        if (message->length) break; // the caller's vectors are full
        kernel_transport_unlink_head(op, self);
        index = self->head;
    }
    return done;
}

// Drops `size` bytes from where the reader is (an urgent byte out of line, MSG_TRUNC).
static void discard(Op *op, Endpoint *self, uint32_t size) {
    unsigned char scratch[256];
    while (size) {
        KernelTransportIovec vector = {scratch, size < sizeof(scratch) ? size : sizeof(scratch)};
        size_t done = stream_copy(op, self, 0, &vector, 1, vector.length, 1, NULL);
        if (!done) break;
        size -= (uint32_t)done;
    }
}

static uint8_t byte_at(Op *op, Endpoint *self, uint32_t position) {
    uint8_t byte = 0;
    KernelTransportIovec vector = {&byte, 1};
    stream_copy(op, self, position - self->inet.copied, &vector, 1, 1, 0, NULL);
    return byte;
}

// The receiver takes in what its window has room for (tcp_data_queue), its urgent byte once that is
// in, and its peer's FIN once all before it is.
static void advance(Op *op, Endpoint *receiver) {
    Inet *in = &receiver->inet;
    if (in->flags & KERNEL_INET_RESET) return;
    uint32_t window = window_of(receiver), pending = in_flight(in);
    uint32_t room = window > unread(in) ? window - unread(in) : 0;
    uint32_t step = pending < room ? pending : room;
    if (step) {
        in->visible += step;
        if (in->urgent == KERNEL_INET_URGENT_NOTYET && in->urgent_seq - in->copied < unread(in)) {
            in->urgent = KERNEL_INET_URGENT_VALID; // tcp_urg
            in->urgent_byte = byte_at(op, receiver, in->urgent_seq);
        }
        kernel_transport_wake_in(op, receiver);
        kernel_transport_signal(op, receiver, KERNEL_POLL_IN, 0);
        Endpoint *sender = peer_of(op, receiver);
        if (sender) {
            kernel_transport_wake_out(op, sender);
            if ((sender->inet.flags & KERNEL_INET_NOSPACE) && writable_to(sender, receiver)) {
                sender->inet.flags &= ~KERNEL_INET_NOSPACE;
                kernel_transport_signal(op, sender, KERNEL_POLL_OUT, 0); // sk_stream_write_space
            }
        }
    }
    if ((in->flags & KERNEL_INET_FIN_PENDING) && !in_flight(in)) {
        in->flags = (in->flags & ~KERNEL_INET_FIN_PENDING) | KERNEL_INET_FIN_RECEIVED; // tcp_fin
        receiver->shutdown |= SHUT_RD;
        wake_both(op, receiver);
        kernel_transport_signal(op, receiver, receiver->shutdown == SHUT_BOTH ? KERNEL_POLL_HUP : KERNEL_POLL_IN, 0);
    }
}

// ---- Resets and closes --------------------------------------------------------------------------

// A connection that ended in an RST (tcp_reset): its error, as Linux picks it for the state it was
// in, and nothing more either way; what it had taken in stays readable.
static void reset(Op *op, Endpoint *self) {
    Inet *in = &self->inet;
    if (in->flags & KERNEL_INET_RESET) return;
    int close_wait = (in->flags & KERNEL_INET_FIN_RECEIVED) && !(in->flags & KERNEL_INET_FIN_SENT);
    self->error = close_wait ? LINUX_EPIPE : LINUX_ECONNRESET;
    in->flags |= KERNEL_INET_RESET;
    in->flags &= ~KERNEL_INET_FIN_PENDING;
    in->received = in->visible; // what was not taken in is gone
    self->shutdown = SHUT_BOTH;
    self->peer = 0;
    wake_both(op, self);
    kernel_transport_signal(op, self, KERNEL_POLL_ERR, 0);
}

// `client`'s SYN waits on the listener for room.
static void syn_queue(Op *op, Endpoint *client, Endpoint *listener) {
    uint32_t index = kernel_transport_index(op, client) + 1;
    client->state = CONNECTING;
    client->listener = ref_of(op, listener);
    client->next_embryo = 0;
    if (listener->inet.syn_tail) op->area->endpoints[listener->inet.syn_tail - 1].next_embryo = index;
    else listener->inet.syn_head = index;
    listener->inet.syn_tail = index;
    ++listener->inet.syn_count;
}

// `child`, a connection made, waits on the listener for its accept.
static void accept_queue(Op *op, Endpoint *child, Endpoint *listener) {
    uint32_t index = kernel_transport_index(op, child) + 1;
    child->state = EMBRYO;
    child->queued = 1;
    child->listener = ref_of(op, listener);
    if (listener->accept_tail) op->area->endpoints[listener->accept_tail - 1].next_embryo = index;
    else listener->accept_head = index;
    listener->accept_tail = index;
    ++listener->accept_count;
}

static void syn_unlink(Op *op, Endpoint *client) {
    Endpoint *listener = live(op, client->listener);
    uint32_t index = kernel_transport_index(op, client) + 1;
    if (listener) {
        uint32_t *link = &listener->inet.syn_head, previous = 0;
        while (*link && *link != index) {
            previous = *link;
            link = &op->area->endpoints[*link - 1].next_embryo;
        }
        if (*link) {
            *link = client->next_embryo;
            if (listener->inet.syn_tail == index) listener->inet.syn_tail = previous;
            --listener->inet.syn_count;
        }
    }
    client->next_embryo = 0;
    client->listener = 0;
    client->state = UNCONNECTED;
}

// A connect that waited ends without a connection (tcp_reset in SYN_SENT, tcp_done).
static void fail(Op *op, Endpoint *client, int error) {
    if (client->state == CONNECTING) syn_unlink(op, client);
    client->state = UNCONNECTED;
    client->error = error;
    client->inet.flags |= KERNEL_INET_FAILED;
    client->shutdown = SHUT_BOTH;
    wake_both(op, client);
    kernel_transport_signal(op, client, KERNEL_POLL_ERR, 0);
}

static void send_fin(Op *op, Endpoint *self) {
    Inet *in = &self->inet;
    if (in->flags & KERNEL_INET_FIN_SENT) return;
    in->flags |= KERNEL_INET_FIN_SENT;
    self->shutdown |= SHUT_WR;
    if (!(in->flags & (KERNEL_INET_FIN_RECEIVED | KERNEL_INET_FIN_PENDING))) in->flags |= KERNEL_INET_ACTIVE_CLOSE;
    Endpoint *peer = peer_of(op, self);
    if (peer && !(peer->inet.flags & KERNEL_INET_RESET)) {
        peer->inet.flags |= KERNEL_INET_FIN_PENDING;
        advance(op, peer);
    }
    wake_both(op, self);
}

// A listener stops (inet_csk_listen_stop): the connections on its accept queue are reset, those
// waiting for room refused.
static void stop_listening(Op *op, Endpoint *listener) {
    while (listener->accept_head) {
        Endpoint *child = &op->area->endpoints[listener->accept_head - 1];
        listener->accept_head = child->next_embryo;
        child->next_embryo = 0;
        child->queued = 0;
        Endpoint *client = peer_of(op, child);
        if (client) reset(op, client);
        child->inet.flags |= KERNEL_INET_DONE;
        kernel_transport_release_later(op, child);
    }
    listener->accept_tail = listener->accept_count = 0;
    while (listener->inet.syn_head) fail(op, &op->area->endpoints[listener->inet.syn_head - 1], LINUX_ECONNREFUSED);
    listener->backlog = 0;
    wake_both(op, listener);
}

// tcp_close: 1 when its name waits in TIME_WAIT.
static int close_endpoint(Op *op, Endpoint *self) {
    Inet *in = &self->inet;
    if (in->flags & KERNEL_INET_DONE) return 0;
    in->flags |= KERNEL_INET_DONE;
    switch (self->state) {
    case LISTENING:
        stop_listening(op, self);
        self->state = UNCONNECTED;
        return 0;
    case CONNECTING: syn_unlink(op, self); return 0;
    case CONNECTED: case EMBRYO: break;
    default: return 0;
    }
    if (in->flags & KERNEL_INET_RESET) return 0;
    Endpoint *peer = peer_of(op, self);
    // Bytes left unread, or SO_LINGER with no time: an RST, and no TIME_WAIT.
    if ((self->linger.enabled && !self->linger.seconds) || in->received != in->copied) {
        if (peer) reset(op, peer);
        return 0;
    }
    send_fin(op, self);
    self->shutdown = SHUT_BOTH;
    return (in->flags & KERNEL_INET_ACTIVE_CLOSE) != 0;
}

void kernel_inet_local_released(Op *op, Endpoint *endpoint) {
    // A UDP endpoint's queue goes with it (the transport drops it).
    if (endpoint->type != KERNEL_UNIX_DGRAM) close_endpoint(op, endpoint);
}

// ---- Connections --------------------------------------------------------------------------------

int kernel_inet_local_open(KernelTransport *view, const KernelInetLocalOptions *from, uint32_t *ref) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *endpoint = kernel_transport_new_endpoint(&op, KERNEL_UNIX_STREAM);
    int error = endpoint ? kernel_transport_add_hold(&op, endpoint, view->table->self) : -LINUX_ENFILE;
    if (endpoint && error) kernel_transport_free_endpoint(&op, endpoint);
    if (!error) {
        endpoint->domain = KERNEL_TRANSPORT_INET;
        memset(&endpoint->inet, 0, sizeof(endpoint->inet));
        endpoint->sndbuf = from && from->initial_send ? from->initial_send : atomic_load(&op.area->tcp_wmem[1]);
        endpoint->rcvbuf = from && from->initial_receive ? from->initial_receive : atomic_load(&op.area->tcp_rmem[1]);
        endpoint->receive_low_water = 1;
        if (from) {
            if (from->sndbuf > 0) {
                endpoint->sndbuf = (uint32_t)from->sndbuf;
                endpoint->inet.flags |= KERNEL_INET_SNDBUF_LOCK;
            }
            if (from->rcvbuf > 0) {
                endpoint->rcvbuf = (uint32_t)from->rcvbuf;
                endpoint->inet.flags |= KERNEL_INET_RCVBUF_LOCK;
            }
            if (from->receive_low_water > 0) endpoint->receive_low_water = from->receive_low_water;
            if (from->timestamp) endpoint->inet.flags |= KERNEL_INET_TIMESTAMP;
            if (from->oobinline) endpoint->inet.flags |= KERNEL_INET_OOBINLINE;
            endpoint->inet.maxseg = from->maxseg;
            endpoint->linger = (KernelSocketLinger){from->abortive != 0, 0};
            endpoint->async = from->async;
        }
        *ref = ref_of(&op, endpoint);
    }
    kernel_transport_end(&op);
    return error;
}

// A connection from `client` that `listener` takes: a new endpoint on its accept queue.
static int establish(Op *op, Endpoint *client, Endpoint *listener) {
    Endpoint *child = kernel_transport_new_endpoint(op, KERNEL_UNIX_STREAM);
    if (!child) return -LINUX_ENOBUFS;
    child->domain = KERNEL_TRANSPORT_INET;
    memset(&child->inet, 0, sizeof(child->inet));
    child->peer = ref_of(op, client);
    child->inet.local = client->inet.peer;
    child->inet.peer = client->inet.local;
    // What a connection inherits of its listener (sk_clone_lock).
    child->sndbuf = listener->sndbuf;
    child->rcvbuf = listener->rcvbuf;
    child->receive_low_water = listener->receive_low_water;
    child->linger = listener->linger;
    child->inet.flags = listener->inet.flags & INHERITED_FLAGS;
    child->inet.maxseg = listener->inet.maxseg;
    uint32_t limit = atomic_load(&op->area->tcp_wmem[2]);
    uint32_t target = limit < SNDBUF_ESTABLISHED ? limit : SNDBUF_ESTABLISHED;
    if (!(child->inet.flags & KERNEL_INET_SNDBUF_LOCK) && child->sndbuf < SNDBUF_ESTABLISHED)
        child->sndbuf = target;
    if (!(client->inet.flags & KERNEL_INET_SNDBUF_LOCK) && client->sndbuf < SNDBUF_ESTABLISHED)
        client->sndbuf = target;
    accept_queue(op, child, listener);
    client->state = CONNECTED;
    client->peer = ref_of(op, child);
    client->listener = 0;
    kernel_transport_wake_in(op, listener);
    kernel_transport_signal(op, listener, KERNEL_POLL_IN, 0);
    wake_both(op, client);
    kernel_transport_signal(op, client, KERNEL_POLL_OUT, 0);
    return 0;
}

// Connections waiting for room come in while the accept queue has it (sk_acceptq_is_full).
static void admit(Op *op, Endpoint *listener) {
    while (listener->inet.syn_head && listener->accept_count <= listener->backlog) {
        Endpoint *client = &op->area->endpoints[listener->inet.syn_head - 1];
        syn_unlink(op, client);
        if (establish(op, client, listener)) fail(op, client, LINUX_ECONNREFUSED);
    }
}

int kernel_inet_local_listen(KernelTransport *view, uint32_t ref, int backlog) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else if ((self->state != UNCONNECTED && self->state != LISTENING) ||
             (self->inet.flags & KERNEL_INET_FAILED)) error = -LINUX_EINVAL;
    else {
        if ((unsigned)backlog > INET_SOMAXCONN) backlog = INET_SOMAXCONN;
        self->backlog = (uint32_t)backlog;
        self->state = LISTENING;
        self->shutdown = 0;
        self->error = 0;
        self->inet.flags &= ~(KERNEL_INET_FAILED | KERNEL_INET_DONE);
        admit(&op, self);
    }
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_local_connect(KernelTransport *view, uint32_t ref, uint32_t listener_ref, const KernelNetSockaddr *local,
                              const KernelNetSockaddr *peer, int nonblock) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref), *listener = live(&op, listener_ref);
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else if (self->inet.flags & KERNEL_INET_FAILED) {
        // The connect that failed says so once (its error, or ECONNABORTED once that was read).
        self->inet.flags &= ~KERNEL_INET_FAILED;
        self->shutdown = 0;
        error = self->error ? -take_error(self) : -LINUX_ECONNABORTED;
        wake_both(&op, self);
    } else if (self->state == CONNECTING) error = -LINUX_EALREADY;
    else if (self->state == CONNECTED || self->state == EMBRYO) {
        if (!(self->inet.flags & KERNEL_INET_REPORTED)) self->inet.flags |= KERNEL_INET_REPORTED;
        else error = -LINUX_EISCONN;
    } else if (self->state != UNCONNECTED) error = -LINUX_EISCONN;
    else if (!listener_ref) error = 1; // only asked: a connect to make
    else if (!listener || listener->domain != KERNEL_TRANSPORT_INET || listener->state != LISTENING) {
        // Its SYN meets no listener: an RST, which the next connect or SO_ERROR reports.
        self->error = LINUX_ECONNREFUSED;
        self->inet.flags |= KERNEL_INET_FAILED;
        self->shutdown = SHUT_BOTH;
        wake_both(&op, self);
        kernel_transport_signal(&op, self, KERNEL_POLL_ERR, 0);
        error = -LINUX_ECONNREFUSED;
    } else {
        Inet *in = &self->inet;
        in->local = *local;
        in->peer = *peer;
        in->flags &= INHERITED_FLAGS;
        in->received = in->visible = in->copied = 0;
        in->urgent = KERNEL_INET_URGENT_NONE;
        self->shutdown = 0;
        self->error = 0;
        if (listener->accept_count > listener->backlog || listener->inet.syn_head) {
            // Its SYN waits for room (Linux drops it, and the client sends it again).
            syn_queue(&op, self, listener);
            wake_both(&op, self);
            error = -LINUX_EINPROGRESS;
        } else {
            error = establish(&op, self, listener);
            if (!error) {
                if (nonblock) error = -LINUX_EINPROGRESS;
                else self->inet.flags |= KERNEL_INET_REPORTED;
            }
        }
    }
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_local_disconnect(KernelTransport *view, uint32_t ref) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else {
        if (self->state == LISTENING) stop_listening(&op, self);
        else if (self->state == CONNECTING) syn_unlink(&op, self);
        else if (established(self)) {
            Endpoint *peer = peer_of(&op, self);
            if (peer) reset(&op, peer);
            self->peer = 0;
        }
        self->state = UNCONNECTED;
        self->shutdown = 0;
        self->inet.flags &= INHERITED_FLAGS;
        wake_both(&op, self);
    }
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_local_connected(KernelTransport *view, uint32_t ref, uint32_t *wait) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    *wait = ref;
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else if (self->state == CONNECTING) error = -LINUX_EAGAIN;
    else if (self->inet.flags & KERNEL_INET_FAILED) {
        self->inet.flags &= ~KERNEL_INET_FAILED;
        self->shutdown = 0;
        error = self->error ? -take_error(self) : -LINUX_ECONNREFUSED;
        wake_both(&op, self);
    } else if (self->state == CONNECTED) self->inet.flags |= KERNEL_INET_REPORTED;
    else error = self->error ? -take_error(self) : -LINUX_ECONNABORTED;
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_local_accept(KernelTransport *view, uint32_t ref, uint32_t *accepted, KernelNetSockaddr *local,
                             KernelNetSockaddr *peer) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else if (self->state != LISTENING) error = -LINUX_EINVAL;
    else if (!self->accept_head) error = -LINUX_EAGAIN;
    else {
        Endpoint *child = &op.area->endpoints[self->accept_head - 1];
        self->accept_head = child->next_embryo;
        if (!self->accept_head) self->accept_tail = 0;
        --self->accept_count;
        child->next_embryo = 0;
        child->queued = 0;
        error = kernel_transport_add_hold(&op, child, view->table->self);
        if (error) {
            Endpoint *client = peer_of(&op, child);
            if (client) reset(&op, client);
            child->inet.flags |= KERNEL_INET_DONE;
            kernel_transport_release_later(&op, child);
        } else {
            child->state = CONNECTED;
            child->inet.flags |= KERNEL_INET_REPORTED; // accept already reported this connection
            child->listener = 0;
            *accepted = ref_of(&op, child);
            *local = child->inet.local;
            *peer = child->inet.peer;
        }
        admit(&op, self);
    }
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_local_shutdown(KernelTransport *view, uint32_t ref, int how) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = 0;
    unsigned bits = (unsigned)how + 1; // RCV_SHUTDOWN, SEND_SHUTDOWN
    if (!self) error = -LINUX_EBADF;
    else if (self->state == LISTENING) {
        if (bits & SHUT_RD) { // tcp_disconnect
            stop_listening(&op, self);
            self->state = UNCONNECTED;
            self->shutdown = 0;
        }
    } else if (self->state == CONNECTING) { // tcp_disconnect of SYN_SENT
        syn_unlink(&op, self);
        self->shutdown = 0;
        self->error = LINUX_ECONNRESET;
    } else if (established(self)) {
        self->shutdown |= (uint8_t)bits;
        if (bits & SHUT_WR) send_fin(&op, self);
    } else {
        // TCP_CLOSE: ENOTCONN, though the bits are set (inet_shutdown's "hack" for poll).
        self->shutdown |= (uint8_t)bits;
        error = -LINUX_ENOTCONN;
    }
    if (self) wake_both(&op, self);
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_local_close(KernelTransport *view, uint32_t ref) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int time_wait = 0;
    if (self) {
        time_wait = close_endpoint(&op, self);
        self->owner = (KernelObjectId){0, 0};
        kernel_transport_drop_hold(&op, self, KERNEL_TRANSPORT_OWNER_PID, 0);
    }
    kernel_transport_end(&op);
    return time_wait;
}

// ---- Sending ------------------------------------------------------------------------------------

// The urgent mark comes to `receiver` at `position` (tcp_check_urg).
static void mark_urgent(Op *op, Endpoint *receiver, uint32_t position) {
    Inet *in = &receiver->inet;
    if (in->urgent != KERNEL_INET_URGENT_NONE && position == in->urgent_seq) return;
    kernel_transport_signal(op, receiver, 0, 1); // SIGURG
    // An urgent byte out of line where the reader is, unread: it goes before the new mark.
    if (in->urgent != KERNEL_INET_URGENT_NONE && in->urgent_seq == in->copied &&
        !(in->flags & KERNEL_INET_OOBINLINE) && unread(in)) {
        discard(op, receiver, 1);
        ++in->copied;
    }
    in->urgent = KERNEL_INET_URGENT_NOTYET;
    in->urgent_seq = position;
}

static int64_t send_on(Op *op, Endpoint *self, const KernelTransportIovec *vectors, size_t count, size_t total,
                       unsigned flags, uint32_t *wait) {
    Inet *in = &self->inet;
    if (self->state == CONNECTING) return self->error ? -take_error(self) : -LINUX_EAGAIN; // sk_stream_wait_connect
    if (self->error) return -take_error(self);
    if (!established(self) || (self->shutdown & SHUT_WR)) return -LINUX_EPIPE;
    if (!total) return 0;
    Endpoint *peer = peer_of(op, self);
    if (!peer || (peer->inet.flags & KERNEL_INET_DONE) ||
        ((peer->inet.flags & KERNEL_INET_FIN_SENT) && (peer->shutdown & SHUT_RD))) {
        // Its peer takes no more: it answers with an RST (the send itself went).
        if (peer) reset(op, peer);
        reset(op, self);
        return (int64_t)total;
    }
    uint32_t flight = in_flight(&peer->inet);
    if (flight >= self->sndbuf) {
        in->flags |= KERNEL_INET_NOSPACE;
        return -LINUX_EAGAIN;
    }
    size_t size = self->sndbuf - flight;
    if (size > total) size = total;
    uint32_t ref = ref_of(op, self), index = peer->tail;
    KernelTransportMessage *message = index ? &op->area->messages[index - 1] : NULL;
    int fresh = !message || message->sender != ref;
    if (fresh) message = kernel_transport_new_message(op, self, &index);
    KernelTransportCursor cursor = {0, 0};
    size_t done = message ? kernel_transport_append(op, self, message, vectors, count, &cursor, size) : 0;
    if (!done) {
        if (message && fresh) kernel_transport_free_message(op, index);
        // The pool is out of chunks: wait for some to go.
        op->area->pool_waiting = 1;
        *wait = KERNEL_TRANSPORT_POOL_REF;
        return -LINUX_EAGAIN;
    }
    // As for coalesced TCP segments, keep the arrival of the last append, never the read time.
    message->stream_arrival_ns = peer->inet.flags & KERNEL_INET_TIMESTAMP ? kernel_clock_realtime_ns() : 0;
    if (fresh) kernel_transport_enqueue(op, peer, index);
    else {
        peer->queue_bytes += (uint32_t)done;
        kernel_transport_wake_in(op, peer);
    }
    peer->inet.received += (uint32_t)done;
    if (done < total) in->flags |= KERNEL_INET_NOSPACE;
    // MSG_OOB: the last byte of the send is urgent, once the send is whole.
    if ((flags & KERNEL_INET_MSG_OOB) && (done == total || (flags & KERNEL_INET_MSG_DONTWAIT)))
        mark_urgent(op, peer, peer->inet.received - 1);
    advance(op, peer);
    return (int64_t)done;
}

int64_t kernel_inet_local_send(KernelTransport *view, uint32_t ref, const KernelTransportIovec *vectors, size_t count,
                               size_t total, unsigned flags, uint32_t *wait) {
    if (total > INT32_MAX) total = INT32_MAX;
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    *wait = ref;
    int64_t result = self ? send_on(&op, self, vectors, count, total, flags, wait) : -LINUX_EBADF;
    kernel_transport_end(&op);
    return result;
}

// ---- Receiving ----------------------------------------------------------------------------------

static size_t put_bytes(const KernelTransportIovec *vectors, size_t count, const void *bytes, size_t size) {
    size_t done = 0;
    for (size_t index = 0; index < count && done < size; ++index) {
        size_t piece = vectors[index].length < size - done ? vectors[index].length : size - done;
        memcpy(vectors[index].base, (const char *)bytes + done, piece);
        done += piece;
    }
    return done;
}

// tcp_recv_urg: the urgent byte, which never waits.
static int64_t receive_urgent(Endpoint *self, const KernelTransportIovec *vectors, size_t count, size_t total,
                              unsigned flags) {
    Inet *in = &self->inet;
    if ((in->flags & KERNEL_INET_OOBINLINE) || in->urgent == KERNEL_INET_URGENT_NONE ||
        in->urgent == KERNEL_INET_URGENT_READ)
        return -LINUX_EINVAL;
    int closed = self->state == UNCONNECTED || (in->flags & KERNEL_INET_RESET);
    if (closed && !(in->flags & KERNEL_INET_FIN_RECEIVED)) return -LINUX_ENOTCONN;
    if (in->urgent == KERNEL_INET_URGENT_VALID) {
        if (!(flags & KERNEL_INET_MSG_PEEK)) in->urgent = KERNEL_INET_URGENT_READ;
        if (!total) return 0;
        if (!(flags & KERNEL_INET_MSG_TRUNC)) put_bytes(vectors, count, &in->urgent_byte, 1);
        return 1;
    }
    if (closed || (self->shutdown & SHUT_RD)) return 0;
    return -LINUX_EAGAIN;
}

// What the reader made room for: its window opens (autotuned, when its buffer is its own), and the
// sender's bytes come in.
static void after_read(Op *op, Endpoint *self) {
    uint32_t limit = atomic_load(&op->area->tcp_rmem[2]);
    if (!(self->inet.flags & KERNEL_INET_RCVBUF_LOCK) && in_flight(&self->inet) && self->rcvbuf < limit) {
        uint64_t grown = (uint64_t)self->rcvbuf * 2;
        self->rcvbuf = grown < limit ? (uint32_t)grown : limit;
    }
    advance(op, self);
}

// tcp_recvmsg's loop, without its waits: what is there, up to the urgent mark.
static int64_t receive_stream(Op *op, Endpoint *self, const KernelTransportIovec *vectors, size_t count, size_t total,
                              unsigned flags, KernelInetReading *reading) {
    Inet *in = &self->inet;
    int peek = (flags & KERNEL_INET_MSG_PEEK) != 0, trunc = (flags & KERNEL_INET_MSG_TRUNC) != 0;
    int continued = reading && reading->copied;
    uint32_t seq = in->copied + (peek && reading ? reading->peeked : 0);
    size_t done = 0;
    int moved = 0;
    KernelTransportIovec rest[64];
    while (done < total) {
        if (in->urgent != KERNEL_INET_URGENT_NONE && in->urgent_seq == seq && (done || continued))
            break; // stop at the mark
        uint32_t ahead = seq - in->copied;
        uint32_t available = ahead < unread(in) ? unread(in) - ahead : 0;
        if (!available) break;
        uint32_t used = available;
        if (in->urgent != KERNEL_INET_URGENT_NONE) {
            uint32_t offset = in->urgent_seq - seq;
            if (offset < used) {
                if (!offset) {
                    if (!(in->flags & KERNEL_INET_OOBINLINE)) { // skip the urgent byte
                        if (!peek) {
                            discard(op, self, 1);
                            ++in->copied;
                            moved = 1;
                        }
                        ++seq;
                        if (!peek && in->urgent != KERNEL_INET_URGENT_NONE && (int32_t)(in->copied - in->urgent_seq) > 0)
                            in->urgent = KERNEL_INET_URGENT_NONE;
                        continue;
                    }
                } else {
                    used = offset;
                }
            }
        }
        if (used > total - done) used = (uint32_t)(total - done);
        if (trunc) {
            if (!peek) discard(op, self, used);
        } else {
            // The caller's vectors from `done` bytes in.
            size_t skip = done, pieces = 0;
            for (size_t index = 0; index < count && pieces < 64; ++index) {
                if (skip >= vectors[index].length) {
                    skip -= vectors[index].length;
                    continue;
                }
                rest[pieces++] = (KernelTransportIovec){(char *)vectors[index].base + skip, vectors[index].length - skip};
                skip = 0;
            }
            size_t copied = stream_copy(op, self, peek ? seq - in->copied : 0, rest, pieces, used, !peek, reading);
            if (copied < used) used = (uint32_t)copied;
            if (!used) break;
        }
        seq += used;
        done += used;
        if (!peek) {
            in->copied = seq;
            moved = 1;
            if (in->urgent != KERNEL_INET_URGENT_NONE && (int32_t)(in->copied - in->urgent_seq) > 0)
                in->urgent = KERNEL_INET_URGENT_NONE;
        }
    }
    if (moved) after_read(op, self);
    if (done) {
        if (peek && reading) reading->peeked += (uint32_t)done;
        return (int64_t)done;
    }
    int closed = self->state == UNCONNECTED || (in->flags & KERNEL_INET_RESET);
    if (!total && unread(in)) return 0;
    if (continued) { // what the call took is its result; an error waits for the next
        int at_mark = in->urgent != KERNEL_INET_URGENT_NONE && in->urgent_seq == seq && unread(in) > seq - in->copied;
        return at_mark || self->error || closed || (self->shutdown & SHUT_RD) || (in->flags & KERNEL_INET_FIN_RECEIVED)
                   ? 0 : -LINUX_EAGAIN;
    }
    if (in->flags & KERNEL_INET_FIN_RECEIVED) return 0;
    if (self->error) return -take_error(self);
    if (self->shutdown & SHUT_RD) return 0;
    if (self->state == UNCONNECTED) return -LINUX_ENOTCONN;
    return -LINUX_EAGAIN;
}

int64_t kernel_inet_local_receive(KernelTransport *view, uint32_t ref, const KernelTransportIovec *vectors,
                                  size_t count, size_t total, unsigned flags, KernelInetReading *reading) {
    if (total > INT32_MAX) total = INT32_MAX;
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int64_t result;
    if (!self) result = -LINUX_EBADF;
    else if (self->state == LISTENING) result = -LINUX_ENOTCONN;
    else if (flags & KERNEL_INET_MSG_OOB) result = receive_urgent(self, vectors, count, total, flags);
    else result = receive_stream(&op, self, vectors, count, total, flags, reading);
    if (reading && result >= 0) {
        // Sample under the queue lock. FIN occupies sequence space in TCP_CM_INQ, unlike FIONREAD.
        reading->inq = (int32_t)unread(&self->inet) + !!(self->inet.flags & KERNEL_INET_FIN_RECEIVED);
    }
    kernel_transport_end(&op);
    return result;
}

// ---- Readiness and options ----------------------------------------------------------------------

// tcp_poll.
uint32_t kernel_inet_local_ready(KernelTransportArea *area, const Endpoint *self) {
    if (self->type == KERNEL_UNIX_DGRAM) return kernel_inet_udp_ready(self);
    const Inet *in = &self->inet;
    if (self->state == LISTENING) return self->accept_head ? GUEST_EVENT_IN : 0;
    uint32_t mask = 0;
    if (self->state == CONNECTING) return self->error ? GUEST_EVENT_ERR : 0;
    int closed = self->state == UNCONNECTED || (in->flags & KERNEL_INET_RESET);
    if (self->shutdown == SHUT_BOTH || closed) mask |= GUEST_EVENT_HUP;
    if (self->shutdown & SHUT_RD) mask |= GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    uint32_t target = self->receive_low_water > 1 ? (uint32_t)self->receive_low_water : 1;
    if (in->urgent != KERNEL_INET_URGENT_NONE && in->urgent_seq == in->copied && !(in->flags & KERNEL_INET_OOBINLINE))
        ++target;
    if (unread(in) >= target) mask |= GUEST_EVENT_IN;
    if ((self->shutdown & SHUT_WR) || closed || writable_to(self, peer_seen(area, self))) mask |= GUEST_EVENT_OUT;
    if (in->urgent == KERNEL_INET_URGENT_VALID) mask |= GUEST_EVENT_PRI;
    if (self->error) mask |= GUEST_EVENT_ERR;
    return mask;
}

static int tcp_state(const Endpoint *self) {
    const Inet *in = &self->inet;
    switch (self->state) {
    case LISTENING: return TCP_LISTEN;
    case CONNECTING: return TCP_SYN_SENT;
    case CONNECTED: case EMBRYO: break;
    default: return TCP_CLOSE;
    }
    if (in->flags & KERNEL_INET_RESET) return TCP_CLOSE;
    int sent = (in->flags & KERNEL_INET_FIN_SENT) != 0, received = (in->flags & KERNEL_INET_FIN_RECEIVED) != 0;
    // The loopback acknowledges at once: FIN_WAIT1, LAST_ACK, CLOSING and TIME_WAIT pass.
    return sent && received ? TCP_CLOSE : sent ? TCP_FIN_WAIT2 : received ? TCP_CLOSE_WAIT : TCP_ESTABLISHED;
}

static uint32_t maxseg_of(const Endpoint *self) {
    uint32_t asked = self->inet.maxseg;
    if (!established(self)) return asked ? asked : KERNEL_INET_MSS_DEFAULT;
    return asked && asked < KERNEL_INET_MSS_LOOPBACK ? asked : KERNEL_INET_MSS_LOOPBACK;
}

int kernel_inet_local_get(KernelTransport *view, uint32_t ref, KernelInetOption option, int64_t *value) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else {
        Inet *in = &self->inet;
        switch (option) {
        case KERNEL_INET_OPTION_ERROR: *value = take_error(self); break;
        case KERNEL_INET_OPTION_ACCEPTCONN: *value = self->state == LISTENING; break;
        case KERNEL_INET_OPTION_SNDBUF: *value = self->sndbuf; break;
        case KERNEL_INET_OPTION_RCVBUF: *value = self->rcvbuf; break;
        case KERNEL_INET_OPTION_TIMESTAMP: *value = !!(in->flags & KERNEL_INET_TIMESTAMP); break;
        case KERNEL_INET_OPTION_OOBINLINE: *value = (in->flags & KERNEL_INET_OOBINLINE) != 0; break;
        case KERNEL_INET_OPTION_RCVLOWAT: *value = self->receive_low_water; break;
        case KERNEL_INET_OPTION_MAXSEG: *value = maxseg_of(self); break;
        case KERNEL_INET_OPTION_INQ:
            // tcp_inq: up to the urgent mark when there is one ahead, out of line.
            if (self->state == LISTENING) error = -LINUX_EINVAL;
            else if (self->state == CONNECTING) *value = 0;
            else if ((in->flags & KERNEL_INET_OOBINLINE) || in->urgent == KERNEL_INET_URGENT_NONE ||
                     in->urgent_seq - in->copied >= unread(in))
                *value = unread(in);
            else *value = in->urgent_seq - in->copied;
            break;
        case KERNEL_INET_OPTION_OUTQ: {
            if (self->state == LISTENING) {
                error = -LINUX_EINVAL;
                break;
            }
            Endpoint *peer = peer_of(&op, self);
            *value = peer ? in_flight(&peer->inet) : 0;
            break;
        }
        case KERNEL_INET_OPTION_ATMARK:
            *value = in->urgent != KERNEL_INET_URGENT_NONE && in->urgent_seq == in->copied;
            break;
        case KERNEL_INET_OPTION_STATE: *value = tcp_state(self); break;
        case KERNEL_INET_OPTION_BACKLOG: *value = self->backlog; break;
        default: error = -LINUX_ENOPROTOOPT; break;
        }
    }
    kernel_transport_end(&op);
    return error;
}

// SO_SNDBUF and SO_RCVBUF: twice what was asked, the maximum capped unless forced.
uint32_t kernel_inet_buffer_size(int64_t asked, int force, int sending) {
    uint32_t least = sending ? KERNEL_INET_SNDBUF_MIN : KERNEL_INET_RCVBUF_MIN;
    if (asked < 0) asked = 0;
    if (!force && asked > KERNEL_INET_BUFFER_MAX) asked = KERNEL_INET_BUFFER_MAX;
    if (asked > INT32_MAX / 2) asked = INT32_MAX / 2;
    uint32_t size = (uint32_t)asked * 2;
    return size > least ? size : least;
}

int kernel_inet_local_set(KernelTransport *view, uint32_t ref, KernelInetOption option, int64_t value) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else {
        Inet *in = &self->inet;
        switch (option) {
        case KERNEL_INET_OPTION_SNDBUF: case KERNEL_INET_OPTION_SNDBUF_FORCE:
            self->sndbuf = kernel_inet_buffer_size(value, option == KERNEL_INET_OPTION_SNDBUF_FORCE, 1);
            in->flags |= KERNEL_INET_SNDBUF_LOCK;
            wake_both(&op, self);
            break;
        case KERNEL_INET_OPTION_RCVBUF: case KERNEL_INET_OPTION_RCVBUF_FORCE:
            self->rcvbuf = kernel_inet_buffer_size(value, option == KERNEL_INET_OPTION_RCVBUF_FORCE, 0);
            in->flags |= KERNEL_INET_RCVBUF_LOCK;
            advance(&op, self);
            break;
        case KERNEL_INET_OPTION_TIMESTAMP:
            if (value) in->flags |= KERNEL_INET_TIMESTAMP;
            else in->flags &= ~KERNEL_INET_TIMESTAMP;
            break;
        case KERNEL_INET_OPTION_OOBINLINE:
            if (value) in->flags |= KERNEL_INET_OOBINLINE;
            else in->flags &= ~KERNEL_INET_OOBINLINE;
            kernel_transport_wake_in(&op, self);
            break;
        case KERNEL_INET_OPTION_RCVLOWAT:
            self->receive_low_water = value < 1 ? 1 : value > INT32_MAX ? INT32_MAX : (int32_t)value;
            kernel_transport_wake_in(&op, self);
            break;
        case KERNEL_INET_OPTION_MAXSEG: in->maxseg = (uint32_t)value; break;
        case KERNEL_INET_OPTION_ERROR:
            self->error = (int32_t)value;
            wake_both(&op, self);
            break;
        case KERNEL_INET_OPTION_LINGER: self->linger = (KernelSocketLinger){value != 0, 0}; break;
        default: error = -LINUX_ENOPROTOOPT; break;
        }
    }
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_local_info(KernelTransport *view, uint32_t ref, void *out, size_t size) {
    enum {
        STATE = 0, OPTIONS = 5, WSCALE = 6, RTO = 8, ATO = 12, SND_MSS = 16, RCV_MSS = 20, PMTU = 60,
        RCV_SSTHRESH = 64, SND_SSTHRESH = 76, SND_CWND = 80, ADVMSS = 84, REORDERING = 88, RCV_SPACE = 96,
        BYTES_ACKED = 120, BYTES_RECEIVED = 128, NOTSENT = 144, BYTES_SENT = 200, SND_WND = 228,
    };
    uint8_t info[KERNEL_INET_TCP_INFO_BYTES] = {0};
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = 0;
    if (!self) error = -LINUX_EBADF;
    else {
        uint32_t words[][2] = {
            {RTO, 200000}, {ATO, 40000}, {SND_MSS, maxseg_of(self)}, {RCV_MSS, maxseg_of(self)},
            {PMTU, 65535}, {SND_SSTHRESH, 0x7fffffff}, {SND_CWND, 10}, {ADVMSS, KERNEL_INET_MSS_LOOPBACK},
            {REORDERING, 3}, {RCV_SSTHRESH, window_of(self)}, {RCV_SPACE, window_of(self)},
        };
        info[STATE] = (uint8_t)tcp_state(self);
        if (established(self)) {
            info[OPTIONS] = 7; // timestamps, SACK, window scaling
            info[WSCALE] = 0x77;
        }
        for (size_t index = 0; index < sizeof(words) / sizeof(words[0]); ++index)
            memcpy(info + words[index][0], &words[index][1], 4);
        Endpoint *peer = established(self) ? peer_of(&op, self) : NULL;
        uint64_t received = self->inet.visible, acked = peer ? peer->inet.visible : 0, sent = peer ? peer->inet.received : 0;
        uint32_t notsent = peer ? in_flight(&peer->inet) : 0, window = peer ? window_of(peer) : 0;
        memcpy(info + BYTES_ACKED, &acked, 8);
        memcpy(info + BYTES_RECEIVED, &received, 8);
        memcpy(info + NOTSENT, &notsent, 4);
        memcpy(info + BYTES_SENT, &sent, 8);
        memcpy(info + SND_WND, &window, 4);
    }
    kernel_transport_end(&op);
    if (error) return error;
    if (size > sizeof(info)) size = sizeof(info);
    memcpy(out, info, size);
    return (int)size;
}

// ---- Snapshots ----------------------------------------------------------------------------------

static void walk_name(SnapshotWalk *walk, KernelNetSockaddr *name) {
    snapshot_walk_bytes(walk, name->address.bytes, sizeof(name->address.bytes));
    snapshot_walk_u16(walk, &name->port);
}

// What an endpoint is by itself, both ways. Not its `restored_with`, which its state decides.
static void walk_endpoint(SnapshotWalk *walk, Endpoint *endpoint) {
    Inet *in = &endpoint->inet;
    snapshot_walk_u8(walk, &endpoint->shutdown);
    snapshot_walk_i32(walk, &endpoint->error);
    snapshot_walk_u32(walk, &endpoint->backlog);
    snapshot_walk_u32(walk, &endpoint->sndbuf);
    snapshot_walk_u32(walk, &endpoint->rcvbuf);
    snapshot_walk_i32(walk, &endpoint->receive_low_water);
    snapshot_walk_i32(walk, &endpoint->linger.enabled);
    snapshot_walk_i32(walk, &endpoint->linger.seconds);
    walk_name(walk, &in->local);
    walk_name(walk, &in->peer);
    snapshot_walk_u32(walk, &in->flags);
    snapshot_walk_u8(walk, &in->urgent);
    snapshot_walk_u8(walk, &in->urgent_byte);
    snapshot_walk_u32(walk, &in->received);
    snapshot_walk_u32(walk, &in->visible);
    snapshot_walk_u32(walk, &in->copied);
    snapshot_walk_u32(walk, &in->urgent_seq);
    snapshot_walk_u32(walk, &in->maxseg);
}

// The bytes its reader has not read, a message at a time with its arrival, then an empty one. After
// a reset, what was not in its window is no part of the stream (reset).
static int put_stream(Op *op, const Endpoint *self, SnapshotWriter *out) {
    uint32_t left = self->inet.received - self->inet.copied;
    for (uint32_t index = self->head; index && left; index = op->area->messages[index - 1].next) {
        KernelTransportMessage *message = &op->area->messages[index - 1];
        uint32_t size = message->length < left ? message->length : left;
        if (!size) continue;
        unsigned char *bytes = malloc(size);
        if (!bytes) return -LINUX_ENOMEM;
        KernelTransportIovec vector = {bytes, size};
        KernelTransportCursor cursor = {0, 0};
        kernel_transport_copy_out(op, message, 0, &vector, 1, &cursor, size, 0);
        snapshot_put_u32(out, size);
        snapshot_put_u64(out, (uint64_t)message->stream_arrival_ns);
        snapshot_put_bytes(out, bytes, size);
        free(bytes);
        left -= size;
    }
    snapshot_put_u32(out, 0);
    return out->error;
}

static int put_endpoint(Op *op, Endpoint *self, SnapshotWriter *out) {
    const Endpoint *with = self->state == CONNECTING ? live(op, self->listener) : established(self) ? peer_of(op, self) : NULL;
    snapshot_put_u32(out, ref_of(op, self));
    snapshot_put_u8(out, self->state);
    snapshot_put_u32(out, with ? ref_of(op, with) : 0);
    walk_endpoint(&(SnapshotWalk){.out = out}, self);
    return put_stream(op, self, out);
}

int kernel_inet_local_snapshot(KernelTransport *view, uint32_t ref, SnapshotWriter *out) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = live(&op, ref);
    int error = self ? put_endpoint(&op, self, out) : -LINUX_EBADF;
    if (!error) snapshot_put_u32(out, self->state == LISTENING ? self->accept_count : 0);
    for (uint32_t child = !error && self->state == LISTENING ? self->accept_head : 0; child && !error;
         child = op.area->endpoints[child - 1].next_embryo) {
        kernel_transport_grab(&op, &op.area->endpoints[child - 1]);
        error = put_endpoint(&op, &op.area->endpoints[child - 1], out);
    }
    kernel_transport_end(&op);
    return error ? error : out->error;
}

// Joins two restored endpoints that were with each other, when these are.
static void join(Op *op, Endpoint *a, Endpoint *b) {
    if (a->inet.restored_with != b->inet.restored) return;
    if (a->state == CONNECTING && b->state == LISTENING) {
        syn_queue(op, a, b);
        a->inet.restored_with = 0;
    } else if (b->inet.restored_with == a->inet.restored && established(a) && established(b)) {
        a->peer = ref_of(op, b);
        b->peer = ref_of(op, a);
        a->inet.restored_with = b->inet.restored_with = 0;
    }
}

static Endpoint *restored_as(Op *op, uint32_t old) {
    for (uint32_t index = 0; index < op->area->endpoints_used; ++index) {
        Endpoint *endpoint = &op->area->endpoints[index];
        if (endpoint->type && endpoint->domain == KERNEL_TRANSPORT_INET && endpoint->state != KERNEL_TRANSPORT_CLOSED &&
            endpoint->inet.restored == old) return endpoint;
    }
    return NULL;
}

// Joins `self` to whichever restored endpoints it was with, here already.
static void join_all(Op *op, Endpoint *self) {
    for (uint32_t index = 0; index < op->area->endpoints_used; ++index) {
        Endpoint *other = &op->area->endpoints[index];
        if (other == self || !other->type || other->domain != KERNEL_TRANSPORT_INET ||
            other->state == KERNEL_TRANSPORT_CLOSED || !other->inet.restored) continue;
        if (other->inet.restored_with != self->inet.restored && self->inet.restored_with != other->inet.restored) continue;
        kernel_transport_grab(op, other);
        if (self->inet.restored_with) join(op, self, other);
        if (other->inet.restored_with) join(op, other, self);
    }
}

// An endpoint's own part of its record, into a fresh one. Its queue is charged to itself: its sender
// may not be here yet, or never be.
static int get_endpoint(Op *op, Endpoint *self, SnapshotReader *in, uint32_t old, unsigned state) {
    self->state = (uint8_t)state;
    self->inet.restored = old;
    self->inet.restored_with = snapshot_get_u32(in);
    walk_endpoint(&(SnapshotWalk){.in = in}, self);
    if (state != CONNECTING && !established(self)) self->inet.restored_with = 0;
    uint32_t queued = 0;
    for (uint32_t size; (size = snapshot_get_u32(in)) != 0; queued += size) {
        int64_t arrival = (int64_t)snapshot_get_u64(in);
        const void *bytes = snapshot_get_view(in, size);
        if (in->error) return in->error;
        uint32_t index;
        KernelTransportMessage *message = kernel_transport_new_message(op, self, &index);
        if (!message) return -LINUX_ENOBUFS;
        KernelTransportIovec vector = {(void *)bytes, size};
        KernelTransportCursor cursor = {0, 0};
        if (kernel_transport_append(op, self, message, &vector, 1, &cursor, size) != size) {
            kernel_transport_free_message(op, index);
            return -LINUX_ENOBUFS;
        }
        message->stream_arrival_ns = arrival;
        kernel_transport_enqueue(op, self, index);
    }
    const Inet *inet = &self->inet;
    // The positions say what the queue holds, and in this order.
    if (queued != inet->received - inet->copied || inet->visible - inet->copied > queued) return -LINUX_EINVAL;
    return in->error;
}

int kernel_inet_local_restore(KernelTransport *view, SnapshotReader *in, KernelObjectId *owner, uint32_t *ref) {
    uint32_t old = snapshot_get_u32(in);
    unsigned state = snapshot_get_u8(in);
    if (in->error || !old || (state != UNCONNECTED && state != LISTENING && state != CONNECTED && state != CONNECTING))
        return -LINUX_EINVAL;
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = restored_as(&op, old);
    if (self) {
        *owner = self->owner;
        *ref = ref_of(&op, self);
        kernel_transport_end(&op);
        return 1;
    }
    self = kernel_transport_new_endpoint(&op, KERNEL_UNIX_STREAM);
    int error = self ? kernel_transport_add_hold(&op, self, KERNEL_TRANSPORT_OWNER_PID) : -LINUX_ENOBUFS;
    if (error) {
        if (self) kernel_transport_free_endpoint(&op, self);
        kernel_transport_end(&op);
        return -LINUX_ENOBUFS;
    }
    self->domain = KERNEL_TRANSPORT_INET;
    memset(&self->inet, 0, sizeof(self->inet));
    self->owner = *owner;
    error = get_endpoint(&op, self, in, old, state);
    uint32_t children = error ? 0 : snapshot_get_u32(in);
    if (children && state != LISTENING) error = -LINUX_EINVAL;
    for (; children && !error; --children) {
        uint32_t child_old = snapshot_get_u32(in);
        unsigned child_state = snapshot_get_u8(in);
        if (in->error || !child_old || child_state != EMBRYO) {
            error = -LINUX_EINVAL;
            break;
        }
        Endpoint *child = kernel_transport_new_endpoint(&op, KERNEL_UNIX_STREAM);
        if (!child) {
            error = -LINUX_ENOBUFS;
            break;
        }
        child->domain = KERNEL_TRANSPORT_INET;
        memset(&child->inet, 0, sizeof(child->inet));
        accept_queue(&op, child, self); // from here on it goes with its listener
        error = get_endpoint(&op, child, in, child_old, EMBRYO);
        if (!error) join_all(&op, child);
    }
    if (!error) error = in->error;
    if (error) kernel_transport_drop_hold(&op, self, KERNEL_TRANSPORT_OWNER_PID, 0);
    else {
        join_all(&op, self);
        *ref = ref_of(&op, self);
    }
    kernel_transport_end(&op);
    return error;
}

void kernel_inet_local_restored(KernelTransport *view) {
    Op op;
    kernel_transport_begin(&op, view);
    for (uint32_t index = 0; index < op.area->endpoints_used; ++index) {
        Endpoint *endpoint = &op.area->endpoints[index];
        if (!endpoint->type || endpoint->domain != KERNEL_TRANSPORT_INET || endpoint->state == KERNEL_TRANSPORT_CLOSED ||
            !endpoint->inet.restored) continue;
        kernel_transport_grab(&op, endpoint);
        uint32_t with = endpoint->inet.restored_with;
        endpoint->inet.restored = endpoint->inet.restored_with = 0;
        if (!with) continue;
        if (endpoint->state == CONNECTING) fail(&op, endpoint, LINUX_ECONNREFUSED);
        else reset(&op, endpoint);
    }
    kernel_transport_end(&op);
}
