#include "core/task/observe.h"
#include "core/net/socket.h"
#include "core/errno_map.h"
#include "core/event/kernel_lock.h"
#include "core/fd/file_io.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/net/identity.h"
#include "core/net/loopback.h"
#include "core/net/egress.h"
#include "core/net/socks5.h"
#include "core/net/tunnel.h"
#include "core/net/sockopt.h"
#include "core/net/unix_socket.h"
#include "core/net/netlink.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/call_memory.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET NativeSocket;
typedef int SocketLength;
typedef WSAPOLLFD NativePoll;
#define BAD_SOCKET INVALID_SOCKET
#define close_socket closesocket
#define poll_socket WSAPoll
#define net_error WSAGetLastError
#define NET(name) WSA##name
#define WOULD_BLOCK WSAEWOULDBLOCK
#define SEND_FLAGS 0
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
typedef int NativeSocket;
typedef socklen_t SocketLength;
typedef struct pollfd NativePoll;
#define BAD_SOCKET (-1)
#define close_socket close
#define poll_socket poll
#define net_error() errno
#define NET(name) name
#define WOULD_BLOCK EWOULDBLOCK
#ifdef MSG_NOSIGNAL
#define SEND_FLAGS MSG_NOSIGNAL
#else
#define SEND_FLAGS 0 // SO_NOSIGPIPE is set on every socket (configure_handle)
#endif
#endif

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    LINUX_AF_UNIX = 1, LINUX_AF_INET = 2, LINUX_AF_INET6 = 10, LINUX_STREAM = 1, LINUX_TCP = 6, LINUX_IPV6 = 41,
    LINUX_DGRAM = 2, LINUX_UDP = 17,
    LINUX_SOL_SOCKET = 1, LINUX_TCP_INFO = 11, LINUX_TCP_INQ = 36,
    LINUX_SO_TIMESTAMP = 29, LINUX_SO_TIMESTAMPNS = 35,
    LINUX_SO_TIMESTAMP_NEW = 63, LINUX_SO_TIMESTAMPNS_NEW = 64,
    LINUX_MSG_OOB = 1, LINUX_MSG_PEEK = 2, LINUX_MSG_CTRUNC = 0x8,
    LINUX_MSG_TRUNC = 0x20, LINUX_MSG_DONTWAIT = 0x40, LINUX_MSG_WAITALL = 0x100,
    LINUX_MSG_NOSIGNAL = 0x4000, LINUX_MSG_ERRQUEUE = 0x2000, LINUX_MSG_WAITFORONE = 0x10000,
    LINUX_MSG_CMSG_CLOEXEC = 0x40000000,
    LINUX_INET_BYTES = 16, LINUX_INET6_BYTES = 28,
};

typedef struct {
    GuestSocketMessage header;
    uint32_t length, padding;
} GuestSocketBatchEntry;

_Static_assert(sizeof(GuestSocketBatchEntry) == 64, "Linux mmsghdr ABI");

typedef struct {
    uint32_t received_flags;
    int short_send;
} SocketMessageInfo;

typedef struct {
    KernelTimespec value;
    unsigned option;
} SocketReceiveTimestamp;

typedef struct SocketEgress SocketEgress;

typedef struct {
    NativeSocket handle;
    uint64_t inode;
    // How a wait of the socket as an open file (its KernelFileOps: socket_transfer, read_guest)
    // lets the calling task's locks go and takes them again: GuestSockets.unlock and .lock alone, the
    // same in every guest process of the host process. Not a process's GuestSockets: the
    // description outlives the process that made it when a fork or SCM_RIGHTS shares it, and such a
    // wait has no memory or descriptors of a process to use (refactor/22-single-process.md, 15.6).
    GuestSockets waits;
    SocketEgress *egress;        // what the instance's egress handler made of it; NULL: nothing yet
    KernelSocketState local_state, *state;
    unsigned flags, family, type;
    int capture_packet_timestamp;
    KernelObjects *description_objects;
    KernelObjectId description;
    GuestFileDescription *file;
    KernelDescriptionStatus *status;
    Instance *instance;
    KernelHostReadySource readiness;
    KernelWakeWatch watch;
    KernelWaiterQueue tcp_waiters;
    int64_t tcp_lifetime;
    _Atomic int tcp_attached;
    _Atomic uint32_t dial_taken; // the dial whose connection this process's host socket is (KernelSocketDial)
#ifndef _WIN32
    char local_name[GUEST_UNIX_PATH + 1];
#endif
} SocketObject;

static int linux_error(int error) {
#ifdef _WIN32
    return linux_errno_from_wsa(error);
#else
    return linux_errno_from_posix(error);
#endif
}

static GuestSockets socket_waits(const GuestSockets *sockets) {
    return (GuestSockets){.unlock = sockets->unlock, .lock = sockets->lock};
}

int guest_socket_resource(GuestFdResource resource) { return resource.kind == GUEST_FILE_SOCKET; }
int guest_socket_kernel(GuestFdResource resource) {
    KernelStat stat;
    return resource.kind == GUEST_FILE_KERNEL && resource.ops && resource.ops->stat &&
           !resource.ops->stat(resource.metadata, &stat) && (stat.mode & 0170000u) == 0140000u;
}
int guest_socket_is_local(GuestFdResource resource) {
    return guest_socket_resource(resource) && ((SocketObject *)resource.metadata)->family == LINUX_AF_UNIX;
}
static int tcp_sync_transport(SocketObject *socket);
static int tcp_activate_transport(SocketObject *socket);
static int replace_handle(SocketObject *object, NativeSocket fresh);
static int replace_handle_in(SocketObject *object, NativeSocket fresh, int relay_locked);
static int tcp_park_transport(SocketObject *socket);

uintptr_t guest_socket_handle(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    return tcp_sync_transport(socket) ? (uintptr_t)BAD_SOCKET : (uintptr_t)socket->handle;
}

static void socket_state_lock(const SocketObject *socket) {
    if (socket->status) kernel_ptable_lock_word(socket->description_objects->processes, &socket->status->lock);
}

static void socket_state_unlock(const SocketObject *socket) {
    if (socket->status) kernel_ptable_unlock_word(&socket->status->lock);
}

int64_t guest_socket_export_native(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    socket_state_lock(socket);
    int error = tcp_activate_transport(socket);
    if (!error && socket->type == LINUX_STREAM) socket->state->tcp_native_exported = 1;
    socket_state_unlock(socket);
    return error < 0 ? (int64_t)error : (int64_t)socket->handle;
}

// Release the description together with the process locks before a host operation may wait.
static void socket_before_wait(const GuestSockets *sockets, const SocketObject *socket) {
    socket_state_unlock(socket);
    sockets->unlock();
}

static void socket_after_wait(const GuestSockets *sockets, const SocketObject *socket) {
    sockets->lock();
    socket_state_lock(socket);
}

int guest_socket_passcred(GuestFdResource resource) {
    if (!guest_socket_resource(resource)) return 0;
    const SocketObject *socket = resource.metadata;
    socket_state_lock(socket);
    int passcred = socket->state->passcred;
    socket_state_unlock(socket);
    return passcred;
}

// The instance's loopback network: see its section below.
enum { LOOPBACK_OUTSIDE = 1, LOOPBACK_DROP = 2, LOOPBACK_QUEUED = 3 };
static Instance *loopback_of(const SocketObject *socket);
static SocketLength native_sockaddr(const KernelNetSockaddr *name, unsigned family, struct sockaddr_storage *out);
static void loopback_release(SocketObject *socket, const KernelInetNames *names);
static int loopback_destination(SocketObject *socket, struct sockaddr_storage *peer, SocketLength *size,
                                const void *bytes, size_t length);
static int native_loopback_send(SocketObject *socket, const struct sockaddr_storage *to,
                                const void *bytes, size_t size, int64_t *result);
static int loopback_received(SocketObject *socket, struct sockaddr_storage *peer);
static int udp_autobind(SocketObject *socket);
static void disconnect_udp_host(SocketObject *socket);
static void egress_free(SocketObject *socket);
static int socket_handoff_ready(const SocketObject *socket);
static const KernelEgress *egress_handler(void);
static int host_take_socket_error(NativeSocket handle);

static int socket_is_tcp(const SocketObject *socket);

static void close_socket_description(GuestFdResource resource, int explicit_close) {
    SocketObject *socket = resource.metadata;
    socket_state_lock(socket);
    KernelInetNames names = socket->state->net;
    int native_reserved = socket->state->tcp_native_reserved;
    int64_t tcp_hold = socket->state->tcp_native_hold;
    int pinned = socket->state->pin_attempted;
    int may_linger = explicit_close && socket_is_tcp(socket) &&
                     socket->state->linger.enabled && socket->state->linger.seconds > 0;
    if (tcp_hold && may_linger) (void)tcp_sync_transport(socket);
    socket_state_unlock(socket);
    Instance *instance = socket->instance;
    // The host process's hold goes with its last wrapper (guest_description_put): a right the host
    // process received meanwhile made another.
    GuestDescriptionFiles *wrappers = instance && instance->fetch_socket ? instance->description_files : NULL;
    if (socket->watch.point) kernel_wake_unwatch(instance->wake, &socket->watch);
    if (socket_is_tcp(socket)) kernel_wq_destroy(&socket->tcp_waiters);
    kernel_host_ready_unregister(&socket->readiness);
    egress_free(socket);
    // Retire an exclusive reservation before the host can reuse the port. Other
    // holders keep the description and native binding alive independently.
    if (native_reserved || tcp_hold)
        guest_description_put(wrappers, socket->description_objects, socket->description, socket->file);
    if (tcp_hold && !kernel_object_live(socket->description_objects, socket->description))
        instance->release_handle(instance, tcp_hold);
    if (socket->tcp_lifetime >= 0) close_socket((NativeSocket)socket->tcp_lifetime);
    if (may_linger) kernel_block_begin_current();
    host_socket_close((uintptr_t)socket->handle);
    if (may_linger) kernel_block_end_current();
    if (!native_reserved && !tcp_hold)
        guest_description_put(wrappers, socket->description_objects, socket->description, socket->file);
    kernel_shared_epoll_host_closed(instance, socket->description);
    if (!socket->description_objects || !kernel_object_live(socket->description_objects, socket->description)) {
        int64_t dialed = socket->status ? atomic_exchange(&socket->state->dial.hold, 0) : 0;
        if (dialed && instance->release_handle) instance->release_handle(instance, dialed);
        if (pinned && instance->reap_sockets) {
            if (may_linger) kernel_block_begin_current();
            instance->reap_sockets(instance);
            if (may_linger) kernel_block_end_current();
        }
        loopback_release(socket, &names);
        if (instance && socket->type == LINUX_DGRAM) kernel_udp_reap(instance);
    }
    free(socket);
}

static void close_guest_socket(GuestFdResource resource) { close_socket_description(resource, 0); }
static void close_guest_socket_explicit(GuestFdResource resource) { close_socket_description(resource, 1); }

int guest_socket_close_fd(GuestFdTable *table, int fd) {
    const GuestFdResource *resource = guest_fd_get(table, fd);
    if (!resource || !guest_socket_resource(*resource)) return guest_fd_close(table, fd);
    return guest_fd_close_with(table, fd, close_guest_socket_explicit);
}

static const KernelFileOps socket_file_ops;

static unsigned socket_flags(const SocketObject *socket) {
    return socket->status ? atomic_load(&socket->status->flags) : socket->flags;
}

static void socket_nonblock(SocketObject *socket, unsigned nonblock) {
    unsigned flags = (socket_flags(socket) & ~GUEST_EVENT_NONBLOCK) | nonblock;
    if (socket->status) atomic_store(&socket->status->flags, flags);
    else socket->flags = flags;
}

int guest_socket_fcntl(GuestFdResource resource, unsigned command, uint64_t value) {
    SocketObject *socket = resource.metadata;
    if (command == 3) return 2 | (socket_flags(socket) & GUEST_EVENT_NONBLOCK);
    if (command != 4) return -22;
    socket_nonblock(socket, (unsigned)(value & GUEST_EVENT_NONBLOCK));
    return 0;
}

static int read_value(const GuestSockets *sockets, uint64_t address, void *value, size_t size) {
    if (guest_memory_prefix(sockets->memory, (GuestAddress){address}, size, GUEST_READ) != size) return -14;
    if (size) memcpy(value, guest_memory_data(sockets->memory, address), size);
    return 0;
}

static int writable(const GuestSockets *sockets, uint64_t address, size_t size) {
    return guest_memory_prefix(sockets->memory, (GuestAddress){address}, size, GUEST_WRITE) == size;
}

static int read_address(const GuestSockets *sockets, uint64_t address, uint32_t length,
                        struct sockaddr_storage *native, SocketLength *size) {
    unsigned char bytes[LINUX_INET6_BYTES];
    uint16_t family;
    if (length < sizeof(family) || length > sizeof(*native)) return -22;
    int error = read_value(sockets, address, &family, sizeof(family));
    if (error) return error;
    unsigned needed = family == LINUX_AF_INET ? LINUX_INET_BYTES : LINUX_INET6_BYTES;
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -97;
    if (length < needed) return -22;
    error = read_value(sockets, address, bytes, needed);
    if (error) return error;
    memset(native, 0, sizeof(*native));
    if (family == LINUX_AF_INET) {
        struct sockaddr_in *out = (void *)native;
        out->sin_family = AF_INET;
#ifdef __APPLE__
        out->sin_len = sizeof(*out);
#endif
        memcpy(&out->sin_port, bytes + 2, 2);
        memcpy(&out->sin_addr, bytes + 4, 4);
        *size = sizeof(*out);
    } else {
        struct sockaddr_in6 *out = (void *)native;
        out->sin6_family = AF_INET6;
#ifdef __APPLE__
        out->sin6_len = sizeof(*out);
#endif
        memcpy(&out->sin6_port, bytes + 2, 2);
        memcpy(&out->sin6_flowinfo, bytes + 4, 4);
        memcpy(&out->sin6_addr, bytes + 8, 16);
        memcpy(&out->sin6_scope_id, bytes + 24, 4);
        *size = sizeof(*out);
    }
    return 0;
}

static int output_capacity(const GuestSockets *sockets, uint64_t length, uint32_t limit, uint32_t *capacity) {
    if (read_value(sockets, length, capacity, sizeof(*capacity))) return -14;
    if (*capacity > INT32_MAX) return -22;
    if (*capacity > limit) *capacity = limit;
    if (!writable(sockets, length, sizeof(*capacity))) return -14;
    return 0;
}

static int write_output(const GuestSockets *sockets, uint64_t buffer, uint64_t length, uint32_t capacity,
                        const void *bytes, uint32_t size) {
    uint32_t count = capacity < size ? capacity : size;
    if (!writable(sockets, length, sizeof(size)) || !writable(sockets, buffer, count)) return -14;
    if (count) memcpy(guest_memory_data(sockets->memory, buffer), bytes, count);
    memcpy(guest_memory_data(sockets->memory, length), &size, sizeof(size));
    return 0;
}

int guest_socket_identity_option(const GuestSockets *sockets, const uint64_t args[6], int reading,
                                 int32_t family, int32_t protocol) {
    if (!reading) {
        int32_t value;
        if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
        int error = read_value(sockets, args[3], &value, sizeof(value));
        return error ? error : -LINUX_ENOPROTOOPT;
    }
    int32_t value = (uint32_t)args[2] == LINUX_SO_DOMAIN ? family : protocol;
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
    // getsockopt writes the number of bytes copied, including a truncated or zero-length value.
    return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
}

int guest_socket_linger_read(const GuestSockets *sockets, const uint64_t args[6], KernelSocketLinger *linger) {
    if ((int32_t)args[4] < (int32_t)sizeof(*linger)) return -LINUX_EINVAL;
    return read_value(sockets, args[3], linger, sizeof(*linger));
}

int guest_socket_linger_write(const GuestSockets *sockets, const uint64_t args[6], KernelSocketLinger linger) {
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(linger), &capacity);
    return error ? error : write_output(sockets, args[3], args[4], capacity, &linger, capacity);
}

static int write_address(const GuestSockets *sockets, uint64_t buffer, uint64_t length, uint32_t capacity,
                         const struct sockaddr_storage *native, const char *local_name) {
#ifndef _WIN32
    if (native->ss_family == AF_UNIX) {
        const struct sockaddr_un *in = (const void *)native;
        char translated[GUEST_UNIX_PATH] = {0};
        if ((!local_name || !*local_name) && in->sun_path[0] &&
            memchr(in->sun_path, 0, sizeof(in->sun_path)) && sockets->local_path)
            sockets->local_path(GUEST_LOCAL_NAME, -1, in->sun_path, translated);
        const char *name = local_name && *local_name ? local_name : translated;
        unsigned char bytes[2 + GUEST_UNIX_PATH + 1] = {LINUX_AF_UNIX, 0};
        if (name[0] == '@') {
            size_t n = strlen(name + 1);
            if (n >= GUEST_UNIX_PATH) n = GUEST_UNIX_PATH - 1;
            bytes[2] = 0;
            memcpy(bytes + 3, name + 1, n);
            return write_output(sockets, buffer, length, capacity, bytes, (uint32_t)(3 + n));
        }
        size_t size = *name ? strlen(name) + 1 : 0;
        memcpy(bytes + 2, name, size);
        return write_output(sockets, buffer, length, capacity, bytes, (uint32_t)(2 + size));
    }
#else
    (void)local_name;
#endif
    unsigned char bytes[LINUX_INET6_BYTES] = {0};
    uint16_t family;
    uint32_t size;
    if (native->ss_family == AF_INET) {
        const struct sockaddr_in *in = (const void *)native;
        family = LINUX_AF_INET;
        size = LINUX_INET_BYTES;
        memcpy(bytes + 2, &in->sin_port, 2);
        memcpy(bytes + 4, &in->sin_addr, 4);
    } else if (native->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in = (const void *)native;
        family = LINUX_AF_INET6;
        size = LINUX_INET6_BYTES;
        memcpy(bytes + 2, &in->sin6_port, 2);
        memcpy(bytes + 4, &in->sin6_flowinfo, 4);
        memcpy(bytes + 8, &in->sin6_addr, 16);
        memcpy(bytes + 24, &in->sin6_scope_id, 4);
    } else return -97;
    memcpy(bytes, &family, 2);
    return write_output(sockets, buffer, length, capacity, bytes, size);
}

static int configure_handle(NativeSocket handle) {
#ifdef _WIN32
    u_long mode = 1;
    if (ioctlsocket(handle, (long)FIONBIO, &mode)) return -linux_error(net_error());
    if (!SetHandleInformation((HANDLE)handle, HANDLE_FLAG_INHERIT, 0)) return -5;
#else
    if (fcntl(handle, F_SETFD, FD_CLOEXEC) || fcntl(handle, F_SETFL, O_NONBLOCK)) return -linux_error(net_error());
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled))) return -linux_error(net_error());
#endif
#endif
    return 0;
}

// The process handoff names the shared description. Its mutable guest state remains in the
// instance, and the host transfers the native socket separately.
typedef struct {
    KernelObjectId description;
    uint64_t inode;
    unsigned family, type;
} SocketHandoffState;

static unsigned socket_ready_kind(const SocketObject *socket) {
    if (socket->type == LINUX_DGRAM) return KERNEL_HOST_READY_DATAGRAM;
    return socket->state->listening ? KERNEL_HOST_READY_LISTENER : KERNEL_HOST_READY_STREAM;
}

static int socket_is_tcp(const SocketObject *socket) {
    return socket->type == LINUX_STREAM && (socket->family == LINUX_AF_INET || socket->family == LINUX_AF_INET6);
}

static int socket_is_udp(const SocketObject *socket) {
    return socket->type == LINUX_DGRAM && (socket->family == LINUX_AF_INET || socket->family == LINUX_AF_INET6);
}

static void configure_udp_timestamp(SocketObject *socket) {
    if (socket_is_udp(socket))
        socket->capture_packet_timestamp = !host_socket_set_receive_timestamp((uintptr_t)socket->handle, 1, 1);
}

static int apply_tcp_options(const SocketObject *socket, NativeSocket handle) {
    if (!socket_is_tcp(socket)) return 0;
    int error = socket->state->linger.enabled
        ? host_socket_set_linger((uintptr_t)handle, socket->state->linger) : 0;
    if (!error && socket->state->receive_timestamp)
        error = host_socket_set_receive_timestamp((uintptr_t)handle, 1, 0);
    return error;
}

static int inet_protocol(unsigned type) { return type == LINUX_DGRAM ? LINUX_UDP : LINUX_TCP; }

static uint32_t filter_stream_readiness(uintptr_t native, uint32_t ready, void *context);
static int tcp_attach_transport(void *context);
static int tcp_prepare_transport(void *context);

static uint32_t udp_shutdown_ready(const KernelSocketState *state) {
    unsigned closed = atomic_load(&state->udp_shutdown);
    uint32_t ready = closed & KERNEL_UDP_SHUT_READ ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_RDHUP : 0;
    if (closed == (KERNEL_UDP_SHUT_READ | KERNEL_UDP_SHUT_WRITE)) ready |= GUEST_EVENT_HUP;
    return ready;
}

static int udp_latch_error(SocketObject *socket, int error) {
    int empty = 0;
    if (!atomic_compare_exchange_strong(&socket->state->udp_error, &empty, error)) return 0;
    if (socket->watch.point)
        kernel_wake_notify(socket->instance->wake, socket->watch.point, GUEST_EVENT_ERR);
    return 1;
}

static void udp_note_error(SocketObject *socket, int error) {
    if (udp_latch_error(socket, error)) kernel_host_ready_refresh(&socket->readiness);
}

static int udp_take_error(SocketObject *socket) {
    if (!atomic_load(&socket->state->udp_error)) return 0;
    int error = atomic_exchange(&socket->state->udp_error, 0);
    if (error) kernel_host_ready_refresh(&socket->readiness);
    return error;
}

static int udp_io_error(SocketObject *socket) {
    int error = udp_take_error(socket);
#ifdef __APPLE__
    // Darwin can retain a pending UDP error on a send. Use the same consumption rule
    // whether a readiness sampler has moved the error to the description or not.
    if (!error && socket->state->udp_native_connected) {
        int native_error = host_take_socket_error(socket->handle);
        if (native_error > 0) error = native_error;
    }
#endif
    return error;
}

static uint32_t udp_readiness(SocketObject *socket, uintptr_t native, uint32_t ready, int locked) {
#ifdef __APPLE__
    if (ready & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM)) {
        // The relay already holds its source list lock. Try the description lock without
        // waiting because an I/O holder may be refreshing readiness from inside that lock.
        int acquired = !locked && socket->status &&
                       kernel_ptable_try_lock_word(socket->description_objects->processes, &socket->status->lock);
        int take_error = (locked || acquired) && !atomic_load(&socket->state->udp_error);
        int error = host_socket_udp_poll(native, &ready, take_error);
        if (error) udp_latch_error(socket, error);
        if (acquired) socket_state_unlock(socket);
    }
#else
    (void)native;
    (void)locked;
#endif
    return ready | udp_shutdown_ready(socket->state) | (atomic_load(&socket->state->udp_error) ? GUEST_EVENT_ERR : 0);
}

static uint32_t filter_udp_readiness(uintptr_t native, uint32_t ready, void *context) {
    return udp_readiness(context, native, ready, 0);
}

static void socket_watch_ready(SocketObject *socket, unsigned kind) {
    Instance *instance = socket->instance;
    KernelHostReadyFilter filter = socket_is_tcp(socket) ? filter_stream_readiness : NULL;
    if (socket_is_udp(socket)) filter = filter_udp_readiness;
    kernel_host_ready_register(instance, &socket->readiness, socket->description, (uintptr_t)socket->handle,
                               kind, filter, socket_is_udp(socket) ? (void *)socket : (void *)socket->state);
    // Before the relay samples the host socket, it is made the description's current one: the
    // broker's connection once a dial made it, the guarded transport once activated.
    if (socket_is_tcp(socket)) kernel_host_ready_set_prepare(&socket->readiness, tcp_prepare_transport, socket);
    if (socket_is_udp(socket))
        kernel_wake_watch(instance->wake, &socket->watch, &socket->state->changed);
}

static void socket_description_created(void *obj, GuestFileDescription *file) {
    SocketObject *socket = obj;
    socket->file = file;
    if (socket->instance && socket->instance->fetch_socket && socket->instance->description_files &&
        kernel_object_valid(socket->description))
        guest_description_publish(socket->instance->description_files, socket->description.index, file);
}

static int publish_socket_state(SocketObject *socket, Instance *instance) {
    if (socket->status) return 1;
    if (!instance || !instance->objects || !instance->inet_sockets) return 0;
    int error = kernel_description_status_create(instance->objects, socket->flags, 0, &socket->description,
                                                 &socket->status);
    if (error) return error;
    socket->description_objects = instance->objects;
    socket->instance = instance;
    socket->local_state.inode = socket->inode;
    socket->local_state.family = socket->family;
    socket->local_state.type = socket->type;
    kernel_socket_state_init(instance, socket->description, &socket->local_state);
    socket->state = &instance->inet_sockets->records[socket->description.index];
    if (socket->file) socket_description_created(socket, socket->file);
    socket_watch_ready(socket, socket_ready_kind(socket));
    return 1;
}

static int share_socket(SocketObject *socket) {
    socket_state_lock(socket);
    int eligible = socket_handoff_ready(socket);
    socket_state_unlock(socket);
    KernelTask *task = kernel_current;
    return eligible ? publish_socket_state(socket, task && task->process ? task->process->instance : NULL) : 0;
}

int guest_socket_prepare_native_fork(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    if (!socket_is_tcp(socket)) return share_socket(socket);
    KernelTask *task = kernel_current;
    int shared = publish_socket_state(socket, task && task->process ? task->process->instance : NULL);
    if (shared <= 0 || !socket->instance->hold_guarded_handle) return shared;
    socket_state_lock(socket);
    int error = tcp_park_transport(socket);
    socket_state_unlock(socket);
    return error ? error : shared;
}

static int socket_fork_prepare(void *obj, int32_t child, int undo) {
    SocketObject *socket = obj;
    if (!undo) {
#ifndef _WIN32
        // Native fork already inherits the wrapper, including any process-local egress state.
        int shared = socket->status ? 1 : guest_socket_prepare_native_fork((GuestFdResource){.metadata = socket});
#else
        int shared = share_socket(socket);
#endif
        if (shared <= 0) return shared;
    }
    return socket->description_objects ? kernel_object_hold(socket->description_objects, socket->description,
                                                             child, undo) : 0;
}

static int socket_after_fork(void *obj, int in_child) {
    SocketObject *socket = obj;
    if (in_child && socket_is_tcp(socket)) kernel_wq_forked(&socket->tcp_waiters);
    return 0;
}

static int socket_poll_description(void *obj, int create, KernelObjectId *id) {
    SocketObject *socket = obj;
    if (create && !socket->status) {
        int shared = share_socket(socket);
        if (shared <= 0) return shared;
    }
    *id = socket->description;
    return kernel_object_valid(*id);
}

int guest_socket_handoff_put(const GuestFdResource *resource, SnapshotWriter *out, uintptr_t *handle) {
    if (resource->ops != &socket_file_ops) return 0;
    SocketObject *socket = resource->metadata;
    int shared = share_socket(socket);
    if (shared <= 0) return shared;
    SocketHandoffState state = {.description = socket->description, .inode = socket->inode,
                                .family = socket->family, .type = socket->type};
    *handle = (uintptr_t)socket->handle;
    snapshot_put_bytes(out, &state, sizeof(state));
    return 1;
}

static int adopt_socket(const GuestSockets *sockets, Instance *instance, uintptr_t native, SocketHandoffState state,
                        GuestFdResource *out) {
    NativeSocket handle = (NativeSocket)native;
    KernelObjects *objects = instance ? instance->objects : NULL;
    KernelDescriptionStatus *status = kernel_description_status(objects, state.description);
    int error = 0;
    if (!error && (!status || !instance->inet_sockets ||
                   (state.family != LINUX_AF_INET && state.family != LINUX_AF_INET6) ||
                   (state.type != LINUX_STREAM && state.type != LINUX_DGRAM))) error = -LINUX_ESTALE;
    SocketObject *socket = error ? NULL : calloc(1, sizeof(*socket));
    if (!error && !socket) error = -LINUX_ENOMEM;
    if (error) {
        close_socket(handle);
        return error;
    }
    *socket = (SocketObject){.handle = handle, .inode = state.inode, .waits = socket_waits(sockets),
                             .family = state.family, .type = state.type,
                             .instance = instance, .tcp_lifetime = -1,
                             .description_objects = objects, .description = state.description, .status = status,
                             .state = &instance->inet_sockets->records[state.description.index]};
    if (socket_is_tcp(socket)) kernel_wq_init(&socket->tcp_waiters);
    socket_state_lock(socket);
    configure_udp_timestamp(socket);
    unsigned kind = socket_ready_kind(socket);
    socket_state_unlock(socket);
    socket_watch_ready(socket, kind);
    *out = (GuestFdResource){.metadata = socket, .kind = GUEST_FILE_SOCKET, .close = close_guest_socket,
                             .ops = &socket_file_ops};
    return 0;
}

int guest_socket_handoff_get(const GuestSockets *sockets, Instance *instance, uintptr_t native, SnapshotReader *in,
                             GuestFdResource *out) {
    SocketHandoffState state;
    snapshot_get_bytes(in, &state, sizeof(state));
    if (in->error) {
        close_socket((NativeSocket)native);
        return in->error;
    }
    return adopt_socket(sockets, instance, native, state, out);
}

int guest_socket_right_export(const GuestFdResource *resource, KernelObjectId *description) {
    if (resource->ops != &socket_file_ops) return -LINUX_EOPNOTSUPP;
    Instance *instance = kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
    if (!instance || !instance->export_socket) return -LINUX_EOPNOTSUPP;
    SocketObject *socket = resource->metadata;
    int shared = share_socket(socket);
    if (shared <= 0) return shared ? shared : -LINUX_EOPNOTSUPP;

    socket_state_lock(socket);
    int error = 0;
    if (!socket->state->data_pinned) {
        socket->state->pin_attempted = 1;
        error = instance->export_socket(instance, socket->description, (uintptr_t)socket->handle);
        if (!error) socket->state->data_pinned = 1;
    }
    socket_state_unlock(socket);
    if (!error) *description = socket->description;
    return error;
}

static int right_install_adopting(const GuestSockets *sockets, Instance *instance, KernelObjectId description,
                                  unsigned fd_flags);

int guest_socket_right_install(const GuestSockets *sockets, Instance *instance, KernelObjectId description,
                               unsigned fd_flags) {
    if (!instance || !instance->fetch_socket || !instance->description_files) return -LINUX_EOPNOTSUPP;
    guest_description_adopt_lock(instance->description_files);
    int fd = right_install_adopting(sockets, instance, description, fd_flags);
    guest_description_adopt_unlock(instance->description_files);
    return fd;
}

// Under the process's adopt lock (core/fd/fd_table.h): its wrapper of the description, or a new one.
static int right_install_adopting(const GuestSockets *sockets, Instance *instance, KernelObjectId description,
                                  unsigned fd_flags) {
    // The receiver's receipt keeps this generation live while checking its local alias table.
    GuestFileDescription *file = guest_description_find(instance->description_files, description.index);
    if (file) return guest_fd_add_file(sockets->files, file, fd_flags);

    KernelObjects *objects = instance->objects;
    int error = kernel_object_hold(objects, description, objects->processes->self, 0);
    if (error) return error;
    const KernelSocketState *shared = &instance->inet_sockets->records[description.index];
    SocketHandoffState state = {.description = description, .inode = shared->inode,
                                .family = shared->family, .type = shared->type};
    uintptr_t native;
    GuestFdResource resource;
    error = instance->fetch_socket(instance, description, &native);
    if (!error) error = adopt_socket(sockets, instance, native, state, &resource);
    if (error) {
        kernel_object_put(objects, description);
        return error;
    }
    return guest_fd_add(sockets->files, resource, fd_flags);
}

static int wrap_socket(const GuestSockets *sockets, NativeSocket handle, unsigned flags, unsigned family,
                       unsigned type, GuestFdResource *out) {
    int error = configure_handle(handle);
    if (error) { close_socket(handle); return error; }
    SocketObject *object = malloc(sizeof(*object));
    if (!object) { close_socket(handle); return -12; }
    *object = (SocketObject){.handle = handle, .inode = (uint64_t)handle, .waits = socket_waits(sockets), .flags = flags,
                             .family = family, .type = type, .state = &object->local_state, .tcp_lifetime = -1};
    kernel_inet_options_init(&object->local_state.options);
    if (socket_is_tcp(object)) kernel_wq_init(&object->tcp_waiters);
    configure_udp_timestamp(object);
    // Publish UDP egress state before the first send or wait can create a local queue/association.
    if (type == LINUX_DGRAM && egress_handler()) {
        error = share_socket(object);
        if (error < 0) { close_socket(handle); free(object); return error; }
    }
    *out = (GuestFdResource){.metadata = object, .kind = GUEST_FILE_SOCKET, .close = close_guest_socket,
                             .ops = &socket_file_ops};
    return 0;
}

