// TCP on the instance's loopback as the guest sees it (inet_local_socket.h).

#include "inet_local_socket.h"
#include "../linux_errno.h"
#include "core/event/park.h"
#include "core/fd/fd_events.h"
#include "core/net/socket.h"
#include "core/net/transport_wait.h"
#include "core/task/call_memory.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stddef.h>
#include <string.h>

enum {
    LINUX_MSG_OOB = 0x1, LINUX_MSG_PEEK = 0x2, LINUX_MSG_TRUNC = 0x20, LINUX_MSG_DONTWAIT = 0x40,
    LINUX_MSG_WAITALL = 0x100, LINUX_MSG_ERRQUEUE = 0x2000, LINUX_MSG_NOSIGNAL = 0x4000,
    VECTORS = 64, // host pieces of one try
};

void kernel_inet_local_file_init(KernelInetLocalFile *file, KernelTransport *view, uint32_t ref) {
    file->instance = NULL;
    file->account = NULL;
    file->view = view;
    file->ref = ref;
    kernel_wake_watch(view->wake, &file->watch, kernel_transport_point(view, ref));
}

void kernel_inet_local_file_destroy(KernelInetLocalFile *file) {
    if (file->view) kernel_wake_unwatch(file->view->wake, &file->watch);
    file->view = NULL;
}

uint32_t kernel_inet_local_file_poll(KernelInetLocalFile *file) {
    // A poll or epoll that sleeps next has subscribed to the watch's queue already.
    if (file->watch.point) kernel_wake_arm(file->view->wake, file->watch.point);
    uint32_t ready;
    kernel_transport_poll_state(file->view, file->ref, &ready, NULL, NULL);
    return guest_poll_with_normal(ready);
}

KernelWaiterQueue *kernel_inet_local_file_queue(KernelInetLocalFile *file) { return &file->watch.queue; }

static int64_t wait_on(KernelInetLocalFile *file, int nonblock, KernelTimeval timeout, uint32_t interest,
                       KernelTransportAttempt attempt, void *context, KernelTransportParkable parkable) {
    KernelTransportWaiter waiter = {file->view, file->ref, &file->watch};
    return kernel_transport_wait(&waiter, nonblock, &timeout, interest, attempt, context, parkable);
}

// The host memory of what is left of `data`, `done` bytes in, as at most VECTORS pieces.
static int host_vectors(const KernelInetLocalData *data, size_t done, int writing, KernelTransportIovec *host,
                        size_t *count, size_t *total) {
    size_t remaining = data->total - done;
    if (!data->memory) {
        host[0] = (KernelTransportIovec){(char *)data->buffer + done, remaining};
        *count = 1;
        *total = remaining;
        return 0;
    }
    size_t skip = done, pieces = 0, bytes = 0;
    unsigned access = writing ? GUEST_READ : GUEST_WRITE;
    for (size_t index = 0; index < data->count && pieces < VECTORS && bytes < remaining; ++index) {
        uint64_t length = data->vectors[index].length;
        if (skip >= length) {
            skip -= (size_t)length;
            continue;
        }
        uint64_t base = data->vectors[index].base.value + skip;
        length -= skip;
        skip = 0;
        if (length > remaining - bytes) length = remaining - bytes;
        if (!length) continue;
        if (guest_memory_prefix(data->memory, (GuestAddress){base}, (size_t)length, access) != length)
            return -LINUX_EFAULT;
        // One host vector a piece of it that lies on the host in one piece.
        for (uint64_t at = 0; at < length && pieces < VECTORS;) {
            size_t piece = guest_memory_piece(data->memory, base + at, (size_t)(length - at));
            host[pieces++] = (KernelTransportIovec){guest_memory_data(data->memory, base + at), piece};
            bytes += piece;
            at += piece;
        }
    }
    *count = pieces;
    *total = bytes;
    return 0;
}

// ---- Sending ------------------------------------------------------------------------------------

typedef struct {
    KernelInetLocalFile *file;
    const KernelInetLocalData *data;
    size_t done;
    unsigned flags;
    int nonblock;
} Sending;

