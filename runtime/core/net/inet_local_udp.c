// UDP on the instance's loopback network (inet_local.h; refactor/38-loopback.md, section 5).
//
// A UDP socket of the instance that has a name has an endpoint of the transport: its receive
// queue. A datagram is one message, with its source and its arrival time, charged to the receiver
// as Linux charges an skb's truesize to sk_rmem_alloc; the receiver's `sent` is that count. Linux
// drops a datagram that comes while the count is over SO_RCVBUF (__udp_enqueue_schedule_skb), and
// so does this, and one the transport has no room for.

#include "inet_local.h"
#include "../linux_errno.h"
#include "core/fd/fd_events.h"

#include <string.h>

typedef KernelTransportOp Op;
typedef KernelTransportEndpoint Endpoint;

// What a datagram of the loopback costs its receiver on Linux 6.x (its skb's truesize), by the size
// of its data with the headroom Linux gives it: measured as how many datagrams of each size an
// SO_RCVBUF of 64 KiB takes (refactor/38-loopback.md, section 5). Beyond 16 KiB the data goes in
// page fragments: its size and about 6 KB more.
enum { UDP_HEADROOM = 384, UDP_FRAGMENTS = 6000 };
static const struct {
    uint32_t data, truesize;
} truesizes[] = {{512, 840}, {1024, 1290}, {2048, 2360}, {4096, 4400}, {8192, 9000}, {16384, 20000}};

uint32_t kernel_inet_udp_truesize(size_t size) {
    size_t data = size + UDP_HEADROOM;
    for (size_t i = 0; i < sizeof(truesizes) / sizeof(truesizes[0]); ++i)
        if (data <= truesizes[i].data) return truesizes[i].truesize;
    return (uint32_t)(size + UDP_FRAGMENTS);
}

int kernel_inet_udp_open(KernelTransport *view, uint32_t *ref) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *endpoint = kernel_transport_new_endpoint(&op, KERNEL_UNIX_DGRAM);
    int error = endpoint ? kernel_transport_add_hold(&op, endpoint, view->table->self) : -LINUX_ENFILE;
    if (endpoint && error) kernel_transport_free_endpoint(&op, endpoint);
    if (!error) {
        endpoint->domain = KERNEL_TRANSPORT_INET;
        memset(&endpoint->inet, 0, sizeof(endpoint->inet));
        *ref = kernel_transport_ref(&op, endpoint);
    }
    kernel_transport_end(&op);
    return error;
}

int kernel_inet_udp_deliver(KernelTransport *view, uint32_t ref, uint32_t rcvbuf, const KernelSocketPeer *source,
                            const void *bytes, size_t size, KernelTimespec arrival) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = kernel_transport_open(&op, ref);
    int result = 0;
    uint32_t index = 0;
    KernelTransportMessage *message = NULL;
    if (!self || self->type != KERNEL_UNIX_DGRAM || self->domain != KERNEL_TRANSPORT_INET) result = -LINUX_ECONNREFUSED;
    else if (self->sent > rcvbuf) result = -LINUX_ENOBUFS;
    else if (!(message = kernel_transport_new_message(&op, self, &index))) result = -LINUX_ENOBUFS;
    if (message) {
        KernelTransportIovec vector = {(void *)(uintptr_t)bytes, size};
        KernelTransportCursor cursor = {0, 0};
        if (kernel_transport_append(&op, self, message, &vector, 1, &cursor, size) != size) {
            kernel_transport_free_message(&op, index);
            result = -LINUX_ENOBUFS;
        } else {
            // The chunks it took are the transport's; what the receiver is charged is Linux's.
            uint32_t truesize = kernel_inet_udp_truesize(size);
            self->sent = self->sent - message->charge + truesize;
            message->charge = truesize;
            message->datagram.source = *source;
            message->datagram.arrival = arrival;
            kernel_transport_enqueue(&op, self, index);
        }
    }
    kernel_transport_end(&op);
    return result;
}

int64_t kernel_inet_udp_take(KernelTransport *view, uint32_t ref, KernelSocketPeer *source, void *bytes,
                             size_t capacity, int peek, KernelTimespec *arrival) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = kernel_transport_open(&op, ref);
    int64_t result = -LINUX_EAGAIN;
    if (self && self->head) {
        KernelTransportMessage *message = &op.area->messages[self->head - 1];
        result = message->length;
        if (source) *source = message->datagram.source;
        if (arrival) *arrival = message->datagram.arrival;
        size_t size = capacity < message->length ? capacity : message->length;
        if (size) {
            KernelTransportIovec vector = {bytes, size};
            KernelTransportCursor cursor = {0, 0};
            kernel_transport_copy_out(&op, message, 0, &vector, 1, &cursor, size, 0);
        }
        if (!peek) {
            self->queue_bytes -= message->length;
            kernel_transport_unlink_head(&op, self);
        }
    }
    kernel_transport_end(&op);
    return result;
}

int64_t kernel_inet_udp_first(KernelTransport *view, uint32_t ref) {
    Op op;
    kernel_transport_begin(&op, view);
    Endpoint *self = kernel_transport_open(&op, ref);
    int64_t result = self && self->head ? (int64_t)op.area->messages[self->head - 1].length : -LINUX_EAGAIN;
    kernel_transport_end(&op);
    return result;
}

uint32_t kernel_inet_udp_ready(const Endpoint *self) {
    return (self->head ? GUEST_EVENT_IN : 0) | GUEST_EVENT_OUT;
}