static int install_socket(const GuestSockets *sockets, NativeSocket handle, unsigned flags, unsigned family,
                          unsigned type) {
    GuestFdResource resource;
    int error = wrap_socket(sockets, handle, flags, family, type, &resource);
    return error ? error : guest_fd_add(sockets->files, resource, flags & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

int guest_socket_wrap_native(const GuestSockets *sockets, uintptr_t handle, unsigned flags, GuestFdResource *out) {
#ifndef _WIN32
    int fd = (int)handle;
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    unsigned family = LINUX_AF_UNIX;
    if (getsockname(fd, (struct sockaddr *)&ss, &slen) == 0) {
        if (ss.ss_family == AF_INET) family = LINUX_AF_INET;
        else if (ss.ss_family == AF_INET6) family = LINUX_AF_INET6;
        else family = LINUX_AF_UNIX;
    }
    int stype = SOCK_STREAM;
    socklen_t tlen = sizeof(stype);
    (void)getsockopt(fd, SOL_SOCKET, SO_TYPE, &stype, &tlen);
    unsigned kind = (stype == SOCK_DGRAM) ? LINUX_DGRAM : LINUX_STREAM;
    struct linger linger = {0};
    socklen_t linger_size = sizeof(linger);
#if defined(__APPLE__) && defined(SO_LINGER_SEC)
    (void)getsockopt(fd, SOL_SOCKET, SO_LINGER_SEC, &linger, &linger_size);
#else
    (void)getsockopt(fd, SOL_SOCKET, SO_LINGER, &linger, &linger_size);
#endif
    int error = wrap_socket(sockets, fd, flags, family, kind, out);
    if (!error) {
        SocketObject *socket = out->metadata;
        socket->state->linger = kernel_socket_linger_set((KernelSocketLinger){0},
            (KernelSocketLinger){.enabled = linger.l_onoff, .seconds = linger.l_linger});
    }
    return error;
#else
    (void)sockets; (void)flags; (void)out;
    close_socket((NativeSocket)handle);
    return -95;
#endif
}

int guest_socket_import(const GuestSockets *sockets, uintptr_t handle, unsigned flags) {
    GuestFdResource resource;
    int error = guest_socket_wrap_native(sockets, handle, flags, &resource);
    return error ? error : guest_fd_add(sockets->files, resource, flags & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

// A new host TCP (LINUX_STREAM) or UDP (LINUX_DGRAM) socket of guest family `family`, not yet
// configured (configure_handle). 0 or a negative errno.
static int open_inet_handle(unsigned family, unsigned kind, NativeSocket *out) {
#ifdef _WIN32
    static int winsock_ready;
    if (!winsock_ready) {
        WSADATA data;
        int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error) return -linux_error(error);
        winsock_ready = 1;
    }
#endif
    NativeSocket handle = socket(family == LINUX_AF_INET ? AF_INET : AF_INET6, kind == LINUX_DGRAM ? SOCK_DGRAM : SOCK_STREAM,
                                 kind == LINUX_DGRAM ? IPPROTO_UDP : IPPROTO_TCP);
    if (handle == BAD_SOCKET) return -linux_error(net_error());
    if (family == LINUX_AF_INET6) {
        // Linux AF_INET6 defaults to dual-stack (IPV6_V6ONLY = 0), whereas Windows defaults to 1.
        int v6only = 0;
        (void)setsockopt(handle, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof(v6only));
    }
    *out = handle;
    return 0;
}

static int make_socket(const GuestSockets *sockets, uint32_t family, uint32_t type, uint32_t protocol) {
    if (family == LINUX_AF_NETLINK) {
        unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
        if (kind != LINUX_DGRAM && kind != 3u) return -LINUX_ESOCKTNOSUPPORT; // SOCK_DGRAM or SOCK_RAW
        unsigned of = ((type & GUEST_EVENT_NONBLOCK) ? KOPEN_NONBLOCK : 0) |
                      ((type & GUEST_EVENT_CLOEXEC) ? KOPEN_CLOEXEC : 0);
        return kernel_netlink_create(sockets->files, (int)protocol, of);
    }
#ifndef _WIN32
    if (family == LINUX_AF_UNIX && sockets->local_path) {
        unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
        if (kind != LINUX_STREAM && kind != LINUX_DGRAM && kind != 5u /* SOCK_SEQPACKET */) return -94;
        if (protocol) return -93;
        int native_kind = (kind == LINUX_DGRAM || kind == 5u) ? SOCK_DGRAM : SOCK_STREAM;
        NativeSocket handle = socket(AF_UNIX, native_kind, 0);
        if (handle != BAD_SOCKET && kind == 5u) {
            int sz = 262144;
            (void)setsockopt(handle, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
            (void)setsockopt(handle, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
        }
        return handle == BAD_SOCKET ? -linux_error(net_error()) : install_socket(sockets, handle, type, family, kind == 5u ? LINUX_DGRAM : kind);
    }
#endif
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -97;
    unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
    if (kind != LINUX_DGRAM && kind != LINUX_STREAM) return -94;
    if (protocol && protocol != (uint32_t)inet_protocol(kind)) return -93;
    NativeSocket handle;
    int error = open_inet_handle(family, kind, &handle);
    return error ? error : install_socket(sockets, handle, type, family, kind);
}

#ifndef _WIN32
static int local_path_operation(const GuestSockets *sockets, SocketObject *object, enum GuestLocalOperation op,
                                const char *name, int abstract) {
    KernelFiles *files = sockets->kernel_files;
    if (abstract || !sockets->local_inode || !files)
        return -linux_error(sockets->local_path(op, object->handle, name, NULL));
    int bind = op == GUEST_LOCAL_BIND;
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, name, bind ? KERNEL_PATH_ENTRY : KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    if (path.mount->ops == &kernel_tmpfs_ops) {
        KernelStat status;
        error = kernel_unix_path_node(&path, kernel_files_umask(files), bind, &status);
        if (!error) {
            error = -linux_error(sockets->local_inode(op, object->handle, name, status.dev, status.ino));
            if (error && bind) kernel_unix_path_rollback(&path, &status);
        }
    } else {
        error = -linux_error(sockets->local_path(op, object->handle, name, NULL));
    }
    kernel_path_release(&path);
    return error;
}

static int local_bind_or_connect(const GuestSockets *sockets, SocketObject *object, GuestOperation op,
                                 uint64_t address, uint64_t length) {
    if (length <= 2 || length > 2 + GUEST_UNIX_PATH) return -22;
    unsigned char bytes[2 + GUEST_UNIX_PATH + 1] = {0};
    int error = read_value(sockets, address, bytes, (size_t)length);
    if (error) return error;
    if (bytes[0] != LINUX_AF_UNIX || bytes[1]) return -97;
    char abstract_key[GUEST_UNIX_PATH];
    const char *path = (const char *)bytes + 2;
    int abstract = !*path;
    if (abstract) {
        if (length <= 3) return -95;
        size_t abs_len = (size_t)length - 3;
        if (abs_len >= sizeof(abstract_key) - 1) return -36;
        if (memchr(bytes + 3, 0, abs_len)) return -95;
        abstract_key[0] = '@';
        memcpy(abstract_key + 1, bytes + 3, abs_len);
        abstract_key[1 + abs_len] = '\0';
        path = abstract_key;
    }
    int bind = op == GUEST_BIND;
    error = local_path_operation(sockets, object, bind ? GUEST_LOCAL_BIND : GUEST_LOCAL_CONNECT, path, abstract);
    if (!error && bind) strcpy(object->local_name, path);
    return error;
}
#endif

static int poll_handle(NativeSocket handle, short events, int timeout, short *returned) {
    NativePoll query = {.fd = handle, .events = events};
    *returned = 0;
    if (poll_socket(&query, 1, timeout) < 0) return -linux_error(net_error());
    *returned = query.revents;
    return 0;
}

static short stream_read_interest(void) {
#ifdef POLLRDHUP
    return POLLIN | POLLRDHUP;
#else
    return POLLIN;
#endif
}

static int stream_read_ended(short revents) {
#ifdef POLLRDHUP
    return (revents & (POLLHUP | POLLRDHUP)) != 0;
#else
    return (revents & POLLHUP) != 0;
#endif
}

static int tcp_refusal_active(unsigned refusal) {
    return refusal == KERNEL_TCP_REFUSAL_PENDING || refusal == KERNEL_TCP_REFUSAL_REPORTED;
}

static uint32_t tcp_refusal_ready(const KernelSocketState *state) {
    unsigned refusal = atomic_load(&state->tcp_refusal);
    if (!refusal || atomic_load(&state->listening)) return 0;
    uint32_t flags = GUEST_EVENT_OUT | GUEST_EVENT_HUP;
    if (tcp_refusal_active(refusal)) flags |= GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    if (refusal == KERNEL_TCP_REFUSAL_PENDING || refusal == KERNEL_TCP_REFUSAL_DETACHED_PENDING)
        flags |= GUEST_EVENT_ERR;
    return guest_poll_with_normal(flags);
}

static uint32_t filter_stream_readiness(uintptr_t native, uint32_t ready, void *context) {
    KernelSocketState *state = context;
    if (atomic_load(&state->listening)) return ready;
    // A dial's: nothing until it ends, then a failed connect's (dial_readiness); the host socket in
    // its place is not connected to anything.
    switch (atomic_load(&state->dial.state)) {
    case KERNEL_SOCKET_DIAL_PENDING: return 0;
    case KERNEL_SOCKET_DIAL_FAILED:
        return GUEST_EVENT_OUT | GUEST_EVENT_HUP | (atomic_load(&state->dial.error) ? GUEST_EVENT_ERR : 0);
    default: break;
    }
    uint32_t refusal = tcp_refusal_ready(state);
    if (refusal) return refusal;
    uint8_t terminal = atomic_load(&state->tcp_close);
    if (terminal & KERNEL_TCP_RESET_PENDING) ready |= GUEST_EVENT_ERR | GUEST_EVENT_HUP;
#if defined(_WIN32) || defined(__APPLE__)
    else if (terminal & KERNEL_TCP_RESET_REPORTED) ready &= ~GUEST_EVENT_ERR;
#ifdef __APPLE__
    else if (ready & GUEST_EVENT_HUP) {
        if (host_socket_stream_hangup_error(native)) ready |= GUEST_EVENT_ERR;
        else if (host_socket_stream_close_wait(native)) {
            atomic_fetch_or(&state->tcp_close, KERNEL_TCP_PEER_FIN);
            ready = (ready & ~GUEST_EVENT_HUP) | GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
            // Darwin can suppress POLLOUT when the same poll reports the peer's FIN.
            // Sample the still-open write side separately so TCP backpressure is preserved.
            if (!(ready & (GUEST_EVENT_OUT | GUEST_EVENT_ERR))) {
                short writable;
                if (!poll_handle((NativeSocket)native, POLLOUT, 0, &writable) && (writable & POLLOUT))
                    ready |= GUEST_EVENT_OUT;
            }
        }
    }
#else
    else if ((ready & GUEST_EVENT_HUP) && !(ready & GUEST_EVENT_ERR) &&
             !(terminal & KERNEL_TCP_PEER_FIN) && host_socket_stream_end(native) == 1) {
        atomic_fetch_or(&state->tcp_close, KERNEL_TCP_PEER_FIN);
    }
#endif
#endif
    if (ready & (GUEST_EVENT_RDHUP | GUEST_EVENT_HUP))
        return guest_poll_with_normal(ready | GUEST_EVENT_IN | GUEST_EVENT_RDHUP);
    if (!(ready & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM)) || (ready & GUEST_EVENT_ERR))
        return ready;
    NativeSocket handle = (NativeSocket)native;
    int32_t threshold = atomic_load(&state->receive_low_water);
    if (host_socket_stream_fin(native)) return ready | GUEST_EVENT_RDHUP;
    char byte;
    if (threshold <= 1) {
#ifdef POLLRDHUP
        return ready;
#else
        return recv(handle, &byte, 1, MSG_PEEK) == 0 ? ready | GUEST_EVENT_RDHUP : ready;
#endif
    }
    int64_t queued = host_socket_stream_queued(native);
    if (queued < 0 || queued >= threshold) return ready;
    // Native EOF remains readable even while the last bytes are below the guest threshold.
    if (!queued && recv(handle, &byte, 1, MSG_PEEK) == 0)
        return ready | GUEST_EVENT_RDHUP;
    return ready & ~(GUEST_EVENT_IN | GUEST_EVENT_RDNORM);
}

// A wait in the host may begin: the calling thread has no signal to take already. One that comes
// meanwhile interrupts the host's wait (EINTR).
static int may_wait(void) { return !(kernel_current && kernel_signal_deliverable(kernel_current)); }

int64_t guest_socket_timeout_deadline(KernelTimeval timeout) {
    if (timeout.sec < 0) return 0;
    if (!timeout.sec && !timeout.usec) return -1;
    if (kernel_current) {
        kernel_current->syscall_no_restart = 1;
        kernel_observe_exit(kernel_current, KERNEL_EXIT_STATE); // read as the call returns
    }
    int64_t now = kernel_clock_monotonic_ns();
    int64_t duration, deadline;
    if (__builtin_mul_overflow(timeout.sec, INT64_C(1000000000), &duration) ||
        __builtin_add_overflow(duration, timeout.usec * 1000, &duration) ||
        __builtin_add_overflow(now, duration, &deadline))
        return INT64_MAX;
    return deadline;
}

static int64_t socket_deadline(const SocketObject *socket, int writing, int nonblocking) {
    if (nonblocking || (socket_flags(socket) & GUEST_EVENT_NONBLOCK)) return 0;
    return guest_socket_timeout_deadline(writing ? socket->state->send_timeout : socket->state->receive_timeout);
}

static int wait_socket_events(NativeSocket handle, short events, int64_t deadline, int recheck_ms, short *returned) {
    int delay = recheck_ms;
    if (deadline >= 0) {
        int64_t remaining = deadline - kernel_clock_monotonic_ns();
        if (remaining <= 0) return -LINUX_EAGAIN;
        int64_t milliseconds = remaining / 1000000 + (remaining % 1000000 != 0);
        if (delay < 0 || milliseconds < delay) delay = milliseconds > INT_MAX ? INT_MAX : (int)milliseconds;
#ifdef _WIN32
        // WSAPoll cannot be woken by the guest's thread interrupt event.
        if (delay > 10) delay = 10;
#endif
    }
    if (!may_wait()) return -LINUX_EINTR;
    int error = poll_handle(handle, events, delay, returned);
    if (error) return error;
    if (*returned & POLLNVAL) return -LINUX_EBADF;
    if (!*returned) {
        if (!may_wait()) return -LINUX_EINTR;
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
    }
    return 0;
}

static int wait_socket(NativeSocket handle, int writing, int64_t deadline) {
    short returned;
    do {
        int error = wait_socket_events(handle, writing ? POLLOUT : POLLIN, deadline, -1, &returned);
        if (error) return error;
    } while (!returned);
    return 0;
}

// ---- Egress (core/net/egress.h) -------------------------------------------------------------------
// A TCP connection the instance's handler sends through a SOCKS5 server is made on the socket's own
// host socket: it connects to the server and the handshake runs on it (SocketEgress.socks). Until
// the server has made the connection the socket is neither readable nor writable, and the calls
// that would use it wait as for a connect in progress; after that it is a plain host socket again,
// its data untouched by the kernel. A UDP socket whose datagrams the handler sends through a
// server holds an association: a TCP connection to the server, which lasts as long as the socket,
// and the relay the server names, which proxied datagrams go to and come from with the SOCKS5 UDP
// header in front of them.

enum { EGRESS_NONE, EGRESS_PENDING, EGRESS_READY, EGRESS_FAILED };

typedef struct EgressAnswer {
    struct EgressAnswer *next;
    struct sockaddr_storage from; // the name server the query was sent to
    SocketLength from_size;
    KernelTimespec arrival;
    size_t size;
    unsigned char bytes[];
} EgressAnswer;

enum { DNS_MESSAGE_MAX = KERNEL_DNS_MESSAGE_MAX };

struct SocketEgress {
    int state;      // of the SOCKS5 handshake: EGRESS_*
    int connecting; // the TCP connection to the server is not confirmed yet
    int error;      // FAILED: what the guest is still to learn (SO_ERROR, or its next call), or 0
    KernelTunnel tunnel; // the handshake with the proxy (core/net/tunnel.h)
    NativeSocket control; // UDP: the association's connection to the server; BAD_SOCKET otherwise
    EgressAnswer *answers; // UDP: what KernelEgress.dns_query answered, oldest first
    // TCP to a name server (the stream answer path, below): the kernel's end of the host stream
    // pair whose other end is the socket's host socket, where the replies go; BAD_SOCKET
    // otherwise. `pending` holds what the guest wrote that is not a whole message yet.
    NativeSocket replies;
    uint8_t *pending;
    size_t pending_size;
};

// Whether the host has made the connection of a stream socket whose connect is in progress
// (KernelSocketState.connecting): writable without an error, which every host's poll says once the
// connection is up, its send queue being empty until then. The host's getpeername alone is not
// the answer everywhere: Wine gives the peer of a connection still in progress.
static int native_stream_connected(const SocketObject *socket) {
    short returned;
    if (poll_handle(socket->handle, POLLOUT, 0, &returned) || !(returned & POLLOUT) ||
        (returned & (POLLERR | POLLNVAL)))
        return 0;
    struct sockaddr_storage peer;
    SocketLength length = sizeof(peer);
    return !getpeername(socket->handle, (struct sockaddr *)&peer, &length);
}

static int socket_handoff_ready(const SocketObject *socket) {
    if (socket->family != LINUX_AF_INET && socket->family != LINUX_AF_INET6) return 0;
    if (socket->type == LINUX_STREAM && socket->state->listening) return 1;
    const SocketEgress *egress = socket->egress;
    if (socket->type == LINUX_DGRAM) return !egress || (egress->control == BAD_SOCKET && !egress->answers);
    if (socket->type != LINUX_STREAM) return 0;
    if (egress) return egress->state == EGRESS_READY && egress->replies == BAD_SOCKET;
    // A direct socket goes in any state, as Linux lets it: before bind (its open description then
    // carries a later bind or listen back to the other holders), and with its connection in
    // progress, which the host makes whoever holds it, and whose completion is the description's
    // (KernelSocketState.connecting, connected_stream).
    return 1;
}

static const KernelEgress *egress_handler(void) {
    KernelTask *task = kernel_current;
    return task && task->process && task->process->instance ? task->process->instance->egress : NULL;
}

static SocketEgress *egress_of(SocketObject *socket) {
    if (!socket->egress && (socket->egress = calloc(1, sizeof(*socket->egress))))
        socket->egress->control = socket->egress->replies = BAD_SOCKET;
    return socket->egress;
}

static void egress_free(SocketObject *socket) {
    SocketEgress *egress = socket->egress;
    if (!egress) return;
    if (egress->control != BAD_SOCKET) close_socket(egress->control); // ends the association
    if (egress->replies != BAD_SOCKET) close_socket(egress->replies);
    free(egress->pending);
    while (egress->answers) {
        EgressAnswer *answer = egress->answers;
        egress->answers = answer->next;
        free(answer);
    }
    free(egress);
    socket->egress = NULL;
}

// What the guest is told of a failed proxied connection, once.
static int egress_take_error(SocketEgress *egress) {
    int error = egress->error ? egress->error : LINUX_ECONNREFUSED;
    egress->error = 0;
    return error;
}

// A host address as an endpoint; an IPv4-mapped IPv6 address is the IPv4 address. Family 0 for
// any other.
static void endpoint_of(const struct sockaddr_storage *native, KernelNetEndpoint *out) {
    static const uint8_t mapped[12] = {[10] = 0xff, [11] = 0xff};
    out->family = 0;
    out->name[0] = 0;
    if (native->ss_family == AF_INET) {
        const struct sockaddr_in *in = (const void *)native;
        out->family = KERNEL_NET_INET;
        out->port = ntohs(in->sin_port);
        memcpy(out->address, &in->sin_addr, 4);
    } else if (native->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in = (const void *)native;
        const uint8_t *address = (const uint8_t *)&in->sin6_addr;
        out->port = ntohs(in->sin6_port);
        if (!memcmp(address, mapped, sizeof(mapped))) {
            out->family = KERNEL_NET_INET;
            memcpy(out->address, address + 12, 4);
        } else {
            out->family = KERNEL_NET_INET6;
            memcpy(out->address, address, 16);
        }
    }
}

// `endpoint` as a host address for a socket of guest family `family`: an IPv4 address on an
// AF_INET6 socket is IPv4-mapped. EAFNOSUPPORT for one the socket cannot reach: an IPv6 address
// from an AF_INET socket, or a name.
static int native_of(const KernelNetEndpoint *endpoint, unsigned family, struct sockaddr_storage *native,
                     SocketLength *size) {
    memset(native, 0, sizeof(*native));
    if (endpoint->family == KERNEL_NET_INET && family == LINUX_AF_INET) {
        struct sockaddr_in *out = (void *)native;
        out->sin_family = AF_INET;
#ifdef __APPLE__
        out->sin_len = sizeof(*out);
#endif
        out->sin_port = htons(endpoint->port);
        memcpy(&out->sin_addr, endpoint->address, 4);
        *size = sizeof(*out);
        return 0;
    }
    if ((endpoint->family != KERNEL_NET_INET && endpoint->family != KERNEL_NET_INET6) || family != LINUX_AF_INET6)
        return -LINUX_EAFNOSUPPORT;
    struct sockaddr_in6 *out = (void *)native;
    out->sin6_family = AF_INET6;
#ifdef __APPLE__
    out->sin6_len = sizeof(*out);
#endif
    out->sin6_port = htons(endpoint->port);
    uint8_t *address = (uint8_t *)&out->sin6_addr;
    if (endpoint->family == KERNEL_NET_INET) {
        address[10] = address[11] = 0xff;
        memcpy(address + 12, endpoint->address, 4);
    } else {
        memcpy(address, endpoint->address, 16);
    }
    *size = sizeof(*out);
    return 0;
}

static KernelSocketPeer socket_peer(const struct sockaddr_storage *native, unsigned family, int direct) {
    KernelNetEndpoint endpoint;
    endpoint_of(native, &endpoint);
    KernelSocketPeer peer = {.address = {kernel_net_endpoint_address(&endpoint), endpoint.port},
                             .family = family, .direct = direct};
    if (native->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in = (const void *)native;
        peer.flow = in->sin6_flowinfo;
        peer.scope = in->sin6_scope_id;
    }
    return peer;
}

static void set_routed_peer(SocketObject *socket, const struct sockaddr_storage *native, int direct) {
    socket->state->routed_peer = socket_peer(native, socket->family, direct);
}

static SocketLength socket_peer_native(const KernelSocketPeer *peer, struct sockaddr_storage *native) {
    if (!peer->family) return 0;
    KernelNetEndpoint endpoint = kernel_net_endpoint_at(&peer->address.address, peer->address.port);
    SocketLength size;
    if (native_of(&endpoint, peer->family, native, &size)) return 0;
    if (native->ss_family == AF_INET6) {
        struct sockaddr_in6 *out = (void *)native;
        out->sin6_flowinfo = peer->flow;
        out->sin6_scope_id = peer->scope;
    }
    return size;
}

static int same_endpoint(const KernelNetEndpoint *a, const KernelNetEndpoint *b) {
    return a->family && a->family == b->family && a->port == b->port &&
           !memcmp(a->address, b->address, a->family == KERNEL_NET_INET ? 4 : 16);
}

// What the instance's handler says of traffic to `destination`, which it may rewrite. Without a
// handler, and for a local destination, the traffic goes directly.
static void egress_route(KernelEgressTransport transport, KernelNetEndpoint *destination, KernelEgressRoute *route) {
    const KernelEgress *handler = egress_handler();
    *route = (KernelEgressRoute){.action = KERNEL_EGRESS_DIRECT};
    if (handler && destination->family && !kernel_net_is_local(destination))
        handler->route(handler, transport, destination, route);
}

// Moves the handshake on `handle` along as far as it goes without waiting, and settles the
// socket's state when it ends.
static void handshake_step(SocketEgress *egress, NativeSocket handle) {
    if (egress->state != EGRESS_PENDING) return;
    KernelTunnel *tunnel = &egress->tunnel;
    if (egress->connecting) {
        short returned;
        if (poll_handle(handle, POLLOUT, 0, &returned) || !(returned & (POLLOUT | POLLERR | POLLHUP))) return;
        int error = 0;
        SocketLength length = sizeof(error);
        if (getsockopt(handle, SOL_SOCKET, SO_ERROR, (char *)&error, &length)) error = net_error();
        if (error) kernel_tunnel_fail(tunnel, linux_error(error));
        egress->connecting = 0;
    }
    KernelTunnelWant want;
    while ((want = kernel_tunnel_want(tunnel)) == KERNEL_TUNNEL_WRITE || want == KERNEL_TUNNEL_READ) {
        size_t size;
        int64_t count;
        if (want == KERNEL_TUNNEL_WRITE) {
            const uint8_t *bytes = kernel_tunnel_output(tunnel, &size);
            count = send(handle, (const char *)bytes, (int)size, SEND_FLAGS);
        } else {
            uint8_t *bytes = kernel_tunnel_input(tunnel, &size);
            count = recv(handle, (char *)bytes, (int)size, 0);
        }
        if (count < 0) {
            int error = linux_error(net_error());
            if (error == LINUX_EAGAIN) return;
            if (error != LINUX_EINTR) kernel_tunnel_fail(tunnel, error);
        } else if (want == KERNEL_TUNNEL_WRITE) {
            kernel_tunnel_sent(tunnel, (size_t)count);
        } else {
            kernel_tunnel_received(tunnel, (size_t)count);
        }
    }
    if (want == KERNEL_TUNNEL_DONE) {
        egress->state = EGRESS_READY;
        return;
    }
    egress->state = EGRESS_FAILED;
    egress->error = kernel_tunnel_error(tunnel);
    // A TCP socket is not connected after all: its connection to the server ends.
    if (egress->control == BAD_SOCKET) shutdown(handle, 2 /* SHUT_RDWR, SD_BOTH */);
}

// The host events the handshake waits for.
static short handshake_events(const SocketEgress *egress) {
    return egress->connecting || kernel_tunnel_want(&egress->tunnel) == KERNEL_TUNNEL_WRITE ? POLLOUT : POLLIN;
}

static NativeSocket handshake_handle(const SocketObject *socket) {
    return socket->egress->control != BAD_SOCKET ? socket->egress->control : socket->handle;
}

// Waits until the handshake ends, with the process locks dropped while it sleeps. 0, or -EINTR
// when the calling thread has a signal to take first; the handshake goes on.
static int handshake_wait(const GuestSockets *sockets, SocketObject *socket, int64_t deadline) {
    SocketEgress *egress = socket->egress;
    for (;;) {
        NativeSocket handle = handshake_handle(socket);
        handshake_step(egress, handle);
        if (egress->state != EGRESS_PENDING) return 0;
        short events = handshake_events(egress), returned;
        socket_before_wait(sockets, socket);
        int error = wait_socket_events(handle, events, deadline, -1, &returned);
        socket_after_wait(sockets, socket);
        if (error) return error;
        if (socket->egress != egress) return -LINUX_EINTR; // another thread started over
    }
}

// Connects `handle` (of guest family `family`) to the server of `proxy`, and starts the handshake
// for `command` there. 0, or the negative errno the connection failed with at once.
static int handshake_start(SocketEgress *egress, NativeSocket handle, unsigned family, const KernelEgressProxy *proxy,
                           KernelSocks5Command command, const KernelNetEndpoint *destination) {
    struct sockaddr_storage server;
    SocketLength size;
    int error = native_of(&proxy->server, family, &server, &size);
    if (error) return error;
    kernel_tunnel_start(&egress->tunnel, proxy, command, destination);
    egress->state = EGRESS_PENDING;
    egress->connecting = 0;
    egress->error = 0;
    if (connect(handle, (const struct sockaddr *)&server, size)) {
        error = linux_error(net_error());
        if (error != LINUX_EAGAIN && error != LINUX_EINPROGRESS) {
            egress->state = EGRESS_FAILED;
            return -error;
        }
        egress->connecting = 1;
    }
    return 0;
}

// A new host socket for `socket`, after a proxied connection failed on the old one: a host socket
// that connected once cannot connect again.
static int renew_handle(SocketObject *socket) {
    NativeSocket handle;
    int error = open_inet_handle(socket->family, socket->type, &handle);
    if (error) return error;
    if ((error = configure_handle(handle)) || (error = apply_tcp_options(socket, handle))) {
        close_socket(handle);
        return error;
    }
    kernel_host_ready_replace(&socket->readiness, (uintptr_t)handle);
    host_socket_close((uintptr_t)socket->handle);
    socket->handle = handle;
    socket->state->connecting = 0;
    socket->state->connected_stream = 0;
    atomic_store(&socket->state->tcp_close, 0);
    return 0;
}

// What connect_routed and connect_dialed return besides a call's result: the host socket is to
// connect to the address itself; or the broker does not dial (it has no proxy of its own), so this
// process makes the handshake (connect_proxied).
enum { CONNECT_DIRECTLY = 1, CONNECT_IN_PROCESS = 2 };

// ---- Dials by the broker ----------------------------------------------------------------------------
// A TCP connection through the proxy is the description's (KernelSocketDial, core/net/dialer.h):
// where the instance has a broker, the broker makes it, whichever process holds the description and
// whether or not a call waits, and the description goes to other processes in any state. Each
// holder takes the connection in place of its host socket once it is made; from then on the
// socket is a plain host socket. Until then it is neither readable nor writable, and its waiters
// sleep on the description's wake point, which the broker notifies.

static unsigned dial_state(const SocketObject *socket) {
    return socket_is_tcp(socket) ? atomic_load(&socket->state->dial.state) : KERNEL_SOCKET_DIAL_NONE;
}

// What a failed dial ended with, once (Linux's sk_err): 0 when the guest learned it already.
static int dial_take_error(SocketObject *socket) { return atomic_exchange(&socket->state->dial.error, 0); }

// Watches the description's wake point (KernelSocketState.changed) in this process.
static void dial_watch(SocketObject *socket) {
    if (!socket->watch.point) kernel_wake_watch(socket->instance->wake, &socket->watch, &socket->state->changed);
}

// A copy of the connection a dial made, from the broker: the description's socket, or its hold.
static int dial_fetch(Instance *instance, KernelObjectId description, const KernelSocketDial *dial, int release,
                      uintptr_t *native) {
    int64_t hold = atomic_load(&dial->hold);
    if (!hold) return instance->fetch_socket ? instance->fetch_socket(instance, description, native) : -LINUX_ENOSYS;
    int64_t out;
    int error = instance->fetch_handle(instance, hold, release, &out);
    if (!error) *native = (uintptr_t)out;
    return error;
}

// Whether `instance` can have the broker dial: it asks, and fetches what the broker made.
static int dial_available(const Instance *instance) {
    return instance && instance->dial && instance->wake && (instance->fetch_socket || instance->fetch_handle);
}

// The connection the broker made, in place of this process's host socket: once per dial. 1 when
// it was taken now, 0 when there was nothing to take, or a negative errno. The readiness relay
// calls it too, before it samples (tcp_prepare_transport), with its own lock held (`relay_locked`).
static int dial_replace(SocketObject *socket, int relay_locked) {
    uint32_t serial = atomic_load(&socket->state->dial.serial);
    if (dial_state(socket) != KERNEL_SOCKET_DIAL_READY || atomic_load(&socket->dial_taken) == serial) return 0;
    uintptr_t native;
    int error = dial_fetch(socket->instance, socket->description, &socket->state->dial, 0, &native);
    if (!error) error = replace_handle_in(socket, (NativeSocket)native, relay_locked);
    if (error) return error;
    atomic_store(&socket->dial_taken, serial);
    return 1;
}

// dial_replace for a system call: the relay then samples the new host socket.
static int dial_take(SocketObject *socket) {
    int taken = dial_replace(socket, 0);
    if (taken > 0) kernel_host_ready_refresh(&socket->readiness);
    return taken < 0 ? taken : 0;
}

// Waits until the dial of `state` ends, on `watch` (watching its wake point), with the process locks
// dropped as `socket`'s calls drop them. 0, -EAGAIN at `deadline`, or -EINTR for a signal the
// thread must take first (the dial goes on).
static int dial_wait_on(const GuestSockets *sockets, SocketObject *socket, Instance *instance, KernelWakeWatch *watch,
                        KernelSocketState *state, int64_t deadline) {
    _Atomic uint8_t *dialing = &state->dial.state; // a TCP connection's or a UDP association's
    while (atomic_load(dialing) == KERNEL_SOCKET_DIAL_PENDING) {
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
        if (!may_wait()) return -LINUX_EINTR;
        KernelThreadBlocker blocker;
        kernel_blocker_init(&blocker);
        KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_OUT};
        kernel_wq_add(&watch->queue, &waiter);
        kernel_wake_arm(instance->wake, watch->point);
        if (atomic_load(dialing) == KERNEL_SOCKET_DIAL_PENDING) {
            socket_before_wait(sockets, socket);
            kernel_blocker_wait_interruptible(&blocker, deadline);
            socket_after_wait(sockets, socket);
        }
        kernel_wq_remove(&watch->queue, &waiter);
        kernel_blocker_destroy(&blocker);
    }
    return 0;
}

// dial_wait_on for the socket's own dial.
static int dial_wait(const GuestSockets *sockets, SocketObject *socket, int64_t deadline) {
    dial_watch(socket);
    return dial_wait_on(sockets, socket, socket->instance, &socket->watch, socket->state, deadline);
}

// ---- Kernel sockets ---------------------------------------------------------------------------------
// A TCP connection of the kernel's own through the proxy (a DNS query that goes on over TCP), as
// Linux's in-kernel users have theirs (sock_create_kern): an open description that no guest
// descriptor names, which the broker connects as it connects a guest's, and which this process
// uses and lets go of. On behalf of `socket`, whose call it is (its waits drop the process locks as
// that call's do).

// The connected host socket in *handle (the caller closes it), or a negative errno; CONNECT_IN_PROCESS
// when there is no broker that dials.
static int kernel_dial(const GuestSockets *sockets, SocketObject *socket, unsigned family,
                       const KernelNetEndpoint *destination, NativeSocket *handle) {
    KernelTask *task = kernel_current;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    if (!dial_available(instance) || !instance->inet_sockets) return CONNECT_IN_PROCESS;
    KernelObjectId id;
    KernelDescriptionStatus *status;
    int error = kernel_description_status_create(instance->objects, 0, 0, &id, &status);
    if (error) return error;
    KernelSocketState initial = {.family = family, .type = LINUX_STREAM,
                                 .dial = {.serial = 1, .state = KERNEL_SOCKET_DIAL_PENDING}};
    kernel_socket_state_init(instance, id, &initial);
    KernelSocketState *state = &instance->inet_sockets->records[id.index];
    KernelWakeWatch watch = {0};
    kernel_wake_watch(instance->wake, &watch, &state->changed);
    error = instance->dial(instance, id, 1, KERNEL_SOCKS5_CONNECT, family, destination);
    if (!error) error = dial_wait_on(sockets, socket, instance, &watch, state, -1);
    if (!error && atomic_load(&state->dial.state) != KERNEL_SOCKET_DIAL_READY) {
        int failed = atomic_load(&state->dial.error);
        error = -(failed ? failed : LINUX_ECONNREFUSED);
    }
    uintptr_t native;
    if (!error && !(error = dial_fetch(instance, id, &state->dial, 1, &native))) {
        *handle = (NativeSocket)native;
        if ((error = configure_handle(*handle))) close_socket(*handle);
    }
    kernel_wake_unwatch(instance->wake, &watch);
    kernel_object_put(instance->objects, id); // the broker lets its connection go with it
    if (instance->reap_sockets) instance->reap_sockets(instance);
    return error == -LINUX_ENOSYS ? CONNECT_IN_PROCESS : error;
}

// Where a dial that the guest's connect waits for stands, as connect reports it: 0 once made (the
// connection taken), EINPROGRESS while it goes on, or the error it failed with.
static int dial_settle(SocketObject *socket) {
    switch (dial_state(socket)) {
    case KERNEL_SOCKET_DIAL_PENDING: return -LINUX_EINPROGRESS;
    case KERNEL_SOCKET_DIAL_READY: {
        int error = dial_take(socket);
        if (error) return error;
        socket->state->connecting = 0;
        socket->state->connected_stream = 1;
        return 0;
    }
    default: {
        socket->state->connecting = 0;
        int error = dial_take_error(socket);
        return -(error ? error : LINUX_ECONNREFUSED);
    }
    }
}

// connect of a TCP socket that the broker connects through the proxy (Instance.dial). As connect
// waits for a connection: a nonblocking socket returns EINPROGRESS, and is writable (SO_ERROR set)
// when the dial has ended.
static int connect_dialed(const GuestSockets *sockets, SocketObject *socket, const struct sockaddr_storage *address,
                          const KernelNetEndpoint *destination) {
    KernelTask *task = kernel_current;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    int shared = publish_socket_state(socket, instance);
    if (shared <= 0) return shared ? shared : -LINUX_ENETUNREACH;
    KernelSocketDial *dial = &socket->state->dial;
    uint32_t serial = atomic_load(&dial->serial) + 1;
    atomic_store(&dial->error, 0);
    atomic_store(&dial->serial, serial);
    atomic_store(&dial->state, KERNEL_SOCKET_DIAL_PENDING);
    socket->state->pin_attempted = 1; // the broker keeps what it makes: the last holder has it reaped
    socket->state->connecting = 1;
    socket->state->connected_stream = 0;
    set_routed_peer(socket, address, 0);
    dial_watch(socket);
    int error = instance->dial(instance, socket->description, serial, KERNEL_SOCKS5_CONNECT, socket->family, destination);
    if (error) {
        atomic_store(&dial->state, KERNEL_SOCKET_DIAL_NONE);
        socket->state->connecting = 0;
        return error == -LINUX_ENOSYS ? CONNECT_IN_PROCESS : error;
    }
    int64_t deadline = socket_deadline(socket, 1, 0);
    if (deadline && (error = dial_wait(sockets, socket, deadline)))
        return error == -LINUX_EAGAIN ? -LINUX_EINPROGRESS : error;
    // A nonblocking connect has only sent its SYN when Linux's returns: EINPROGRESS, even where the
    // broker's dial has failed already (its thread may answer first), the failure left for SO_ERROR
    // and EPOLLERR as when it comes later.
    if (!deadline && dial_state(socket) == KERNEL_SOCKET_DIAL_FAILED) return -LINUX_EINPROGRESS;
    return dial_settle(socket);
}

// connect of a TCP socket whose destination the handler sends through `proxy`. Waits for the
// handshake as connect waits for a connection: a nonblocking socket returns EINPROGRESS, and is
// writable (with SO_ERROR set) when the server has answered.
static int connect_proxied(const GuestSockets *sockets, SocketObject *socket, const struct sockaddr_storage *address,
                           const KernelNetEndpoint *destination, const KernelEgressProxy *proxy) {
    SocketEgress *egress = egress_of(socket);
    if (!egress) return -LINUX_ENOMEM;
    set_routed_peer(socket, address, 0);
    int error = handshake_start(egress, socket->handle, socket->family, proxy, KERNEL_SOCKS5_CONNECT, destination);
    if (error) return error;
    socket->state->connecting = 1;
    int64_t deadline = socket_deadline(socket, 1, 0);
    if (!deadline) handshake_step(egress, socket->handle);
    else if ((error = handshake_wait(sockets, socket, deadline))) return error == -LINUX_EAGAIN ? -LINUX_EINPROGRESS : error;
    if (egress->state == EGRESS_READY) return 0;
    if (egress->state == EGRESS_PENDING) return -LINUX_EINPROGRESS;
    socket->state->connecting = 0;
    return -egress_take_error(egress);
}

// Whether the data of a stream socket may flow: 0 when it is not proxied or its proxied
// connection is made. Otherwise what the call fails with: EAGAIN while the handshake goes on and
// the call may not wait for it, the error the connection failed with (once), then ENOTCONN, or
// EPIPE for a write.
static int stream_ready(const GuestSockets *sockets, SocketObject *socket, int64_t deadline, int writing) {
    unsigned dial = dial_state(socket);
    if (dial == KERNEL_SOCKET_DIAL_PENDING) {
        int error = deadline ? dial_wait(sockets, socket, deadline) : -LINUX_EAGAIN;
        if (error) return error;
        dial = dial_state(socket);
    }
    if (dial == KERNEL_SOCKET_DIAL_READY) return dial_take(socket);
    if (dial == KERNEL_SOCKET_DIAL_FAILED) {
        int error = dial_take_error(socket);
        return -(error ? error : writing ? LINUX_EPIPE : LINUX_ENOTCONN);
    }
    SocketEgress *egress = socket->egress;
    if (!egress || egress->state == EGRESS_READY) return 0;
    if (egress->state == EGRESS_PENDING) {
        int error = 0;
        if (deadline) error = handshake_wait(sockets, socket, deadline);
        else handshake_step(egress, socket->handle);
        if (error) return error;
        if (egress->state == EGRESS_PENDING) return -LINUX_EAGAIN;
        if (egress->state == EGRESS_READY) return 0;
    }
    if (egress->error) return -egress_take_error(egress);
    return writing ? -LINUX_EPIPE : -LINUX_ENOTCONN;
}

// Binds a UDP socket that has no address yet to the wildcard one: a relay sends to the address
// datagrams come from, which must exist before the first one goes out.
static int bind_any(SocketObject *socket) {
    struct sockaddr_storage local;
    int family = socket->family == LINUX_AF_INET ? AF_INET : AF_INET6;
    KernelNetEndpoint endpoint;
    int length = host_socket_udp_local((uintptr_t)socket->handle, family, &local, sizeof(local));
    if (length < 0) return length;
    endpoint_of(&local, &endpoint);
    if (endpoint.port) return 0;
    endpoint = (KernelNetEndpoint){.family = socket->family == LINUX_AF_INET ? KERNEL_NET_INET : KERNEL_NET_INET6};
    SocketLength size;
    int error = native_of(&endpoint, socket->family, &local, &size);
    if (!error && bind(socket->handle, (const struct sockaddr *)&local, size)) error = -linux_error(net_error());
    return error;
}

// The association of a UDP socket with the server of `proxy`, made now when it has none. Waits
// for the handshake with the process locks dropped, also for a nonblocking socket: its first
// proxied datagram goes out once the association is there. 0 or a negative errno.
enum { UDP_RECHECK_MS = 5 };

// Wait for the host queue and guest-side changes together. The current I/O holds a reference to
// the file. Install the waiter under the description lock so shutdown cannot pass it unseen.
static int wait_packet_events(const GuestSockets *sockets, SocketObject *socket, int writing, int64_t deadline) {
    int udp = socket_is_udp(socket);
    if (udp && !socket->status && share_socket(socket) > 0) socket_state_lock(socket);
    KernelWakeWatch *watch = &socket->watch;
    if (!watch->point) {
        NativeSocket handle = socket->handle;
        short returned;
        socket_before_wait(sockets, socket);
        int error = wait_socket_events(handle, writing ? POLLOUT : POLLIN, deadline, udp ? UDP_RECHECK_MS : -1,
                                       &returned);
        socket_after_wait(sockets, socket);
        return error;
    }
    if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
    if (!may_wait()) return -LINUX_EINTR;
    uint32_t interest = writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = interest};
    kernel_wq_add(&watch->queue, &waiter);
    kernel_wake_arm(socket->instance->wake, watch->point);
    // A different socket can enqueue between the empty read and arming this waiter.
    if (writing || !kernel_udp_pending(socket->instance, socket->description)) {
        socket_before_wait(sockets, socket);
        host_socket_wait((GuestFdResource){.kind = GUEST_FILE_SOCKET, .metadata = socket}, interest, &blocker, deadline);
        socket_after_wait(sockets, socket);
    }
    kernel_wq_remove(&watch->queue, &waiter);
    kernel_blocker_destroy(&blocker);
    return may_wait() ? 0 : -LINUX_EINTR;
}

static int wait_for_association(const GuestSockets *sockets, SocketObject *socket, int64_t deadline) {
    int64_t pause = UDP_RECHECK_MS * INT64_C(1000000);
    if (deadline >= 0) {
        int64_t remaining = deadline - kernel_clock_monotonic_ns();
        if (remaining <= 0) return -LINUX_EAGAIN;
        if (remaining < pause) pause = remaining;
    }
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    socket_before_wait(sockets, socket);
    kernel_blocker_wait_interruptible(&blocker, kernel_clock_monotonic_ns() + pause);
    socket_after_wait(sockets, socket);
    kernel_blocker_destroy(&blocker);
    return may_wait() ? 0 : -LINUX_EINTR;
}

static int negotiate_udp(const GuestSockets *sockets, SocketObject *socket, SocketEgress *link, NativeSocket control,
                         unsigned family, const KernelEgressProxy *proxy, KernelSocketPeer *peer, int64_t deadline) {
    static const KernelNetEndpoint unknown = {.family = KERNEL_NET_INET};
    int error = handshake_start(link, control, family, proxy, KERNEL_SOCKS5_UDP_ASSOCIATE, &unknown);
    if (error) return error;
    for (;;) {
        handshake_step(link, control);
        if (link->state == EGRESS_READY) break;
        if (link->state == EGRESS_FAILED) return -egress_take_error(link);
        short returned;
        socket_before_wait(sockets, socket);
        error = wait_socket_events(control, handshake_events(link), deadline, -1, &returned);
        socket_after_wait(sockets, socket);
        if (error) return error;
    }

    // An unspecified relay address means the server's own address.
    static const uint8_t unspecified[16];
    KernelNetEndpoint relay = *kernel_tunnel_bound(&link->tunnel);
    if (relay.family != KERNEL_NET_NAME &&
        !memcmp(relay.address, unspecified, relay.family == KERNEL_NET_INET ? 4 : 16)) {
        uint16_t port = relay.port;
        relay = proxy->server;
        relay.port = port;
    }
    struct sockaddr_storage native;
    SocketLength length;
    if ((error = native_of(&relay, socket->family, &native, &length))) return error;
    if ((error = bind_any(socket))) return error;
    *peer = socket_peer(&native, socket->family, 0);
    return 0;
}

// A UDP association that the broker makes (Instance.dial, UDP_ASSOCIATE): its connection to the
// server is the description's control socket at the broker, which lasts as long as the
// description, and the relay is in the description's state. Made synchronously, as before: the
// call waits. Sets *relay; CONNECT_IN_PROCESS when the broker does not dial.
static int associate_dialed(const GuestSockets *sockets, SocketObject *socket, Instance *instance, int64_t deadline,
                            KernelSocketPeer *relay) {
    KernelSocketDial *dial = &socket->state->dial;
    uint32_t serial = atomic_load(&dial->serial) + 1;
    atomic_store(&dial->error, 0);
    atomic_store(&dial->serial, serial);
    atomic_store(&dial->state, KERNEL_SOCKET_DIAL_PENDING);
    socket->state->pin_attempted = 1;
    static const KernelNetEndpoint any = {.family = KERNEL_NET_INET};
    int error = instance->dial(instance, socket->description, serial, KERNEL_SOCKS5_UDP_ASSOCIATE, socket->family, &any);
    if (error) {
        atomic_store(&dial->state, KERNEL_SOCKET_DIAL_NONE);
        return error == -LINUX_ENOSYS ? CONNECT_IN_PROCESS : error;
    }
    if ((error = dial_wait(sockets, socket, deadline))) return error;
    if (atomic_load(&dial->state) != KERNEL_SOCKET_DIAL_READY) {
        error = dial_take_error(socket);
        return -(error ? error : LINUX_ECONNREFUSED);
    }
    KernelNetEndpoint endpoint = kernel_net_endpoint_at(&dial->relay.address, dial->relay.port);
    struct sockaddr_storage native;
    SocketLength length;
    if ((error = native_of(&endpoint, socket->family, &native, &length))) return error;
    if ((error = bind_any(socket))) return error;
    *relay = socket_peer(&native, socket->family, 0);
    return 0;
}

static int associate(const GuestSockets *sockets, SocketObject *socket, const KernelEgressProxy *proxy, int64_t deadline) {
    Instance *instance = socket->instance;
    KernelSocketState *state = socket->state;
    while (state->association_owner && !atomic_load(&state->association_ready)) {
        if (instance && !kernel_object_held(instance->objects, socket->description, state->association_owner)) break;
        int error = wait_for_association(sockets, socket, deadline);
        if (error) return error;
        state = socket->state;
    }
    if (atomic_load(&state->association_ready)) return 0;
    state->association_owner = instance ? instance->processes->self : 1;

    KernelTask *task = kernel_current;
    Instance *current = task && task->process ? task->process->instance : NULL;
    if (dial_available(current) && publish_socket_state(socket, current) > 0) {
        KernelSocketPeer relay;
        state = socket->state;
        state->association_owner = current->processes->self;
        int error = associate_dialed(sockets, socket, current, deadline, &relay);
        if (error != CONNECT_IN_PROCESS) {
            if (!error) {
                state->relay = relay;
                atomic_store(&state->association_ready, 1);
            }
            state->association_owner = 0;
            return error;
        }
    }

    unsigned family = proxy->server.family == KERNEL_NET_INET ? LINUX_AF_INET : LINUX_AF_INET6;
    NativeSocket control = BAD_SOCKET;
    SocketEgress link = {0};
    KernelSocketPeer relay;
    int error = open_inet_handle(family, LINUX_STREAM, &control);
    if (!error) {
        link.control = control;
        error = configure_handle(control);
        if (!error) error = negotiate_udp(sockets, socket, &link, control, family, proxy, &relay, deadline);
    }
    if (!error && instance && instance->pin_socket) {
        // The broker keeps this transport alive even if the negotiating process exits before
        // another existing holder has performed I/O.
        state->pin_attempted = 1;
        error = instance->pin_socket(instance, socket->description, (uintptr_t)control);
    } else if (!error) {
        SocketEgress *egress = egress_of(socket);
        if (!egress) error = -LINUX_ENOMEM;
        else {
            egress->control = control;
            control = BAD_SOCKET;
        }
    }
    if (control != BAD_SOCKET) close_socket(control);
    if (!error) {
        state->relay = relay;
        atomic_store(&state->association_ready, 1);
    }
    state->association_owner = 0;
    return error;
}

// Send with the process locks dropped. *peer_size 0 sends to the connected peer.
static int64_t send_host_packet(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                                struct sockaddr_storage *peer, SocketLength *peer_size, int mode, int64_t deadline) {
    int64_t result;
    for (;;) {
        int error = socket_is_udp(socket) ? udp_io_error(socket) : 0;
        if (error) return -error;
        if (atomic_load(&socket->state->udp_shutdown) & KERNEL_UDP_SHUT_WRITE) return -LINUX_EPIPE;
        NativeSocket handle = socket->handle;
#ifdef __APPLE__
        // Keep the description locked across a nonblocking native send so the relay cannot
        // move a native error between the error check and the call.
        int unlock = !socket_is_udp(socket);
#else
        int unlock = 1;
#endif
        if (unlock) socket_before_wait(sockets, socket);
        result = host_socket_send_packet((uintptr_t)handle, data, size, mode, *peer_size ? peer : NULL,
                                         (uint32_t)*peer_size);
        if (unlock) socket_after_wait(sockets, socket);
        if (result >= 0) break;
        if (!deadline || result != -LINUX_EAGAIN) break;
        result = wait_packet_events(sockets, socket, 1, deadline);
        if (result) break;
    }
    if (result >= 0) kernel_host_ready_refresh(&socket->readiness);
    return result;
}

// A datagram along `route` to `destination` (an address or a name): through the socket's
// association with the SOCKS5 UDP header in front, or (DIRECT) to the host address *native
// (*native_size 0: the host socket's connected peer); a refused one fails.
static int64_t send_along(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                          const KernelEgressRoute *route, const KernelNetEndpoint *destination,
                          struct sockaddr_storage *native, SocketLength *native_size, int mode, int64_t deadline) {
    if (route->action == KERNEL_EGRESS_REFUSE) return -route->error;
    if (route->action == KERNEL_EGRESS_DIRECT)
        return send_host_packet(sockets, socket, data, size, native, native_size, mode, deadline);
    // First-use association has always finished before a nonblocking datagram can be sent.
    int64_t setup_deadline = deadline ? deadline : guest_socket_timeout_deadline(socket->state->send_timeout);
    int error = associate(sockets, socket, route->proxy, setup_deadline);
    if (error) return error;
    unsigned char *packet = kernel_call_alloc(KERNEL_SOCKS5_UDP_HEADER_MAX + size);
    if (!packet) return -LINUX_ENOMEM;
    size_t header = kernel_socks5_udp_header(destination, packet);
    if (size) memcpy(packet + header, data, size);
    struct sockaddr_storage relay;
    SocketLength relay_size = socket_peer_native(&socket->state->relay, &relay);
    int64_t result = send_host_packet(sockets, socket, packet, header + size, &relay, &relay_size, mode, deadline);
    kernel_call_free(packet);
    return result < 0 ? result : (int64_t)size;
}

// ---- DNS ----------------------------------------------------------------------------------------
// Every query the guest sends a name server reaches the instance's DNS hook first
// (KernelEgress.dns_query; the configured handler's strategies are core/net/dns.h). A UDP query's
// reply waits in the socket's queue (EgressAnswer) as from the server the guest asked; a query the
// hook sends to another name server comes back from that one, and the guest receives the reply
// from its own (EgressStandIn). A TCP connection to a name server is answered here as a whole (the
// stream answer path, below). A query sent on over TCP (to a resolver through a proxy that has no
// UDP ASSOCIATE, or for a TCP connection) is a whole exchange, waited for with the locks dropped.

enum { DNS_WAIT_MS = 5000 }; // how long one step of an exchange may take

static KernelTimespec udp_arrival(void) {
    int64_t ns = kernel_clock_realtime_ns();
    KernelTimespec arrival = {.sec = ns / 1000000000, .nsec = ns % 1000000000};
    if (arrival.nsec < 0) {
        --arrival.sec;
        arrival.nsec += 1000000000;
    }
    return arrival;
}

// Queues `reply` for the socket to receive, from `from`.
static int queue_answer(SocketObject *socket, const struct sockaddr_storage *from, SocketLength from_size,
                        const uint8_t *reply, size_t size) {
    KernelTimespec arrival = udp_arrival();
    if (socket->instance) return kernel_udp_dns_enqueue(socket->instance, socket->description,
                                                        socket_peer(from, socket->family, 0), reply, size, arrival);
    SocketEgress *egress = egress_of(socket);
    EgressAnswer *answer = egress ? malloc(sizeof(*answer) + size) : NULL;
    if (!answer) return -LINUX_ENOMEM;
    *answer = (EgressAnswer){.from = *from, .from_size = from_size, .arrival = arrival, .size = size};
    memcpy(answer->bytes, reply, size);
    EgressAnswer **tail = &egress->answers;
    while (*tail) tail = &(*tail)->next;
    *tail = answer;
    return 0;
}

// Records that the socket's queries to `asked` go to `server`, whose replies are then `asked`'s.
static int stand_in(SocketObject *socket, const KernelNetEndpoint *server, const KernelNetEndpoint *asked) {
    if (same_endpoint(server, asked)) return 0;
    if (server->family == KERNEL_NET_NAME || asked->family == KERNEL_NET_NAME) return 0;
    KernelNetSockaddr address = {kernel_net_endpoint_address(server), server->port};
    KernelDnsStandIn *aliases = socket->state->dns_aliases;
    size_t at = 0;
    while (at + 1 < KERNEL_UDP_DNS_ALIASES &&
           (!aliases[at].used || !kernel_net_sockaddr_equal(&aliases[at].server, &address))) ++at;
    memmove(aliases + 1, aliases, at * sizeof(*aliases));
    aliases[0] = (KernelDnsStandIn){.server = address,
                                   .asked = {kernel_net_endpoint_address(asked), asked->port}, .used = 1};
    return 0;
}

// The guest's name server when the DNS hook forwarded its query to this source.
static const KernelNetSockaddr *stood_in(const KernelDnsStandIn *aliases, const KernelNetEndpoint *source) {
    KernelNetSockaddr address = {kernel_net_endpoint_address(source), source->port};
    for (size_t i = 0; i < KERNEL_UDP_DNS_ALIASES; ++i)
        if (aliases[i].used && kernel_net_sockaddr_equal(&aliases[i].server, &address)) return &aliases[i].asked;
    return NULL;
}

// Waits up to DNS_WAIT_MS for `events` on `handle`, with the process locks dropped: 0, ETIMEDOUT,
// or EINTR when the thread has a signal to take.
static int exchange_wait(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle, short events) {
    if (!may_wait()) return -LINUX_EINTR;
    short returned;
    socket_before_wait(sockets, socket);
    int error = poll_handle(handle, events, DNS_WAIT_MS, &returned);
    socket_after_wait(sockets, socket);
    return error ? error : returned ? 0 : -LINUX_ETIMEDOUT;
}

// Sends (writing) or receives exactly `size` bytes on the nonblocking `handle`, waiting as it must.
static int exchange_io(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle, uint8_t *bytes, size_t size, int writing) {
    for (size_t done = 0; done < size;) {
        int64_t count = writing ? send(handle, (const char *)bytes + done, (int)(size - done), SEND_FLAGS)
                                : recv(handle, (char *)bytes + done, (int)(size - done), 0);
        if (count > 0) {
            done += (size_t)count;
            continue;
        }
        int error = count ? linux_error(net_error()) : LINUX_ECONNRESET; // 0: the peer closed
        if (error == LINUX_EINTR) continue;
        if (error != LINUX_EAGAIN) return -error;
        if ((error = exchange_wait(sockets, socket, handle, writing ? POLLOUT : POLLIN))) return error;
    }
    return 0;
}

// Asks `server` over TCP, along `route` (directly, or by a SOCKS5 CONNECT), and waits for its
// reply. Returns the reply's length in `reply`, or a negative errno.
static int64_t dns_exchange(const GuestSockets *sockets, SocketObject *socket,
                            const KernelNetEndpoint *server, const KernelEgressRoute *route,
                            const void *query, size_t size, uint8_t *reply, size_t capacity) {
    if (route->action == KERNEL_EGRESS_REFUSE) return -route->error;
    const KernelNetEndpoint *first = route->action == KERNEL_EGRESS_PROXY ? &route->proxy->server : server;
    unsigned family = first->family == KERNEL_NET_INET ? LINUX_AF_INET : LINUX_AF_INET6;
    NativeSocket handle;
    int64_t error;
    int dialed = route->action == KERNEL_EGRESS_PROXY ? kernel_dial(sockets, socket, family, server, &handle)
                                                      : CONNECT_IN_PROCESS;
    if (dialed != CONNECT_IN_PROCESS) {
        if (dialed) return dialed; // the broker connected it, or could not
        error = 0;
    } else if ((error = open_inet_handle(family, LINUX_STREAM, &handle))) {
        return error;
    } else if (!(error = configure_handle(handle)) && route->action == KERNEL_EGRESS_PROXY) {
        SocketEgress link = {.control = BAD_SOCKET, .replies = BAD_SOCKET};
        error = handshake_start(&link, handle, family, route->proxy, KERNEL_SOCKS5_CONNECT, server);
        while (!error) {
            handshake_step(&link, handle);
            if (link.state != EGRESS_PENDING) {
                if (link.state == EGRESS_FAILED) error = -egress_take_error(&link);
                break;
            }
            error = exchange_wait(sockets, socket, handle, handshake_events(&link));
        }
    } else if (!error) {
        struct sockaddr_storage native;
        SocketLength native_size;
        error = native_of(server, family, &native, &native_size);
        if (!error && connect(handle, (const struct sockaddr *)&native, native_size)) {
            int failure = linux_error(net_error());
            if (failure != LINUX_EAGAIN && failure != LINUX_EINPROGRESS) error = -failure;
            else if (!(error = exchange_wait(sockets, socket, handle, POLLOUT))) {
                int value = 0;
                SocketLength length = sizeof(value);
                if (getsockopt(handle, SOL_SOCKET, SO_ERROR, (char *)&value, &length)) value = net_error();
                if (value) error = -linux_error(value);
            }
        }
    }
    // The query and its length in one write: written apart, the second part waits (Nagle) for the
    // ACK of the first, which the server delays, as it waits for the whole query (40 ms on Linux).
    uint8_t prefix[2] = {(uint8_t)(size >> 8), (uint8_t)size};
    uint8_t *framed = error ? NULL : kernel_call_alloc(2 + size);
    if (!error && !framed) error = -LINUX_ENOMEM;
    if (!error) {
        memcpy(framed, prefix, 2);
        memcpy(framed + 2, query, size);
        error = exchange_io(sockets, socket, handle, framed, 2 + size, 1);
    }
    kernel_call_free(framed);
    if (!error) error = exchange_io(sockets, socket, handle, prefix, sizeof(prefix), 0);
    size_t length = (size_t)prefix[0] << 8 | prefix[1];
    if (!error && length > capacity) error = -LINUX_EMSGSIZE;
    if (!error) error = exchange_io(sockets, socket, handle, reply, length, 0);
    close_socket(handle);
    return error ? error : (int64_t)length;
}

// The reply to a query that went on over TCP (`length`, or the errno of the exchange): SERVFAIL
// when the exchange failed. Returns the reply's length (0: none to give), or EINTR.
static int64_t exchanged(const void *query, size_t size, int64_t length, uint8_t *reply, size_t capacity) {
    if (length == -LINUX_EINTR) return length;
    return length >= 0 ? length : (int64_t)kernel_dns_error(query, size, KERNEL_DNS_SERVFAIL, reply, capacity);
}

// The DNS hook's verdict on `query` (core/net/egress.h), the clock set for its answer cache. When
// an identical exchange of the instance is in flight (CACHE_BUSY), waits for it to settle, with
// the locks dropped, up to DNS_WAIT_MS, asking again each time the instance's DNS wake point rings;
// then goes alone. Returns the verdict, or EINTR when the thread has a signal to take.
static int dns_ask(const GuestSockets *sockets, SocketObject *socket, const KernelEgress *handler,
                   const uint8_t *query, size_t size, KernelEgressDns *dns) {
    const KernelEgressDns asked = *dns;
    dns->now = kernel_clock_monotonic_ns();
    int verdict = handler->dns_query(handler, query, size, dns);
    if (verdict < 0 || dns->cache != KERNEL_EGRESS_DNS_CACHE_BUSY) return verdict;
    KernelTask *task = kernel_current;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    int64_t deadline = dns->now + (int64_t)DNS_WAIT_MS * 1000000;
    if (instance && instance->dns_settled && instance->wake) {
        KernelWakeWatch watch = {0};
        kernel_wake_watch(instance->wake, &watch, instance->dns_settled);
        for (;;) {
            KernelThreadBlocker blocker;
            kernel_blocker_init(&blocker);
            KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN};
            kernel_wq_add(&watch.queue, &waiter);
            kernel_wake_arm(instance->wake, watch.point);
            *dns = asked;
            dns->now = kernel_clock_monotonic_ns();
            dns->retry = 1;
            verdict = handler->dns_query(handler, query, size, dns);
            int waiting = verdict >= 0 && dns->cache == KERNEL_EGRESS_DNS_CACHE_BUSY && dns->now < deadline;
            if (waiting && !may_wait()) verdict = -LINUX_EINTR;
            else if (waiting) {
                socket_before_wait(sockets, socket);
                kernel_blocker_wait_interruptible(&blocker, deadline);
                socket_after_wait(sockets, socket);
            }
            kernel_wq_remove(&watch.queue, &waiter);
            kernel_blocker_destroy(&blocker);
            if (verdict < 0 || !waiting) break;
        }
        kernel_wake_unwatch(instance->wake, &watch);
        if (verdict < 0 || dns->cache != KERNEL_EGRESS_DNS_CACHE_BUSY) return verdict;
    }
    *dns = asked;
    dns->now = kernel_clock_monotonic_ns();
    dns->retry = 1;
    dns->alone = 1;
    return handler->dns_query(handler, query, size, dns);
}

// Tells the DNS hook's answer cache the reply of an exchange (`length`, or the errno it failed
// with), and wakes those of the instance that wait for it.
static void dns_settle(const KernelEgress *handler, const uint8_t *query, size_t size, KernelEgressDns *dns,
                       const uint8_t *reply, int64_t length) {
    if (!handler || !handler->dns_reply) return;
    dns->now = kernel_clock_monotonic_ns();
    if (!handler->dns_reply(handler, query, size, dns, reply, length > 0 ? (size_t)length : 0)) return;
    KernelTask *task = kernel_current;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    if (instance && instance->dns_settled && instance->wake)
        kernel_wake_notify(instance->wake, instance->dns_settled, GUEST_EVENT_IN);
}

// A UDP reply that came from port 53 of `source`, for the DNS hook's answer cache (which keeps it
// only when a query of the instance asked for it). It is copied first: `bytes` may be the guest's.
static void dns_heard(const KernelEgress *handler, const KernelNetEndpoint *source, const void *bytes, size_t size) {
    if (!handler->dns_reply || size > KERNEL_DNS_CACHE_REPLY_MAX || size < KERNEL_DNS_HEADER) return;
    uint8_t copy[KERNEL_DNS_CACHE_REPLY_MAX];
    memcpy(copy, bytes, size);
    KernelEgressDns dns = {.transport = KERNEL_EGRESS_DATAGRAM, .server = *source};
    dns_settle(handler, NULL, 0, &dns, copy, (int64_t)size);
}

// A UDP query to name server `destination` (the host address `to`, as the guest gave it): what the
// DNS hook makes of it. Returns 0 when it is routed as any datagram, else 1 with *result what the
// send returns.
static int dns_datagram(const GuestSockets *sockets, SocketObject *socket, const KernelEgress *handler,
                        const KernelNetEndpoint *destination, const struct sockaddr_storage *to, SocketLength to_size,
                        void *data, size_t size, int mode, int64_t deadline, int64_t *result) {
    uint8_t *reply = kernel_call_alloc(DNS_MESSAGE_MAX);
    if (!reply) {
        *result = -LINUX_ENOMEM;
        return 1;
    }
    KernelEgressDns dns = {.transport = KERNEL_EGRESS_DATAGRAM, .server = *destination, .answer = reply,
                           .capacity = DNS_MESSAGE_MAX};
    int verdict = dns_ask(sockets, socket, handler, data, size, &dns);
    int64_t sent = verdict < 0 ? verdict : (int64_t)size;
    if (verdict == KERNEL_EGRESS_DNS_ANSWER) {
        int error = queue_answer(socket, to, to_size, reply, dns.size);
        if (error) sent = error;
    } else if (verdict == KERNEL_EGRESS_DNS_FORWARD && dns.transport == KERNEL_EGRESS_STREAM) {
        int64_t length = dns_exchange(sockets, socket, &dns.server, &dns.route, data, size, reply, DNS_MESSAGE_MAX);
        dns_settle(handler, data, size, &dns, reply, length);
        length = exchanged(data, size, length, reply, DNS_MESSAGE_MAX);
        KernelDnsQuery query;
        if (length > 0 && !kernel_dns_parse_query(data, size, &query))
            length = (int64_t)kernel_dns_truncate(reply, (size_t)length, query.udp_size);
        if (length > 0) length = queue_answer(socket, to, to_size, reply, (size_t)length);
        if (length < 0) sent = length;
    } else if (verdict == KERNEL_EGRESS_DNS_FORWARD) {
        struct sockaddr_storage native;
        SocketLength native_size = 0;
        int error = dns.route.action == KERNEL_EGRESS_DIRECT ? native_of(&dns.server, socket->family, &native, &native_size)
                                                             : 0;
        if (!error) error = stand_in(socket, &dns.server, destination);
        sent = error ? error : send_along(sockets, socket, data, size, &dns.route, &dns.server, &native, &native_size,
                                          mode, deadline);
    }
    kernel_call_free(reply);
    *result = sent;
    return verdict != KERNEL_EGRESS_DNS_PASS;
}

// A datagram the socket sends to `peer` (*peer_size 0: to its connected peer): the DNS hook sees
// it first, whatever the name server's address; then one to the guest's own addresses goes to the
// instance's socket of that name (the instance's loopback network, below), and any other where the
// instance's handler says.
static int udp_connected(const SocketObject *socket) {
    return socket->state->net.connected || socket->state->routed_peer.family || socket->state->udp_native_connected;
}

static const KernelNetSockaddr *udp_zero_peer(const SocketObject *socket) {
    if (!socket_is_udp(socket)) return NULL;
    const KernelInetNames *names = &socket->state->net;
    const KernelSocketPeer *routed = &socket->state->routed_peer;
    if (names->connected && !names->peer.port) return &names->peer;
    return routed->family && !routed->address.port ? &routed->address : NULL;
}

static int64_t send_packet(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                           struct sockaddr_storage *peer, SocketLength *peer_size, int mode, int64_t deadline) {
    const KernelEgress *handler = socket->family == LINUX_AF_UNIX ? NULL : egress_handler();
    struct sockaddr_storage routed, guest_peer;
    SocketLength routed_size = !*peer_size ? socket_peer_native(&socket->state->routed_peer, &routed) : 0;
    SocketLength guest_peer_size = !*peer_size && socket->state->net.connected
                                       ? native_sockaddr(&socket->state->net.peer, socket->family, &guest_peer) : 0;
    struct sockaddr_storage *to = *peer_size ? peer : guest_peer_size ? &guest_peer : routed_size ? &routed : NULL;
    KernelNetEndpoint destination = {0};
    if (to) endpoint_of(to, &destination);
    if (socket_is_udp(socket)) {
        int address_error = *peer_size && !destination.port ? LINUX_EINVAL
                          : !to && !udp_connected(socket) ? LINUX_EDESTADDRREQ : 0;
        if (address_error) {
            int error = udp_autobind(socket);
            return error ? error : -address_error;
        }
        int error = udp_take_error(socket);
        if (error) return -error;
        if (atomic_load(&socket->state->udp_shutdown) & KERNEL_UDP_SHUT_WRITE) {
            error = udp_io_error(socket);
            return error ? -error : -LINUX_EPIPE;
        }
        if (!*peer_size && udp_zero_peer(socket) && !socket->state->udp_native_connected) {
            udp_note_error(socket, LINUX_ECONNREFUSED);
            return (int64_t)size;
        }
    }
    if (handler && to && destination.port == 53 && handler->dns_query) {
        SocketLength to_size = to == peer ? *peer_size : to == &guest_peer ? guest_peer_size : routed_size;
        int64_t result;
        if (dns_datagram(sockets, socket, handler, &destination, to, to_size, data, size, mode, deadline, &result))
            return result;
    }
    int local = loopback_destination(socket, peer, peer_size, data, size);
    if (local == LOOPBACK_QUEUED || local == LOOPBACK_DROP) return (int64_t)size;
    if (local != LOOPBACK_OUTSIDE) {
        if (local < 0) return local;
        return send_host_packet(sockets, socket, data, size, peer, peer_size, mode, deadline);
    }
    KernelEgressRoute route = {.action = KERNEL_EGRESS_DIRECT};
    if (handler && to) egress_route(KERNEL_EGRESS_DATAGRAM, &destination, &route);
    if (route.action == KERNEL_EGRESS_DIRECT && !*peer_size && routed_size && !socket->state->routed_peer.direct) {
        // Connected through the handler before; the host socket is not connected.
        *peer = routed;
        *peer_size = routed_size;
    }
    int64_t result;
    if (route.action == KERNEL_EGRESS_DIRECT && socket_is_udp(socket) &&
        native_loopback_send(socket, to, data, size, &result)) return result;
    return send_along(sockets, socket, data, size, &route, &destination, peer, peer_size, mode, deadline);
}

// A datagram the socket receives: a committed guest datagram or DNS answer first, then what the
// host socket receives. A datagram from the relay comes from the address in its header; one that is malformed
// or a fragment is dropped, and so is any from other than the peer of a socket connected through
// the handler, and any the instance's loopback network does not let the socket see
// (loopback_received).
static int64_t read_queued_datagram(SocketObject *socket, void *data, size_t size, struct sockaddr_storage *peer,
                                    SocketLength *peer_size, int peek, KernelTimespec *arrival) {
    if (socket->instance) {
        KernelSocketPeer sender;
        int64_t result = kernel_udp_read(socket->instance, socket->description, &sender, data, size, peek, arrival);
        if (result >= 0) *peer_size = socket_peer_native(&sender, peer);
        return result;
    }
    SocketEgress *egress = socket->egress;
    EgressAnswer *answer = egress ? egress->answers : NULL;
    if (!answer) return -LINUX_EAGAIN;
    if (size) memcpy(data, answer->bytes, answer->size < size ? answer->size : size);
    *peer = answer->from;
    *peer_size = answer->from_size;
    if (arrival) *arrival = answer->arrival;
    int64_t length = (int64_t)answer->size;
    if (!peek) {
        egress->answers = answer->next;
        free(answer);
    }
    return length;
}

static int socket_take_pending_error(SocketObject *socket) {
    int error = socket->state->pending_error;
    socket->state->pending_error = 0;
    return error;
}

static int64_t receive_packet(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                              struct sockaddr_storage *peer, SocketLength *peer_size, int mode, int64_t deadline,
                              KernelTimespec *arrival) {
    // A size query is a nonblocking peek with no guest data or arrival timestamp output.
    int query = !arrival;
    const KernelEgress *handler = egress_handler();
    int dns = handler && handler->dns_query && socket->family != LINUX_AF_UNIX;
    int loopback = loopback_of(socket) != NULL;
    int filter = handler || socket->state->routed_peer.family || loopback;
    unsigned char *staging = NULL;
    int64_t result;
    for (;;) {
        if (!query && socket_is_udp(socket)) {
            int error = udp_io_error(socket);
            if (error) { result = -error; break; }
        }
        if (dns || socket->watch.point) {
            result = read_queued_datagram(socket, data, size, peer, peer_size, mode & MSG_PEEK, arrival);
            if (result != -LINUX_EAGAIN) break;
        }
        if (query && !filter) {
            result = host_socket_datagram_queued((uintptr_t)socket->handle);
            break;
        }
        if (query) {
            short events;
            result = poll_handle(socket->handle, POLLIN, 0, &events);
            if (result < 0 || !(events & POLLIN)) break;
        }
        const KernelSocketPeer *relay = atomic_load(&socket->state->association_ready) ? &socket->state->relay : NULL;
        size_t capacity = query ? GUEST_STREAM_CHUNK : relay ? size + KERNEL_SOCKS5_UDP_HEADER_MAX : size;
        if ((query || relay) && !staging && !(staging = kernel_call_alloc(capacity))) return -LINUX_ENOMEM;
        unsigned char *buffer = staging ? staging : data;
        uint32_t length = sizeof(*peer);
        KernelTimespec native_arrival = {.nsec = -1};
        result = host_socket_receive((uintptr_t)socket->handle, buffer, capacity, mode, peer, &length,
                                     arrival && socket->capture_packet_timestamp ? &native_arrival : NULL);
        if (result < 0) {
            if (!deadline || result != -LINUX_EAGAIN) break;
            if (atomic_load(&socket->state->udp_shutdown) & KERNEL_UDP_SHUT_READ) {
                *peer_size = 0;
                result = 0;
                break;
            }
            int error = wait_packet_events(sockets, socket, 0, deadline);
            if (error) { result = error; break; }
            continue;
        }
        *peer_size = (SocketLength)length;
        if (!filter || !length) {
            if (arrival) *arrival = native_arrival;
            break;
        }
        KernelNetEndpoint source;
        endpoint_of(peer, &source);
        size_t header = 0;
        int keep = 1;
        if (relay && source.port == relay->address.port) {
            KernelNetAddress address = kernel_net_endpoint_address(&source);
            if (kernel_net_address_equal(&address, &relay->address.address)) {
                header = kernel_socks5_udp_parse(buffer, (size_t)result, &source);
                keep = header && !native_of(&source, socket->family, peer, peer_size);
            }
        }
        const KernelNetSockaddr *asked = keep && dns ? stood_in(socket->state->dns_aliases, &source) : NULL;
        if (asked) {
            *peer_size = native_sockaddr(asked, socket->family, peer);
            keep = *peer_size != 0;
        } else {
            const KernelSocketPeer *routed = &socket->state->routed_peer;
            if (keep && routed->family && !routed->direct) {
                KernelNetSockaddr address = {kernel_net_endpoint_address(&source), source.port};
                keep = kernel_net_sockaddr_equal(&address, &routed->address);
            }
            if (keep) keep = loopback_received(socket, peer);
        }
        if (keep) {
            if (arrival) *arrival = native_arrival;
            result -= (int64_t)header;
            if (relay && size) memcpy(data, buffer + header, (size_t)result < size ? (size_t)result : size);
            if (dns && source.port == 53 && !query && !(mode & MSG_PEEK) && (size_t)result <= size)
                dns_heard(handler, &source, relay ? buffer + header : data, (size_t)result);
            break;
        }
        // A peeked datagram that is dropped still leaves the queue.
        if (query) {
            result = host_socket_receive((uintptr_t)socket->handle, buffer, capacity, 0, NULL, NULL, NULL);
            if (result < 0) break;
        } else if (mode & MSG_PEEK) {
            (void)recv(socket->handle, (char *)buffer, 1, 0);
        }
    }
    kernel_call_free(staging);
    kernel_host_ready_refresh(&socket->readiness);
    return result;
}

// Called with the open description locked. Only packets visible to recv count.
static int64_t socket_queued_datagram(SocketObject *socket) {
    struct sockaddr_storage peer = {0};
    SocketLength peer_size = 0;
    int64_t result = receive_packet(NULL, socket, NULL, 0, &peer, &peer_size, MSG_PEEK, 0, NULL);
    switch (result) {
    case -LINUX_EAGAIN: case -LINUX_EPIPE:
        return 0;
    case -LINUX_ECONNREFUSED: case -LINUX_ECONNRESET:
    case -LINUX_EHOSTUNREACH: case -LINUX_ENETUNREACH:
        // A native peek can take a pending network error. Keep it for the guest's next read or SO_ERROR.
        udp_note_error(socket, (int)-result);
        return 0;
    default:
        return result;
    }
}

static int64_t transfer_packet(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                               struct sockaddr_storage *peer, SocketLength *peer_size,
                               unsigned flags, int writing, SocketReceiveTimestamp *timestamp) {
    int mode = flags & LINUX_MSG_PEEK ? MSG_PEEK : 0;
    socket_state_lock(socket);
    int64_t deadline = socket_deadline(socket, writing, (flags & LINUX_MSG_DONTWAIT) != 0);
    KernelTimespec arrival = {.nsec = -1};
    int pending = writing ? 0 : socket_take_pending_error(socket);
    int64_t result = writing ? send_packet(sockets, socket, data, size, peer, peer_size, mode, deadline) : -pending;
    if (!writing && !pending)
        result = receive_packet(sockets, socket, data, size, peer, peer_size, mode, deadline, &arrival);
    if (!writing && result >= 0 && *peer_size && socket_is_udp(socket)) {
        unsigned option = socket->state->receive_timestamp;
        if (!option) {
            socket->state->packet_stamp_valid = arrival.nsec >= 0;
            socket->state->packet_stamp = arrival;
        } else if (timestamp && arrival.nsec >= 0) {
            *timestamp = (SocketReceiveTimestamp){.value = arrival, .option = option};
        }
    }
    socket_state_unlock(socket);
    return result;
}

// Puts `fresh` in the place of the socket's host socket. On POSIX hosts the guest's descriptor stays
// the same host descriptor. `relay_locked`: from the readiness relay's prepare hook, which holds
// the relay's lock.
static int replace_handle_in(SocketObject *object, NativeSocket fresh, int relay_locked) {
    int error = apply_tcp_options(object, fresh);
    if (error) {
        close_socket(fresh);
        return error;
    }
#ifdef _WIN32
    if (relay_locked) kernel_host_ready_replace_locked(&object->readiness, (uintptr_t)fresh);
    else kernel_host_ready_replace(&object->readiness, (uintptr_t)fresh);
    host_socket_close((uintptr_t)object->handle);
    object->handle = fresh;
    return 0;
#else
    (void)relay_locked;
    int moved = dup2(fresh, object->handle) < 0 ? -linux_error(errno) : configure_handle(object->handle);
    close_socket(fresh);
    return moved;
#endif
}

static int replace_handle(SocketObject *object, NativeSocket fresh) { return replace_handle_in(object, fresh, 0); }

static int copy_tcp_option(NativeSocket old, NativeSocket fresh, int level, int option, int divisor) {
    int value = 0;
    SocketLength length = sizeof(value);
    if (getsockopt(old, level, option, (char *)&value, &length)) return -linux_error(net_error());
    value = divisor ? value / divisor : value != 0;
    return setsockopt(fresh, level, option, (const char *)&value, sizeof(value)) ? -linux_error(net_error()) : 0;
}

static int copy_tcp_transport_options(const SocketObject *socket, NativeSocket old, NativeSocket fresh) {
    const struct { int level, option; } options[] = {
        {SOL_SOCKET, SO_REUSEADDR}, {SOL_SOCKET, SO_KEEPALIVE}, {IPPROTO_TCP, TCP_NODELAY},
#ifdef SO_REUSEPORT
        {SOL_SOCKET, SO_REUSEPORT},
#endif
#ifdef TCP_NOPUSH
        {IPPROTO_TCP, TCP_NOPUSH},
#endif
    };
    for (size_t i = 0; i < sizeof(options) / sizeof(*options); ++i) {
        int error = copy_tcp_option(old, fresh, options[i].level, options[i].option, 0);
        if (error) return error;
    }
    int error = socket->family == LINUX_AF_INET6 ? copy_tcp_option(old, fresh, IPPROTO_IPV6, IPV6_V6ONLY, 0) : 0;
    // Linux reports twice the requested capacity. Only carry over an explicit
    // buffer setting, so that host autotuning remains enabled by default.
#ifdef __linux__
    const int buffer_scale = 2;
#else
    const int buffer_scale = 1;
#endif
    if (!error && socket->state->sndbuf > 0) error = copy_tcp_option(old, fresh, SOL_SOCKET, SO_SNDBUF, buffer_scale);
    if (!error && socket->state->rcvbuf > 0) error = copy_tcp_option(old, fresh, SOL_SOCKET, SO_RCVBUF, buffer_scale);
    return error;
}

// A dormant transport can still be replaced. Keep it at the broker across
// fork, where no native wrapper can pin the bound port after a refusal.
static int tcp_park_transport(SocketObject *socket) {
#ifndef _WIN32
    KernelSocketState *state = socket->state;
    if (state->tcp_native_hold) return tcp_sync_transport(socket);
    if (state->listening || state->connecting || state->connected_stream || socket->egress || egress_handler() ||
        state->tcp_native_exported || !kernel_object_exclusive(socket->description_objects, socket->description))
        return 0;
    NativeSocket placeholder;
    int error = open_inet_handle(socket->family, LINUX_STREAM, &placeholder);
    if (error) return error;
    error = configure_handle(placeholder);
    int64_t hold = 0, lifetime = -1;
    Instance *instance = socket->instance;
    if (!error) error = instance->hold_guarded_handle(instance, socket->handle, &hold, &lifetime);
    if (!error && dup2(placeholder, socket->handle) < 0) error = -linux_error(errno);
    close_socket(placeholder);
    if (error) {
        if (hold) instance->release_handle(instance, hold);
        if (lifetime >= 0) close_socket((NativeSocket)lifetime);
        return error;
    }
    (void)fcntl(socket->handle, F_SETFD, FD_CLOEXEC);
    socket->tcp_lifetime = lifetime;
    state->tcp_native_hold = hold;
#else
    (void)socket;
#endif
    return 0;
}

// The relay's KernelHostReadyPrepare of a TCP socket (socket_watch_ready).
static int tcp_prepare_transport(void *context) {
    SocketObject *socket = context;
    int taken = dial_replace(socket, 1);
    if (taken < 0) return taken;
    return socket->instance->hold_guarded_handle ? tcp_attach_transport(socket) : 0;
}

static int tcp_attach_transport(void *context) {
    SocketObject *socket = context;
#ifndef _WIN32
    if (atomic_load(&socket->state->tcp_native_active) && !atomic_load(&socket->tcp_attached)) {
        Instance *instance = socket->instance;
        int64_t native;
        int error = instance->fetch_handle(instance, socket->state->tcp_native_hold, 0, &native);
        if (error) return error;
        if (dup2((int)native, socket->handle) < 0) error = -linux_error(errno);
        close_socket((NativeSocket)native);
        if (error) return error;
        (void)fcntl(socket->handle, F_SETFD, FD_CLOEXEC);
        atomic_store(&socket->tcp_attached, 1);
    }
#else
    (void)socket;
#endif
    return 0;
}

static int tcp_sync_transport(SocketObject *socket) {
    if (dial_state(socket) == KERNEL_SOCKET_DIAL_READY) {
        int error = dial_take(socket);
        if (error) return error;
    }
    if (!atomic_load(&socket->state->tcp_native_active) || atomic_load(&socket->tcp_attached)) return 0;
    return socket->readiness.local ? kernel_host_ready_prepare(&socket->readiness) : tcp_attach_transport(socket);
}

static int tcp_activate_transport(SocketObject *socket) {
    if (!socket->state->tcp_native_hold) return 0;
    atomic_store(&socket->state->tcp_native_active, 1);
    return tcp_sync_transport(socket);
}

// The description lock serializes short operations on a dormant transport
// with replacement and activation. Callers close borrowed handles before unlocking.
static int tcp_borrow_transport(SocketObject *socket, NativeSocket *handle) {
    *handle = socket->handle;
    int64_t hold = socket->state->tcp_native_hold;
    if (!hold || atomic_load(&socket->state->tcp_native_active)) return tcp_sync_transport(socket);
    int64_t native;
    int error = socket->instance->fetch_handle(socket->instance, hold, 0, &native);
    if (!error) *handle = (NativeSocket)native;
    return error;
}

// Two connected host stream sockets, configured: a socket pair, or on Windows, which has none, a
// connection over the host's loopback.
static int stream_pair(NativeSocket pair[2]) {
    pair[0] = pair[1] = BAD_SOCKET;
    int error;
#ifdef _WIN32
    NativeSocket listener;
    if ((error = open_inet_handle(LINUX_AF_INET, LINUX_STREAM, &listener))) return error;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    SocketLength length = sizeof(address);
    if (bind(listener, (struct sockaddr *)&address, length) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&address, &length))
        error = -linux_error(net_error());
    if (!error) error = open_inet_handle(LINUX_AF_INET, LINUX_STREAM, &pair[0]);
    if (!error && connect(pair[0], (struct sockaddr *)&address, length)) error = -linux_error(net_error());
    if (!error && (pair[1] = accept(listener, NULL, NULL)) == BAD_SOCKET) error = -linux_error(net_error());
    close_socket(listener);
#else
    int fds[2];
    error = socketpair(AF_UNIX, SOCK_STREAM, 0, fds) ? -linux_error(errno) : 0;
    if (!error) pair[0] = fds[0], pair[1] = fds[1];
#endif
    for (int i = 0; i < 2 && !error; ++i) error = configure_handle(pair[i]);
    for (int i = 0; i < 2 && error; ++i)
        if (pair[i] != BAD_SOCKET) close_socket(pair[i]);
    return error;
}