static int64_t try_send(void *context, uint32_t *wait) {
    Sending *sending = context;
    for (;;) {
        KernelTransportIovec host[VECTORS];
        size_t count, total;
        int error = host_vectors(sending->data, sending->done, 1, host, &count, &total);
        if (error) return sending->done ? (int64_t)sending->done : error;
        int whole = sending->done + total == sending->data->total;
        unsigned flags = (whole ? sending->flags & LINUX_MSG_OOB : 0) |
                         (sending->nonblock ? KERNEL_INET_MSG_DONTWAIT : 0);
        int64_t result = kernel_inet_local_send(sending->file->view, sending->file->ref, host, count, total, flags, wait);
        if (result == -LINUX_EAGAIN && sending->done && sending->nonblock) return (int64_t)sending->done;
        if (result < 0) return result;
        // Account only new progress. A parked send may resume with done > 0.
        kernel_net_charge(sending->file->instance, sending->file->account, KNET_LO, KNET_TCP, KNET_TX, (uint64_t)result);
        sending->done += (size_t)result;
        if (sending->done == sending->data->total) return (int64_t)sending->done;
        if ((size_t)result < total) {
            // Room for the rest is what a blocking send waits for.
            if (sending->nonblock) return (int64_t)sending->done;
            *wait = sending->file->ref;
            return -LINUX_EAGAIN;
        }
    }
}

// A send that waits for room parks with what it sent, and goes on from there when it runs again.
static int send_parkable(void *context) {
    const Sending *sending = context;
    kernel_park_progress(kernel_current, (int64_t)sending->done);
    return 1;
}

int64_t kernel_inet_local_file_send(KernelInetLocalFile *file, const KernelInetLocalData *data, unsigned flags,
                                    const KernelInetLocalWait *how) {
    int nonblock = how->nonblock || (flags & LINUX_MSG_DONTWAIT);
    Sending sending = {.file = file, .data = data, .flags = flags, .nonblock = nonblock};
    if (data->memory && guest_memory_vectors_ready(data->memory, data->vectors, data->count, data->total))
        return -LINUX_EFAULT;
    int64_t redo = kernel_park_may(kernel_current) ? kernel_park_redo(kernel_current) : 0;
    if (redo > 0 && (size_t)redo <= data->total) sending.done = (size_t)redo;
    int64_t result;
    if (!data->total && sending.done == 0) {
        uint32_t wait;
        result = kernel_inet_local_send(file->view, file->ref, NULL, 0, 0, 0, &wait);
        if (result == -LINUX_EAGAIN) result = 0;
    } else {
        result = wait_on(file, nonblock, how->timeout, GUEST_EVENT_OUT, try_send, &sending, send_parkable);
    }
    // What went before the error; a parked one carries it to its run again.
    if (result < 0 && result != KERNEL_PARK && sending.done) result = (int64_t)sending.done;
    if (result == -LINUX_EPIPE && !(flags & LINUX_MSG_NOSIGNAL)) kernel_signal_broken_pipe(kernel_current);
    return result;
}

// ---- Receiving ----------------------------------------------------------------------------------

typedef struct {
    KernelInetLocalFile *file;
    const KernelInetLocalData *data;
    size_t done, target;
    unsigned flags;
    uint32_t peeked;
} Receiving;

static int64_t try_receive(void *context, uint32_t *wait) {
    Receiving *receiving = context;
    (void)wait;
    unsigned flags = receiving->flags & (LINUX_MSG_OOB | LINUX_MSG_PEEK | LINUX_MSG_TRUNC);
    for (;;) {
        KernelTransportIovec host[VECTORS];
        size_t count, total;
        int error = host_vectors(receiving->data, receiving->done, 0, host, &count, &total);
        if (error) return receiving->done ? (int64_t)receiving->done : error;
        if (!total && receiving->data->total) return (int64_t)receiving->done;
        KernelInetReading reading = {.peeked = receiving->peeked, .copied = (uint32_t)receiving->done};
        int64_t result = kernel_inet_local_receive(receiving->file->view, receiving->file->ref, host, count, total,
                                                   flags, &reading);
        receiving->peeked = reading.peeked;
        if (result >= 0 && receiving->data->metadata) {
            KernelInetReading *metadata = receiving->data->metadata;
            if (result) metadata->arrival_ns = reading.arrival_ns;
            metadata->inq = reading.inq;
        }
        if (result == -LINUX_EAGAIN)
            return receiving->done >= receiving->target && receiving->done ? (int64_t)receiving->done : -LINUX_EAGAIN;
        if (result < 0) return receiving->done ? (int64_t)receiving->done : result;
        if (!result) return (int64_t)receiving->done; // the end, or the urgent mark after some
        if (!(flags & LINUX_MSG_PEEK))
            kernel_net_charge(receiving->file->instance, receiving->file->account, KNET_LO, KNET_TCP, KNET_RX,
                              (uint64_t)result);
        receiving->done += (size_t)result;
        if ((flags & LINUX_MSG_OOB) || receiving->done >= receiving->data->total) return (int64_t)receiving->done;
        if ((size_t)result == total) continue; // the pieces of this try are full: the next ones
        if (receiving->done >= receiving->target) return (int64_t)receiving->done;
    }
}