// ---- The stream answer path -----------------------------------------------------------------------
// A guest TCP connection to port 53 of a name server outside, when the handler has a DNS hook, is
// answered here: connect succeeds at once, and the socket's host socket is one end of a host stream
// pair whose other end (SocketEgress.replies) the kernel keeps. Each message the guest writes (a
// query, with its 2-byte length in front) goes to the DNS hook, as a UDP query does; the reply,
// framed alike, goes in at the other end, and the guest reads it as from the server. A query the
// hook passes on, or forwards, is exchanged with the name server over TCP (dns_exchange). Reading,
// readiness and closing are the pair's own.

static int dns_stream_open(SocketObject *socket, const struct sockaddr_storage *address) {
    SocketEgress *egress = egress_of(socket);
    if (!egress) return -LINUX_ENOMEM;
    NativeSocket pair[2];
    int error = stream_pair(pair);
    if (!error && (error = replace_handle(socket, pair[0]))) close_socket(pair[1]);
    if (error) return error;
    egress->replies = pair[1];
    egress->state = EGRESS_READY;
    set_routed_peer(socket, address, 0);
    return 0;
}

// One query of the stream: its reply, framed, goes to the guest. 0 or a negative errno.
static int dns_stream_query(const GuestSockets *sockets, SocketObject *socket, const uint8_t *query, size_t size) {
    uint8_t *reply = kernel_call_alloc(2 + DNS_MESSAGE_MAX);
    if (!reply) return -LINUX_ENOMEM;
    const KernelEgress *handler = egress_handler();
    KernelEgressDns dns = {.transport = KERNEL_EGRESS_STREAM, .answer = reply + 2, .capacity = DNS_MESSAGE_MAX};
    const KernelNetSockaddr *peer = &socket->state->routed_peer.address;
    dns.server = kernel_net_endpoint_at(&peer->address, peer->port);
    int verdict = handler && handler->dns_query ? dns_ask(sockets, socket, handler, query, size, &dns)
                                                : KERNEL_EGRESS_DNS_PASS;
    if (verdict == -LINUX_EINTR) {
        kernel_call_free(reply);
        return verdict;
    }
    if (verdict == KERNEL_EGRESS_DNS_PASS) {
        egress_route(KERNEL_EGRESS_STREAM, &dns.server, &dns.route);
        verdict = KERNEL_EGRESS_DNS_FORWARD;
    }
    int64_t length = 0;
    if (verdict == KERNEL_EGRESS_DNS_ANSWER) length = (int64_t)dns.size;
    else if (verdict == KERNEL_EGRESS_DNS_FORWARD) {
        length = dns_exchange(sockets, socket, &dns.server, &dns.route, query, size, reply + 2, DNS_MESSAGE_MAX);
        dns_settle(handler, query, size, &dns, reply + 2, length);
        length = exchanged(query, size, length, reply + 2, DNS_MESSAGE_MAX);
    }
    else if (verdict < 0)
        length = (int64_t)kernel_dns_error(query, size, KERNEL_DNS_SERVFAIL, reply + 2, DNS_MESSAGE_MAX);
    int error = length < 0 ? (int)length : 0;
    if (length > 0) {
        reply[0] = (uint8_t)(length >> 8);
        reply[1] = (uint8_t)length;
        error = exchange_io(sockets, socket, socket->egress->replies, reply, 2 + (size_t)length, 1);
    }
    kernel_call_free(reply);
    return error;
}

// What the guest writes to the stream: whole messages are taken off it one by one, the rest waits
// for the bytes that complete it.
static int64_t dns_stream_write(const GuestSockets *sockets, SocketObject *socket, const void *data, size_t size) {
    SocketEgress *egress = socket->egress;
    uint8_t *pending = realloc(egress->pending, egress->pending_size + size);
    if (!pending) return -LINUX_ENOMEM;
    memcpy(pending + egress->pending_size, data, size);
    egress->pending = pending;
    egress->pending_size += size;
    for (;;) {
        // The locks are dropped while a query is exchanged: take each message out first.
        egress = socket->egress;
        size_t length = egress->pending_size < 2 ? SIZE_MAX : (size_t)egress->pending[0] << 8 | egress->pending[1];
        if (length == SIZE_MAX || egress->pending_size - 2 < length) break;
        uint8_t *query = kernel_call_alloc(length + 1);
        if (!query) return -LINUX_ENOMEM;
        memcpy(query, egress->pending + 2, length);
        egress->pending_size -= 2 + length;
        memmove(egress->pending, egress->pending + 2 + length, egress->pending_size);
        int error = dns_stream_query(sockets, socket, query, length);
        kernel_call_free(query);
        if (error) return error;
    }
    return (int64_t)size;
}

// connect through the instance's handler. Returns CONNECT_DIRECTLY when the host socket is to
// connect to `address` itself, or what the call returns.

static int connect_routed(const GuestSockets *sockets, SocketObject *socket, const struct sockaddr_storage *address,
                          SocketLength size) {
    SocketEgress *egress = socket->egress;
    KernelNetEndpoint destination;
    KernelEgressRoute route;
    endpoint_of(address, &destination);
    const KernelEgress *handler = egress_handler();
    int name_server = handler && handler->dns_query && destination.port == 53;
    if (socket->type == LINUX_DGRAM) {
        if (name_server) {
            // Its queries go to the DNS hook (send_packet), which decides where each goes.
            if (socket->state->udp_native_connected) disconnect_udp_host(socket);
            set_routed_peer(socket, address, 0);
            return 0;
        }
        egress_route(KERNEL_EGRESS_DATAGRAM, &destination, &route);
        if (route.action == KERNEL_EGRESS_REFUSE) return -route.error;
        int error = route.action == KERNEL_EGRESS_PROXY
                  ? associate(sockets, socket, route.proxy, guest_socket_timeout_deadline(socket->state->send_timeout))
                  : connect(socket->handle, (const struct sockaddr *)address, size) ? -linux_error(net_error()) : 0;
        if (error) return error;
        if (route.action == KERNEL_EGRESS_DIRECT) socket->state->udp_native_connected = 1;
        else if (socket->state->udp_native_connected) disconnect_udp_host(socket);
        // The peer, for the datagrams the socket sends without an address and the ones it accepts.
        set_routed_peer(socket, address, route.action == KERNEL_EGRESS_DIRECT);
        return 0;
    }
    if (egress && egress->state == EGRESS_PENDING) return -LINUX_EALREADY;
    if (egress && egress->state == EGRESS_READY) return -LINUX_EISCONN;
    if (dial_state(socket) == KERNEL_SOCKET_DIAL_PENDING) return -LINUX_EALREADY;
    route = (KernelEgressRoute){.action = KERNEL_EGRESS_DIRECT};
    if (!name_server) egress_route(KERNEL_EGRESS_STREAM, &destination, &route);
    if (route.action == KERNEL_EGRESS_REFUSE) return -route.error;
    if (egress) { // a proxied connection failed on this socket: start over on a new host socket
        int error = renew_handle(socket);
        if (error) return error;
        egress_free(socket);
        socket->state->routed_peer = (KernelSocketPeer){0};
    }
    if (name_server) return dns_stream_open(socket, address);
    if (route.action == KERNEL_EGRESS_PROXY) {
        Instance *instance = kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
        if (dial_available(instance)) {
            int dialed = connect_dialed(sockets, socket, address, &destination);
            if (dialed != CONNECT_IN_PROCESS) return dialed;
        }
        return connect_proxied(sockets, socket, address, &destination, route.proxy);
    }
    return CONNECT_DIRECTLY;
}

uint32_t guest_socket_wait_events(GuestFdResource resource, uint32_t requested, int *recheck) {
    const SocketObject *object = resource.metadata;
    // A dial in progress: its host socket has nothing to say; the broker wakes the description.
    if (dial_state(object) == KERNEL_SOCKET_DIAL_PENDING) return 0;
    const SocketEgress *egress = object->egress;
    if (!egress || object->type != LINUX_STREAM || egress->state != EGRESS_PENDING) {
        const uint32_t read_events = GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_RDHUP;
        if (recheck && socket_is_udp(object) && !object->watch.point) *recheck = 1;
#ifdef __APPLE__
        if (socket_is_udp(object) && !(requested & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))) {
            // An error also wakes native read interest. If genuine input is already ready,
            // resample on the poll interval instead of spinning on the unread datagram.
            if (!host_socket_udp_has_input((uintptr_t)object->handle)) requested |= GUEST_EVENT_IN;
            else if (recheck) *recheck = 1;
        }
        // Darwin only exposes TCP hangup with read interest. Sample it separately when
        // the guest waits for other events, so queued data does not keep waking the wait.
        if (recheck && !(requested & read_events) && socket_is_tcp(object) && !object->state->listening)
            *recheck = 1;
#endif
        if (recheck && (requested & read_events) && socket_is_tcp(object) &&
            atomic_load(&object->state->receive_low_water) > 1) {
            // The host wakes at one byte. Use the guest poll resample interval for this read
            // interest so an undersized queue does not keep waking the thread in a tight loop.
            *recheck = 1;
            requested &= ~read_events;
        }
        if (requested & GUEST_EVENT_RDNORM) requested |= GUEST_EVENT_IN;
        if (requested & GUEST_EVENT_WRNORM) requested |= GUEST_EVENT_OUT;
        return requested;
    }
    return handshake_events(egress) == POLLOUT ? GUEST_EVENT_OUT : GUEST_EVENT_IN;
}

// A dial's readiness, whatever the host socket in its place says: nothing until it ends; then as
// a failed connect. 1 with *ready while the dial decides it; 0 once its connection is this
// process's host socket.
static int dial_readiness(SocketObject *object, uint32_t *ready) {
    switch (dial_state(object)) {
    case KERNEL_SOCKET_DIAL_PENDING: *ready = 0; return 1;
    case KERNEL_SOCKET_DIAL_FAILED:
        *ready = GUEST_EVENT_OUT | GUEST_EVENT_HUP | (atomic_load(&object->state->dial.error) ? GUEST_EVENT_ERR : 0);
        return 1;
    case KERNEL_SOCKET_DIAL_READY: return dial_take(object) ? (*ready = GUEST_EVENT_ERR, 1) : 0;
    default: return 0;
    }
}

static uint32_t socket_poll_result(SocketObject *object, uint32_t events, short returned) {
    uint32_t refusal = tcp_refusal_ready(object->state);
    if (refusal) return refusal;
    uint32_t dialed;
    if (dial_readiness(object, &dialed)) return dialed;
    SocketEgress *egress = object->egress;
    int queued = object->watch.point ? kernel_udp_pending(object->instance, object->description)
                                         : egress && egress->answers;
    uint32_t pending = object->state->pending_error ? GUEST_EVENT_ERR : 0;
    uint32_t flags = 0;
    if (returned & POLLOUT) {
        flags |= GUEST_EVENT_OUT;
        if (object->state->connecting && !object->state->connected_stream && native_stream_connected(object))
            object->state->connected_stream = 1;
    }
    if (returned & (POLLERR | POLLNVAL)) {
        flags |= GUEST_EVENT_ERR;
        if (object->state->connecting && !object->state->connected_stream) {
            // Failed nonblocking connect on Windows reports POLLERR without POLLOUT/POLLHUP;
            // Linux reports EPOLLOUT | EPOLLERR | EPOLLHUP.
            flags |= GUEST_EVENT_OUT | GUEST_EVENT_HUP;
            object->state->connecting = 0;
        }
    }
    if (returned & POLLHUP) flags |= GUEST_EVENT_HUP | GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    if (socket_is_tcp(object) && !object->state->listening && stream_read_ended(returned))
        flags |= GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    if (returned & POLLIN) {
        flags |= GUEST_EVENT_IN;
        char byte;
        if ((events & GUEST_EVENT_RDHUP) && !(flags & GUEST_EVENT_ERR) && object->type == LINUX_STREAM &&
            !socket_is_tcp(object) && !object->state->listening &&
            recv(object->handle, &byte, 1, MSG_PEEK) == 0) flags |= GUEST_EVENT_RDHUP;
    }
    if (socket_is_tcp(object) && !object->state->listening)
        flags = filter_stream_readiness((uintptr_t)object->handle, flags, object->state);
    if (socket_is_udp(object)) flags = udp_readiness(object, (uintptr_t)object->handle, flags, 1);
    return flags | pending | (queued ? GUEST_EVENT_IN : 0);
}

static uint32_t socket_poll(SocketObject *object, uint32_t events) {
    uint32_t refusal = tcp_refusal_ready(object->state);
    if (refusal) return refusal;
    if (tcp_sync_transport(object)) return GUEST_EVENT_ERR;
    uint32_t dialed;
    if (dial_readiness(object, &dialed)) return dialed;
    SocketEgress *egress = object->egress;
    if (egress && object->type == LINUX_STREAM && egress->state != EGRESS_READY) {
        // A proxied connection: nothing until the server has answered; then as a failed connect.
        handshake_step(egress, object->handle);
        if (egress->state == EGRESS_PENDING) return 0;
        if (egress->state == EGRESS_FAILED)
            return GUEST_EVENT_OUT | GUEST_EVENT_HUP | (egress->error ? GUEST_EVENT_ERR : 0);
    }
    short returned;
    short requested = ((events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_RDHUP))
                       ? (socket_is_tcp(object) && !object->state->listening ? stream_read_interest() : POLLIN) : 0) |
                      ((events & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM)) ? POLLOUT : 0);
#ifdef __APPLE__
    // This sample is nonblocking. Darwin can report TCP hangup or UDP error as readable.
    if ((socket_is_tcp(object) && !object->state->listening) || socket_is_udp(object)) requested |= POLLIN;
#endif
    if (poll_handle(object->handle, requested, 0, &returned)) return GUEST_EVENT_ERR;
    return socket_poll_result(object, events, returned);
}

uint32_t guest_socket_poll_local_result(GuestFdResource resource, uint32_t events, short returned) {
    SocketObject *object = resource.metadata;
    socket_state_lock(object);
    uint32_t ready = socket_poll_result(object, events, returned);
    socket_state_unlock(object);
    return guest_poll_with_normal(ready);
}

uint32_t guest_socket_poll(GuestFdResource resource, uint32_t events) {
    SocketObject *object = resource.metadata;
    socket_state_lock(object);
    uint32_t ready = socket_poll(object, events);
    socket_state_unlock(object);
    return guest_poll_with_normal(ready);
}

typedef struct {
    const GuestSockets *sockets;
    unsigned flags;
} SocketTransfer;

static int wait_stream_recheck(const GuestSockets *sockets, SocketObject *object, int64_t deadline) {
    int64_t limit = kernel_clock_monotonic_ns() + 5000000;
    if (deadline >= 0 && deadline < limit) limit = deadline;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    socket_before_wait(sockets, object);
    int error = kernel_blocker_wait_interruptible(&blocker, limit);
    socket_after_wait(sockets, object);
    kernel_blocker_destroy(&blocker);
    if (error == -LINUX_ETIMEDOUT) return limit == deadline ? -LINUX_EAGAIN : 0;
    // A host-only interrupt, such as the notification to reap a child, just resamples the queue.
    if (error == -LINUX_EINTR && may_wait()) return 0;
    return error;
}