// A receive that took some sleeps rather than parks: a run again would not know what it took. A peek
// took nothing, and looks again from the start.
static int receive_parkable(void *context) {
    const Receiving *receiving = context;
    return !receiving->done || (receiving->flags & LINUX_MSG_PEEK);
}

int64_t kernel_inet_local_file_receive(KernelInetLocalFile *file, const KernelInetLocalData *data, unsigned flags,
                                       const KernelInetLocalWait *how) {
    if (flags & LINUX_MSG_ERRQUEUE) return -LINUX_EAGAIN; // the loopback has no errors to queue
    // The urgent byte never waits (tcp_recv_urg).
    int nonblock = how->nonblock || (flags & (LINUX_MSG_DONTWAIT | LINUX_MSG_OOB));
    Receiving receiving = {.file = file, .data = data, .flags = flags, .target = 1};
    if (data->memory && guest_memory_vectors_ready(data->memory, data->vectors, data->count, data->total))
        return -LINUX_EFAULT;
    if (!nonblock) {
        size_t target = flags & LINUX_MSG_WAITALL ? data->total
                        : how->low_water > 1 ? (size_t)how->low_water : 1;
        receiving.target = target < data->total ? target : data->total;
        if (!receiving.target) receiving.target = 1;
    }
    int64_t result = wait_on(file, nonblock, how->timeout, GUEST_EVENT_IN, try_receive, &receiving, receive_parkable);
    // What it took before its time ran out or a signal ended it is its result (tcp_recvmsg returns
    // `copied`): a run again would not find those bytes in the queue.
    if (result < 0 && result != KERNEL_PARK && receiving.done) result = (int64_t)receiving.done;
    return result;
}

static int read_vectors(const GuestMemory *memory, uint64_t address, uint64_t count, GuestIOVec **out, size_t *total) {
    *out = NULL;
    *total = 0;
    if (count > GUEST_SOCKET_IOV_MAX) return -LINUX_EMSGSIZE;
    if (!count) return 0;
    GuestIOVec *vectors = kernel_call_alloc((size_t)count * sizeof(*vectors));
    if (!vectors) return -LINUX_ENOMEM;
    if (guest_copy_in(memory, address, vectors, (size_t)count * sizeof(*vectors))) {
        kernel_call_free(vectors);
        return -LINUX_EFAULT;
    }
    uint64_t sum = 0;
    for (uint64_t index = 0; index < count; ++index) {
        if ((int64_t)vectors[index].length < 0) {
            kernel_call_free(vectors);
            return -LINUX_EINVAL;
        }
        sum += vectors[index].length;
        if (sum > INT32_MAX) sum = INT32_MAX; // as Linux, a transfer moves at most MAX_RW_COUNT
    }
    *out = vectors;
    *total = (size_t)sum;
    return 0;
}

int64_t kernel_inet_local_file_sendmsg(KernelInetLocalFile *file, const struct GuestSockets *sockets, uint64_t address,
                                       unsigned flags, const KernelInetLocalWait *how, int *short_send) {
    GuestSocketMessage message;
    if (guest_copy_in(sockets->memory, address, &message, sizeof(message))) return -LINUX_EFAULT;
    GuestIOVec *vectors;
    size_t total;
    int error = read_vectors(sockets->memory, message.vectors, message.vector_count, &vectors, &total);
    if (error) return error;
    KernelInetLocalData data = {.memory = sockets->memory, .vectors = vectors, .count = (size_t)message.vector_count,
                                .total = total};
    int64_t result = kernel_inet_local_file_send(file, &data, flags, how);
    kernel_call_free(vectors);
    if (short_send && result >= 0) *short_send = (size_t)result < total;
    return result;
}