// Once a receive sleeps, Linux wakes it on the socket's receive watermark. The target for
// this syscall may be smaller, especially after copying a partial result.
static int wait_stream_receive(const GuestSockets *sockets, SocketObject *object, int64_t deadline) {
    for (;;) {
        NativeSocket handle = object->handle;
        short revents;
        socket_before_wait(sockets, object);
        int error = wait_socket_events(handle, stream_read_interest(), deadline, -1, &revents);
        socket_after_wait(sockets, object);
        if (error == -LINUX_EINTR && may_wait()) continue;
        if (error) return error;
        if (!revents) continue;
        if ((revents & POLLERR) || stream_read_ended(revents) ||
            atomic_load(&object->state->receive_low_water) <= 1 ||
            (filter_stream_readiness((uintptr_t)handle, GUEST_EVENT_IN, object->state) & GUEST_EVENT_IN))
            return 0;
        error = wait_stream_recheck(sockets, object, deadline);
        if (error) return error;
    }
}

// Peeking leaves the bytes in place. Check FIN before sleeping on a host queue already readable.
static int wait_stream_peek(const GuestSockets *sockets, SocketObject *object, int64_t deadline) {
    short revents;
    int error = poll_handle(object->handle, stream_read_interest(), 0, &revents);
    if (error || (revents & (POLLERR | POLLNVAL)) || stream_read_ended(revents) ||
        host_socket_stream_fin((uintptr_t)object->handle))
        return error ? error : 1;
    return wait_stream_recheck(sockets, object, deadline);
}

static int host_take_socket_error(NativeSocket handle) {
    int value;
    SocketLength size = sizeof(value);
    if (getsockopt(handle, SOL_SOCKET, SO_ERROR, (char *)&value, &size)) return -linux_error(net_error());
    return linux_error(value);
}

#if defined(_WIN32) || defined(__APPLE__)
static int observe_tcp_end(SocketObject *socket) {
    int result = host_socket_stream_end((uintptr_t)socket->handle);
    if (result == 1) atomic_fetch_or(&socket->state->tcp_close, KERNEL_TCP_PEER_FIN);
    return result;
}
#endif

// Linux consumes a reset once and reports EPIPE for a reset in CLOSE_WAIT. These
// transitions run under the open-description lock and are visible to the readiness relay.
static int take_tcp_reset(SocketObject *socket) {
    uint8_t old = atomic_fetch_or(&socket->state->tcp_close, KERNEL_TCP_RESET_REPORTED);
    if (old & KERNEL_TCP_RESET_REPORTED) return 0;
    atomic_fetch_and(&socket->state->tcp_close, (uint8_t)~KERNEL_TCP_RESET_PENDING);
    kernel_host_ready_refresh(&socket->readiness);
    return old & KERNEL_TCP_PEER_FIN ? LINUX_EPIPE : LINUX_ECONNRESET;
}

static void defer_tcp_reset(SocketObject *socket) {
    uint8_t old = atomic_load(&socket->state->tcp_close);
    if (old & (KERNEL_TCP_RESET_REPORTED | KERNEL_TCP_RESET_PENDING)) return;
    atomic_fetch_or(&socket->state->tcp_close, KERNEL_TCP_RESET_PENDING);
    kernel_host_ready_refresh(&socket->readiness);
}

static int64_t tcp_transfer_result(SocketObject *socket, int64_t result, int writing, size_t moved,
                                   int has_room) {
    uint8_t terminal = atomic_load(&socket->state->tcp_close);
    if (result <= 0 && (terminal & KERNEL_TCP_RESET_PENDING)) result = -LINUX_ECONNRESET;
    if (result == -LINUX_ECONNRESET && moved) {
        // The host consumed the reset during a read that must return the bytes already copied.
        defer_tcp_reset(socket);
        return 0;
    }
#ifdef __APPLE__
    // Darwin send reports EPIPE while leaving the socket's reset pending for a later call.
    if (writing && result == -LINUX_EPIPE && !(terminal & KERNEL_TCP_RESET_REPORTED)) {
        int error = host_take_socket_error(socket->handle);
        if (error > 0) result = -error;
    }
#endif
#if defined(_WIN32) || defined(__APPLE__)
    if (!writing && has_room && !result && !terminal)
        atomic_fetch_or(&socket->state->tcp_close, KERNEL_TCP_PEER_FIN);
    if (result != -LINUX_ECONNRESET) return result;
    if (!writing && (terminal & KERNEL_TCP_PEER_FIN)) {
        // Reading EOF after FIN leaves the error for a write or SO_ERROR.
        defer_tcp_reset(socket);
        return 0;
    }
    int error = take_tcp_reset(socket);
    return writing && !error ? -LINUX_EPIPE : -error;
#else
    (void)writing;
    (void)has_room;
    return result == -LINUX_ECONNRESET && (terminal & KERNEL_TCP_RESET_PENDING)
        ? -take_tcp_reset(socket) : result;
#endif
}

typedef struct {
    const GuestMemory *memory;
    const GuestIOVec *vectors;
    size_t count, index, offset;
} SocketReadCursor;

// Walk one window of the guest vectors. With no source, measure the writable prefix.
static size_t socket_read_window(SocketReadCursor *cursor, const char *source, size_t size) {
    size_t done = 0;
    while (done < size && cursor->index < cursor->count) {
        const GuestIOVec *vector = &cursor->vectors[cursor->index];
        size_t length = (size_t)vector->length - cursor->offset;
        if (!length) {
            ++cursor->index;
            cursor->offset = 0;
            continue;
        }
        if (length > size - done) length = size - done;
        GuestAddress address = {vector->base.value + cursor->offset};
        size_t count = source ? guest_copy_out_prefix(cursor->memory, address, source + done, length)
                              : guest_memory_prefix(cursor->memory, address, length, GUEST_WRITE);
        cursor->offset += count;
        done += count;
        if (count != length) break;
    }
    return done;
}

static size_t stream_receive_window(NativeSocket handle, size_t remaining, int peek) {
    if (remaining <= GUEST_STREAM_CHUNK) return remaining;
    if (!peek) return GUEST_STREAM_CHUNK;
    // A native peek starts at the queue head. Size a single peek to what the host
    // currently has ready, rather than allocating against the full guest request.
    int64_t queued = host_socket_stream_queued((uintptr_t)handle);
    if (queued <= GUEST_STREAM_CHUNK) return GUEST_STREAM_CHUNK;
    return (uint64_t)queued < remaining ? (size_t)queued : remaining;
}

// The description lock serializes SO_ERROR, data operations, and connect retries.
static int tcp_take_refusal(SocketObject *socket) {
    unsigned refusal = atomic_load(&socket->state->tcp_refusal);
    if (refusal == KERNEL_TCP_REFUSAL_PENDING)
        atomic_store(&socket->state->tcp_refusal, KERNEL_TCP_REFUSAL_REPORTED);
    else if (refusal == KERNEL_TCP_REFUSAL_DETACHED_PENDING)
        atomic_store(&socket->state->tcp_refusal, KERNEL_TCP_REFUSAL_DETACHED);
    else return 0;
    kernel_host_ready_refresh(&socket->readiness);
    return LINUX_ECONNREFUSED;
}

static int64_t transfer_stream(const GuestSockets *sockets, SocketObject *object, void *buffer,
                                size_t size, unsigned flags, int writing, SocketReceiveTimestamp *timestamp,
                                SocketReadCursor *output) {
    // Reading urgent data never waits on Linux (tcp_recv_urg): without any, it fails at once.
    int urgent = !writing && (flags & LINUX_MSG_OOB);
    unsigned refusal = atomic_load(&object->state->tcp_refusal);
    if (refusal && !atomic_load(&object->state->listening)) {
        if (urgent) return -LINUX_EINVAL;
        int error = tcp_take_refusal(object);
        if (error) return -error;
        if (writing) return -LINUX_EPIPE;
        return tcp_refusal_active(refusal) ? 0 : -LINUX_ENOTCONN;
    }
    int error = tcp_sync_transport(object);
    if (error) return error;
    int64_t deadline = socket_deadline(object, writing, urgent || (flags & LINUX_MSG_DONTWAIT));
    int64_t result = stream_ready(sockets, object, deadline, writing);
    if (result) return result;
    if (writing && object->egress && object->egress->replies != BAD_SOCKET)
        return dns_stream_write(sockets, object, buffer, size);
    int peek = (flags & LINUX_MSG_PEEK) != 0;
    int tcp = socket_is_tcp(object);
    int discard = tcp && !writing && (flags & LINUX_MSG_TRUNC);
    int staged_read = discard || output;
    // A zero-length TCP receive still observes readiness, errors and EOF. Probe one byte
    // privately with peek so the host cannot advance the stream when no bytes were requested.
    int probe = tcp && !writing && !urgent && !size;
    char probe_byte;
    char *scratch = NULL;
    size_t scratch_size = 0;
    size_t target = 1;
    if (!writing && !urgent && (!peek || tcp)) {
        if ((flags & LINUX_MSG_WAITALL) && (!peek || deadline)) target = size;
        else if (tcp && deadline) {
            size_t threshold = (size_t)guest_socket_receive_low_water(atomic_load(&object->state->receive_low_water));
            target = threshold < size ? threshold : size;
        }
    }
    int mode = (flags & LINUX_MSG_PEEK ? MSG_PEEK : 0) | (flags & LINUX_MSG_OOB ? MSG_OOB : 0);
    if (probe) mode |= MSG_PEEK;
#ifdef MSG_NOSIGNAL
    if (writing) mode |= MSG_NOSIGNAL;
#endif
    size_t moved = 0;
    int final_peek = 0;
    for (;;) {
        NativeSocket handle = object->handle;
        size_t offset = peek ? 0 : moved;
        size_t span = size - offset;
        if (staged_read && !probe) {
            span = stream_receive_window(handle, span, peek && !urgent);
            if (output && span) {
                SocketReadCursor next = *output;
                span = socket_read_window(&next, NULL, span);
                if (!span) {
                    result = -LINUX_EFAULT;
                    break;
                }
            }
            if (span > scratch_size) {
                char *grown = kernel_call_realloc(scratch, span);
                if (!grown) {
                    result = -LINUX_ENOMEM;
                    break;
                }
                scratch = grown;
                scratch_size = span;
            }
        }
        unsigned timestamp_option = timestamp ? object->state->receive_timestamp : 0;
        KernelTimespec arrival = {.nsec = -1};
#if defined(_WIN32) || defined(__APPLE__)
        if (tcp && writing && !atomic_load(&object->state->tcp_close)) {
            // A successful send following FIN can elicit the reset, hiding FIN from later probes.
            observe_tcp_end(object);
        }
#endif
        int unlocked = 1;
#ifdef __APPLE__
        // A nonblocking Darwin receive can consume the host error. Publish its guest
        // disposition before another holder can read SO_ERROR or attempt a write.
        unlocked = !tcp || urgent;
#elif !defined(_WIN32)
        // A continuation of a Linux receive may have to defer a consumed error.
        unlocked = !tcp || !moved;
#endif
        // Keep mappings stable between validating a window and committing its receive.
        // The native socket is nonblocking. Only the wait below drops the process locks.
        if (output) unlocked = 0;
        if (unlocked) socket_before_wait(sockets, object);
        if (writing) {
            result = send(handle, buffer, (int)size, mode);
            if (result < 0) result = -linux_error(net_error());
        } else {
            void *destination = probe || !span ? &probe_byte
                                : staged_read ? scratch : (char *)buffer + offset;
            result = host_socket_receive((uintptr_t)handle, destination, probe ? 1 : span, mode,
                                         NULL, NULL, timestamp_option ? &arrival : NULL);
        }
        if (unlocked) socket_after_wait(sockets, object);
        if (timestamp_option && arrival.nsec >= 0)
            *timestamp = (SocketReceiveTimestamp){.value = arrival, .option = timestamp_option};
        if (probe && result > 0) {
            result = 0;
            break;
        }
        if (tcp && !urgent) {
            int64_t native = result;
            result = tcp_transfer_result(object, result, writing, moved, size > offset);
            if (moved && native < 0 && !result) break;
        }
        if (result > 0) {
            moved = offset + (size_t)result;
            if (output && !peek) {
                size_t copied = socket_read_window(output, scratch, (size_t)result);
                moved = offset + copied;
                if (copied != (size_t)result) {
                    result = -LINUX_EFAULT;
                    break;
                }
            }
            // A full scratch window may leave queued data for this same logical receive.
            if (staged_read && !peek && !urgent && (size_t)result == span && moved < size) continue;
            if (moved >= target) break;
            if (peek) {
                if (final_peek || object->state->pending_error) break;
                int ready = wait_stream_peek(sockets, object, deadline);
                if (ready < 0) break;
                // Input may have arrived with FIN after the previous peek. Read the
                // terminal queue once more before returning a short result.
                final_peek = ready > 0;
                continue;
            }
            if (tcp) kernel_host_ready_refresh(&object->readiness);
            if (!tcp || !deadline || atomic_load(&object->state->receive_low_water) <= 1) continue;
            // A short native receive exhausted the queue for this attempt. New data must
            // satisfy the wake threshold before starting the next receive.
            result = -LINUX_EAGAIN;
        }
        if (peek && (result == 0 || result == -LINUX_EAGAIN)) {
            if (final_peek && moved) break;
            moved = 0;
        }
        // TCP gives queued stream bytes priority over an error deferred by a batch.
        if (!writing && !urgent && (result == 0 || result == -LINUX_EAGAIN) && object->state->pending_error) {
            if (!moved) result = -socket_take_pending_error(object);
            break;
        }
        if (writing && result == -LINUX_ENOTCONN) result = -LINUX_EPIPE;
#ifdef _WIN32
        // Winsock's nonblocking socket has no urgent byte to give (WSAEWOULDBLOCK) where Linux
        // has none either: EINVAL ("Yes this is right!", tcp_recv_urg).
        if (urgent && result == -LINUX_EAGAIN) result = -LINUX_EINVAL;
#endif
        if (!deadline || result != -LINUX_EAGAIN || (staged_read && moved && moved >= target)) break;
        if (tcp && !writing) {
            result = wait_stream_receive(sockets, object, deadline);
            if (result == -LINUX_EAGAIN) {
                // A timed receive can still copy bytes queued below the watermark at expiry.
                deadline = 0;
                continue;
            }
        } else {
            handle = object->handle;
            socket_before_wait(sockets, object);
            result = wait_socket(handle, writing, deadline);
            socket_after_wait(sockets, object);
        }
        if (result) break;
    }
    if (output && peek && moved) {
        moved = socket_read_window(output, scratch, moved);
        if (!moved) result = -LINUX_EFAULT;
    }
    kernel_call_free(scratch);
    if (moved) result = (int64_t)moved;
    if (result >= 0 && !(mode & MSG_PEEK)) kernel_host_ready_refresh(&object->readiness);
    return result;
}

static int64_t transfer(const void *context, GuestFdResource resource, void *buffer, size_t size, int writing) {
    const SocketTransfer *transfer = context;
    SocketObject *object = resource.metadata;
    if (object->type == LINUX_DGRAM) {
        struct sockaddr_storage peer;
        SocketLength peer_size = 0;
        return transfer_packet(transfer->sockets, object, buffer, size, &peer, &peer_size, transfer->flags, writing, NULL);
    }
    socket_state_lock(object);
    int64_t result = transfer_stream(transfer->sockets, object, buffer, size, transfer->flags, writing, NULL, NULL);
    socket_state_unlock(object);
    return result;
}

static int64_t datagram(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6], int writing) {
    uint64_t flags = args[3];
    unsigned allowed = LINUX_MSG_DONTWAIT |
                       (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK | LINUX_MSG_TRUNC | LINUX_MSG_WAITALL);
    // The error queue (IP_RECVERR) is always empty, as recvmsg finds it (inet_socket_message).
    if (!writing && (flags & LINUX_MSG_ERRQUEUE) && socket->family != LINUX_AF_UNIX) return -LINUX_EAGAIN;
    if (flags & ~(uint64_t)allowed) return -95;
    if (writing && args[2] > GUEST_STREAM_CHUNK) return -90;
    size_t size = (size_t)(args[2] <= GUEST_STREAM_CHUNK ? args[2] : GUEST_STREAM_CHUNK);
    GuestAddress buffer = {args[1]};
    unsigned access = writing ? GUEST_READ : GUEST_WRITE;
    if (guest_memory_prefix(sockets->memory, buffer, size, access) != size) return -14;

    struct sockaddr_storage peer = {0};
    SocketLength peer_size = 0;
    uint32_t capacity = 0;
    if (args[4]) {
        int error;
        if (writing) {
            if (args[5] > sizeof(peer)) return -22;
            error = read_address(sockets, args[4], (uint32_t)args[5], &peer, &peer_size);
        } else {
            error = output_capacity(sockets, args[5], LINUX_INET6_BYTES, &capacity);
            if (!error && !writable(sockets, args[4], capacity)) error = -14;
        }
        if (error) return error;
    }
    size_t staging_size = writing ? size : GUEST_STREAM_CHUNK;
    unsigned char *staged = kernel_call_alloc(staging_size ? staging_size : 1);
    if (!staged) return -12;
    if (writing && size) memcpy(staged, guest_memory_data(sockets->memory, buffer.value), size);
    int64_t result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size,
                                     (unsigned)flags, writing, NULL);
    if (!writing && result >= 0) {
        size_t count = (size_t)result < size ? (size_t)result : size;
        if (guest_memory_prefix(sockets->memory, buffer, count, GUEST_WRITE) != count) result = -14;
        if (result >= 0 && args[4]) {
            int error = peer_size ? write_address(sockets, args[4], args[5], capacity, &peer, NULL)
                                  : write_output(sockets, args[4], args[5], capacity, &peer, 0);
            if (error) result = error;
        }
        if (result >= 0) {
            if (count) memcpy(guest_memory_data(sockets->memory, buffer.value), staged, count);
            if (!(flags & LINUX_MSG_TRUNC)) result = (int64_t)count;
        }
    }
    kernel_call_free(staged);
    return result;
}

static int32_t tcp_inq_hint(SocketObject *socket) {
    uintptr_t native = (uintptr_t)socket->handle;
    int64_t queued = host_socket_stream_queued(native);
    if (queued < 0) queued = 0;
    uint8_t terminal = atomic_load(&socket->state->tcp_close);
    if (!terminal && host_socket_stream_received_fin(native))
        terminal = atomic_fetch_or(&socket->state->tcp_close, KERNEL_TCP_PEER_FIN) | KERNEL_TCP_PEER_FIN;
    if (terminal & KERNEL_TCP_PEER_FIN) ++queued;
    return queued > INT32_MAX ? INT32_MAX : (int32_t)queued;
}

typedef struct {
    uint64_t length;
    int32_t level, type;
} GuestSocketControlHeader;

_Static_assert(sizeof(GuestSocketControlHeader) == 16, "Linux cmsghdr ABI");

typedef struct {
    uint64_t address, available, used;
    uint32_t flags;
} GuestSocketControl;

static void append_socket_control(const GuestSockets *sockets, GuestSocketControl *control,
                                  int32_t level, int32_t type, const void *value, size_t size) {
    const size_t length = sizeof(GuestSocketControlHeader) + size;
    if (control->available < length) control->flags |= LINUX_MSG_CTRUNC;
    if (control->available < sizeof(GuestSocketControlHeader)) return;
    size_t copied = control->available < length ? (size_t)control->available : length;
    uint64_t address = control->address + control->used;
    // Linux reports the consumed data even if copying ancillary bytes to the guest faults.
    if (!writable(sockets, address, copied)) return;
    GuestSocketControlHeader header = {.length = copied, .level = level, .type = type};
    unsigned char *output = guest_memory_data(sockets->memory, address);
    memcpy(output, &header, sizeof(header));
    memcpy(output + sizeof(header), value, copied - sizeof(header));
    size_t aligned = (length + 7) & ~(size_t)7;
    uint64_t used = control->available < aligned ? control->available : aligned;
    control->used += used;
    control->available -= used;
}

static int socket_payload_access(const GuestSockets *sockets, GuestAddress address, size_t size,
                                 int writing, int stream_read) {
    // A stream receive checks access to each writable window just before using it.
    // At import, reject kernel addresses and wrapping ranges.
    if (stream_read) return guest_user_range(address, size);
    return guest_memory_prefix(sockets->memory, address, size, writing ? GUEST_READ : GUEST_WRITE) == size;
}

static size_t socket_stream_receive_limit(const GuestMemory *memory, int stream_read) {
    return stream_read ? (size_t)INT32_MAX & ~(memory->page_size - 1) : GUEST_STREAM_CHUNK;
}

static int64_t inet_socket_message(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6],
                                   int writing, SocketMessageInfo *info) {
    int packet = socket->type == LINUX_DGRAM;
    unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL :
                            LINUX_MSG_PEEK | LINUX_MSG_TRUNC | LINUX_MSG_WAITALL | LINUX_MSG_CMSG_CLOEXEC);
    uint64_t flags = args[2];
    if ((uint32_t)flags & 0x80000000u) return -LINUX_EINVAL; // MSG_CMSG_COMPAT, a 32-bit call's
    if (!packet) allowed |= LINUX_MSG_OOB | LINUX_MSG_CTRUNC;
    if (!writing && socket->family != LINUX_AF_UNIX) allowed |= LINUX_MSG_ERRQUEUE;
    if (flags & ~(uint64_t)allowed) return -95;

    GuestSocketMessage message;
    uint64_t address = args[1];
    int error = read_value(sockets, address, &message, sizeof(message));
    if (error) return error;
    if (!writing && !writable(sockets, address, sizeof(message))) return -14;
    if (message.name && (int32_t)message.name_length < 0) return -LINUX_EINVAL; // __copy_msghdr
    if (writing && message.control_length) return -95;
    if (message.vector_count > GUEST_SOCKET_IOV_MAX) return -LINUX_EMSGSIZE;
    GuestIOVec vectors[GUEST_SOCKET_IOV_MAX];
    error = read_value(sockets, message.vectors, vectors, (size_t)message.vector_count * sizeof(*vectors));
    if (error) return error;

    struct sockaddr_storage peer = {0};
    SocketLength peer_size = 0;
    uint32_t capacity = message.name_length < LINUX_INET6_BYTES ? message.name_length : LINUX_INET6_BYTES;
    if (message.name && packet) {
        if (writing) {
            error = read_address(sockets, message.name, message.name_length, &peer, &peer_size);
            if (error) return error;
        } else if (!writable(sockets, message.name, capacity)) return -14;
    } else if (message.name && writing) {
        if (message.name_length > sizeof(peer)) return -LINUX_EINVAL;
        error = read_value(sockets, message.name, &peer, message.name_length);
        if (error) return error;
    }

    int stream_read = !packet && !writing;
    int discard = stream_read && (flags & LINUX_MSG_TRUNC);
    size_t limit = socket_stream_receive_limit(sockets->memory, stream_read);
    int clipped = 0;
    size_t size = 0;
    size_t count = (size_t)message.vector_count;
    for (size_t i = 0; i < count; ++i) {
        GuestIOVec *vector = &vectors[i];
        if (vector->length > INT64_MAX) return -LINUX_EINVAL;
        if (stream_read && !socket_payload_access(sockets, vector->base, (size_t)vector->length, 0, 1))
            return -LINUX_EFAULT;
        if (vector->length > limit - size) {
            if (writing && packet) return -90;
            clipped = 1;
            vector->length = limit - size;
        }
        size_t length = (size_t)vector->length;
        if (!stream_read && !socket_payload_access(sockets, vector->base, length, writing, 0))
            return -14;
        size += length;
    }
    if (flags & LINUX_MSG_ERRQUEUE) return -LINUX_EAGAIN; // no Internet error queue

    size_t staging_size = !writing && packet ? GUEST_STREAM_CHUNK : size;
    if (!packet && !writing && (flags & LINUX_MSG_OOB) && !size) staging_size = 1;
    SocketReadCursor cursor = {.memory = sockets->memory, .vectors = vectors, .count = count};
    SocketReadCursor *output = stream_read && !discard && size ? &cursor : NULL;
    unsigned char *staged = discard || output ? NULL : kernel_call_alloc(staging_size ? staging_size : 1);
    if (!discard && !output && !staged) return -12;
    if (writing) {
        size_t offset = 0;
        for (size_t i = 0; i < count; ++i) {
            size_t length = (size_t)vectors[i].length;
            if (length) memcpy(staged + offset, guest_memory_data(sockets->memory, vectors[i].base.value), length);
            offset += length;
        }
    }
    int64_t result;
    int32_t inq = -1;
    SocketReceiveTimestamp timestamp = {0};
    if (packet) {
        result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size, (unsigned)flags, writing,
                                 writing ? NULL : &timestamp);
    } else {
        socket_state_lock(socket);
        result = transfer_stream(sockets, socket, staged, staging_size, (unsigned)flags, writing,
                                 writing ? NULL : &timestamp, output);
        if (!writing && result >= 0 && socket->state->receive_inq) inq = tcp_inq_hint(socket);
        socket_state_unlock(socket);
        if (writing && result == -LINUX_EPIPE && !(flags & LINUX_MSG_NOSIGNAL))
            kernel_signal_broken_pipe(kernel_current);
    }
    if (writing && result >= 0 && info) info->short_send = clipped || (size_t)result < size;
    if (!writing && result >= 0) {
        size_t received = (size_t)result < size ? (size_t)result : size;
        size_t offset = 0;
        if (!writable(sockets, address, sizeof(message))) result = -14;
        for (size_t i = 0; !stream_read && result >= 0 && i < count && offset < received; ++i) {
            size_t length = (size_t)vectors[i].length;
            if (length > received - offset) length = received - offset;
            if (!writable(sockets, vectors[i].base.value, length)) result = -14;
            else if (length) memcpy(guest_memory_data(sockets->memory, vectors[i].base.value), staged + offset, length);
            offset += length;
        }
        if (result >= 0 && packet && message.name && peer_size) {
            error = write_address(sockets, message.name, address + offsetof(GuestSocketMessage, name_length),
                                  capacity, &peer, NULL);
            if (error) result = error;
        }
        if (result >= 0) {
            uint32_t output_flags = (uint32_t)flags & LINUX_MSG_CMSG_CLOEXEC;
            if ((size_t)result > size) output_flags |= LINUX_MSG_TRUNC;
            if (!packet && result > 0 && (flags & LINUX_MSG_OOB)) output_flags |= LINUX_MSG_OOB;
            GuestSocketControl control = {.address = message.control,
                .available = message.control ? message.control_length : 0, .flags = output_flags};
            if (timestamp.option) {
                int64_t value[2] = {timestamp.value.sec, timestamp.value.nsec};
                if (timestamp.option == LINUX_SO_TIMESTAMP || timestamp.option == LINUX_SO_TIMESTAMP_NEW)
                    value[1] /= 1000;
                append_socket_control(sockets, &control, LINUX_SOL_SOCKET, (int32_t)timestamp.option,
                                      value, sizeof(value));
            }
            if (inq >= 0) append_socket_control(sockets, &control, LINUX_TCP, LINUX_TCP_INQ, &inq, sizeof(inq));
            uint32_t no_name = 0;
            if (packet ? !message.name || !peer_size : message.name != 0)
                memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, name_length)),
                       &no_name, sizeof(no_name));
            memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, control_length)),
                   &control.used, sizeof(control.used));
            memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, flags)),
                   &control.flags, sizeof(control.flags));
            if (info) info->received_flags = control.flags;
            if (!packet || !(flags & LINUX_MSG_TRUNC)) result = (int64_t)received;
        }
    }
    kernel_call_free(staged);
    return result;
}

static int64_t tcp_receive_guest(const GuestSockets *sockets, SocketObject *socket, SocketReadCursor *output,
                                 size_t size, unsigned flags) {
    int discard = flags & LINUX_MSG_TRUNC;
    socket_state_lock(socket);
    int64_t result = transfer_stream(sockets, socket, NULL, size, flags, 0, NULL, size && !discard ? output : NULL);
    socket_state_unlock(socket);
    return result;
}

static int64_t transfer_guest(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                              size_t size, int writing, unsigned flags) {
    SocketObject *socket = resource.metadata;
    if (socket->type == LINUX_DGRAM && (size || writing))
        return datagram(sockets, socket, (const uint64_t[6]){0, address.value, size, flags}, writing);
    if (!writing && socket_is_tcp(socket)) {
        GuestIOVec vector = {.base = address, .length = size};
        SocketReadCursor output = {.memory = sockets->memory, .vectors = &vector, .count = 1};
        return tcp_receive_guest(sockets, socket, &output, size, flags);
    }
    SocketTransfer context = {sockets, flags};
    return guest_stream_rw(sockets->memory, resource, address, size, writing, transfer, &context);
}

int64_t guest_socket_rw(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                        size_t size, int writing) {
    if (!size && !writing && socket_is_tcp(resource.metadata)) return 0;
    return transfer_guest(sockets, resource, address, size, writing, 0);
}

int64_t guest_socket_writev(const GuestSockets *sockets, GuestFdResource resource,
                            const GuestIOVec *vectors, size_t count) {
    SocketTransfer context = {sockets, 0};
    return guest_stream_writev(sockets->memory, resource, vectors, count, transfer, &context);
}

int64_t guest_socket_readv(const GuestSockets *sockets, GuestFdResource resource,
                           const GuestIOVec *vectors, size_t count) {
    SocketTransfer context = {sockets, 0};
    return guest_stream_readv(sockets->memory, resource, vectors, count, transfer, &context);
}

// ---- As an open file ----------------------------------------------------------------------------
// What core/fd/sys_file.c asks of any open file: read and write as recv and send without flags,
// which wait as the socket's blocking mode says, with the process locks dropped (GuestSockets).

static int64_t socket_transfer(SocketObject *socket, void *buffer, size_t size, int writing) {
    SocketTransfer context = {&socket->waits, 0};
    return transfer(&context, (GuestFdResource){.metadata = socket}, buffer, size, writing);
}

static int64_t socket_read(void *obj, void *buffer, size_t size, unsigned flags) {
    (void)flags;
    return socket_transfer(obj, buffer, size, 0);
}

static int socket_read_guest(void *obj, const GuestMemory *memory, const GuestIOVec *vectors,
                             size_t count, int64_t *result) {
    SocketObject *socket = obj;
    if (!socket_is_tcp(socket)) return 0;
    size_t limit = socket_stream_receive_limit(memory, 1);
    size_t size = 0;
    for (size_t i = 0; i < count && size < limit; ++i) {
        size_t remaining = limit - size;
        size += vectors[i].length < remaining ? (size_t)vectors[i].length : remaining;
    }
    SocketReadCursor output = {.memory = memory, .vectors = vectors, .count = count};
    *result = size ? tcp_receive_guest(&socket->waits, socket, &output, size, 0) : 0;
    return 1;
}

static int64_t socket_write(void *obj, const void *buffer, size_t size, unsigned flags) {
    (void)flags;
    SocketObject *socket = obj;
    if (!size && socket->type != LINUX_DGRAM) return 0;
    return socket_transfer(socket, (void *)buffer, size, 1);
}

static KernelWaiterQueue *socket_wait_queue(void *obj, int writing) {
    SocketObject *socket = obj;
    (void)writing;
    if (socket_is_tcp(socket) && dial_state(socket) == KERNEL_SOCKET_DIAL_PENDING) {
        dial_watch(socket);
        kernel_wake_arm(socket->instance->wake, socket->watch.point);
        return &socket->watch.queue;
    }
    if (socket_is_tcp(socket)) return &socket->tcp_waiters;
    if (!socket_is_udp(socket)) return NULL;
    if (!socket->watch.point && share_socket(socket) <= 0) return NULL;
    kernel_wake_arm(socket->instance->wake, socket->watch.point);
    return &socket->watch.queue;
}

static uint32_t socket_poll_mask(void *obj) {
    return guest_socket_poll((GuestFdResource){.metadata = obj}, GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_RDHUP);
}

static int socket_get_flags(void *obj) {
    return KOPEN_RDWR | (socket_flags(obj) & GUEST_EVENT_NONBLOCK ? KOPEN_NONBLOCK : 0);
}

static int socket_set_flags(void *obj, unsigned flags) {
    socket_nonblock(obj, flags & KOPEN_NONBLOCK ? GUEST_EVENT_NONBLOCK : 0);
    return 0;
}

static int socket_stat(void *obj, KernelStat *out) {
    *out = (KernelStat){.ino = ((SocketObject *)obj)->inode, .mode = 0140777, .nlink = 1,
                        .uid = guest_effective_uid(), .gid = guest_effective_gid(), .blksize = 4096};
    return 0;
}

static int socket_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(socket_stat, obj, out, cap);
}

static int64_t socket_ioctl(void *obj, uint32_t request, void *arg) {
    SocketObject *socket = obj;
    switch (request) {
    case KERNEL_SIOCGSTAMP: case KERNEL_SIOCGSTAMP_NEW:
    case KERNEL_SIOCGSTAMPNS: case KERNEL_SIOCGSTAMPNS_NEW: {
        if (!socket_is_udp(socket)) return -LINUX_ENOTTY;
        socket_state_lock(socket);
        int valid = socket->state->packet_stamp_valid;
        KernelTimespec stamp = socket->state->packet_stamp;
        socket_state_unlock(socket);
        if (!valid) return -LINUX_ENOENT;
        int64_t time[2] = {stamp.sec, stamp.nsec};
        if (request == KERNEL_SIOCGSTAMP || request == KERNEL_SIOCGSTAMP_NEW) time[1] /= 1000;
        memcpy(arg, time, sizeof(time));
        return 0;
    }
    }
    int udp = socket_is_udp(socket);
    if (request != KERNEL_FIONREAD || (!udp && !socket_is_tcp(socket))) return -LINUX_ENOTTY;

    socket_state_lock(socket);
    int64_t queued = 0;
    if (udp) queued = socket_queued_datagram(socket);
    else if (socket->state->listening) queued = -LINUX_EINVAL;
    else if (!socket->egress || socket->egress->state == EGRESS_READY) {
        queued = tcp_sync_transport(socket);
        if (!queued) queued = host_socket_stream_queued((uintptr_t)socket->handle);
    }
    socket_state_unlock(socket);
    if (queued < 0) return queued;

    int32_t bytes = queued > INT32_MAX ? INT32_MAX : (int32_t)queued;
    memcpy(arg, &bytes, sizeof(bytes));
    return 0;
}

// Called with the socket description locked. A latched guest error precedes the host's error.
static int socket_take_error(SocketObject *socket) {
    if (atomic_load(&socket->state->tcp_refusal)) return tcp_take_refusal(socket);
    int pending = socket_take_pending_error(socket);
    if (pending) return pending;
    if (socket_is_udp(socket) && (pending = udp_take_error(socket))) return pending;
    int error = tcp_sync_transport(socket);
    if (error) return error;
    unsigned dial = dial_state(socket);
    if (dial == KERNEL_SOCKET_DIAL_PENDING) return 0;
    if (dial == KERNEL_SOCKET_DIAL_FAILED) return dial_take_error(socket);
    SocketEgress *egress = socket->egress;
    if (socket->type == LINUX_STREAM && egress && (!socket->status || egress->state != EGRESS_READY)) {
        // An established shared tunnel gets SO_ERROR from the host in every holder.
        handshake_step(egress, socket->handle);
        int error = egress->state == EGRESS_FAILED ? egress->error : 0;
        egress->error = 0;
        return error;
    }
    int tcp = socket_is_tcp(socket) && !socket->state->listening;
    if (tcp && (atomic_load(&socket->state->tcp_close) & KERNEL_TCP_RESET_PENDING))
        return take_tcp_reset(socket);
    int value = host_take_socket_error(socket->handle);
    if (value < 0) return value;
#if defined(_WIN32) || defined(__APPLE__)
    if (tcp && value == LINUX_ECONNRESET) return take_tcp_reset(socket);
#endif
#ifdef _WIN32
    if (tcp && !value && observe_tcp_end(socket) == -LINUX_ECONNRESET)
        return take_tcp_reset(socket);
    // Some Winsock providers retain a failed connect error after SO_ERROR.
    int previous = socket->state->reported_error;
    socket->state->reported_error = value;
    if (value == previous) value = 0;
#endif
    return value;
}

static int native_socket_error(void *obj, int error) {
    SocketObject *socket = obj;
    socket_state_lock(socket);
    int result = 0;
    if (error) socket->state->pending_error = error;
    else result = socket_take_error(socket);
    socket_state_unlock(socket);
    return result;
}

static const KernelFileOps socket_file_ops = {
    .description_created = socket_description_created,
    .scope = KSCOPE_DESCRIPTION,
    .fork_prepare = socket_fork_prepare,
    .after_fork = socket_after_fork,
    .poll_description = socket_poll_description,
    .check_empty_write = 1,
    .waits = 1,
    .read = socket_read,
    .read_guest = socket_read_guest,
    .write = socket_write,
    .ioctl = socket_ioctl,
    .poll_mask = socket_poll_mask,
    .wait_queue = socket_wait_queue,
    .get_flags = socket_get_flags,
    .set_flags = socket_set_flags,
    .stat = socket_stat,
    .socket_error = native_socket_error,
    .describe = socket_describe,
};

// ---- The instance's loopback network ------------------------------------------------------------
// TCP and UDP sockets on the guest's own addresses (127.0.0.0/8, ::1, the wildcard and eth0's
// address: kernel_net_classify) belong to the instance (core/net/loopback.h). Each is a host socket
// on the host's loopback, at a port the host picks, and the instance's table holds the guest's name
// for it. Guest names are turned into host addresses on the way in (bind, listen, connect, sendto)
// and back on the way out (accept, recvfrom, getsockname, getpeername). Data and shutdown use
// the host socket. The open description also tracks guest errors deferred by a receive batch.
// A destination outside goes to the host as it is.

// The calling process's instance, when it has a loopback network and `socket` is an internet one.
static Instance *loopback_of(const SocketObject *socket) {
    KernelTask *task = kernel_current;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    if (!instance || !instance->loopback) return NULL;
    return socket->family == LINUX_AF_INET || socket->family == LINUX_AF_INET6 ? instance : NULL;
}

static Instance *native_loopback_instance(void) {
    KernelTask *task = kernel_current;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    return instance && !instance->loopback && instance->inet_sockets ? instance : NULL;
}

static uint8_t loopback_protocol(const SocketObject *socket) {
    return socket->type == LINUX_DGRAM ? KERNEL_LOOPBACK_UDP : KERNEL_LOOPBACK_TCP;
}

static int64_t loopback_call(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                             KernelLoopbackName *other) {
    KernelLoopbackName unused;
    return instance->loopback(instance, operation, name, other ? other : &unused);
}

// A host sockaddr as the guest's socket address; returns its Linux family, 0 for another.
static unsigned sockaddr_of(const struct sockaddr_storage *native, KernelNetSockaddr *out) {
    KernelNetEndpoint endpoint;
    endpoint_of(native, &endpoint);
    if (!endpoint.family) return 0;
    *out = (KernelNetSockaddr){kernel_net_endpoint_address(&endpoint), endpoint.port};
    return native->ss_family == AF_INET ? LINUX_AF_INET : LINUX_AF_INET6;
}

// A socket address as a host sockaddr of a socket of Linux family `family` (IPv4 v4-mapped in an
// IPv6 one). Returns its size, 0 when an IPv4 socket cannot hold it.
static SocketLength native_sockaddr(const KernelNetSockaddr *name, unsigned family, struct sockaddr_storage *out) {
    KernelNetEndpoint endpoint = kernel_net_endpoint_at(&name->address, name->port);
    SocketLength size;
    return native_of(&endpoint, family, out, &size) ? 0 : size;
}

static KernelNetAddress loopback_address(int ipv6) {
    KernelNetAddress address = {{0}};
    if (!ipv6) return kernel_net_ipv4((const uint8_t[4]){127, 0, 0, 1});
    address.bytes[15] = 1;
    return address;
}

static KernelNetAddress wildcard(unsigned family) {
    KernelNetAddress any = {{0}};
    return family == LINUX_AF_INET ? kernel_net_ipv4((const uint8_t[4]){0}) : any;
}

// The address a packet from a socket bound to the wildcard comes from: the loopback address of the
// destination's kind.
static KernelNetAddress source_for(const KernelNetAddress *bound, const KernelNetAddress *destination) {
    if (kernel_net_classify(bound) != KERNEL_NET_ANY) return *bound;
    if (kernel_net_classify(destination) == KERNEL_NET_GUEST) return *destination;
    return loopback_address(!kernel_net_is_ipv4(destination));
}

// Look up exact instance endpoints only. The host still selects receivers for
// wildcard, shared-port and non-instance traffic.
static KernelNetSockaddr native_loopback_binding(NativeSocket handle) {
    KernelNetSockaddr local = {0};
    struct sockaddr_storage address;
    SocketLength length = sizeof(address);
    if (getsockname(handle, (struct sockaddr *)&address, &length) || !sockaddr_of(&address, &local) ||
        kernel_net_classify(&local.address) != KERNEL_NET_LOOPBACK) return (KernelNetSockaddr){0};
    int reuse = 0;
    length = sizeof(reuse);
    if (getsockopt(handle, SOL_SOCKET, SO_REUSEADDR, (char *)&reuse, &length) || reuse)
        return (KernelNetSockaddr){0};
#ifdef SO_REUSEPORT
    length = sizeof(reuse);
    if (getsockopt(handle, SOL_SOCKET, SO_REUSEPORT, (char *)&reuse, &length) || reuse)
        return (KernelNetSockaddr){0};
#endif
    return local;
}

static void native_tcp_publish_reservation(SocketObject *socket, KernelNetSockaddr local) {
    if (!local.port) return;
    kernel_tcp_reservation_update(socket->instance, socket->description, local);
    socket->state->tcp_native_reserved = 1;
}

static KernelNetSockaddr native_tcp_withdraw_reservation(SocketObject *socket) {
    if (!socket->state->tcp_native_reserved) return (KernelNetSockaddr){0};
    socket->state->tcp_native_reserved = 0;
    return kernel_tcp_reservation_update(socket->instance, socket->description, (KernelNetSockaddr){0});
}

static void native_tcp_bound(SocketObject *socket, Instance *instance, NativeSocket handle) {
    KernelNetSockaddr local = native_loopback_binding(handle);
    if (!local.port) return;
    // A reservation needs the description's lifetime even before any transport
    // can be handed off. Keep the process lock while promoting its local state.
    if (!socket->status) {
        if (publish_socket_state(socket, instance) <= 0) return;
        socket_state_lock(socket);
    }
    native_tcp_publish_reservation(socket, local);
}

static int native_tcp_destination_reserved(SocketObject *socket, const struct sockaddr_storage *address) {
    Instance *instance = native_loopback_instance();
    KernelNetSockaddr peer;
    return instance && sockaddr_of(address, &peer) == socket->family && peer.port &&
           kernel_net_classify(&peer.address) == KERNEL_NET_LOOPBACK &&
           kernel_tcp_reservation_contains(instance, &peer, socket->description);
}

static int native_inet_bind(Instance *instance, NativeSocket handle, const struct sockaddr_storage *address,
                            SocketLength size) {
    if (!bind(handle, (const struct sockaddr *)address, size)) return 0;
    int error = linux_error(net_error());
    // A worker can finish exiting before the broker runs its lifetime event.
    if (error != LINUX_EADDRINUSE || !instance || !instance->reap_guarded_handles ||
        instance->reap_guarded_handles(instance)) return -error;
    return bind(handle, (const struct sockaddr *)address, size) ? -linux_error(net_error()) : 0;
}

// Ingress admission belongs to the receive queue. Producers read this configuration under
// the queue lock, since they can already hold a different socket description's lock.
static void udp_update_ingress(SocketObject *socket) {
    KernelSocketState *state = socket->state;
    int native_binding = state->udp_native_loopback_bound;
    if (!socket->instance || (!state->net.bound && !native_binding)) return;
    KernelNetSockaddr local = native_binding ? native_loopback_binding(socket->handle) : (KernelNetSockaddr){0};
    // A socket that allowed sharing may already have other sockets bound to its port.
    // Turning the reuse flag back off does not reinstate an exclusive binding.
    if (native_binding && !local.port) state->udp_native_loopback_bound = 0;
    KernelNetSockaddr peer = state->net.peer;
    int connected = udp_connected(socket);
    if (!state->net.connected && state->routed_peer.family) peer = state->routed_peer.address;
    else if (!state->net.connected && state->udp_native_connected) {
        struct sockaddr_storage native;
        SocketLength length = sizeof(native);
        if (!getpeername(socket->handle, (struct sockaddr *)&native, &length) && sockaddr_of(&native, &peer) &&
            !native_binding && kernel_net_classify(&peer.address) == KERNEL_NET_LOOPBACK)
            peer.address = kernel_net_gateway_address();
    }
    int bytes = state->rcvbuf;
    if (bytes <= 0) {
        SocketLength length = sizeof(bytes);
        if (getsockopt(socket->handle, SOL_SOCKET, SO_RCVBUF, (char *)&bytes, &length) || bytes <= 0)
            bytes = 212992;
    }
    kernel_udp_ingress_set(socket->instance, socket->description, local, peer, connected, (size_t)bytes);
}

static int native_loopback_send(SocketObject *socket, const struct sockaddr_storage *to,
                                const void *bytes, size_t size, int64_t *result) {
    Instance *instance = native_loopback_instance();
    if (!instance) return 0;
    struct sockaddr_storage connected;
    SocketLength length = sizeof(connected);
    if (socket->state->udp_native_connected) {
        if (getpeername(socket->handle, (struct sockaddr *)&connected, &length)) return 0;
        if (!to) to = &connected;
    }
    KernelNetSockaddr destination;
    if (!to || !sockaddr_of(to, &destination) || !destination.port ||
        kernel_net_classify(&destination.address) != KERNEL_NET_LOOPBACK) return 0;
    if (socket->state->udp_native_connected && to != &connected) {
        KernelNetSockaddr peer;
        if (!sockaddr_of(&connected, &peer) || !kernel_net_sockaddr_equal(&destination, &peer)) return 0;
    }
    KernelObjectId receiver = kernel_udp_native_receiver(instance, &destination);
    if (!kernel_object_valid(receiver)) return 0;
    int error = udp_io_error(socket);
    if (error) {
        *result = -error;
        return 1;
    }
    if (size > (kernel_net_is_ipv4(&destination.address) ? 65507u : 65527u)) {
        *result = -LINUX_EMSGSIZE;
        return 1;
    }
    // Reserve the source port on the host even when the packet stays in this instance.
    // A native endpoint can reply to that port through the host socket.
    if (bind_any(socket)) return 0;
    struct sockaddr_storage address;
    length = sizeof(address);
    KernelSocketPeer sender = {0};
    if (getsockname(socket->handle, (struct sockaddr *)&address, &length) ||
        !sockaddr_of(&address, &sender.address) || !sender.address.port ||
        kernel_net_is_ipv4(&sender.address.address) != kernel_net_is_ipv4(&destination.address)) return 0;
    KernelNetClass source = kernel_net_classify(&sender.address.address);
    if (source != KERNEL_NET_ANY && source != KERNEL_NET_LOOPBACK) return 0;
    sender.address.address = source_for(&sender.address.address, &destination.address);
    error = kernel_udp_native_enqueue(instance, receiver, &destination, sender, bytes, size, udp_arrival());
    if (error && error != -LINUX_ENOBUFS) return 0;
    *result = (int64_t)size;
    return 1;
}

// Whether nothing on the host holds `host` any more: the host socket that did is closed in every
// process of the instance. It binds the address itself to find out; with SO_REUSEADDR on POSIX
// hosts, which gets past connections in TIME_WAIT that a listener left, not past a live socket.
static int host_name_free(uint8_t protocol, const KernelNetSockaddr *host) {
    unsigned family = kernel_net_is_ipv4(&host->address) ? LINUX_AF_INET : LINUX_AF_INET6;
    struct sockaddr_storage native;
    SocketLength size = native_sockaddr(host, family, &native);
    NativeSocket probe = socket(family == LINUX_AF_INET ? AF_INET : AF_INET6,
                                protocol == KERNEL_LOOPBACK_UDP ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (probe == BAD_SOCKET) return 0;
#ifndef _WIN32
    int enabled = 1;
    (void)setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
#endif
    int free_name = !bind(probe, (const struct sockaddr *)&native, size);
    close_socket(probe);
    return free_name;
}

static int loopback_name_gone(Instance *instance, const KernelLoopbackName *name) {
    if (name->protocol == KERNEL_LOOPBACK_TCP && kernel_object_valid(name->description))
        return !kernel_object_live(instance->objects, name->description);
    return name->host.port && host_name_free(name->protocol, &name->host);
}

// Frees the names in the table whose host sockets are gone: those of processes that ended or
// closed them without telling the instance (close_guest_socket does when it can).
static void loopback_sweep(Instance *instance) {
    KernelLoopbackName cursor = {0}, name;
    while (!loopback_call(instance, KERNEL_LOOPBACK_NEXT, &cursor, &name)) {
        cursor.id = name.id;
        if (loopback_name_gone(instance, &name))
            loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
    }
}

// Applies BIND or LISTEN; a name in the way whose host socket is gone is freed and the operation
// tried again.
static int64_t loopback_claim(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name) {
    KernelLoopbackName request = *name, other;
    int64_t result = -LINUX_EADDRINUSE;
    for (int attempt = 0; attempt < 8; ++attempt) {
        *name = request;
        result = loopback_call(instance, operation, name, &other);
        if (result == -LINUX_ENOBUFS && !attempt) loopback_sweep(instance);
        else if (result != -LINUX_EADDRINUSE || !other.id || !loopback_name_gone(instance, &other))
            break;
        else loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &other, NULL);
    }
    return result == -LINUX_ENOBUFS ? -LINUX_EADDRINUSE : result;
}

static int loopback_bind_transport(SocketObject *socket, Instance *instance, KernelLoopbackName *name) {
    KernelNetClass kind = kernel_net_classify(&name->guest.address);
    // Where the host socket goes: the published address; or the host's loopback, of the guest
    // name's kind (an IPv6 wildcard that covers IPv4 as 127.0.0.1, which IPv6 sockets reach
    // v4-mapped). A UDP socket on a wildcard takes the host's wildcard, so that it can also send
    // outside: datagrams that come to it from the host's loopback pass the table like any other.
    KernelNetSockaddr at = {.address = loopback_address(0)};
    int ipv6_only = !kernel_net_is_ipv4(&name->guest.address) &&
                    (kind == KERNEL_NET_LOOPBACK || (name->flags & KERNEL_LOOPBACK_V6ONLY));
    if (name->flags & KERNEL_LOOPBACK_PUBLISHED) at = name->host;
    else if (ipv6_only) at.address = loopback_address(1);
    else if (name->protocol == KERNEL_LOOPBACK_UDP && kind != KERNEL_NET_LOOPBACK) at.address = wildcard(LINUX_AF_INET);
    struct sockaddr_storage native;
    SocketLength size = native_sockaddr(&at, socket->family, &native);
#ifndef _WIN32
    // A published TCP port is a well-known host port, which the previous holder's connections may
    // still hold in TIME_WAIT.
    if ((name->flags & KERNEL_LOOPBACK_PUBLISHED) && name->protocol == KERNEL_LOOPBACK_TCP) {
        int enabled = 1;
        (void)setsockopt(socket->handle, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    }
#endif
    SocketLength length = sizeof(native);
    if (!size) return -LINUX_EAFNOSUPPORT;
    if (bind(socket->handle, (const struct sockaddr *)&native, size) ||
        getsockname(socket->handle, (struct sockaddr *)&native, &length)) return -linux_error(net_error());
    // A host wildcard is reached at the host's loopback.
    sockaddr_of(&native, &name->host);
    if (kernel_net_classify(&name->host.address) == KERNEL_NET_ANY) name->host.address = loopback_address(0);
    return (int)loopback_call(instance, KERNEL_LOOPBACK_ATTACH, name, NULL);
}

// A private TCP bind reserves a guest name. Attach a host address when a
// connection or listener needs a transport. UDP and published ports bind now.
static int loopback_bind(SocketObject *socket, Instance *instance, KernelNetSockaddr wanted) {
    if (socket->state->net.bound) return -LINUX_EINVAL;
    if (kernel_net_classify(&wanted.address) == KERNEL_NET_OUTSIDE) return -LINUX_EADDRNOTAVAIL;
    if (socket->family == LINUX_AF_INET && !kernel_net_is_ipv4(&wanted.address)) return -LINUX_EAFNOSUPPORT;
    uint8_t protocol = loopback_protocol(socket);
    if (!socket->status) {
        int shared = protocol == KERNEL_LOOPBACK_TCP ? publish_socket_state(socket, instance) : share_socket(socket);
        if (shared < 0) return shared;
        if (shared) socket_state_lock(socket);
    }
    unsigned options = socket->state->net.options;
    if (socket->family == LINUX_AF_INET || kernel_net_is_ipv4(&wanted.address)) options &= ~KERNEL_LOOPBACK_V6ONLY;
    KernelLoopbackName name = {.protocol = protocol, .flags = (uint8_t)options, .guest = wanted,
                               .family = (uint8_t)socket->family, .description = socket->description};
    int result = (int)loopback_claim(instance, KERNEL_LOOPBACK_BIND, &name);
    if (result) return result;
    if (name.protocol == KERNEL_LOOPBACK_UDP || (name.flags & KERNEL_LOOPBACK_PUBLISHED)) {
        result = loopback_bind_transport(socket, instance, &name);
        if (result) {
            loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
            return result;
        }
    }
    socket->state->net.id = name.id;
    socket->state->net.published = (name.flags & KERNEL_LOOPBACK_PUBLISHED) != 0;
    socket->state->net.bound = 1;
    socket->state->net.bound_flags = name.flags;
    socket->state->net.local = name.guest;
    socket->state->net.host = name.host;
    socket->state->tcp_refused_local = (KernelNetSockaddr){0};
    if (name.protocol == KERNEL_LOOPBACK_UDP) udp_update_ingress(socket);
    return 0;
}

static int loopback_ensure_tcp_transport(SocketObject *socket, Instance *instance) {
    KernelInetNames *names = &socket->state->net;
    if (names->host.port) return 0;
    KernelLoopbackName name = {.id = names->id, .protocol = KERNEL_LOOPBACK_TCP,
                               .flags = names->bound_flags, .guest = names->local};
    int result = loopback_bind_transport(socket, instance, &name);
    if (!result) names->host = name.host;
    return result;
}

static int udp_autobind(SocketObject *socket) {
    Instance *instance = loopback_of(socket);
    if (!instance) return bind_any(socket);
    if (socket->state->net.bound) return 0;
    struct sockaddr_storage native;
    int family = socket->family == LINUX_AF_INET ? AF_INET : AF_INET6;
    int length = host_socket_udp_local((uintptr_t)socket->handle, family, &native, sizeof(native));
    if (length < 0) return length;
    KernelNetSockaddr local;
    if (sockaddr_of(&native, &local) && local.port) return 0;
    return loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
}

// Forgets the socket's name when it closes: at once for a TCP connection's, which only reserves its
// port (its host side may wait in TIME_WAIT), and otherwise once no process holds the host socket.
static void loopback_release(SocketObject *socket, const KernelInetNames *names) {
    Instance *instance = socket->instance ? socket->instance : loopback_of(socket);
    if (!instance || !instance->loopback || !names->id) return;
    KernelLoopbackName name = {.id = names->id};
    if ((loopback_protocol(socket) == KERNEL_LOOPBACK_TCP && (socket->status || names->connected)) ||
        host_name_free(loopback_protocol(socket), &names->host))
        loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
}

// bind(2) on a socket of the instance.
static int loopback_bind_guest(SocketObject *socket, Instance *instance, const struct sockaddr_storage *address) {
    KernelNetSockaddr wanted;
    unsigned family = sockaddr_of(address, &wanted);
    if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
    int result = loopback_bind(socket, instance, wanted);
    if (!result && socket_is_tcp(socket)) socket->state->net.explicit_bind = 1;
    return result;
}

static int loopback_listen(SocketObject *socket, Instance *instance) {
    if (socket->type != LINUX_STREAM) return -LINUX_EOPNOTSUPP;
    int error = socket->state->net.bound ? 0 : loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
    if (error) return error;
    if (socket->state->net.id) {
        error = loopback_ensure_tcp_transport(socket, instance);
        if (error) return error;
        KernelLoopbackName name = {.id = socket->state->net.id};
        int64_t result = loopback_claim(instance, KERNEL_LOOPBACK_LISTEN, &name);
        if (result) return (int)result;
#ifndef _WIN32
        // Connections this listener accepts inherit it, so that their TIME_WAIT does not keep the
        // listener's host address taken once it closes (host_name_free).
        int enabled = 1;
        (void)setsockopt(socket->handle, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
#endif
    }
    return 0;
}

// A host socket of its own for a TCP socket bound in the loopback network that connects outside:
// the host socket on the host's loopback cannot. Its guest name goes; getsockname then reports the
// guest's own address with the port the host picks.
static int loopback_leave(SocketObject *object, Instance *instance) {
    if (kernel_net_classify(&object->state->net.local.address) == KERNEL_NET_LOOPBACK) return -LINUX_ENETUNREACH;
    if (object->type != LINUX_STREAM) return 0; // a UDP socket on a wildcard is on the host's wildcard
    if (object->state->net.host.port) {
        NativeSocket fresh;
        int error = open_inet_handle(object->family, LINUX_STREAM, &fresh);
        if (error) return error;
        error = configure_handle(fresh);
        if (error) {
            close_socket(fresh);
            return error;
        }
        if ((error = replace_handle(object, fresh))) return error;
    }
    KernelLoopbackName name = {.id = object->state->net.id};
    loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
    object->state->net = (KernelInetNames){.options = object->state->net.options};
    return 0;
}

// The host address that a connection or datagram to guest name *destination reaches, as a host
// sockaddr of this socket: LOOPBACK_DROP when no socket of the instance has it. A wildcard
// destination is the loopback address, as on Linux.
static int loopback_route(SocketObject *socket, Instance *instance, KernelNetSockaddr *destination,
                          KernelLoopbackName *target, struct sockaddr_storage *native, SocketLength *size) {
    if (kernel_net_classify(&destination->address) == KERNEL_NET_ANY)
        destination->address = loopback_address(!kernel_net_is_ipv4(&destination->address));
    KernelLoopbackName name = {.protocol = loopback_protocol(socket), .guest = *destination};
    if (loopback_call(instance, KERNEL_LOOPBACK_CONNECT, &name, target)) return LOOPBACK_DROP;
    *size = native_sockaddr(&target->host, socket->family, native);
    return *size ? 0 : LOOPBACK_DROP;
}

static int connect_host(const GuestSockets *sockets, GuestFdResource resource, const struct sockaddr_storage *address,
                        SocketLength size);
static int loopback_disconnect(SocketObject *socket);

static void disconnect_udp_host(SocketObject *socket) {
    struct sockaddr unspecified = {.sa_family = AF_UNSPEC};
#ifdef __APPLE__
    unspecified.sa_len = sizeof(unspecified);
#endif
    (void)connect(socket->handle, &unspecified, sizeof(unspecified));
    socket->state->udp_native_connected = 0;
}

static int udp_connect_zero_port(SocketObject *socket, const struct sockaddr_storage *address) {
    if (socket->state->udp_native_connected) disconnect_udp_host(socket);
    int error = udp_autobind(socket);
    if (!error) set_routed_peer(socket, address, 0);
    return error;
}

// A refusal can leave a local address visible after the port is available
// again. Replace only the dormant transport, preserving the guest description.
static int tcp_replace_dormant_transport(SocketObject *socket, NativeSocket old) {
    int parked = old != socket->handle;
    NativeSocket fresh;
    int error = open_inet_handle(socket->family, LINUX_STREAM, &fresh);
    if (error) {
        if (parked) close_socket(old);
        return error;
    }
    error = configure_handle(fresh);
    if (!error) error = copy_tcp_transport_options(socket, old, fresh);
    if (parked) {
        // Only the broker can retain the old physical binding after this close.
        close_socket(old);
        if (!error) error = apply_tcp_options(socket, fresh);
    }
    if (error) {
        close_socket(fresh);
        return error;
    }
    KernelNetSockaddr reservation = native_tcp_withdraw_reservation(socket);
    if (parked) {
        Instance *instance = socket->instance;
        error = instance->replace_guarded_handle(instance, socket->state->tcp_native_hold, fresh);
        close_socket(fresh);
    } else {
        error = replace_handle(socket, fresh);
    }
    if (error) native_tcp_publish_reservation(socket, reservation);
    return error;
}

static void tcp_release_refused_binding(SocketObject *socket, Instance *loopback) {
    KernelSocketState *state = socket->state;
    KernelNetSockaddr local = state->net.local;
    if (loopback && !state->net.explicit_bind) local.address = wildcard(socket->family);
    int replace = !loopback || state->net.host.port;
    if (replace && (state->tcp_native_exported || atomic_load(&state->tcp_native_active))) return;
    if (replace && !state->tcp_native_hold && socket->status &&
        !kernel_object_exclusive(socket->description_objects, socket->description)) return;
    if (loopback && (!local.port || !state->net.bound)) return;
    if (replace) {
        NativeSocket old;
        if (tcp_borrow_transport(socket, &old)) return;
        if (!loopback) {
            struct sockaddr_storage address;
            SocketLength size = sizeof(address);
            if (getsockname(old, (struct sockaddr *)&address, &size) || !sockaddr_of(&address, &local) || !local.port) {
                if (old != socket->handle) close_socket(old);
                return;
            }
        }
        if (tcp_replace_dormant_transport(socket, old)) return;
    }
    if (loopback && state->net.id) {
        KernelLoopbackName name = {.id = state->net.id};
        loopback_call(loopback, KERNEL_LOOPBACK_UNBIND, &name, NULL);
    }
    state->net = (KernelInetNames){.options = state->net.options};
    state->tcp_refused_local = local;
    atomic_store(&state->tcp_close, 0);
}

static int tcp_refuse_connect(SocketObject *socket, Instance *loopback) {
    if (!(socket_flags(socket) & GUEST_EVENT_NONBLOCK)) {
        atomic_store(&socket->state->tcp_refusal, 0);
        tcp_release_refused_binding(socket, loopback);
        kernel_host_ready_refresh(&socket->readiness);
        return -LINUX_ECONNREFUSED;
    }
    atomic_store(&socket->state->tcp_refusal, KERNEL_TCP_REFUSAL_PENDING);
    kernel_host_ready_refresh(&socket->readiness);
    kernel_wq_notify(&socket->tcp_waiters, tcp_refusal_ready(socket->state));
    return -LINUX_EINPROGRESS;
}

static void tcp_disconnect_refusal(SocketObject *socket, Instance *loopback, unsigned refusal) {
    if (!tcp_refusal_active(refusal)) return;
    tcp_release_refused_binding(socket, loopback);
    // The connect attempt is gone, but a refusal the guest has yet to read
    // remains available to SO_ERROR or the next stream operation.
    atomic_store(&socket->state->tcp_refusal, refusal == KERNEL_TCP_REFUSAL_PENDING
        ? KERNEL_TCP_REFUSAL_DETACHED_PENDING : KERNEL_TCP_REFUSAL_DETACHED);
    kernel_host_ready_refresh(&socket->readiness);
}

// connect(2) on a socket of the instance: LOOPBACK_OUTSIDE when the destination is outside, which
// the host connects to as it is (egress).
static int loopback_connect(const GuestSockets *sockets, GuestFdResource resource, Instance *instance,
                            const struct sockaddr_storage *address) {
    SocketObject *socket = resource.metadata;
    KernelNetSockaddr destination;
    unsigned family = sockaddr_of(address, &destination);
    if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
    KernelNetClass where = kernel_net_classify(&destination.address);
    if (where == KERNEL_NET_OUTSIDE || where == KERNEL_NET_HOST) {
        int error = socket->state->net.id ? loopback_leave(socket, instance) : 0;
        socket->state->net.connected = 0;
        if (error || where == KERNEL_NET_OUTSIDE) return error ? error : LOOPBACK_OUTSIDE;
        // The gateway is the host's loopback, at the same port; never through egress.
        struct sockaddr_storage native;
        destination.address = loopback_address(0);
        SocketLength size = native_sockaddr(&destination, socket->family, &native);
        socket->state->routed_peer = (KernelSocketPeer){0};
        socket->state->net.host_peers = 1;
        return connect_host(sockets, resource, &native, size);
    }
    if (kernel_net_classify(&destination.address) == KERNEL_NET_ANY)
        destination.address = loopback_address(!kernel_net_is_ipv4(&destination.address));
    // Unbound, it takes an ephemeral port on the address it sends from, as Linux's autobind.
    if (!socket->state->net.bound) {
        KernelNetSockaddr source = {.address = socket->type == LINUX_STREAM
                                                   ? source_for(&(KernelNetAddress){{0}}, &destination.address)
                                                   : wildcard(socket->family)};
        int error = loopback_bind(socket, instance, source);
        if (error) return error;
    }
    if (socket->type == LINUX_DGRAM) {
        // A datagram socket only remembers its peer: each datagram finds the peer's host address
        // when it is sent (loopback_destination), so the peer may bind after this.
        if (socket->state->udp_native_connected) disconnect_udp_host(socket);
        socket->state->routed_peer = (KernelSocketPeer){0};
        socket->state->net.peer = destination;
        socket->state->net.connected = 1;
        return 0;
    }
    KernelLoopbackName target;
    struct sockaddr_storage native;
    SocketLength size;
    if (loopback_route(socket, instance, &destination, &target, &native, &size)) return tcp_refuse_connect(socket, instance);
    int error = loopback_ensure_tcp_transport(socket, instance);
    if (error) return error;
    socket->state->net.peer = destination;
    socket->state->net.connected = 1;
    int result = connect_host(sockets, resource, &native, size);
    if (result == -LINUX_ECONNREFUSED) {
        if (loopback_name_gone(instance, &target))
            loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &target, NULL); // its listener is gone
        tcp_release_refused_binding(socket, instance);
        kernel_host_ready_refresh(&socket->readiness);
    }
    if (result && result != -LINUX_EINPROGRESS && result != -LINUX_EINTR && result != -LINUX_EALREADY)
        socket->state->net.connected = 0;
    return result;
}

// connect(2) to AF_UNSPEC: a datagram socket forgets its peer.
static int loopback_disconnect(SocketObject *socket) {
    if (socket->type == LINUX_STREAM) return socket->state->net.connected ? -LINUX_EISCONN : 0;
    socket->state->net.connected = 0;
    socket->state->routed_peer = (KernelSocketPeer){0};
    disconnect_udp_host(socket);
    return 0;
}

// Admit an instance datagram to the destination queue. Native forwarding covers the host
// gateway and instances without a queue for the destination. Outside traffic goes to egress.
static int loopback_destination(SocketObject *socket, struct sockaddr_storage *peer, SocketLength *size,
                                const void *bytes, size_t length) {
    Instance *instance = loopback_of(socket);
    if (!instance) return LOOPBACK_OUTSIDE;
    KernelNetSockaddr destination;
    if (*size) {
        unsigned family = sockaddr_of(peer, &destination);
        if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
        KernelNetClass where = kernel_net_classify(&destination.address);
        if (where == KERNEL_NET_OUTSIDE || where == KERNEL_NET_HOST) {
            if (socket->state->net.id && kernel_net_classify(&socket->state->net.local.address) == KERNEL_NET_LOOPBACK)
                return -LINUX_ENETUNREACH;
            if (where == KERNEL_NET_OUTSIDE) return LOOPBACK_OUTSIDE;
            // The gateway is the host's loopback, at the same port.
            destination.address = loopback_address(0);
            socket->state->net.host_peers = 1;
            *size = native_sockaddr(&destination, socket->family, peer);
            return *size ? 0 : -LINUX_EAFNOSUPPORT;
        }
    } else if (socket->state->net.connected) {
        destination = socket->state->net.peer;
    } else {
        return LOOPBACK_OUTSIDE; // the peer egress connected it to, or EDESTADDRREQ
    }
    if (!socket->state->net.bound) {
        int error = loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
        if (error) return error;
    }
    if (length > (kernel_net_is_ipv4(&destination.address) ? 65507u : 65527u)) return -LINUX_EMSGSIZE;
    KernelLoopbackName target;
    int result = loopback_route(socket, instance, &destination, &target, peer, size);
    if (!result && kernel_object_valid(target.description)) {
        KernelSocketPeer sender = {.address = socket->state->net.local, .family = target.family};
        sender.address.address = source_for(&sender.address.address, &destination.address);
        result = kernel_udp_loopback_enqueue(instance, target.description, sender, bytes, length, udp_arrival());
        if (!result || result == -LINUX_ENOBUFS) return LOOPBACK_QUEUED;
        if (result == -LINUX_ECONNREFUSED) result = LOOPBACK_DROP;
    }
    if (result == LOOPBACK_DROP && socket->state->net.connected &&
        kernel_net_sockaddr_equal(&destination, &socket->state->net.peer)) udp_note_error(socket, LINUX_ECONNREFUSED);
    return result;
}

// The guest name of the host peer *peer of a socket of the instance, put back into *peer as a host
// sockaddr of the socket's family: 1, or 0 when it may not reach the socket. A peer on the host's
// loopback must be a socket of the instance, or come to a published port (the gateway is then its
// address); one outside is egress traffic and keeps its address.
static int loopback_admit(Instance *instance, uint8_t protocol, const KernelInetNames *names, unsigned family,
                          struct sockaddr_storage *peer, KernelNetSockaddr *guest_peer, KernelNetSockaddr *local) {
    KernelLoopbackName name = {.protocol = protocol}, found;
    if (!sockaddr_of(peer, &name.host)) return 0;
    KernelNetClass kind = kernel_net_classify(&name.host.address);
    if (kind == KERNEL_NET_OUTSIDE || kind == KERNEL_NET_GUEST) {
        if (!names->published && (protocol == KERNEL_LOOPBACK_TCP || names->connected)) return 0;
        *guest_peer = name.host;
    } else if (!loopback_call(instance, KERNEL_LOOPBACK_PEER, &name, &found)) {
        *guest_peer = found.guest;
        guest_peer->address = source_for(&found.guest.address, &names->local.address);
    } else if (names->published || (protocol == KERNEL_LOOPBACK_UDP && names->host_peers)) {
        *guest_peer = (KernelNetSockaddr){.address = kernel_net_gateway_address(), .port = name.host.port};
    } else {
        return 0;
    }
    if (names->connected && protocol == KERNEL_LOOPBACK_UDP && !kernel_net_sockaddr_equal(guest_peer, &names->peer))
        return 0;
    if (local) {
        *local = names->local;
        if (kernel_net_classify(&local->address) == KERNEL_NET_ANY)
            local->address = kernel_net_classify(&guest_peer->address) == KERNEL_NET_LOOPBACK
                                 ? source_for(&local->address, &guest_peer->address)
                                 : kernel_net_guest_address();
    }
    return native_sockaddr(guest_peer, family, peer) != 0;
}

// Whether a datagram the socket received from host peer *peer is one it may see, with *peer then
// its guest name.
static int loopback_received(SocketObject *socket, struct sockaddr_storage *peer) {
    Instance *instance = loopback_of(socket);
    KernelNetSockaddr guest_peer;
    return !instance || loopback_admit(instance, KERNEL_LOOPBACK_UDP, &socket->state->net, socket->family, peer, &guest_peer,
                                       NULL);
}

// getsockname and getpeername of a socket of the instance: 0 with *out, or an error.
static void udp_zero_peer_local(const SocketObject *socket, KernelNetSockaddr *local) {
    const KernelNetSockaddr *peer = udp_zero_peer(socket);
    if (!peer) return;
    KernelNetClass kind = kernel_net_classify(&peer->address);
    if (kind == KERNEL_NET_LOOPBACK || kind == KERNEL_NET_ANY || kind == KERNEL_NET_GUEST)
        local->address = source_for(&local->address, &peer->address);
}

static int loopback_name(SocketObject *socket, int peer, KernelNetSockaddr *out) {
    struct sockaddr_storage native;
    SocketLength size = sizeof(native);
    if (peer) {
        // A TCP socket has its peer once the host connection is up (ENOTCONN before).
        if (socket->type == LINUX_STREAM || !socket->state->net.connected) {
            if (getpeername(socket->handle, (struct sockaddr *)&native, &size)) return -linux_error(net_error());
            if (!socket->state->net.connected) {
                if (!sockaddr_of(&native, out)) return -LINUX_ENOTCONN;
                // Connected outside the instance to the host's loopback: through the gateway.
                if (kernel_net_classify(&out->address) == KERNEL_NET_LOOPBACK)
                    out->address = kernel_net_gateway_address();
                return 0;
            }
        }
        *out = socket->state->net.peer;
        return 0;
    }
    if (socket->state->net.bound) {
        *out = socket->state->net.local;
        udp_zero_peer_local(socket, out);
        return 0;
    }
    // Outside, or not bound: the host's port, on the guest's own address rather than the host's.
    if (socket_is_udp(socket)) {
        int family = socket->family == LINUX_AF_INET ? AF_INET : AF_INET6;
        int result = host_socket_udp_local((uintptr_t)socket->handle, family, &native, sizeof(native));
        if (result < 0) return result;
    } else if (getsockname(socket->handle, (struct sockaddr *)&native, &size)) return -linux_error(net_error());
    if (!sockaddr_of(&native, out)) return -LINUX_EINVAL;
    if (kernel_net_classify(&out->address) != KERNEL_NET_ANY)
        out->address = kernel_net_is_ipv4(&out->address) ? kernel_net_guest_address() : wildcard(LINUX_AF_INET6);
    else
        out->address = wildcard(socket->family);
    udp_zero_peer_local(socket, out);
    return 0;
}

// SO_REUSEADDR, SO_REUSEPORT and IPV6_V6ONLY of a socket of the instance are the guest's names'
// (KernelLoopbackName.flags): the host socket keeps its own. 1 when `args` is one of them.
static int loopback_option(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6], int reading,
                           int *result) {
    unsigned flag;
    if (args[1] == LINUX_SOL_SOCKET && args[2] == 2) flag = KERNEL_LOOPBACK_REUSEADDR;
    else if (args[1] == LINUX_SOL_SOCKET && args[2] == 15) flag = KERNEL_LOOPBACK_REUSEPORT;
    else if (args[1] == LINUX_IPV6 && args[2] == 26 && socket->family == LINUX_AF_INET6) flag = KERNEL_LOOPBACK_V6ONLY;
    else return 0;
    int value = (socket->state->net.options & flag) != 0;
    if (reading) {
        uint32_t capacity;
        *result = output_capacity(sockets, args[4], sizeof(value), &capacity);
        if (!*result) *result = write_output(sockets, args[3], args[4], capacity, &value, capacity);
        return 1;
    }
    if (args[4] < sizeof(value)) *result = -LINUX_EINVAL;
    else if (!(*result = read_value(sockets, args[3], &value, sizeof(value))))
        socket->state->net.options = (uint8_t)(value ? socket->state->net.options | flag : socket->state->net.options & ~flag);
    return 1;
}