int64_t kernel_inet_local_file_recvmsg(KernelInetLocalFile *file, const struct GuestSockets *sockets, uint64_t address,
                                       unsigned flags, const KernelInetLocalWait *how, int inq, unsigned timestamp) {
    GuestSocketMessage message;
    if (guest_copy_in(sockets->memory, address, &message, sizeof(message))) return -LINUX_EFAULT;
    GuestIOVec *vectors;
    size_t total;
    int error = read_vectors(sockets->memory, message.vectors, message.vector_count, &vectors, &total);
    if (error) return error;
    KernelInetLocalData data = {.memory = sockets->memory, .vectors = vectors, .count = (size_t)message.vector_count,
                                .total = total};
    KernelInetReading metadata = {0};
    data.metadata = &metadata;
    int64_t result = guest_socket_message_ready(sockets->memory, &message);
    if (!result) result = kernel_inet_local_file_receive(file, &data, flags, how);
    kernel_call_free(vectors);
    if (result < 0) return result;
    uint32_t out_flags = flags & LINUX_MSG_OOB ? LINUX_MSG_OOB : 0;
    SocketReceiveTimestamp stamp = {0};
    if (metadata.arrival_ns && timestamp) {
        stamp.option = timestamp;
        stamp.value.sec = metadata.arrival_ns / 1000000000;
        stamp.value.nsec = metadata.arrival_ns % 1000000000;
    }
    guest_socket_receive_control(sockets, &message, out_flags, stamp, inq ? metadata.inq : -1);
    uint32_t none = 0;
    if (guest_copy_out(sockets->memory, address + offsetof(GuestSocketMessage, name_length), &none, sizeof(none)) ||
        guest_copy_out(sockets->memory, address + offsetof(GuestSocketMessage, control_length), &message.control_length, 8) ||
        guest_copy_out(sockets->memory, address + offsetof(GuestSocketMessage, flags), &message.flags, 4))
        return -LINUX_EFAULT;
    return result;
}

// ---- Connections --------------------------------------------------------------------------------

static int64_t try_connected(void *context, uint32_t *wait) {
    KernelInetLocalFile *file = context;
    return kernel_inet_local_connected(file->view, file->ref, wait);
}

// A connect that waits sleeps: a run again would connect again.
static int never_park(void *context) {
    (void)context;
    return 0;
}

int kernel_inet_local_file_connect(KernelInetLocalFile *file, uint32_t listener, const KernelNetSockaddr *local,
                                   const KernelNetSockaddr *peer, const KernelInetLocalWait *how) {
    int error = kernel_inet_local_connect(file->view, file->ref, listener, local, peer, how->nonblock);
    if (error == -LINUX_ECONNREFUSED) {
        // A nonblocking connect learns of the refusal later (SO_ERROR, poll), as on Linux; a
        // blocking one now.
        if (how->nonblock) return -LINUX_EINPROGRESS;
        uint32_t wait;
        return kernel_inet_local_connected(file->view, file->ref, &wait);
    }
    // A blocking connect waits for a connection on its way, also when it runs again (a signal cut
    // it with SA_RESTART): EALREADY is only a nonblocking one's (__inet_stream_connect).
    if ((error != -LINUX_EINPROGRESS && error != -LINUX_EALREADY) || how->nonblock) return error;
    int64_t result = wait_on(file, 0, how->timeout, GUEST_EVENT_OUT, try_connected, file, never_park);
    // SO_SNDTIMEO ran out: the connection goes on, as Linux's does.
    return result == -LINUX_EAGAIN ? -LINUX_EINPROGRESS : (int)result;
}

typedef struct {
    KernelInetLocalFile *file;
    uint32_t *accepted;
    KernelNetSockaddr *local, *peer;
} Accepting;

static int64_t try_accept(void *context, uint32_t *wait) {
    Accepting *accepting = context;
    *wait = accepting->file->ref;
    return kernel_inet_local_accept(accepting->file->view, accepting->file->ref, accepting->accepted, accepting->local,
                                    accepting->peer);
}

int kernel_inet_local_file_accept(KernelInetLocalFile *file, const KernelInetLocalWait *how, uint32_t *accepted,
                                  KernelNetSockaddr *local, KernelNetSockaddr *peer) {
    Accepting accepting = {file, accepted, local, peer};
    return (int)wait_on(file, how->nonblock, how->timeout, GUEST_EVENT_IN, try_accept, &accepting, NULL);
}