static int write_endpoint(const GuestSockets *sockets, const SocketObject *socket, uint64_t buffer, uint64_t length,
                          uint32_t capacity, const KernelNetSockaddr *endpoint) {
    struct sockaddr_storage native;
    if (!native_sockaddr(endpoint, socket->family, &native)) return -LINUX_EINVAL;
    return write_address(sockets, buffer, length, capacity, &native, NULL);
}

static int connect_guest(const GuestSockets *sockets, GuestFdResource resource,
                         const struct sockaddr_storage *address, SocketLength size) {
    SocketObject *object = resource.metadata;
    if (object->egress || egress_handler()) {
        int routed = connect_routed(sockets, object, address, size);
        if (routed != CONNECT_DIRECTLY) {
            if (socket_is_tcp(object) && (!routed || routed == -LINUX_EINPROGRESS)) {
                atomic_store(&object->state->tcp_refusal, 0);
                if (!routed) {
                    object->state->connecting = 0;
                    object->state->connected_stream = 1;
                }
            }
            return routed;
        }
    }
    return connect_host(sockets, resource, address, size);
}

// connect of the host socket to `address` itself, waiting as a blocking socket does.
static int connect_host(const GuestSockets *sockets, GuestFdResource resource, const struct sockaddr_storage *address,
                        SocketLength size) {
    SocketObject *object = resource.metadata;
    NativeSocket handle = object->handle;
    int64_t deadline = socket_deadline(object, 1, 0);
    if (!connect(handle, (const struct sockaddr *)address, size)) {
        if (object->type == LINUX_STREAM) {
            object->state->connecting = 0;
            object->state->connected_stream = 1;
        }
        if (socket_is_tcp(object)) {
            atomic_store(&object->state->tcp_refusal, 0);
            object->state->tcp_refused_local = (KernelNetSockaddr){0};
            atomic_store(&object->state->tcp_close, 0);
        }
        if (socket_is_udp(object)) object->state->udp_native_connected = 1;
        return 0;
    }
    int error = linux_error(net_error());
    if (error == LINUX_EISCONN && socket_is_tcp(object) && object->state->connecting) {
        object->state->connecting = 0;
        object->state->connected_stream = 1;
        return 0;
    }
    if (error != 11 && error != 115) return -error;
    if (socket_is_tcp(object)) {
        atomic_store(&object->state->tcp_refusal, 0);
        object->state->tcp_refused_local = (KernelNetSockaddr){0};
        atomic_store(&object->state->tcp_close, 0);
    }
#ifdef _WIN32
    object->state->reported_error = 0;
#endif
    object->state->connecting = object->type == LINUX_STREAM;
    if (!deadline) return -LINUX_EINPROGRESS;
    socket_before_wait(sockets, object);
    int result = wait_socket(handle, 1, deadline);
    if (!result) {
        SocketLength length = sizeof(error);
        if (getsockopt(handle, SOL_SOCKET, SO_ERROR, (char *)&error, &length)) error = net_error();
        result = -linux_error(error);
    }
    socket_after_wait(sockets, object);
    if (result == -LINUX_EAGAIN) return -LINUX_EINPROGRESS;
    if (result != -LINUX_EINTR) object->state->connecting = 0;
    if (!result && object->type == LINUX_STREAM) object->state->connected_stream = 1;
    if (!result && socket_is_udp(object)) object->state->udp_native_connected = 1;
#ifdef _WIN32
    if (result < 0 && result != -4) object->state->reported_error = (int)-result;
#endif
    return result;
}

static int accept_guest(const GuestSockets *sockets, GuestFdResource resource, const uint64_t args[6]) {
    if (args[3] & ~(uint64_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -22;
    SocketObject *object = resource.metadata;
    uint32_t limit = object->family == LINUX_AF_UNIX ? 2 + GUEST_UNIX_PATH + 1 : LINUX_INET6_BYTES;
    uint32_t capacity;
    int error = args[1] ? output_capacity(sockets, args[2], limit, &capacity) : 0;
    if (error) return error;
    int64_t deadline = socket_deadline(object, 0, 0);
    NativeSocket listener = object->handle, handle;
    struct sockaddr_storage address = {0};
    // In the instance's loopback network, a connection comes from one of its sockets or to a
    // published port; any other host process's is closed as it comes.
    Instance *instance = object->state->net.id ? loopback_of(object) : NULL;
    KernelInetNames listening = object->state->net, accepted = {0};
    socket_before_wait(sockets, object);
    for (;;) {
        SocketLength size = sizeof(address);
        handle = accept(listener, (struct sockaddr *)&address, &size);
        if (handle != BAD_SOCKET) {
            if (!instance || loopback_admit(instance, KERNEL_LOOPBACK_TCP, &listening, object->family, &address,
                                             &accepted.peer, &accepted.local))
                break;
            close_socket(handle);
            continue;
        }
        error = -linux_error(net_error());
        if (!deadline || error != -LINUX_EAGAIN) break;
        error = wait_socket(listener, 0, deadline);
        if (error) break;
    }
    socket_after_wait(sockets, object);
    if (handle == BAD_SOCKET) return error;
    kernel_host_ready_refresh(&object->readiness);
    error = args[1] ? write_address(sockets, args[1], args[2], capacity, &address, NULL) : 0;
    if (!error) error = apply_tcp_options(object, handle);
    if (error) { close_socket(handle); return error; }
    int fd = install_socket(sockets, handle, (unsigned)args[3], object->family, LINUX_STREAM);
    if (fd >= 0) {
        SocketObject *socket = guest_fd_get(sockets->files, fd)->metadata;
        socket->state->connected_stream = 1;
        socket->state->linger = object->state->linger;
        atomic_store(&socket->state->receive_low_water, atomic_load(&object->state->receive_low_water));
        socket->state->rcvbuf = object->state->rcvbuf;
        socket->state->receive_timeout = object->state->receive_timeout;
        socket->state->send_timeout = object->state->send_timeout;
        socket->state->receive_inq = object->state->receive_inq;
        socket->state->receive_timestamp = object->state->receive_timestamp;
        // A connection takes its listener's options (sk_clone_lock).
        kernel_inet_options_clone(&socket->state->options, &object->state->options);
        if (instance) {
            accepted.bound = accepted.connected = 1;
            socket->state->net = accepted;
        }
    }
#ifndef _WIN32
    if (fd >= 0 && object->family == LINUX_AF_UNIX) {
        SocketObject *accepted = guest_fd_get(sockets->files, fd)->metadata;
        strcpy(accepted->local_name, object->local_name);
    }
#endif
    return fd;
}

#ifndef _WIN32
// The effective ids of the peer of a connected Unix socket. getpeereid is the BSD interface;
// Linux reports the same through SO_PEERCRED.
static int peer_ids(NativeSocket handle, uid_t *uid, gid_t *gid) {
#ifdef SO_PEERCRED
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (getsockopt(handle, SOL_SOCKET, SO_PEERCRED, &peer, &size)) return -1;
    *uid = peer.uid;
    *gid = peer.gid;
    return 0;
#else
    return getpeereid(handle, uid, gid);
#endif
}
#endif

static int tcp_receive_capacity(NativeSocket handle) {
    int bytes;
    SocketLength length = sizeof(bytes);
    if (getsockopt(handle, SOL_SOCKET, SO_RCVBUF, (char *)&bytes, &length)) return 0;
#ifdef __linux__
    bytes /= 2; // Linux includes bookkeeping space in the reported size.
#endif
    return bytes > 0 ? bytes : 0;
}

static int tcp_receive_low_water(const SocketObject *socket, NativeSocket handle, int threshold) {
    if (threshold == 1) return 1;
    int capacity = tcp_receive_capacity(handle);
    if (socket->state->rcvbuf > 0) {
        int explicit_limit = socket->state->rcvbuf / 2;
        if (!capacity || explicit_limit < capacity) capacity = explicit_limit;
    } else if (capacity && threshold > capacity) {
        // A read watermark needs room in the host receive queue. Grow an unfixed buffer
        // where possible and use the capacity the host granted.
        setsockopt(handle, SOL_SOCKET, SO_RCVBUF, (const char *)&threshold, sizeof(threshold));
        capacity = tcp_receive_capacity(handle);
    }
    return capacity && threshold > capacity ? capacity : threshold;
}

int guest_socket_timeout_read(const GuestSockets *sockets, const uint64_t args[6], KernelTimeval *timeout) {
    KernelTimeval value;
    if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
    int error = read_value(sockets, args[3], &value, sizeof(value));
    if (error) return error;
    if (value.usec < 0 || value.usec >= 1000000) return -LINUX_EDOM;
    *timeout = value.sec < 0 ? (KernelTimeval){.sec = -1} : value;
    return 0;
}

int guest_socket_timeout_write(const GuestSockets *sockets, const uint64_t args[6], KernelTimeval timeout) {
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(timeout), &capacity);
    if (timeout.sec < 0) timeout = (KernelTimeval){0};
    return error ? error : write_output(sockets, args[3], args[4], capacity, &timeout, capacity);
}

// ---- Socket options -----------------------------------------------------------------------------
// What an internet socket's options are, as Linux has them, is core/net/sockopt.c's. Here is the
// one place they become the host socket's own: each host's option for each, its unit and its type.
// A host that has none for one leaves it as kept (refactor/90-known-defects.md, "Socket options").

// The host's address of the guest's interface `ifindex` (sockopt.h): the host's loopback for the
// guest's lo, else whatever interface the host routes by (INADDR_ANY), the guest's other
// interfaces being names of the instance's own.
static void host_interface(const KernelSockApply *apply, struct in_addr *out) {
    static const uint8_t loopback[4] = {127, 0, 0, 1};
    memset(out, 0, sizeof(*out));
    if (apply->ifindex == 1 || apply->local[0] == 127) memcpy(out, loopback, 4);
}

static int host_apply(NativeSocket handle, const KernelSockApply *apply) {
    int level = SOL_SOCKET, option = -1, value = apply->value;
    const void *data = &value;
    SocketLength size = sizeof(value);
    struct linger linger;
    struct in_addr address;
    struct ip_mreq request;
#ifdef __APPLE__
    unsigned char byte = (unsigned char)apply->value; // Darwin's IP_MULTICAST_TTL and _LOOP
#endif
    switch (apply->what) {
    case KERNEL_SOCKOPT_APPLY_NONE: return 0;
    case KERNEL_SOCKOPT_APPLY_KEEPALIVE: option = SO_KEEPALIVE; break;
    case KERNEL_SOCKOPT_APPLY_OOBINLINE: option = SO_OOBINLINE; break;
    case KERNEL_SOCKOPT_APPLY_DONTROUTE: option = SO_DONTROUTE; break;
    case KERNEL_SOCKOPT_APPLY_LINGER: {
#ifdef _WIN32
        linger = (struct linger){.l_onoff = (u_short)apply->value,
                                 .l_linger = (u_short)(apply->value2 > 0xffff ? 0xffff : apply->value2)};
        option = SO_LINGER;
#else
        linger = (struct linger){.l_onoff = apply->value, .l_linger = apply->value2};
#ifdef SO_LINGER_SEC
        option = SO_LINGER_SEC; // Darwin's SO_LINGER counts ticks
#else
        option = SO_LINGER;
#endif
#endif
        data = &linger;
        size = sizeof(linger);
        break;
    }
    case KERNEL_SOCKOPT_APPLY_RCVLOWAT:
#ifndef _WIN32
        option = SO_RCVLOWAT;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_PRIORITY:
#ifdef SO_PRIORITY
        option = SO_PRIORITY;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_CORK:
        level = IPPROTO_TCP;
#if defined(TCP_CORK)
        option = TCP_CORK;
#elif defined(TCP_NOPUSH)
        option = TCP_NOPUSH;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPIDLE:
        level = IPPROTO_TCP;
#if defined(TCP_KEEPIDLE)
        option = TCP_KEEPIDLE;
#elif defined(TCP_KEEPALIVE)
        option = TCP_KEEPALIVE; // Darwin's name
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPINTVL:
        level = IPPROTO_TCP;
#ifdef TCP_KEEPINTVL
        option = TCP_KEEPINTVL;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPCNT:
        level = IPPROTO_TCP;
#ifdef TCP_KEEPCNT
        option = TCP_KEEPCNT;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_SYNCNT:
        level = IPPROTO_TCP;
#ifdef TCP_SYNCNT
        option = TCP_SYNCNT;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_LINGER2:
        level = IPPROTO_TCP;
#ifdef TCP_LINGER2
        option = TCP_LINGER2;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_QUICKACK:
        level = IPPROTO_TCP;
#ifdef TCP_QUICKACK
        option = TCP_QUICKACK;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_USER_TIMEOUT:
        level = IPPROTO_TCP;
#if defined(TCP_USER_TIMEOUT)
        option = TCP_USER_TIMEOUT;
#elif defined(TCP_MAXRT) || defined(TCP_RXT_CONNDROPTIME)
        // Seconds, and no way back to the system's own: 0 leaves the host's as it is.
        if (!value) return 0;
        value = (int)(((int64_t)value + 999) / 1000);
#ifdef TCP_MAXRT
        option = TCP_MAXRT;
#else
        option = TCP_RXT_CONNDROPTIME;
#endif
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_IP_TOS: level = IPPROTO_IP, option = IP_TOS; break;
    case KERNEL_SOCKOPT_APPLY_IP_TTL: level = IPPROTO_IP, option = IP_TTL; break;
    case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL: case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_LOOP:
        level = IPPROTO_IP;
        option = apply->what == KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL ? IP_MULTICAST_TTL : IP_MULTICAST_LOOP;
#ifdef __APPLE__
        data = &byte;
        size = sizeof(byte);
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_IF: {
        host_interface(apply, &address);
        level = IPPROTO_IP, option = IP_MULTICAST_IF, data = &address, size = sizeof(address);
        break;
    }
    case KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP: case KERNEL_SOCKOPT_APPLY_IP_DROP_MEMBERSHIP: {
        memcpy(&request.imr_multiaddr, apply->group, 4);
        host_interface(apply, &request.imr_interface);
        level = IPPROTO_IP;
        option = apply->what == KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP;
        data = &request, size = sizeof(request);
        break;
    }
    case KERNEL_SOCKOPT_APPLY_IPV6_TCLASS: level = IPPROTO_IPV6, option = IPV6_TCLASS; break;
    }
    if (option < 0) return 0;
    return setsockopt(handle, level, option, (const char *)data, size) ? -linux_error(net_error()) : 0;
}

// TCP_INFO: a Linux host's own; elsewhere what the socket knows of its state (TCP_ESTABLISHED,
// TCP_SYN_SENT, TCP_LISTEN, TCP_CLOSE), the host's segment size and Linux's initial window
// (refactor/90-known-defects.md).
static int tcp_info(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle, const uint64_t args[6]) {
    enum { LINUX_TCP_INFO_BYTES = 232, STATE = 0, CA_STATE = 1, SND_MSS = 16, RCV_MSS = 20, SND_CWND = 80 };
    uint8_t info[512] = {0};
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(info), &capacity);
    if (error) return error;
#ifdef __linux__
    (void)socket;
    SocketLength size = capacity;
    if (getsockopt(handle, IPPROTO_TCP, TCP_INFO, info, &size)) return -linux_error(net_error());
    return write_output(sockets, args[3], args[4], capacity, info, (uint32_t)size);
#else
    struct sockaddr_storage peer;
    SocketLength peer_size = sizeof(peer);
    info[STATE] = socket->state->listening ? 10
                : !getpeername(handle, (struct sockaddr *)&peer, &peer_size) ? 1
                : socket->state->connecting ? 2 : 7;
    info[CA_STATE] = 0; // TCP_CA_Open
    int32_t mss = 0;
    SocketLength mss_size = sizeof(mss);
    if (info[STATE] == 1 && getsockopt(handle, IPPROTO_TCP, TCP_MAXSEG, (char *)&mss, &mss_size)) mss = 0;
    if (info[STATE] != 1 || mss <= 0) mss = 536; // TCP_MSS_DEFAULT
    uint32_t window = 10; // TCP_INIT_CWND
    memcpy(info + SND_MSS, &mss, 4);
    memcpy(info + RCV_MSS, &mss, 4);
    memcpy(info + SND_CWND, &window, 4);
    return write_output(sockets, args[3], args[4], capacity, info,
                        capacity < LINUX_TCP_INFO_BYTES ? capacity : LINUX_TCP_INFO_BYTES);
#endif
}

// The options of an internet socket that core/net/sockopt.c keeps: 1 with the call's result in
// *result; 0 for the others.
static int inet_option(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle, const uint64_t args[6],
                       int reading, int *result) {
    // The options are the open file description's (KernelSocketState): the caller holds its lock
    // (guest_socket_operation), as for every call on the socket that moves no data.
    KernelInetOptions kept = socket->state->options;
    KernelSockApply apply;
    int64_t outcome;
    if (!kernel_inet_option(&socket->state->options, sockets->memory, socket->family, socket->type, reading, args,
                            &outcome, &apply))
        return 0;
    *result = (int)outcome;
    if (!outcome && apply.what != KERNEL_SOCKOPT_APPLY_NONE) {
        int error = host_apply(handle, &apply);
        if (error && apply.strict) {
            socket->state->options = kept;
            *result = error;
        }
    }
    return 1;
}

static int socket_option(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle,
                         const uint64_t args[6], int reading) {
#ifndef _WIN32
    if (reading && args[1] == LINUX_SOL_SOCKET && args[2] == 17 && socket->family == LINUX_AF_UNIX) {
        struct { int32_t pid; uint32_t uid, gid; } credentials = {0, UINT32_MAX, UINT32_MAX};
        uint32_t capacity;
        int error = output_capacity(sockets, args[4], sizeof(credentials), &capacity);
        if (error) return error;
        uid_t uid;
        gid_t gid;
        if (!peer_ids(handle, &uid, &gid)) {
            // Pathname connections use the broker on the host, so the native
            // peer PID is not a stable guest identity. PID 0 denotes unmapped.
            // A peer of this host user is one of the instance's processes: the standard user.
            credentials.uid = uid == geteuid() ? kernel_identity()->uid : 65534;
            credentials.gid = gid == getegid() ? kernel_identity()->gid : 65534;
        } else if (errno != ENOTCONN) {
            return -linux_error(errno);
        }
        return write_output(sockets, args[3], args[4], capacity, &credentials, capacity);
    }
#endif
    if (reading && args[1] == LINUX_SOL_SOCKET && args[2] == 4) {
        uint32_t capacity;
        int value;
        int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
        if (error) return error;
        value = socket_take_error(socket);
        return value < 0 ? value : write_output(sockets, args[3], args[4], capacity, &value, capacity);
    }
    if (args[1] == LINUX_TCP && args[2] == LINUX_TCP_INQ) {
        if (!socket_is_tcp(socket)) return -LINUX_ENOPROTOOPT;
        int32_t value = socket->state->receive_inq;
        if (reading) {
            uint32_t capacity;
            int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
            return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
        }
        if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
        int error = read_value(sockets, args[3], &value, sizeof(value));
        if (error) return error;
        if (value != 0 && value != 1) return -LINUX_EINVAL;
        socket->state->receive_inq = (uint8_t)value;
        return 0;
    }
    // An internet socket's options are core/net/sockopt.c's, but for those kept here, which the
    // send, receive and close paths act on: the timeouts, SO_LINGER, SO_RCVLOWAT, SO_SNDLOWAT,
    // the timestamps, SO_DOMAIN and SO_PROTOCOL.
    int kept_here = args[1] == LINUX_SOL_SOCKET &&
                    (args[2] == LINUX_SO_RCVTIMEO_OLD || args[2] == LINUX_SO_RCVTIMEO_NEW ||
                     args[2] == LINUX_SO_SNDTIMEO_OLD || args[2] == LINUX_SO_SNDTIMEO_NEW ||
                     args[2] == LINUX_SO_LINGER || args[2] == LINUX_SO_SNDLOWAT || args[2] == LINUX_SO_RCVLOWAT ||
                     args[2] == LINUX_SO_TIMESTAMP || args[2] == LINUX_SO_TIMESTAMPNS ||
                     args[2] == LINUX_SO_TIMESTAMP_NEW || args[2] == LINUX_SO_TIMESTAMPNS_NEW ||
                     args[2] == LINUX_SO_DOMAIN || args[2] == LINUX_SO_PROTOCOL);
    int result;
    if (socket->family != LINUX_AF_UNIX && !kept_here) {
        if (inet_option(sockets, socket, handle, args, reading, &result)) return result;
        if (args[1] == LINUX_TCP && args[2] == LINUX_TCP_INFO)
            return reading ? tcp_info(sockets, socket, handle, args) : -LINUX_ENOPROTOOPT;
    }
    int level, option;
    if (args[1] == LINUX_SOL_SOCKET) {
        level = SOL_SOCKET;
        switch (args[2]) {
        case LINUX_SO_TIMESTAMP: case LINUX_SO_TIMESTAMPNS:
        case LINUX_SO_TIMESTAMP_NEW: case LINUX_SO_TIMESTAMPNS_NEW: {
            int udp = socket_is_udp(socket);
            if (!udp && !socket_is_tcp(socket)) return -LINUX_ENOPROTOOPT;
            int32_t value;
            if (reading) {
                unsigned option = socket->state->receive_timestamp;
                value = option == args[2] || (args[2] == LINUX_SO_TIMESTAMP_NEW && option == LINUX_SO_TIMESTAMPNS_NEW);
                uint32_t capacity;
                int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
                return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
            }
            if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
            int error = read_value(sockets, args[3], &value, sizeof(value));
            if (error) return error;
            if (!udp) {
                error = host_socket_set_receive_timestamp((uintptr_t)handle, value != 0, 0);
            }
            // UDP selects the guest format independently of the native provider. The
            // instance receive queue already carries timestamps for loopback and DNS.
            if (!error) socket->state->receive_timestamp = value ? (uint8_t)args[2] : 0;
            return error;
        }
        case 2: option = SO_REUSEADDR; break;
        case 3: option = SO_TYPE; break;
        case 4: option = SO_ERROR; break;
        case 6: option = SO_BROADCAST; break;
        case 7: option = SO_SNDBUF; break;
        case 8: option = SO_RCVBUF; break;
        case 9: option = SO_KEEPALIVE; break;
        case LINUX_SO_LINGER: {
            if (reading) return guest_socket_linger_write(sockets, args, socket->state->linger);
            KernelSocketLinger requested;
            int error = guest_socket_linger_read(sockets, args, &requested);
            if (error) return error;
            KernelSocketLinger updated = kernel_socket_linger_set(socket->state->linger, requested);
            if (socket_is_tcp(socket)) {
                error = host_socket_set_linger((uintptr_t)handle, updated);
                if (error) return error;
            }
            socket->state->linger = updated;
            return 0;
        }
        case 15: // SO_REUSEPORT (cached on Windows, forwarded on macOS)
#ifdef SO_REUSEPORT
            option = SO_REUSEPORT;
            break;
#else
            if (!reading) {
                int v = 0;
                if (args[4] < sizeof(v)) return -LINUX_EINVAL;
                int err = read_value(sockets, args[3], &v, sizeof(v));
                if (err) return err;
                socket->state->reuseport = v ? 1 : 0;
                return 0;
            } else {
                uint32_t cap;
                int err = output_capacity(sockets, args[4], sizeof(int), &cap);
                if (err) return err;
                return write_output(sockets, args[3], args[4], cap, &socket->state->reuseport, cap);
            }
#endif
        case 16: // SO_PASSCRED
            if (!reading) {
                int v = 0;
                if (args[4] < sizeof(v)) return -LINUX_EINVAL;
                int err = read_value(sockets, args[3], &v, sizeof(v));
                if (err) return err;
                socket->state->passcred = v ? 1 : 0;
                return 0;
            } else {
                uint32_t cap;
                int err = output_capacity(sockets, args[4], sizeof(int), &cap);
                if (err) return err;
                return write_output(sockets, args[3], args[4], cap, &socket->state->passcred, cap);
            }
        case LINUX_SO_SNDLOWAT: {
            if (!reading) return -LINUX_ENOPROTOOPT;
            const int32_t value = 1;
            uint32_t capacity;
            int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
            return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
        }
        case LINUX_SO_RCVLOWAT: {
            int tcp = socket_is_tcp(socket);
            if (!tcp && socket->type != LINUX_DGRAM) return -LINUX_ENOPROTOOPT;
            int32_t value;
            if (reading) {
                uint32_t capacity;
                int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
                value = guest_socket_receive_low_water(atomic_load(&socket->state->receive_low_water));
                return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
            }
            if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
            int error = read_value(sockets, args[3], &value, sizeof(value));
            if (!error) {
                value = guest_socket_receive_low_water(value);
                atomic_store(&socket->state->receive_low_water, tcp ? tcp_receive_low_water(socket, handle, value) : value);
                if (tcp) kernel_host_ready_refresh(&socket->readiness);
            }
            return error;
        }
        case LINUX_SO_RCVTIMEO_OLD: case LINUX_SO_RCVTIMEO_NEW:
            return reading ? guest_socket_timeout_write(sockets, args, socket->state->receive_timeout)
                           : guest_socket_timeout_read(sockets, args, &socket->state->receive_timeout);
        case LINUX_SO_SNDTIMEO_OLD: case LINUX_SO_SNDTIMEO_NEW:
            return reading ? guest_socket_timeout_write(sockets, args, socket->state->send_timeout)
                           : guest_socket_timeout_read(sockets, args, &socket->state->send_timeout);
        case 30: option = SO_ACCEPTCONN; break;
        case LINUX_SO_DOMAIN: case LINUX_SO_PROTOCOL: {
            // The two supported Internet transport types have a single effective protocol.
            int32_t protocol = socket->family == LINUX_AF_UNIX ? 0 : inet_protocol(socket->type);
            return guest_socket_identity_option(sockets, args, reading, (int32_t)socket->family, protocol);
        }
        default: return -LINUX_ENOPROTOOPT;
        }
    } else if (args[1] == LINUX_TCP && args[2] == 1) {
        level = IPPROTO_TCP;
        option = TCP_NODELAY;
    } else if (args[1] == LINUX_TCP && args[2] == 3) {
        // TCP_CORK -> TCP_NOPUSH on BSD/Darwin, no-op on Windows.
#ifdef TCP_NOPUSH
        level = IPPROTO_TCP;
        option = TCP_NOPUSH;
#else
        return reading ? -LINUX_ENOPROTOOPT : 0;
#endif
    } else if (args[1] == LINUX_TCP && (args[2] == 4 || args[2] == 5 || args[2] == 6)) {
        // TCP_KEEPIDLE / TCP_KEEPINTVL / TCP_KEEPCNT: accept as no-op for Go/Rust/Node tuning
        return reading ? -LINUX_ENOPROTOOPT : 0;
    } else if (args[1] == LINUX_IPV6 && args[2] == 26) {
        level = IPPROTO_IPV6;
        option = IPV6_V6ONLY;
    } else return -LINUX_ENOPROTOOPT;

    int value;
    if (!reading) {
        if (args[4] < sizeof(value)) return -LINUX_EINVAL;
        int error = read_value(sockets, args[3], &value, sizeof(value));
        if (error) return error;
        if (level == SOL_SOCKET && option == SO_RCVBUF && socket_is_udp(socket)) {
            enum { LINUX_UDP_RCVBUF_MIN = 2304 };
            int budget = value <= LINUX_UDP_RCVBUF_MIN / 2 ? LINUX_UDP_RCVBUF_MIN
                         : value <= INT_MAX / 2 ? value * 2 : INT_MAX;
            error = host_socket_set_udp_receive_buffer((uintptr_t)handle, value, &budget);
            if (!error) socket->state->rcvbuf = budget;
            return error;
        }
        int allow_reuse = level == SOL_SOCKET && (args[2] == 2 || args[2] == 15) && value;
        KernelNetSockaddr reservation = allow_reuse ? native_tcp_withdraw_reservation(socket) : (KernelNetSockaddr){0};
        if (setsockopt(handle, level, option, (const char *)&value, sizeof(value))) {
            int failure = linux_error(net_error());
            native_tcp_publish_reservation(socket, reservation);
            return -failure;
        }
        if (args[1] == LINUX_SOL_SOCKET && args[2] == 7) socket->state->sndbuf = value * 2;
        if (args[1] == LINUX_SOL_SOCKET && args[2] == 8)
            socket->state->rcvbuf = value <= 0 ? 0 : value <= INT_MAX / 2 ? value * 2 : INT_MAX;
        if (args[1] == LINUX_IPV6 && args[2] == 26) socket->state->v6only = value ? 1 : 0;
        return 0;
    }
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
    if (error) return error;
    if (args[1] == LINUX_SOL_SOCKET && args[2] == 7 && socket->state->sndbuf > 0)
        return write_output(sockets, args[3], args[4], capacity, &socket->state->sndbuf, capacity);
    if (args[1] == LINUX_SOL_SOCKET && args[2] == 8 && socket->state->rcvbuf > 0)
        return write_output(sockets, args[3], args[4], capacity, &socket->state->rcvbuf, capacity);
    SocketLength size = sizeof(value);
    if (getsockopt(handle, level, option, (char *)&value, &size)) return -linux_error(net_error());
    // The native provider may return the option's bitmask instead of 0 or 1.
    if ((level == IPPROTO_TCP && option == TCP_NODELAY) || (level == SOL_SOCKET && option == SO_KEEPALIVE))
        value = value != 0;
    return write_output(sockets, args[3], args[4], capacity, &value, capacity);
}

static int udp_shutdown(SocketObject *socket, unsigned how) {
    // Linux records the requested directions even when an unconnected UDP socket reports ENOTCONN.
    int connected = udp_connected(socket);
    unsigned closed = how + 1;
    unsigned previous = atomic_fetch_or(&socket->state->udp_shutdown, closed);
    if (closed & ~previous) {
        kernel_host_ready_refresh(&socket->readiness);
        if (socket->watch.point) {
            uint32_t events = (closed & KERNEL_UDP_SHUT_READ ? GUEST_EVENT_IN : 0) |
                              (closed & KERNEL_UDP_SHUT_WRITE ? GUEST_EVENT_OUT : 0);
            kernel_wake_notify(socket->instance->wake, socket->watch.point, events);
        }
    }
    return connected ? 0 : -LINUX_ENOTCONN;
}

// Poll can observe an established transport before connect reports success to the guest.
static int tcp_connect_retry(SocketObject *socket) {
    KernelSocketState *state = socket->state;
    unsigned refusal = atomic_load(&state->tcp_refusal);
    if (tcp_refusal_active(refusal)) {
        atomic_store(&state->tcp_refusal, 0);
        tcp_release_refused_binding(socket, loopback_of(socket));
        kernel_host_ready_refresh(&socket->readiness);
        return refusal == KERNEL_TCP_REFUSAL_PENDING ? -LINUX_ECONNREFUSED : -LINUX_ECONNABORTED;
    }
    if (!state->connecting) return state->connected_stream || state->listening ? -LINUX_EISCONN : CONNECT_DIRECTLY;
    unsigned dial = dial_state(socket);
    // A dial that ended: connect reports it as it reports a connection made or failed.
    if (dial == KERNEL_SOCKET_DIAL_READY || dial == KERNEL_SOCKET_DIAL_FAILED) return dial_settle(socket);
    int ready = socket->egress ? socket->egress->state == EGRESS_READY
                               : state->connected_stream || native_stream_connected(socket);
    if (!ready) return CONNECT_DIRECTLY;
    state->connecting = 0;
    state->connected_stream = 1;
    return 0;
}

static int64_t socket_operation(const GuestSockets *sockets, GuestFdResource resource,
                                NativeSocket handle, GuestOperation op, const uint64_t args[6]) {
    SocketObject *object = resource.metadata;
    struct sockaddr_storage address = {0};
    SocketLength size = sizeof(address);
    uint32_t capacity;
    int error;
    switch (op) {
    case GUEST_BIND: case GUEST_CONNECT: {
#ifndef _WIN32
        if (object->family == LINUX_AF_UNIX)
            return local_bind_or_connect(sockets, object, op, args[1], args[2]);
#endif
        Instance *instance = loopback_of(object);
        uint16_t family = 0;
        unsigned refusal = object->state->listening ? 0 : atomic_load(&object->state->tcp_refusal);
        if ((instance || socket_is_udp(object) || refusal) && op == GUEST_CONNECT && args[2] >= sizeof(family) &&
            !read_value(sockets, args[1], &family, sizeof(family)) && family == 0) {
            if (refusal) {
                tcp_disconnect_refusal(object, instance, refusal);
                return 0;
            }
            return loopback_disconnect(object);
        }
        error = read_address(sockets, args[1], (uint32_t)args[2], &address, &size);
        if (error) return error;
        if (op == GUEST_CONNECT && socket_is_tcp(object)) {
            error = tcp_connect_retry(object);
            if (error != CONNECT_DIRECTLY) return error;
        }
        if (instance && op == GUEST_BIND) return loopback_bind_guest(object, instance, &address);
        if (instance) {
            error = loopback_connect(sockets, resource, instance, &address);
            if (error != LOOPBACK_OUTSIDE) return error;
        }
        if (op == GUEST_CONNECT) {
            if (socket_is_tcp(object)) {
                if (native_tcp_destination_reserved(object, &address)) return tcp_refuse_connect(object, NULL);
                error = tcp_activate_transport(object);
                if (error) return error;
                native_tcp_withdraw_reservation(object);
                return connect_guest(sockets, resource, &address, size);
            }
            if (!socket_is_udp(object)) return connect_guest(sockets, resource, &address, size);
            KernelNetSockaddr peer;
            if (sockaddr_of(&address, &peer) == object->family && !peer.port) {
                KernelNetClass kind = kernel_net_classify(&peer.address);
                if (kind == KERNEL_NET_ANY || kind == KERNEL_NET_LOOPBACK)
                    return udp_connect_zero_port(object, &address);
            }
            error = connect_guest(sockets, resource, &address, size);
            if (!error && udp_zero_peer(object) && !object->state->routed_peer.direct)
                object->state->routed_peer = (KernelSocketPeer){0};
            return error;
        }
        KernelNetSockaddr local;
        Instance *native_instance = native_loopback_instance();
        int register_native = native_instance && sockaddr_of(&address, &local) &&
                              kernel_net_classify(&local.address) == KERNEL_NET_LOOPBACK;
        error = native_inet_bind(socket_is_tcp(object) ? native_instance : NULL, handle, &address, size);
        if (error) return error;
        object->state->tcp_refused_local = (KernelNetSockaddr){0};
        if (register_native && socket_is_tcp(object)) native_tcp_bound(object, native_instance, handle);
        if (register_native && socket_is_udp(object)) {
            // The host binding remains usable if the instance cannot share another description.
            if (!object->status && share_socket(object) > 0) socket_state_lock(object);
            if (object->status) object->state->udp_native_loopback_bound = 1;
        }
        return 0;
    }
    case GUEST_LISTEN: {
        if (object->state->connected_stream || object->state->connecting ||
            tcp_refusal_active(atomic_load(&object->state->tcp_refusal)))
            return -LINUX_EINVAL;
        Instance *instance = loopback_of(object);
        if (instance && (error = loopback_listen(object, instance))) return error;
        error = tcp_activate_transport(object);
        if (error) return error;
        KernelNetSockaddr reservation = native_tcp_withdraw_reservation(object);
        if (listen(handle, (int)(uint32_t)args[1])) {
            error = linux_error(net_error());
            native_tcp_publish_reservation(object, reservation);
            return -error;
        }
        object->state->listening = 1;
        if (atomic_load(&object->state->tcp_refusal) == KERNEL_TCP_REFUSAL_DETACHED)
            atomic_store(&object->state->tcp_refusal, 0);
        object->state->tcp_refused_local = (KernelNetSockaddr){0};
        kernel_host_ready_refresh(&object->readiness);
        return 0;
    }
    case GUEST_ACCEPT4: return accept_guest(sockets, resource, args);
    case GUEST_GETSOCKNAME: case GUEST_GETPEERNAME: {
        uint32_t limit = object->family == LINUX_AF_UNIX ? 2 + GUEST_UNIX_PATH + 1 : LINUX_INET6_BYTES;
        error = output_capacity(sockets, args[2], limit, &capacity);
        if (error) return error;
        if (op == GUEST_GETSOCKNAME && object->state->tcp_refused_local.port)
            return write_endpoint(sockets, object, args[1], args[2], capacity, &object->state->tcp_refused_local);
        const SocketEgress *egress = object->egress;
        if (op == GUEST_GETPEERNAME) {
            if (udp_zero_peer(object)) return -LINUX_ENOTCONN;
            if (egress && object->type == LINUX_STREAM && egress->state != EGRESS_READY) return -LINUX_ENOTCONN;
            unsigned dial = dial_state(object);
            if (dial == KERNEL_SOCKET_DIAL_PENDING || dial == KERNEL_SOCKET_DIAL_FAILED) return -LINUX_ENOTCONN;
            // A connection in progress has no peer yet (Linux: ENOTCONN until TCP_ESTABLISHED),
            // whatever the host says of it.
            if (socket_is_tcp(object) && object->state->connecting && !object->state->connected_stream) {
                if (!native_stream_connected(object)) return -LINUX_ENOTCONN;
                object->state->connected_stream = 1;
            }
            if (socket_peer_native(&object->state->routed_peer, &address))
                return write_address(sockets, args[1], args[2], capacity, &address, NULL);
        }
        if (egress && egress->replies != BAD_SOCKET) { // answered by the stream answer path: no host port
            KernelNetSockaddr name = {.address = object->family == LINUX_AF_INET ? kernel_net_guest_address()
                                                                                 : wildcard(LINUX_AF_INET6)};
            return write_endpoint(sockets, object, args[1], args[2], capacity, &name);
        }
        if (loopback_of(object)) {
            KernelNetSockaddr name;
            error = loopback_name(object, op == GUEST_GETPEERNAME, &name);
            return error ? error : write_endpoint(sockets, object, args[1], args[2], capacity, &name);
        }
        if (op == GUEST_GETSOCKNAME && socket_is_udp(object)) {
            int native_family = object->family == LINUX_AF_INET ? AF_INET : AF_INET6;
            error = host_socket_udp_local((uintptr_t)handle, native_family, &address, sizeof(address));
            if (error < 0) return error;
            KernelNetSockaddr local;
            if (udp_zero_peer(object) && sockaddr_of(&address, &local)) {
                udp_zero_peer_local(object, &local);
                return write_endpoint(sockets, object, args[1], args[2], capacity, &local);
            }
            return write_address(sockets, args[1], args[2], capacity, &address, NULL);
        }
        error = op == GUEST_GETSOCKNAME ? getsockname(handle, (struct sockaddr *)&address, &size)
                                        : getpeername(handle, (struct sockaddr *)&address, &size);
        const char *name = NULL;
#ifndef _WIN32
        if (op == GUEST_GETSOCKNAME) name = object->local_name;
#endif
        return error ? -linux_error(net_error()) : write_address(sockets, args[1], args[2], capacity, &address, name);
    }
    case GUEST_SHUTDOWN:
        if (args[1] > 2) return -22;
        if (socket_is_udp(object)) return udp_shutdown(object, (unsigned)args[1]);
        return shutdown(handle, (int)args[1]) ? -linux_error(net_error()) : 0;
    case GUEST_SETSOCKOPT: case GUEST_GETSOCKOPT:
        if (loopback_of(object) && loopback_option(sockets, object, args, op == GUEST_GETSOCKOPT, &error)) return error;
        return socket_option(sockets, object, handle, args, op == GUEST_GETSOCKOPT);
    case GUEST_SENDMSG: case GUEST_RECVMSG:
        if (object->type != LINUX_DGRAM &&
            (object->type != LINUX_STREAM || (object->family != LINUX_AF_INET && object->family != LINUX_AF_INET6)))
            return -LINUX_EOPNOTSUPP;
        return inet_socket_message(sockets, object, args, op == GUEST_SENDMSG, NULL);
    case GUEST_SENDTO: case GUEST_RECVFROM: {
        int writing = op == GUEST_SENDTO;
        if (object->type == LINUX_DGRAM) return datagram(sockets, object, args, writing);
        uint64_t flags = args[3];
        // Out-of-band data goes out as the host's, whose receiver's owner gets SIGURG (core/fd/fasync.h),
        // and comes in as the host's too (transfer).
        unsigned allowed = LINUX_MSG_DONTWAIT | LINUX_MSG_OOB |
                           (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK | LINUX_MSG_WAITALL);
        int stream_read = !writing && socket_is_tcp(object);
        if (stream_read) allowed |= LINUX_MSG_TRUNC | LINUX_MSG_CTRUNC;
        // An internet socket's error queue (IP_RECVERR) is never filled here: reading it finds it
        // empty, which Linux answers with EAGAIN without waiting.
        if (!writing && (flags & LINUX_MSG_ERRQUEUE) && object->family != LINUX_AF_UNIX) return -LINUX_EAGAIN;
        if (flags & ~((uint64_t)allowed)) return -95;
        if (writing && args[4]) {
            uint32_t length = (uint32_t)args[5];
            if (length > sizeof(struct sockaddr_storage)) return -22;
            if (guest_memory_prefix(sockets->memory, (GuestAddress){args[4]}, length, GUEST_READ) != length)
                return -14;
        }
        GuestAddress buffer = {args[1]};
        size_t limit = socket_stream_receive_limit(sockets->memory, stream_read);
        size_t size = args[2] > limit ? limit : (size_t)args[2];
        if (!socket_payload_access(sockets, buffer, size, writing, stream_read)) return -14;
        int64_t result = transfer_guest(sockets, resource, buffer, size, writing, (unsigned)flags);
        if (!writing && args[4] && result >= 0) {
            error = output_capacity(sockets, args[5], 0, &capacity);
            if (!error) error = write_output(sockets, args[4], args[5], capacity, NULL, 0);
            if (error) return error;
        }
        return result;
    }
    default: return -38;
    }
}

static int64_t kernel_socket_op(const GuestSockets *sockets, GuestFdResource resource,
                                GuestOperation op, const uint64_t args[6], SocketMessageInfo *info) {
    const KernelFileOps *ops = resource.ops;
    int flags = guest_resource_open_flags(&resource);
    if (flags >= 0 && (flags & KOPEN_PATH)) return -LINUX_EBADF;
    // A socket call on any other file (a device, a pipe, an eventfd) is ENOTSOCK, as Linux's
    // sockfd_lookup answers; a socket without the operation is EOPNOTSUPP below.
    if (!guest_socket_kernel(resource)) return -LINUX_ENOTSOCK;
    if ((op == GUEST_GETSOCKOPT || op == GUEST_SETSOCKOPT) && args[1] == LINUX_SOL_SOCKET &&
        (args[2] == LINUX_SO_DOMAIN || args[2] == LINUX_SO_PROTOCOL)) {
        int protocol = kernel_netlink_protocol(&resource);
        return protocol < 0 ? protocol :
               guest_socket_identity_option(sockets, args, op == GUEST_GETSOCKOPT, LINUX_AF_NETLINK, protocol);
    }
    switch (op) {
    case GUEST_BIND: {
        if (!ops->bind) return -LINUX_EOPNOTSUPP;
        unsigned char buf[128];
        uint32_t len = (uint32_t)args[2];
        if (len > sizeof(buf)) return -LINUX_EINVAL;
        int err = read_value(sockets, args[1], buf, len);
        return err ? err : ops->bind(resource.metadata, buf, len);
    }
    case GUEST_GETSOCKNAME: {
        if (!ops->getsockname) return -LINUX_EOPNOTSUPP;
        uint32_t cap = 0;
        int err = output_capacity(sockets, args[2], 128, &cap);
        if (err) return err;
        unsigned char buf[128];
        uint32_t out_len = cap;
        err = ops->getsockname(resource.metadata, buf, &out_len);
        return err ? err : write_output(sockets, args[1], args[2], cap, buf, out_len);
    }
    case GUEST_SENDTO: {
        if (!ops->sendto) return -LINUX_EOPNOTSUPP;
        size_t len = (size_t)args[2];
        if (len > GUEST_STREAM_CHUNK) return -LINUX_EMSGSIZE;
        if (guest_memory_prefix(sockets->memory, (GuestAddress){args[1]}, len, GUEST_READ) != len)
            return -LINUX_EFAULT;
        unsigned char addr[128];
        uint32_t alen = (uint32_t)args[5];
        if (args[4] && alen) {
            if (alen > sizeof(addr)) return -LINUX_EINVAL;
            int err = read_value(sockets, args[4], addr, alen);
            if (err) return err;
        }
        return ops->sendto(resource.metadata, guest_memory_data(sockets->memory, args[1]),
                           len, (uint32_t)args[3], args[4] ? addr : NULL, alen);
    }
    case GUEST_RECVFROM: {
        if (!ops->recvfrom) return -LINUX_EOPNOTSUPP;
        size_t len = (size_t)(args[2] > GUEST_STREAM_CHUNK ? GUEST_STREAM_CHUNK : args[2]);
        if (guest_memory_prefix(sockets->memory, (GuestAddress){args[1]}, len, GUEST_WRITE) != len)
            return -LINUX_EFAULT;
        uint32_t cap = 0;
        if (args[4]) {
            int err = output_capacity(sockets, args[5], 128, &cap);
            if (err) return err;
        }
        unsigned char addr[128];
        uint32_t out_alen = cap;
        int64_t n = ops->recvfrom(resource.metadata, guest_memory_data(sockets->memory, args[1]),
                                  len, (uint32_t)args[3], args[4] ? addr : NULL,
                                  args[4] ? &out_alen : NULL);
        if (n >= 0 && args[4]) {
            int err = write_output(sockets, args[4], args[5], cap, addr, out_alen);
            if (err) return err;
        }
        return n;
    }
    case GUEST_SENDMSG:
    case GUEST_RECVMSG: {
        int writing = (op == GUEST_SENDMSG);
        if (writing ? !ops->sendto : !ops->recvfrom) return -LINUX_EOPNOTSUPP;
        GuestSocketMessage msg;
        int err = read_value(sockets, args[1], &msg, sizeof(msg));
        if (err) return err;
        if (!writing && !writable(sockets, args[1], sizeof(msg))) return -LINUX_EFAULT;
        if (msg.vector_count > 64) return -LINUX_EINVAL;
        GuestIOVec vecs[64];
        if (msg.vector_count) {
            err = read_value(sockets, msg.vectors, vecs, (size_t)msg.vector_count * sizeof(*vecs));
            if (err) return err;
        }
        size_t total = 0;
        int clipped = 0;
        for (size_t i = 0; i < msg.vector_count; ++i) {
            if (vecs[i].length > INT64_MAX) return -LINUX_EINVAL;
            if (vecs[i].length > GUEST_STREAM_CHUNK - total) {
                clipped = 1;
                vecs[i].length = GUEST_STREAM_CHUNK - total;
            }
            if (guest_memory_prefix(sockets->memory, vecs[i].base, (size_t)vecs[i].length,
                                    writing ? GUEST_READ : GUEST_WRITE) != (size_t)vecs[i].length)
                return -LINUX_EFAULT;
            total += (size_t)vecs[i].length;
        }
        // Kernel events have pid zero. Userspace uevents carry the publisher's
        // nonzero pid, and the netlink publisher checks its uid and gid.
        int kernel_credentials = !writing && kernel_netlink_passcred(&resource, -1) > 0;
        unsigned char credentials[32] = {0}; // CMSG_SPACE(sizeof(struct ucred))
        bool copy_credentials = kernel_credentials && msg.control_length >= sizeof(credentials);
        if (copy_credentials && !writable(sockets, msg.control, sizeof(credentials))) return -LINUX_EFAULT;
        unsigned char addr[128];
        if (writing && msg.name) {
            if (msg.name_length > sizeof(addr)) return -LINUX_EINVAL;
            err = read_value(sockets, msg.name, addr, msg.name_length);
            if (err) return err;
        }
        unsigned char *tmp = kernel_call_alloc(total ? total : 1);
        if (!tmp) return -LINUX_ENOMEM;
        if (writing) {
            size_t off = 0;
            for (size_t i = 0; i < msg.vector_count; ++i) {
                if (vecs[i].length) memcpy(tmp + off, guest_memory_data(sockets->memory, vecs[i].base.value), (size_t)vecs[i].length);
                off += (size_t)vecs[i].length;
            }
            int64_t r = ops->sendto(resource.metadata, tmp, total, (uint32_t)args[2],
                                    msg.name ? addr : NULL, msg.name ? msg.name_length : 0);
            kernel_call_free(tmp);
            if (info && r >= 0) info->short_send = clipped || (size_t)r < total;
            return r;
        }
        uint32_t alen = msg.name ? (msg.name_length < sizeof(addr) ? msg.name_length : sizeof(addr)) : 0;
        uint32_t pid = 0;
        void *name = msg.name ? addr : NULL;
        uint32_t *name_len = msg.name ? &alen : NULL;
        int64_t n = copy_credentials
            ? kernel_netlink_recvmsg(&resource, tmp, total, (uint32_t)args[2], name, name_len, &pid)
            : ops->recvfrom(resource.metadata, tmp, total, (uint32_t)args[2], name, name_len);
        if (n >= 0) {
            size_t got = (size_t)n < total ? (size_t)n : total;
            size_t off = 0;
            for (size_t i = 0; i < msg.vector_count && off < got; ++i) {
                size_t chunk = (size_t)vecs[i].length;
                if (chunk > got - off) chunk = got - off;
                if (chunk) memcpy(guest_memory_data(sockets->memory, vecs[i].base.value), tmp + off, chunk);
                off += chunk;
            }
            if (msg.name) {
                err = write_output(sockets, msg.name, args[1] + offsetof(GuestSocketMessage, name_length),
                                   msg.name_length, addr, alen);
                if (err) n = err;
            }
            uint64_t control_size = 0;
            uint32_t out_flags = ((size_t)n > total) ? LINUX_MSG_TRUNC : 0;
            if (copy_credentials) {
                struct { uint64_t length; int32_t level, type; } header = {
                    sizeof(header) + 12u, LINUX_SOL_SOCKET, 2 /* SCM_CREDENTIALS */};
                memcpy(credentials, &header, sizeof(header));
                memcpy(credentials + sizeof(header), &pid, sizeof(pid));
                memcpy(guest_memory_data(sockets->memory, msg.control), credentials, sizeof(credentials));
                control_size = sizeof(credentials);
            } else if (kernel_credentials) out_flags |= 8u; // MSG_CTRUNC
            memcpy(guest_memory_data(sockets->memory, args[1] + offsetof(GuestSocketMessage, control_length)), &control_size, 8);
            memcpy(guest_memory_data(sockets->memory, args[1] + offsetof(GuestSocketMessage, flags)), &out_flags, 4);
        }
        kernel_call_free(tmp);
        return n;
    }
    case GUEST_SHUTDOWN:
        return ops->shutdown ? ops->shutdown(resource.metadata, (int)args[1]) : -LINUX_EOPNOTSUPP;
    case GUEST_SETSOCKOPT:
        if (args[1] == LINUX_SOL_SOCKET && args[2] == 16 /* SO_PASSCRED */ &&
            kernel_netlink_passcred(&resource, -1) >= 0) {
            int enabled;
            if (args[4] < sizeof(enabled)) return -LINUX_EINVAL;
            int error = read_value(sockets, args[3], &enabled, sizeof(enabled));
            if (error) return error;
            kernel_netlink_passcred(&resource, enabled != 0);
            return 0;
        }
        return 0; // Tolerate SO_RCVBUF / SO_SNDBUF / NETLINK_EXT_ACK tuning on kernel sockets
    case GUEST_GETSOCKOPT: {
        int value = args[1] == LINUX_SOL_SOCKET && args[2] == 16 ? kernel_netlink_passcred(&resource, -1) : 0;
        if (value < 0) value = 0;
        uint32_t cap = 0;
        int err = output_capacity(sockets, args[4], sizeof(value), &cap);
        return err ? err : write_output(sockets, args[3], args[4], cap, &value, cap);
    }
    default:
        return -LINUX_EOPNOTSUPP;
    }
}

// The instance's AF_UNIX sockets (core/net/unix_socket.h).
static KernelUnix *unix_sockets(void) { return kernel_current->process->instance->unix_sockets; }

static KernelTimespec batch_time_left(KernelTimespec timeout, int64_t started) {
    const int64_t nanoseconds = INT64_C(1000000000);
    int64_t now = kernel_clock_monotonic_ns();
    uint64_t elapsed = now > started ? (uint64_t)now - (uint64_t)started : 0;
    timeout.sec -= (int64_t)(elapsed / nanoseconds);
    timeout.nsec -= (int64_t)(elapsed % nanoseconds);
    if (timeout.nsec < 0) {
        --timeout.sec;
        timeout.nsec += nanoseconds;
    }
    return timeout.sec < 0 ? (KernelTimespec){0} : timeout;
}

static int socket_batch_check(const GuestFdResource *resource, int writing) {
    int open_flags = guest_resource_open_flags(resource);
    if (open_flags >= 0 && (open_flags & KOPEN_PATH)) return -LINUX_EBADF;
    int native = guest_socket_resource(*resource);
    if (!native && !guest_socket_kernel(*resource)) return -LINUX_ENOTSOCK;
    if (native) {
        const SocketObject *socket = resource->metadata;
        if ((socket->type != LINUX_DGRAM && socket->type != LINUX_STREAM) ||
            (socket->family != LINUX_AF_INET && socket->family != LINUX_AF_INET6))
            return -LINUX_ENOSYS;
    }
    const KernelFileOps *ops = resource->ops;
    if (writing) return native || (ops && (ops->socket_sendmsg || ops->sendto)) ? 0 : -LINUX_EOPNOTSUPP;
    return ops && ops->socket_error && (native || ops->socket_call) ? 0 : -LINUX_ENOSYS;
}

static int socket_batch_entry(const GuestSockets *sockets, const GuestFdResource *resource, GuestOperation op,
                              const uint64_t args[6], uint32_t index, uint32_t flags, SocketMessageInfo *info) {
    uint64_t address, length_address;
    if (__builtin_add_overflow(args[1], index * (uint64_t)sizeof(GuestSocketBatchEntry), &address) ||
        __builtin_add_overflow(address, offsetof(GuestSocketBatchEntry, length), &length_address))
        return -LINUX_EFAULT;

    const uint64_t entry_args[6] = {args[0], address, flags};
    const KernelFileOps *ops = resource->ops;
    int64_t result;
    if (guest_socket_resource(*resource))
        result = inet_socket_message(sockets, resource->metadata, entry_args, op == GUEST_SENDMSG, info);
    else if (op == GUEST_RECVMSG)
        result = ops->socket_call(resource->metadata, sockets, op, entry_args);
    else if (ops->socket_sendmsg)
        result = ops->socket_sendmsg(resource->metadata, sockets, address, flags, &info->short_send);
    else
        result = kernel_socket_op(sockets, *resource, op, entry_args, info);
    if (result < 0) return (int)result;
    uint32_t length = (uint32_t)result;
    // Linux counts the entry only after reporting its length, even if sending already queued it.
    return guest_copy_out(sockets->memory, length_address, &length, sizeof(length));
}

static int64_t send_socket_batch(const GuestSockets *sockets, const GuestFdResource *resource, const uint64_t args[6]) {
    int error = socket_batch_check(resource, 1);
    if (error) return error;
    uint32_t count = (uint32_t)args[2];
    if (count > GUEST_SOCKET_IOV_MAX) count = GUEST_SOCKET_IOV_MAX;
    uint32_t sent = 0;
    while (sent < count) {
        SocketMessageInfo info = {0};
        error = socket_batch_entry(sockets, resource, GUEST_SENDMSG, args, sent, (uint32_t)args[3], &info);
        if (error) break;
        ++sent;
        if (info.short_send) break;
    }
    return sent ? (int64_t)sent : error;
}

static int64_t receive_socket_batch(const GuestSockets *sockets, const GuestFdResource *resource,
                                    const uint64_t args[6], KernelTimespec timeout, int64_t started) {
    int result = socket_batch_check(resource, 0);
    if (result) return result;
    const KernelFileOps *ops = resource->ops;
    uint32_t flags = (uint32_t)args[3];
    if (!(flags & LINUX_MSG_ERRQUEUE)) {
        int pending = ops->socket_error(resource->metadata, 0);
        if (pending) return pending > 0 ? -pending : pending;
    }

    uint32_t capacity = (uint32_t)args[2], received = 0;
    KernelTimespec remaining = timeout;
    while (received < capacity) {
        SocketMessageInfo info = {0};
        result = socket_batch_entry(sockets, resource, GUEST_RECVMSG, args, received,
                                    flags & ~(uint32_t)LINUX_MSG_WAITFORONE, &info);
        if (result) break;
        ++received;
        if (flags & LINUX_MSG_WAITFORONE) flags |= LINUX_MSG_DONTWAIT;
        // Linux checks the deadline between messages, after counting a successful receive.
        if (args[4]) {
            remaining = batch_time_left(timeout, started);
            if (!remaining.sec && !remaining.nsec) break;
        }
        if (info.received_flags & LINUX_MSG_OOB) break;
    }
    if (!received) return result;
    if (result < 0 && result != -LINUX_EAGAIN) ops->socket_error(resource->metadata, (int)-result);
    if (args[4] && guest_copy_out(sockets->memory, args[4], &remaining, sizeof(remaining))) return -LINUX_EFAULT;
    return received;
}

int64_t guest_socket_operation(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]) {
    KernelUnix *local = (op == GUEST_SOCKET || op == GUEST_SOCKETPAIR) && args[0] == LINUX_AF_UNIX ? unix_sockets() : NULL;
    if (op == GUEST_SOCKET) {
        unsigned kind = (uint32_t)args[1] & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
        if (local && (!sockets->local_path || kind == KERNEL_UNIX_SEQPACKET))
            return kernel_unix_socket(sockets, local, (uint32_t)args[1], (uint32_t)args[2]);
        return make_socket(sockets, args[0], args[1], args[2]);
    }
    if (op == GUEST_SOCKETPAIR) return local ? kernel_unix_socketpair(sockets, local, args) : -LINUX_EAFNOSUPPORT;
    KernelTimespec timeout = {0};
    int64_t started = 0;
    if ((op == GUEST_RECVMMSG || op == GUEST_SENDMMSG) && ((uint32_t)args[3] & UINT32_C(0x80000000)))
        return -LINUX_EINVAL; // MSG_CMSG_COMPAT
    if (op == GUEST_RECVMMSG) {
        if (args[4]) {
            int error = read_value(sockets, args[4], &timeout, sizeof(timeout));
            if (error) return error;
            if (timeout.sec < 0 || timeout.nsec < 0 || timeout.nsec >= INT64_C(1000000000)) return -LINUX_EINVAL;
            started = kernel_clock_monotonic_ns();
        }
    }
    // Under KSYS_LOCK_FILE for the calls that move data or look at the socket (core/syscall_table.c):
    // a socket that is not KernelFileOps.concurrent sends the call back to run holding the
    // process's tables alone.
    GuestFileDescription *file;
    int64_t result = guest_fd_use(sockets->files, (int)(uint32_t)args[0], &file);
    if (result) return result;
    GuestFdResource resource = *guest_file_resource(file);
    if (op == GUEST_RECVMMSG) result = receive_socket_batch(sockets, &resource, args, timeout, started);
    else if (op == GUEST_SENDMMSG) result = send_socket_batch(sockets, &resource, args);
    else if (guest_socket_resource(resource)) {
        SocketObject *socket = resource.metadata;
        int data = op == GUEST_SENDTO || op == GUEST_RECVFROM || op == GUEST_SENDMSG || op == GUEST_RECVMSG;
        if (!data) socket_state_lock(socket);
        int set_socket_option = op == GUEST_SETSOCKOPT && args[1] == LINUX_SOL_SOCKET;
        int native_change = (op == GUEST_CONNECT || (set_socket_option && (args[2] == 2 || args[2] == 15))) &&
                            socket->state->udp_native_loopback_bound;
        if (native_change) {
            // A different sender may run while the host changes the native binding or peer.
            kernel_udp_ingress_set(socket->instance, socket->description, (KernelNetSockaddr){0},
                                   (KernelNetSockaddr){0}, 0, 0);
        }
        NativeSocket handle = socket->handle;
        if (op == GUEST_BIND || op == GUEST_GETSOCKNAME || op == GUEST_SETSOCKOPT || op == GUEST_GETSOCKOPT)
            result = tcp_borrow_transport(socket, &handle);
        else
            result = data ? 0 : tcp_sync_transport(socket);
        int borrowed = handle != socket->handle;
        if (!result) result = socket_operation(sockets, resource, handle, op, args);
        if (borrowed) close_socket(handle);
        if (socket_is_udp(socket) &&
            (native_change || op == GUEST_CONNECT || (!result && set_socket_option && args[2] == 8) ||
             (!result && op == GUEST_BIND && socket->state->udp_native_loopback_bound)))
            udp_update_ingress(socket);
        if (!data) socket_state_unlock(socket);
    }
    else if (resource.kind != GUEST_FILE_KERNEL) result = -88;
    else if (resource.ops && resource.ops->socket_call) // the file takes the call whole
        result = resource.ops->socket_call(resource.metadata, sockets, op, args);
    else result = kernel_socket_op(sockets, resource, op, args, NULL);
    guest_file_release(file);
    return result;
}
