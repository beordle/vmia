#include "core/task/observe.h"
#include "core/net/socket.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/fd/fasync.h"
#include "core/fd/file_io.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/net/identity.h"
#include "core/net/loopback.h"
#include "core/net/egress.h"
#include "core/net/host_net.h"
#include "core/net/socks5.h"
#include "core/net/tunnel.h"
#include "core/net/sockopt.h"
#include "core/net/unix_socket.h"
#include "core/net/inet_local_socket.h"
#include "core/net/netlink.h"
#include "core/task/policy.h"
#include "core/util/debug_options.h"
#include "core/snapshot/record_walk.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/call_memory.h"

// The host's sockets are core/net/host_net.h's primitives: this file has no host of its own.
typedef KernelHostSocket NativeSocket;
typedef uint32_t SocketLength;
#define BAD_SOCKET KERNEL_HOST_SOCKET_NONE

static void close_socket(NativeSocket handle) { kernel_host_net.close(handle); }

#include <assert.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    LINUX_UDP = 17, LINUX_TCP_INFO = 11, LINUX_TCP_INQ = 36,
    LINUX_SO_OOBINLINE = 10, LINUX_TCP_MIN_MSS = 88, LINUX_MAX_TCP_WINDOW = 32767,
    LINUX_SO_TIMESTAMP = 29, LINUX_SO_TIMESTAMPNS = 35,
    LINUX_SO_TIMESTAMP_NEW = 63, LINUX_SO_TIMESTAMPNS_NEW = 64,
    LINUX_MSG_CTRUNC = 0x8,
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
    // The instance's DNS wake point (Instance.dns_settled), watched while a query of the socket
    // waits for an identical exchange (dns_ask); dns_watching: the instance, NULL until then.
    KernelWakeWatch dns_watch;
    Instance *dns_watching;
    KernelWaiterQueue tcp_waiters;
    _Atomic uint32_t dial_taken; // the dial whose connection this process's host socket is (KernelSocketDial)
    // A TCP socket on the instance's loopback: what this process has of its endpoint (state->lo),
    // made at its first use; `lo_ref` is the endpoint it is of, 0 before.
    KernelInetLocalFile lo;
    _Atomic uint32_t lo_ref;
} SocketObject;

static GuestSockets socket_waits(const GuestSockets *sockets) {
    return (GuestSockets){.unlock = sockets->unlock, .lock = sockets->lock};
}

int guest_socket_resource(GuestFdResource resource) { return resource.kind == GUEST_FILE_SOCKET; }

int guest_socket_local_endpoint(const GuestFdResource *resource, uint32_t *ref) {
    if (!guest_socket_resource(*resource)) return 0;
    const SocketObject *socket = resource->metadata;
    *ref = socket->type == LINUX_STREAM && !socket->state->dual_listener ? atomic_load(&socket->state->lo) : 0;
    return *ref != 0;
}
int guest_socket_kernel(GuestFdResource resource) {
    KernelStat stat;
    return resource.kind == GUEST_FILE_KERNEL && resource.ops && resource.ops->stat &&
           !resource.ops->stat(resource.metadata, &stat) && (stat.mode & 0170000u) == 0140000u;
}
static int tcp_sync_transport(SocketObject *socket);
static int replace_handle(SocketObject *object, NativeSocket fresh);
static int replace_handle_in(SocketObject *object, NativeSocket fresh, int relay_locked);

uintptr_t guest_socket_handle(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    // A socket on the instance's transport has nothing on the host to wait for.
    if (socket->type == LINUX_STREAM && atomic_load(&socket->state->lo) && !socket->state->dual_listener)
        return (uintptr_t)BAD_SOCKET;
    return tcp_sync_transport(socket) ? (uintptr_t)BAD_SOCKET : (uintptr_t)socket->handle;
}

// A description's lock is a member's word (core/instance/process_table.h): its holder pins and exports
// the socket, which asks the broker, and only a process that has the socket open takes it, which the
// broker's never has.
static void socket_state_lock(const SocketObject *socket) {
    if (socket->status) kernel_ptable_lock_member_word(socket->description_objects->processes, &socket->status->lock);
}

static void socket_state_unlock(const SocketObject *socket) {
    if (socket->status) kernel_ptable_unlock_member_word(&socket->status->lock);
}

int64_t guest_socket_export_native(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    socket_state_lock(socket);
    int error = tcp_sync_transport(socket);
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

// The instance's loopback network: see its section below.
enum { LOOPBACK_OUTSIDE = 1, LOOPBACK_DROP = 2, LOOPBACK_QUEUED = 3 };
static Instance *loopback_of(const SocketObject *socket);
static unsigned sockaddr_of(const KernelSockaddr *native, KernelNetSockaddr *out);
static int socket_route(SocketObject *socket, Instance *instance, const KernelNetAddress *address);
static SocketLength native_sockaddr(const KernelNetSockaddr *name, unsigned family, KernelSockaddr *out);
static void loopback_release(SocketObject *socket, const KernelInetNames *names);
static int loopback_destination(SocketObject *socket, KernelSockaddr *peer, SocketLength *size,
                                const void *bytes, size_t length);
static int loopback_received(SocketObject *socket, KernelSockaddr *peer);
static int udp_autobind(SocketObject *socket);
static void disconnect_udp_host(SocketObject *socket);
static void egress_free(SocketObject *socket);
static int socket_handoff_ready(const SocketObject *socket);
static const KernelEgress *egress_handler(void);
static int host_take_socket_error(NativeSocket handle);

static int socket_is_tcp(const SocketObject *socket);
static int socket_is_local(const SocketObject *socket);
static KernelInetLocalFile *socket_local_file(SocketObject *socket, int locked);
static int wait_listener(SocketObject *object, NativeSocket listener, KernelInetLocalFile *local, int64_t deadline);
static void loopback_time_wait(SocketObject *socket, const KernelInetNames *names);

static void close_socket_description(GuestFdResource resource, int explicit_close) {
    SocketObject *socket = resource.metadata;
    socket_state_lock(socket);
    KernelInetNames names = socket->state->net;
    int pinned = socket->state->pin_attempted;
    uint32_t lo = atomic_load(&socket->state->lo);
    int may_linger = explicit_close && socket_is_tcp(socket) &&
                     socket->state->linger.enabled && socket->state->linger.seconds > 0;
    socket_state_unlock(socket);
    Instance *instance = socket->instance;
    // The host process's hold goes with its last wrapper (guest_description_put): a right the host
    // process received meanwhile made another.
    GuestDescriptionFiles *wrappers = instance && (instance->fetch_socket || instance->unix_host_handle)
                                          ? instance->description_files : NULL;
    if (atomic_load(&socket->lo_ref)) kernel_inet_local_file_destroy(&socket->lo);
    if (socket->watch.point) {
        assert(instance); // dial_watch watches on the instance the state was published in
        kernel_wake_unwatch(instance->wake, &socket->watch);
    }
    if (socket->dns_watching) kernel_wake_unwatch(socket->dns_watching->wake, &socket->dns_watch);
    if (socket_is_tcp(socket)) kernel_wq_destroy(&socket->tcp_waiters);
    kernel_host_ready_unregister(&socket->readiness);
    egress_free(socket);
    if (may_linger) kernel_block_begin_current();
    kernel_host_net.close(socket->handle);
    if (may_linger) kernel_block_end_current();
    guest_description_put(wrappers, socket->description_objects, socket->description, socket->file);
    kernel_shared_epoll_host_closed(instance, socket->description);
    if (!socket->description_objects || !kernel_object_live(socket->description_objects, socket->description)) {
        int64_t dialed = socket->status ? atomic_exchange(&socket->state->dial.hold, 0) : 0;
        // A published socket's (publish_socket_state): only those dial, and only through an instance.
        assert((!dialed && !pinned) || instance);
        if (dialed && instance->release_handle) instance->release_handle(instance, dialed);
        if (pinned && instance->reap_sockets) {
            if (may_linger) kernel_block_begin_current();
            instance->reap_sockets(instance);
            if (may_linger) kernel_block_end_current();
        }
        // The description's endpoint closes with it (refactor/38-loopback.md, section 3); a
        // connection that closed first keeps its name in TIME_WAIT.
        int time_wait = 0;
        if (lo && instance && instance->unix_sockets && socket->type == LINUX_DGRAM)
            kernel_transport_disown(instance->unix_sockets, lo);
        else if (lo && instance && instance->unix_sockets)
            time_wait = kernel_inet_local_close(instance->unix_sockets, lo);
        if (time_wait) loopback_time_wait(socket, &names);
        else loopback_release(socket, &names);
        if (instance && socket->state) kernel_socket_state_reap_one(instance, socket->description);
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
    if (size) guest_memory_read(sockets->memory, address, value, size);
    return 0;
}

static int writable(const GuestSockets *sockets, uint64_t address, size_t size) {
    return guest_memory_prefix(sockets->memory, (GuestAddress){address}, size, GUEST_WRITE) == size;
}

static int socket_policy(KernelPolicySocketOp op, const KernelPath *path, KernelPolicyTransport transport) {
    const KernelPolicy *policy = kernel_policy_current();
    if (!policy) return 0;
    KernelProcess *process = kernel_current->process;
    char name[KERNEL_PATH_MAX];
    // Some file systems have no stable name for an open directory, and a policy that compares names
    // needs one before the operation is dispatched.
    if (path && kernel_path_guest_name(path, name, sizeof(name))) return policy->active(process) ? -LINUX_EPERM : 0;
    return kernel_policy_errno(policy->socket(process, op, path ? name : NULL, transport));
}

int guest_socket_policy_address(int bind, const KernelPath *path) {
    return socket_policy(bind ? KERNEL_POLICY_SOCKET_BIND : KERNEL_POLICY_SOCKET_CONNECT,
                          path, KERNEL_POLICY_SOCKET_OTHER);
}

int guest_socket_policy_inbound(void) {
    return socket_policy(KERNEL_POLICY_SOCKET_RECEIVE, NULL, KERNEL_POLICY_SOCKET_OTHER);
}

static int read_address(const GuestSockets *sockets, uint64_t address, uint32_t length,
                        KernelSockaddr *native, SocketLength *size) {
    uint16_t family;
    if (length < sizeof(family) || length > sizeof(*native)) return -22;
    int error = read_value(sockets, address, &family, sizeof(family));
    if (error) return error;
    unsigned needed = family == LINUX_AF_INET ? LINUX_INET_BYTES : LINUX_INET6_BYTES;
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -97;
    if (length < needed) return -22;
    memset(native, 0, sizeof(*native));
    error = read_value(sockets, address, native, needed);
    if (error) return error;
    if (family == LINUX_AF_INET) memset(native->in.zero, 0, sizeof(native->in.zero));
    *size = needed;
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
    if (count) guest_memory_write(sockets->memory, buffer, bytes, count);
    guest_memory_write(sockets->memory, length, &size, sizeof(size));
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
                         const KernelSockaddr *native) {
    if (native->family == LINUX_AF_INET)
        return write_output(sockets, buffer, length, capacity, native, LINUX_INET_BYTES);
    if (native->family == LINUX_AF_INET6)
        return write_output(sockets, buffer, length, capacity, native, LINUX_INET6_BYTES);
    return -97;
}

static int configure_handle(NativeSocket handle) { return kernel_host_net.configure(handle); }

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

// An AF_INET address given to an AF_INET6 datagram socket is its IPv4-mapped address, as Linux's
// __ip6_datagram_connect and udpv6_sendmsg take it; an IPV6_V6ONLY socket refuses it, connect with
// EAFNOSUPPORT and sendmsg with ENETUNREACH (`refusal`). Rewrites *native as that AF_INET6
// address: 0 or a negative errno. glibc's getaddrinfo connects one AF_INET6 datagram socket to each
// answer to order them (RFC 6724), so an IPv4 address refused here sorted every IPv4 answer last.
static int udp6_mapped_peer(const SocketObject *socket, KernelSockaddr *native, SocketLength *size, int refusal) {
    if (native->family != LINUX_AF_INET || socket->family != LINUX_AF_INET6 || !socket_is_udp(socket)) return 0;
    // A socket of the instance keeps IPV6_V6ONLY with its name (loopback_option), another its host's.
    int v6only = loopback_of(socket) ? (socket->state->net.options & KERNEL_LOOPBACK_V6ONLY) != 0
                                     : socket->state->v6only;
    if (v6only) return -refusal;
    KernelNetSockaddr peer;
    if (!sockaddr_of(native, &peer)) return -LINUX_EINVAL;
    SocketLength mapped = native_sockaddr(&peer, LINUX_AF_INET6, native);
    if (!mapped) return -LINUX_EINVAL;
    *size = mapped;
    return 0;
}

// Host streams need not have published their description yet. They still
// contribute to the same instance as local and cross-process sockets.
static Instance *account_instance(const SocketObject *socket) {
    if (socket->instance) return socket->instance;
    return kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
}

int guest_socket_account_tag(GuestFdResource resource, int remove, uint32_t uid, uint32_t tag) {
    if (!guest_socket_resource(resource)) return -LINUX_ENOTSOCK;
    SocketObject *socket = resource.metadata;
    if (!socket_is_tcp(socket) && !socket_is_udp(socket)) return -LINUX_EOPNOTSUPP;
    Instance *instance = account_instance(socket);
    KernelSocketAccount *account = &socket->state->account;
    return remove ? kernel_net_untag(instance, account) : kernel_net_tag(instance, account, uid, tag);
}

static KernelPolicyTransport policy_transport(const SocketObject *socket) {
    if (socket_is_tcp(socket)) return KERNEL_POLICY_SOCKET_TCP;
    if (socket_is_udp(socket)) return KERNEL_POLICY_SOCKET_UDP;
    return KERNEL_POLICY_SOCKET_OTHER;
}

static void configure_udp_timestamp(SocketObject *socket) {
    if (socket_is_udp(socket))
        socket->capture_packet_timestamp = !kernel_host_net.set_receive_timestamp(socket->handle, 1, 1);
}

static int apply_tcp_options(const SocketObject *socket, NativeSocket handle) {
    if (!socket_is_tcp(socket)) return 0;
    int error = socket->state->linger.enabled
        ? kernel_host_net.set_linger(handle, socket->state->linger) : 0;
    if (!error && socket->state->receive_timestamp)
        error = kernel_host_net.set_receive_timestamp(handle, 1, 0);
    return error;
}

static int inet_protocol(unsigned type) { return type == LINUX_DGRAM ? LINUX_UDP : LINUX_TCP; }

static uint32_t filter_stream_readiness(uintptr_t native, uint32_t ready, void *context);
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
    // Darwin can retain a pending UDP error on a send. Use the same consumption rule
    // whether a readiness sampler has moved the error to the description or not.
    if (!error && (kernel_host_net.quirks & KERNEL_NET_IO_TAKES_ERROR) && socket->state->udp_native_connected) {
        int native_error = host_take_socket_error(socket->handle);
        if (native_error > 0) error = native_error;
    }
    return error;
}

static uint32_t udp_readiness(SocketObject *socket, uintptr_t native, uint32_t ready, int locked) {
    if (kernel_host_net.udp_poll && (ready & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))) {
        // The relay already holds its source list lock. Try the description lock without
        // waiting because an I/O holder may be refreshing readiness from inside that lock.
        int acquired = !locked && socket->status &&
                       kernel_ptable_try_lock_member_word(socket->description_objects->processes, &socket->status->lock);
        int take_error = (locked || acquired) && !atomic_load(&socket->state->udp_error);
        int error = kernel_host_net.udp_poll(native, &ready, take_error);
        if (error) udp_latch_error(socket, error);
        if (acquired) socket_state_unlock(socket);
    }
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
    if (socket->instance && (socket->instance->fetch_socket || socket->instance->unix_host_handle) &&
        socket->instance->description_files &&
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
    KernelSocketState *shared = kernel_socket_state_init(instance, socket->description, &socket->local_state);
    if (!shared) {
        kernel_object_put(instance->objects, socket->description);
        socket->description = (KernelObjectId){0};
        socket->status = NULL;
        socket->description_objects = NULL;
        socket->instance = NULL;
        return -LINUX_ENFILE;
    }
    socket->state = shared;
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
    return publish_socket_state(socket, task && task->process ? task->process->instance : NULL);
}

static int socket_fork_prepare(void *obj, int32_t child, int undo) {
    SocketObject *socket = obj;
    if (!undo) {
        // A host whose fork copies its sockets inherits the wrapper, including any process-local
        // egress state; elsewhere the child fetches the description from the instance.
        int shared = !(kernel_host_net.quirks & KERNEL_NET_FORK_COPIES) ? share_socket(socket)
                     : socket->status ? 1 : guest_socket_prepare_native_fork((GuestFdResource){.metadata = socket});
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
    assert(!status || instance); // none without objects
    int error = 0;
    KernelSocketState *shared_state =
        (!error && status && instance->inet_sockets) ? kernel_socket_state_of(instance, state.description) : NULL;
    if (!error && (!status || !shared_state ||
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
                             .instance = instance,
                             .description_objects = objects, .description = state.description, .status = status,
                             .state = shared_state};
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

int guest_socket_right_adopt(const GuestSockets *sockets, Instance *instance, KernelObjectId description,
                              uintptr_t handle, GuestFdResource *out) {
    KernelObjects *objects = instance->objects;
    int error = kernel_object_hold(objects, description, objects->processes->self, 0);
    if (error) {
        close_socket((NativeSocket)handle);
        return error;
    }
    const KernelSocketState *shared = kernel_socket_state_of(instance, description);
    if (!shared) {
        close_socket((NativeSocket)handle);
        error = -LINUX_ESTALE;
    } else {
        SocketHandoffState state = {.description = description, .inode = shared->inode,
                                    .family = shared->family, .type = shared->type};
        error = adopt_socket(sockets, instance, handle, state, out);
    }
    if (error) kernel_object_put(objects, description);
    return error;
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
    const KernelSocketState *shared = kernel_socket_state_of(instance, description);
    if (!shared) {
        kernel_object_put(objects, description);
        return -LINUX_ESTALE;
    }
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
                             .family = family, .type = type, .state = &object->local_state};
    object->local_state.account.ipv6 = family == LINUX_AF_INET6;
    object->local_state.account.owner = kernel_cred_current()->fsuid;
    object->local_state.group = kernel_cred_current()->fsgid;
    kernel_inet_options_init(&object->local_state.options);
    if (socket_is_tcp(object)) {
        kernel_wq_init(&object->tcp_waiters);
        Instance *instance = account_instance(object);
        KernelTransportArea *area = instance && instance->unix_sockets ? instance->unix_sockets->area : NULL;
        object->state->tcp_initial_send = area ? atomic_load(&area->tcp_wmem[1]) : KERNEL_INET_SNDBUF_DEFAULT;
        object->state->tcp_initial_receive = area ? atomic_load(&area->tcp_rmem[1]) : KERNEL_INET_RCVBUF_DEFAULT;
    }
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
    unsigned family, kind;
    KernelSocketLinger linger = {0};
    int error = kernel_host_net.describe((NativeSocket)handle, &family, &kind, &linger);
    if (error) {
        close_socket((NativeSocket)handle);
        return error;
    }
    error = wrap_socket(sockets, (NativeSocket)handle, flags, family, kind, out);
    if (!error) {
        SocketObject *socket = out->metadata;
        socket->state->linger = kernel_socket_linger_set((KernelSocketLinger){0}, linger);
    }
    return error;
}

int guest_socket_import(const GuestSockets *sockets, uintptr_t handle, unsigned flags) {
    GuestFdResource resource;
    int error = guest_socket_wrap_native(sockets, handle, flags, &resource);
    return error ? error : guest_fd_add(sockets->files, resource, flags & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

// A new host TCP (LINUX_STREAM) or UDP (LINUX_DGRAM) socket of guest family `family`, configured. 0 or a negative errno.
static int open_inet_handle(unsigned family, unsigned kind, NativeSocket *out) {
    return kernel_host_net.open(family, kind, out);
}

static int make_socket(const GuestSockets *sockets, uint32_t family, uint32_t type, uint32_t protocol) {
    if (family == LINUX_AF_NETLINK) {
        int error = socket_policy(KERNEL_POLICY_SOCKET_CREATE, NULL, KERNEL_POLICY_SOCKET_OTHER);
        if (error) return error;
        unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
        if (kind != LINUX_DGRAM && kind != 3u) return -LINUX_ESOCKTNOSUPPORT; // SOCK_DGRAM or SOCK_RAW
        unsigned of = ((type & GUEST_EVENT_NONBLOCK) ? KOPEN_NONBLOCK : 0) |
                      ((type & GUEST_EVENT_CLOEXEC) ? KOPEN_CLOEXEC : 0);
        return kernel_netlink_create(sockets->files, (int)protocol, of);
    }
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -97;
    unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
    if (kind == 3u && protocol == 255u) { // SOCK_RAW, IPPROTO_RAW, guest table control only
        int error = socket_policy(KERNEL_POLICY_SOCKET_CREATE, NULL, KERNEL_POLICY_SOCKET_OTHER);
        return error ? error : kernel_xt_socket(sockets, family, type);
    }
    if (kind == 3u) {
        // SOCK_RAW: no raw protocol is the wildcard's (inet_create), and opening one asks CAP_NET_RAW.
        if (!protocol) return -LINUX_EPROTONOSUPPORT;
        if (!kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_RAW)) return -LINUX_EPERM;
    }
    if (kind != LINUX_DGRAM && kind != LINUX_STREAM) return -94;
    if (protocol && protocol != (uint32_t)inet_protocol(kind)) return -93;
    NativeSocket handle;
    int error = open_inet_handle(family, kind, &handle);
    return error ? error : install_socket(sockets, handle, type, family, kind);
}

// Readiness now (GUEST_EVENT_*, and KERNEL_NET_POLL_NVAL) for `events`.
static int poll_handle(NativeSocket handle, uint32_t events, uint32_t *returned) {
    int64_t ready = kernel_host_net.poll(handle, events);
    *returned = ready < 0 ? 0 : (uint32_t)ready;
    return ready < 0 ? (int)ready : 0;
}

// Sleeps in the host, out of the park window, until the socket may be ready for `events`, the
// thread has a signal to take, or the monotonic `deadline` (< 0: none).
static void host_sleep(NativeSocket handle, uint32_t events, int64_t deadline) {
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelHostWait wait = {.resource = {.kind = GUEST_FILE_SOCKET, .handle = handle}, .events = events};
    kernel_host_net.wait(&wait, 1, &blocker, deadline);
    kernel_blocker_destroy(&blocker);
}

static int host_reports_rdhup(void) { return (kernel_host_net.quirks & KERNEL_NET_POLL_RDHUP) != 0; }

static uint32_t stream_read_interest(void) {
    return GUEST_EVENT_IN | (host_reports_rdhup() ? GUEST_EVENT_RDHUP : 0);
}

static int stream_read_ended(uint32_t revents) {
    return (revents & (GUEST_EVENT_HUP | (host_reports_rdhup() ? GUEST_EVENT_RDHUP : 0))) != 0;
}

// A nonblocking peek at a stream's next byte: 0 at the peer's FIN.
static int64_t peek_byte(NativeSocket handle) {
    char byte;
    return kernel_host_net.receive(handle, &byte, 1, LINUX_MSG_PEEK, NULL, NULL, NULL);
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
    uint8_t terminal = atomic_load(&state->tcp_close);
    if (terminal & KERNEL_TCP_RESET_PENDING) ready |= GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    else if ((kernel_host_net.quirks & KERNEL_NET_RESET_TAKEN) && (terminal & KERNEL_TCP_RESET_REPORTED))
        ready &= ~GUEST_EVENT_ERR;
    else if (kernel_host_net.stream_close_wait && (ready & GUEST_EVENT_HUP)) {
        if (kernel_host_net.stream_hangup_error(native)) ready |= GUEST_EVENT_ERR;
        else if (kernel_host_net.stream_close_wait(native)) {
            atomic_fetch_or(&state->tcp_close, KERNEL_TCP_PEER_FIN);
            ready = (ready & ~GUEST_EVENT_HUP) | GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
            // Darwin can suppress POLLOUT when the same poll reports the peer's FIN.
            // Sample the still-open write side separately so TCP backpressure is preserved.
            if (!(ready & (GUEST_EVENT_OUT | GUEST_EVENT_ERR))) {
                uint32_t writable;
                if (!poll_handle((NativeSocket)native, GUEST_EVENT_OUT, &writable) && (writable & GUEST_EVENT_OUT))
                    ready |= GUEST_EVENT_OUT;
            }
        }
    } else if ((kernel_host_net.quirks & KERNEL_NET_RESET_TAKEN) && (ready & GUEST_EVENT_HUP) &&
               !(ready & GUEST_EVENT_ERR) && !(terminal & KERNEL_TCP_PEER_FIN) &&
               kernel_host_net.stream_end(native) == 1) {
        atomic_fetch_or(&state->tcp_close, KERNEL_TCP_PEER_FIN);
    }
    if (ready & (GUEST_EVENT_RDHUP | GUEST_EVENT_HUP))
        return guest_poll_with_normal(ready | GUEST_EVENT_IN | GUEST_EVENT_RDHUP);
    if (!(ready & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM)) || (ready & GUEST_EVENT_ERR))
        return ready;
    NativeSocket handle = (NativeSocket)native;
    int32_t threshold = atomic_load(&state->receive_low_water);
    if (kernel_host_net.stream_fin(native)) return ready | GUEST_EVENT_RDHUP;
    if (threshold <= 1) return host_reports_rdhup() || peek_byte(handle) ? ready : ready | GUEST_EVENT_RDHUP;
    int64_t queued = kernel_host_net.stream_queued(native);
    if (queued < 0 || queued >= threshold) return ready;
    // Native EOF remains readable even while the last bytes are below the guest threshold.
    if (!queued && !peek_byte(handle)) return ready | GUEST_EVENT_RDHUP;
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
        deadline = INT64_MAX;
    // A call that parks runs again: its timeout is the one it began with (Linux's restart_block).
    return kernel_park_may(kernel_current) ? kernel_park_fixed(kernel_current, deadline) : deadline;
}

static int64_t socket_deadline(const SocketObject *socket, int writing, int nonblocking) {
    if (nonblocking || (socket_flags(socket) & GUEST_EVENT_NONBLOCK)) return 0;
    return guest_socket_timeout_deadline(writing ? socket->state->send_timeout : socket->state->receive_timeout);
}

static int wait_socket_events(NativeSocket handle, uint32_t events, int64_t deadline, int recheck_ms,
                              uint32_t *returned) {
    int64_t until = deadline;
    if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
    if (recheck_ms >= 0) {
        int64_t recheck = kernel_clock_monotonic_ns() + (int64_t)recheck_ms * 1000000;
        if (until < 0 || recheck < until) until = recheck;
    }
    if (!may_wait()) return -LINUX_EINTR;
    host_sleep(handle, events, until);
    int error = poll_handle(handle, events, returned);
    if (error) return error;
    if (*returned & KERNEL_NET_POLL_NVAL) return -LINUX_EBADF;
    if (!*returned) {
        if (!may_wait()) return -LINUX_EINTR;
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
    }
    return 0;
}

static int wait_socket(NativeSocket handle, int writing, int64_t deadline) {
    uint32_t returned;
    do {
        int error = wait_socket_events(handle, writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN, deadline, -1, &returned);
        if (error) return error;
    } while (!returned);
    return 0;
}

// The wait of a call on the host socket `handle` for `events` (BAD_SOCKET: none) and on `watch`
// (NULL: none) for `interest`, until the monotonic `until` (< 0: none), where the call may park
// (core/event/park.h): KERNEL_PARK, after which the dispatcher lets go of the call's locks, waits,
// and runs the whole call again; -EINTR for a signal the thread takes first; -EAGAIN when
// `deadline`, the call's own, has passed. 1 where the call cannot park: the caller sleeps in place.
// With `pending`, a datagram the instance queued for it meanwhile (before its waiter was armed)
// ends the wait at once: 0.
static int64_t socket_park(const SocketObject *socket, NativeSocket handle, uint32_t events, KernelWakeWatch *watch,
                           uint32_t interest, int64_t deadline, int64_t until, int pending) {
    KernelTask *task = kernel_current;
    if (!kernel_park_may(task)) return 1;
    if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
    KernelParkWait *slot = kernel_park_reserve(task, watch ? 1 : 0); // resets the park's blocker
    KernelHostWait *native = slot && handle != BAD_SOCKET ? kernel_park_reserve_native(task, 1) : NULL;
    if (!slot || (handle != BAD_SOCKET && !native)) return 1;
    if (native)
        *native = (KernelHostWait){.resource = {.kind = GUEST_FILE_SOCKET, .handle = handle}, .events = events};
    if (watch) {
        slot->queue = &watch->queue;
        slot->waiter.interest_mask = interest;
        kernel_wq_add(&watch->queue, &slot->waiter);
        kernel_wake_arm(socket->instance->wake, watch->point);
        if (pending && kernel_udp_pending(socket->instance, socket->description)) {
            kernel_park_drop(slot, 1);
            return 0;
        }
    }
    return kernel_park_hold(task, watch ? 1 : 0, native ? 1 : 0, native ? kernel_host_net.wait : NULL, until);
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
    KernelSockaddr from; // the name server the query was sent to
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
    uint32_t returned;
    if (poll_handle(socket->handle, GUEST_EVENT_OUT, &returned) || !(returned & GUEST_EVENT_OUT) ||
        (returned & (GUEST_EVENT_ERR | KERNEL_NET_POLL_NVAL)))
        return 0;
    KernelSockaddr peer;
    SocketLength length;
    return !kernel_host_net.name(socket->handle, 1, socket->family, &peer, &length);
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
static void endpoint_of(const KernelSockaddr *native, KernelNetEndpoint *out) {
    static const uint8_t mapped[12] = {[10] = 0xff, [11] = 0xff};
    out->family = 0;
    out->port = 0; // of any other family too, which callers read: no port
    out->name[0] = 0;
    if (native->family == LINUX_AF_INET) {
        out->family = KERNEL_NET_INET;
        out->port = kernel_sockaddr_port(native);
        memcpy(out->address, native->in.address, 4);
    } else if (native->family == LINUX_AF_INET6) {
        const uint8_t *address = native->in6.address;
        out->port = kernel_sockaddr_port(native);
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
static int native_of(const KernelNetEndpoint *endpoint, unsigned family, KernelSockaddr *native,
                     SocketLength *size) {
    memset(native, 0, sizeof(*native));
    if (endpoint->family == KERNEL_NET_INET && family == LINUX_AF_INET) {
        native->family = LINUX_AF_INET;
        kernel_sockaddr_set_port(native, endpoint->port);
        memcpy(native->in.address, endpoint->address, 4);
        *size = KERNEL_SOCKADDR_IN_SIZE;
        return 0;
    }
    if ((endpoint->family != KERNEL_NET_INET && endpoint->family != KERNEL_NET_INET6) || family != LINUX_AF_INET6)
        return -LINUX_EAFNOSUPPORT;
    native->family = LINUX_AF_INET6;
    kernel_sockaddr_set_port(native, endpoint->port);
    uint8_t *address = native->in6.address;
    if (endpoint->family == KERNEL_NET_INET) {
        address[10] = address[11] = 0xff;
        memcpy(address + 12, endpoint->address, 4);
    } else {
        memcpy(address, endpoint->address, 16);
    }
    *size = KERNEL_SOCKADDR_IN6_SIZE;
    return 0;
}

static KernelSocketPeer socket_peer(const KernelSockaddr *native, unsigned family, int direct) {
    KernelNetEndpoint endpoint;
    endpoint_of(native, &endpoint);
    KernelSocketPeer peer = {.address = {kernel_net_endpoint_address(&endpoint), endpoint.port},
                             .family = family, .direct = direct};
    if (native->family == LINUX_AF_INET6) {
        peer.flow = native->in6.flowinfo;
        peer.scope = native->in6.scope_id;
    }
    return peer;
}

static void set_routed_peer(SocketObject *socket, const KernelSockaddr *native, int direct) {
    socket->state->routed_peer = socket_peer(native, socket->family, direct);
}

static SocketLength socket_peer_native(const KernelSocketPeer *peer, KernelSockaddr *native) {
    if (!peer->family) return 0;
    KernelNetEndpoint endpoint = kernel_net_endpoint_at(&peer->address.address, peer->address.port);
    SocketLength size;
    if (native_of(&endpoint, peer->family, native, &size)) return 0;
    if (native->family == LINUX_AF_INET6) {
        native->in6.flowinfo = peer->flow;
        native->in6.scope_id = peer->scope;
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
        uint32_t returned;
        if (poll_handle(handle, GUEST_EVENT_OUT, &returned) ||
            !(returned & (GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP)))
            return;
        int error = kernel_host_net.take_error(handle);
        if (error) kernel_tunnel_fail(tunnel, error < 0 ? -error : error);
        egress->connecting = 0;
    }
    KernelTunnelWant want;
    while ((want = kernel_tunnel_want(tunnel)) == KERNEL_TUNNEL_WRITE || want == KERNEL_TUNNEL_READ) {
        size_t size;
        int64_t count;
        if (want == KERNEL_TUNNEL_WRITE) {
            const uint8_t *bytes = kernel_tunnel_output(tunnel, &size);
            count = kernel_host_net.send(handle, bytes, size, 0, NULL, 0);
        } else {
            uint8_t *bytes = kernel_tunnel_input(tunnel, &size);
            count = kernel_host_net.receive(handle, bytes, size, 0, NULL, NULL, NULL);
        }
        if (count < 0) {
            int error = (int)-count;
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
    if (egress->control == BAD_SOCKET) kernel_host_net.shutdown(handle, LINUX_SHUT_RDWR);
}

// The host events the handshake waits for.
static uint32_t handshake_events(const SocketEgress *egress) {
    return egress->connecting || kernel_tunnel_want(&egress->tunnel) == KERNEL_TUNNEL_WRITE ? GUEST_EVENT_OUT
                                                                                          : GUEST_EVENT_IN;
}

static NativeSocket handshake_handle(const SocketObject *socket) {
    return socket->egress->control != BAD_SOCKET ? socket->egress->control : socket->handle;
}

// Waits until the handshake ends, with the process locks dropped while it sleeps. 0, or -EINTR
// when the calling thread has a signal to take first; the handshake goes on. Where the call may
// park (core/event/park.h), it parks instead (KERNEL_PARK), and finds the handshake where it is
// when it runs again (connect_routed: a blocking connect waits on for it).
static int handshake_wait(const GuestSockets *sockets, SocketObject *socket, int64_t deadline) {
    SocketEgress *egress = socket->egress;
    for (;;) {
        NativeSocket handle = handshake_handle(socket);
        handshake_step(egress, handle);
        if (egress->state != EGRESS_PENDING) return 0;
        uint32_t events = handshake_events(egress), returned;
        int64_t parked = socket_park(socket, handle, events, NULL, 0, deadline, deadline, 0);
        if (parked != 1) return (int)parked;
        socket_before_wait(sockets, socket);
        int error = wait_socket_events(handle, events, deadline, -1, &returned);
        socket_after_wait(sockets, socket);
        if (error) return error;
        if (socket->egress != egress) return -LINUX_EINTR; // another thread started over
    }
}

// Connects `handle` (of guest family `family`) to the server of `proxy`, and starts the handshake
// for `command` there. 0, or the negative errno the connection failed with at once. A Wisp relay's
// connection is the host's stream to the destination itself (KernelHostNet.connect_relay): its
// tunnel has no bytes, and it is made once the host's stream is.
static int handshake_start(SocketEgress *egress, NativeSocket handle, unsigned family, const KernelEgressProxy *proxy,
                           KernelSocks5Command command, const KernelNetEndpoint *destination) {
    KernelSockaddr server;
    SocketLength size = 0;
    int relay = proxy->kind == KERNEL_PROXY_WISP, error = 0;
    if (relay && !kernel_host_net.connect_relay) return -LINUX_ENETUNREACH;
    if (!relay && (error = native_of(&proxy->server, family, &server, &size))) return error;
    kernel_tunnel_start(&egress->tunnel, proxy, command, destination);
    egress->state = EGRESS_PENDING;
    egress->connecting = 0;
    egress->error = 0;
    if (relay && kernel_tunnel_want(&egress->tunnel) == KERNEL_TUNNEL_FAILED) {
        egress->state = EGRESS_FAILED;
        return -kernel_tunnel_error(&egress->tunnel);
    }
    if ((error = relay ? -kernel_host_net.connect_relay(handle, proxy, destination)
                       : -kernel_host_net.connect(handle, &server, size))) {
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
    kernel_host_net.close(socket->handle);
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
    assert(socket->instance); // a dialed socket's state is published (publish_socket_state)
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
    assert(instance); // the instance whose broker dials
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
    KernelSocketState *state = kernel_socket_state_init(instance, id, &initial);
    if (!state) {
        kernel_object_put(instance->objects, id);
        return -LINUX_ENFILE;
    }
    KernelWakeWatch watch = {0};
    kernel_wake_watch_call(instance->wake, &watch, &state->changed);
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
    kernel_socket_state_reap_one(instance, id);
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
static int connect_dialed(const GuestSockets *sockets, SocketObject *socket, const KernelSockaddr *address,
                          const KernelNetEndpoint *destination) {
    KernelTask *task = kernel_current;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    int shared = publish_socket_state(socket, instance);
    if (shared <= 0) return shared ? shared : -LINUX_ENETUNREACH;
    assert(instance); // a system call's task has one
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
static int connect_proxied_settle(const GuestSockets *sockets, SocketObject *socket);

static int connect_proxied(const GuestSockets *sockets, SocketObject *socket, const KernelSockaddr *address,
                           const KernelNetEndpoint *destination, const KernelEgressProxy *proxy) {
    SocketEgress *egress = egress_of(socket);
    if (!egress) return -LINUX_ENOMEM;
    set_routed_peer(socket, address, 0);
    int error = handshake_start(egress, socket->handle, socket->family, proxy, KERNEL_SOCKS5_CONNECT, destination);
    if (error) return error;
    socket->state->connecting = 1;
    return connect_proxied_settle(sockets, socket);
}

// Where the handshake of a connect stands, as connect reports it: a blocking one waits for it
// first (also when it runs again after it parked, or after a signal cut its wait short, as Linux's
// __inet_stream_connect waits for a connection in progress).
static int connect_proxied_settle(const GuestSockets *sockets, SocketObject *socket) {
    SocketEgress *egress = socket->egress;
    int64_t deadline = socket_deadline(socket, 1, 0);
    int error;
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
    KernelSockaddr local;
    KernelNetEndpoint endpoint;
    SocketLength length;
    int error = kernel_host_net.name(socket->handle, 0, socket->family, &local, &length);
    if (error) return error;
    endpoint_of(&local, &endpoint);
    if (endpoint.port) return 0;
    endpoint = (KernelNetEndpoint){.family = socket->family == LINUX_AF_INET ? KERNEL_NET_INET : KERNEL_NET_INET6};
    SocketLength size;
    error = native_of(&endpoint, socket->family, &local, &size);
    return error ? error : kernel_host_net.bind(socket->handle, &local, size);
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
    uint32_t interest = writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN;
    int64_t until = deadline;
    if (!watch->point && udp) {
        // Without the instance's wake point, what the instance queues for the socket is looked at
        // again after a while.
        int64_t recheck = kernel_clock_monotonic_ns() + UDP_RECHECK_MS * INT64_C(1000000);
        if (until < 0 || recheck < until) until = recheck;
    }
    int64_t parked = socket_park(socket, socket->handle, interest, watch->point ? watch : NULL, interest, deadline,
                                 until, !writing);
    if (parked != 1) return (int)parked;
    if (!watch->point) {
        NativeSocket handle = socket->handle;
        uint32_t returned;
        socket_before_wait(sockets, socket);
        int error = wait_socket_events(handle, writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN, deadline,
                                       udp ? UDP_RECHECK_MS : -1, &returned);
        socket_after_wait(sockets, socket);
        return error;
    }
    if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
    if (!may_wait()) return -LINUX_EINTR;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = interest};
    kernel_wq_add(&watch->queue, &waiter);
    kernel_wake_arm(socket->instance->wake, watch->point);
    // A different socket can enqueue between the empty read and arming this waiter.
    if (writing || !kernel_udp_pending(socket->instance, socket->description)) {
        socket_before_wait(sockets, socket);
        KernelHostWait wait = {.resource = {.kind = GUEST_FILE_SOCKET, .handle = socket->handle}, .events = interest};
        kernel_host_net.wait(&wait, 1, &blocker, deadline);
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
        uint32_t returned;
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
    KernelSockaddr native;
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
    KernelSockaddr native;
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
                                KernelSockaddr *peer, SocketLength *peer_size, int mode, int64_t deadline) {
    int64_t result;
    for (;;) {
        int error = socket_is_udp(socket) ? udp_io_error(socket) : 0;
        if (error) return -error;
        if (atomic_load(&socket->state->udp_shutdown) & KERNEL_UDP_SHUT_WRITE) return -LINUX_EPIPE;
        NativeSocket handle = socket->handle;
        // Where a send can take the socket's pending error, keep the description locked across
        // the nonblocking send so the relay cannot move it between the error check and the call.
        int unlock = !(kernel_host_net.quirks & KERNEL_NET_IO_TAKES_ERROR) || !socket_is_udp(socket);
        if (unlock) socket_before_wait(sockets, socket);
        result = kernel_host_net.send(handle, data, size, (unsigned)mode, *peer_size ? peer : NULL, *peer_size);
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
                          KernelSockaddr *native, SocketLength *native_size, int mode, int64_t deadline) {
    if (route->action == KERNEL_EGRESS_REFUSE) return -route->error;
    if (route->action == KERNEL_EGRESS_DIRECT)
        return send_host_packet(sockets, socket, data, size, native, native_size, mode, deadline);
    if (route->proxy->kind == KERNEL_PROXY_WISP) {
        // Wisp v1 carries outbound UDP datagrams natively on stream type 0x02 (no SOCKS5 header).
        if (!kernel_host_net.connect_relay) return -LINUX_ENETUNREACH;
        int error = kernel_host_net.connect_relay(socket->handle, route->proxy, destination);
        if (error && error != -LINUX_EINPROGRESS) return error;
        return send_host_packet(sockets, socket, data, size, native, native_size, mode, deadline);
    }
    // First-use association has always finished before a nonblocking datagram can be sent.
    int64_t setup_deadline = deadline ? deadline : guest_socket_timeout_deadline(socket->state->send_timeout);
    int error = associate(sockets, socket, route->proxy, setup_deadline);
    if (error) return error;
    unsigned char *packet = kernel_call_alloc(KERNEL_SOCKS5_UDP_HEADER_MAX + size);
    if (!packet) return -LINUX_ENOMEM;
    size_t header = kernel_socks5_udp_header(destination, packet);
    if (size) memcpy(packet + header, data, size);
    KernelSockaddr relay;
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
static int queue_answer(SocketObject *socket, const KernelSockaddr *from, SocketLength from_size,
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
static int exchange_wait(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle, uint32_t events) {
    if (!may_wait()) return -LINUX_EINTR;
    uint32_t returned;
    socket_before_wait(sockets, socket);
    host_sleep(handle, events, kernel_clock_monotonic_ns() + (int64_t)DNS_WAIT_MS * 1000000);
    int error = poll_handle(handle, events, &returned);
    socket_after_wait(sockets, socket);
    if (!error && !returned && !may_wait()) error = -LINUX_EINTR;
    return error ? error : returned ? 0 : -LINUX_ETIMEDOUT;
}

// Sends (writing) or receives exactly `size` bytes on the nonblocking `handle`, waiting as it must.
static int exchange_io(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle, uint8_t *bytes, size_t size, int writing) {
    for (size_t done = 0; done < size;) {
        int64_t count = writing ? kernel_host_net.send(handle, bytes + done, size - done, 0, NULL, 0)
                                : kernel_host_net.receive(handle, bytes + done, size - done, 0, NULL, NULL, NULL);
        if (count > 0) {
            done += (size_t)count;
            continue;
        }
        int error = count ? (int)-count : LINUX_ECONNRESET; // 0: the peer closed
        if (error == LINUX_EINTR) continue;
        if (error != LINUX_EAGAIN) return -error;
        if ((error = exchange_wait(sockets, socket, handle, writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN))) return error;
    }
    return 0;
}

// One exchange of a query over TCP (dns_exchange), kept by its call while the call is parked
// (core/event/park.h, kernel_park_keep), so that the run again goes on where it stopped rather
// than asking anew.
typedef struct DnsExchange {
    NativeSocket handle;
    SocketEgress link; // the connection, and the handshake with the proxy when the route has one
    int direct;        // no proxy: `link` only says whether the connection is made
    int stage;         // DNS_STAGE_*
    int64_t deadline;  // monotonic: when the stage it is in has taken too long
    size_t done;       // bytes of the stage's message moved
    size_t length;     // of the reply
    uint8_t *out;      // the query with its 2-byte length in front
    size_t out_size;
    uint8_t prefix[2];
    uint8_t reply[DNS_MESSAGE_MAX];
} DnsExchange;

enum { DNS_STAGE_CONNECT, DNS_STAGE_SEND, DNS_STAGE_PREFIX, DNS_STAGE_REPLY };
static const char dns_exchange_tag = 0;

static void dns_exchange_free(void *object) {
    DnsExchange *exchange = object;
    if (exchange->handle != BAD_SOCKET) close_socket(exchange->handle);
    free(exchange->out);
    free(exchange);
}

static void dns_exchange_stage(DnsExchange *exchange, int stage) {
    exchange->stage = stage;
    exchange->done = 0;
    exchange->deadline = kernel_clock_monotonic_ns() + (int64_t)DNS_WAIT_MS * 1000000;
}

// Opens the exchange's connection to `server` along `route`. 0, or a negative errno.
static int dns_exchange_open(const GuestSockets *sockets, SocketObject *socket, DnsExchange *exchange,
                             const KernelNetEndpoint *server, const KernelEgressRoute *route) {
    const KernelNetEndpoint *first = route->action == KERNEL_EGRESS_PROXY ? &route->proxy->server : server;
    unsigned family = first->family == KERNEL_NET_INET ? LINUX_AF_INET : LINUX_AF_INET6;
    int dialed = route->action == KERNEL_EGRESS_PROXY ? kernel_dial(sockets, socket, family, server, &exchange->handle)
                                                      : CONNECT_IN_PROCESS;
    if (dialed != CONNECT_IN_PROCESS) { // the broker connected it (0), or could not
        exchange->link.state = EGRESS_READY;
        return dialed;
    }
    int error = open_inet_handle(family, LINUX_STREAM, &exchange->handle);
    if (!error) error = configure_handle(exchange->handle);
    if (error) return error;
    if (route->action == KERNEL_EGRESS_PROXY)
        return handshake_start(&exchange->link, exchange->handle, family, route->proxy, KERNEL_SOCKS5_CONNECT, server);
    exchange->direct = 1;
    KernelSockaddr native;
    SocketLength native_size;
    if ((error = native_of(server, family, &native, &native_size))) return error;
    int failure = -kernel_host_net.connect(exchange->handle, &native, native_size);
    if (failure && failure != LINUX_EAGAIN && failure != LINUX_EINPROGRESS) return -failure;
    exchange->link.state = failure ? EGRESS_PENDING : EGRESS_READY;
    return 0;
}

// Moves the exchange's connection along; the events it waits for while it is not made, else 0.
static int dns_exchange_connect(DnsExchange *exchange, uint32_t *events) {
    SocketEgress *link = &exchange->link;
    if (!exchange->direct) {
        handshake_step(link, exchange->handle);
    } else if (link->state == EGRESS_PENDING) {
        uint32_t returned;
        int error = poll_handle(exchange->handle, GUEST_EVENT_OUT, &returned);
        if (error) return error;
        if (returned & (GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP)) {
            int value = kernel_host_net.take_error(exchange->handle);
            if (value) return value < 0 ? value : -value;
            link->state = EGRESS_READY;
        }
    }
    if (link->state == EGRESS_FAILED) return -egress_take_error(link);
    *events = link->state != EGRESS_PENDING ? 0 : exchange->direct ? GUEST_EVENT_OUT : handshake_events(link);
    return 0;
}

// Asks `server` over TCP, along `route` (directly, or through the proxy), and waits for its reply.
// Returns the reply's length in `reply`, or a negative errno. With `may_park`, where the call may
// park, it parks (KERNEL_PARK) with the exchange kept, and its run again goes on with it (a UDP
// query's send, which has done nothing else yet); otherwise it waits with the process locks
// dropped (the stream answer path, whose write took the guest's bytes already).
static int64_t dns_exchange(const GuestSockets *sockets, SocketObject *socket,
                            const KernelNetEndpoint *server, const KernelEgressRoute *route,
                            const void *query, size_t size, uint8_t *reply, size_t capacity, int may_park) {
    if (route->action == KERNEL_EGRESS_REFUSE) return -route->error;
    KernelTask *task = kernel_current;
    int parks = may_park && task && kernel_park_may(task);
    DnsExchange *exchange = parks && kernel_park_again(task) ? kernel_park_reclaim(task, &dns_exchange_tag) : NULL;
    int64_t error = 0;
    if (!exchange) {
        if (!(exchange = calloc(1, sizeof(*exchange))) || !(exchange->out = malloc(2 + size))) {
            free(exchange);
            return -LINUX_ENOMEM;
        }
        exchange->handle = exchange->link.control = exchange->link.replies = BAD_SOCKET;
        exchange->out[0] = (uint8_t)(size >> 8);
        exchange->out[1] = (uint8_t)size;
        memcpy(exchange->out + 2, query, size);
        exchange->out_size = 2 + size;
        dns_exchange_stage(exchange, DNS_STAGE_CONNECT);
        error = dns_exchange_open(sockets, socket, exchange, server, route);
    }
    while (!error) {
        uint32_t events = 0;
        if (exchange->stage == DNS_STAGE_CONNECT) {
            if ((error = dns_exchange_connect(exchange, &events))) break;
            if (!events) {
                dns_exchange_stage(exchange, DNS_STAGE_SEND);
                continue;
            }
        } else {
            int writing = exchange->stage == DNS_STAGE_SEND;
            uint8_t *bytes = writing ? exchange->out : exchange->stage == DNS_STAGE_PREFIX ? exchange->prefix
                                                                                         : exchange->reply;
            size_t want = writing ? exchange->out_size : exchange->stage == DNS_STAGE_PREFIX ? 2 : exchange->length;
            if (exchange->done == want) {
                if (exchange->stage == DNS_STAGE_REPLY) break;
                if (exchange->stage == DNS_STAGE_PREFIX) {
                    exchange->length = (size_t)exchange->prefix[0] << 8 | exchange->prefix[1];
                    if (exchange->length > capacity) {
                        error = -LINUX_EMSGSIZE;
                        break;
                    }
                }
                dns_exchange_stage(exchange, exchange->stage + 1);
                continue;
            }
            int64_t count = writing ? kernel_host_net.send(exchange->handle, bytes + exchange->done, want - exchange->done,
                                                           0, NULL, 0)
                                    : kernel_host_net.receive(exchange->handle, bytes + exchange->done,
                                                              want - exchange->done, 0, NULL, NULL, NULL);
            if (count > 0) {
                exchange->done += (size_t)count;
                continue;
            }
            int failure = count ? (int)-count : LINUX_ECONNRESET; // 0: the peer closed
            if (failure == LINUX_EINTR) continue;
            if (failure != LINUX_EAGAIN) {
                error = -failure;
                break;
            }
            events = writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN;
        }
        int64_t parked = parks ? socket_park(socket, exchange->handle, events, NULL, 0, exchange->deadline,
                                             exchange->deadline, 0)
                               : 1;
        if (parked == KERNEL_PARK)
            return kernel_park_keep(task, exchange, dns_exchange_free, &dns_exchange_tag) ? -LINUX_ENOMEM : KERNEL_PARK;
        if (parked == 1) error = exchange_wait(sockets, socket, exchange->handle, events);
        else if (parked == -LINUX_EAGAIN) error = -LINUX_ETIMEDOUT;
        else error = parked;
    }
    int64_t length = error ? error : (int64_t)exchange->length;
    if (!error) memcpy(reply, exchange->reply, exchange->length);
    dns_exchange_free(exchange);
    return length;
}

// The reply to a query that went on over TCP (`length`, or the errno of the exchange): SERVFAIL
// when the exchange failed. Returns the reply's length (0: none to give), or EINTR.
static int64_t exchanged(const void *query, size_t size, int64_t length, uint8_t *reply, size_t capacity) {
    if (length == -LINUX_EINTR || length == KERNEL_PARK) return length;
    return length >= 0 ? length : (int64_t)kernel_dns_error(query, size, KERNEL_DNS_SERVFAIL, reply, capacity);
}

// When a call waiting for another's DNS exchange (dns_ask) gives up and goes alone: kept across its
// runs again after a park (kernel_park_keep), so that each run again waits only for what is left.
typedef struct {
    int64_t deadline;
} DnsWait;
static const char dns_wait_tag = 0;

// The DNS hook's verdict on `query` (core/net/egress.h), the clock set for its answer cache. When
// an identical exchange of the instance is in flight (CACHE_BUSY), waits for it to settle, up to
// DNS_WAIT_MS, asking again each time the instance's DNS wake point rings (the socket's dns_watch);
// then goes alone. With `may_park`, where the call may park (a UDP query's send, which has done
// nothing yet), it parks on the wake point (KERNEL_PARK), as an M:1 host needs, and its run again
// asks anew; otherwise it waits with the process locks dropped. Returns the verdict, KERNEL_PARK,
// or EINTR when the thread has a signal to take.
static int dns_ask(const GuestSockets *sockets, SocketObject *socket, const KernelEgress *handler,
                   const uint8_t *query, size_t size, KernelEgressDns *dns, int may_park) {
    const KernelEgressDns asked = *dns;
    KernelTask *task = kernel_current;
    int parks = may_park && task && kernel_park_may(task);
    DnsWait *wait = parks && kernel_park_again(task) ? kernel_park_reclaim(task, &dns_wait_tag) : NULL;
    dns->now = kernel_clock_monotonic_ns();
    dns->retry = parks && kernel_park_again(task); // audited when it first ran
    int verdict = handler->dns_query(handler, query, size, dns);
    int64_t deadline = wait ? wait->deadline : dns->now + (int64_t)DNS_WAIT_MS * 1000000;
    free(wait);
    if (verdict < 0 || dns->cache != KERNEL_EGRESS_DNS_CACHE_BUSY) return verdict;
    Instance *instance = task && task->process ? task->process->instance : NULL;
    if (instance && instance->dns_settled && instance->wake && dns->now < deadline) {
        if (socket->dns_watching != instance) {
            if (socket->dns_watching) kernel_wake_unwatch(socket->dns_watching->wake, &socket->dns_watch);
            kernel_wake_watch(instance->wake, &socket->dns_watch, instance->dns_settled);
            socket->dns_watching = instance;
        }
        KernelWakeWatch *watch = &socket->dns_watch;
        if (parks) {
            // Armed, then asked once more: a settling after the arm rings the parked waiter.
            KernelParkWait *slot = kernel_park_reserve(task, 1);
            DnsWait *kept = slot ? malloc(sizeof(*kept)) : NULL;
            if (kept) {
                slot->queue = &watch->queue;
                slot->waiter.interest_mask = GUEST_EVENT_IN;
                kernel_wq_add(&watch->queue, &slot->waiter);
                kernel_wake_arm(instance->wake, watch->point);
                *dns = asked;
                dns->now = kernel_clock_monotonic_ns();
                dns->retry = 1;
                verdict = handler->dns_query(handler, query, size, dns);
                if (verdict < 0 || dns->cache != KERNEL_EGRESS_DNS_CACHE_BUSY) {
                    kernel_park_drop(slot, 1);
                    free(kept);
                    return verdict;
                }
                kept->deadline = deadline;
                int64_t parked = kernel_park_hold(task, 1, 0, NULL, deadline);
                if (parked != KERNEL_PARK) {
                    free(kept);
                    return (int)parked;
                }
                if (kernel_park_keep(task, kept, free, &dns_wait_tag)) free(kept); // goes alone next time
                return KERNEL_PARK;
            }
        }
        for (;;) {
            KernelThreadBlocker blocker;
            kernel_blocker_init(&blocker);
            KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN};
            kernel_wq_add(&watch->queue, &waiter);
            kernel_wake_arm(instance->wake, watch->point);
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
            kernel_wq_remove(&watch->queue, &waiter);
            kernel_blocker_destroy(&blocker);
            if (verdict < 0 || !waiting) break;
        }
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
    if (!handler || !handler->dns_reply || length == KERNEL_PARK) return; // parked: it goes on later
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
                        const KernelNetEndpoint *destination, const KernelSockaddr *to, SocketLength to_size,
                        void *data, size_t size, int mode, int64_t deadline, int64_t *result) {
    uint8_t *reply = kernel_call_alloc(DNS_MESSAGE_MAX);
    if (!reply) {
        *result = -LINUX_ENOMEM;
        return 1;
    }
    KernelEgressDns dns = {.transport = KERNEL_EGRESS_DATAGRAM, .server = *destination, .answer = reply,
                           .capacity = DNS_MESSAGE_MAX};
    int verdict = dns_ask(sockets, socket, handler, data, size, &dns, 1);
    int64_t sent = verdict < 0 ? verdict : (int64_t)size;
    if (verdict == KERNEL_EGRESS_DNS_ANSWER) {
        int error = queue_answer(socket, to, to_size, reply, dns.size);
        if (error) sent = error;
    } else if (verdict == KERNEL_EGRESS_DNS_FORWARD && dns.transport == KERNEL_EGRESS_STREAM) {
        int64_t length = dns_exchange(sockets, socket, &dns.server, &dns.route, data, size, reply, DNS_MESSAGE_MAX, 1);
        dns_settle(handler, data, size, &dns, reply, length);
        length = exchanged(data, size, length, reply, DNS_MESSAGE_MAX);
        KernelDnsQuery query;
        if (length > 0 && !kernel_dns_parse_query(data, size, &query))
            length = (int64_t)kernel_dns_truncate(reply, (size_t)length, query.udp_size);
        if (length > 0) length = queue_answer(socket, to, to_size, reply, (size_t)length);
        if (length < 0) sent = length;
    } else if (verdict == KERNEL_EGRESS_DNS_FORWARD) {
        KernelSockaddr native;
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
                           KernelSockaddr *peer, SocketLength *peer_size, int mode, int64_t deadline) {
    const KernelEgress *handler = egress_handler();
    KernelSockaddr routed, guest_peer;
    SocketLength routed_size = !*peer_size ? socket_peer_native(&socket->state->routed_peer, &routed) : 0;
    SocketLength guest_peer_size = !*peer_size && socket->state->net.connected
                                       ? native_sockaddr(&socket->state->net.peer, socket->family, &guest_peer) : 0;
    KernelSockaddr *to = *peer_size ? peer : guest_peer_size ? &guest_peer : routed_size ? &routed : NULL;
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
        Instance *instance = loopback_of(socket);
        if (instance) {
            KernelNetSockaddr address;
            if (sockaddr_of(to, &address)) {
                int error = socket_route(socket, instance, &address.address);
                if (error) return error;
            }
        }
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
    return send_along(sockets, socket, data, size, &route, &destination, peer, peer_size, mode, deadline);
}

// A datagram the socket receives: a committed guest datagram or DNS answer first, then what the
// host socket receives. A datagram from the relay comes from the address in its header; one that is malformed
// or a fragment is dropped, and so is any from other than the peer of a socket connected through
// the handler, and any the instance's loopback network does not let the socket see
// (loopback_received).
static int64_t read_queued_datagram(SocketObject *socket, void *data, size_t size, KernelSockaddr *peer,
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
                              KernelSockaddr *peer, SocketLength *peer_size, int mode, int64_t deadline,
                              KernelTimespec *arrival) {
    // A size query is a nonblocking peek with no guest data or arrival timestamp output.
    int query = !arrival;
    const KernelEgress *handler = egress_handler();
    int dns = handler && handler->dns_query;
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
            result = read_queued_datagram(socket, data, size, peer, peer_size, mode & LINUX_MSG_PEEK, arrival);
            if (result != -LINUX_EAGAIN) break;
        }
        if (query && !filter) {
            result = kernel_host_net.datagram_queued(socket->handle);
            break;
        }
        if (query) {
            uint32_t events;
            result = poll_handle(socket->handle, GUEST_EVENT_IN, &events);
            if (result < 0 || !(events & GUEST_EVENT_IN)) break;
        }
        const KernelSocketPeer *relay = atomic_load(&socket->state->association_ready) ? &socket->state->relay : NULL;
        size_t capacity = query ? GUEST_STREAM_CHUNK : relay ? size + KERNEL_SOCKS5_UDP_HEADER_MAX : size;
        if ((query || relay) && !staging && !(staging = kernel_call_alloc(capacity))) return -LINUX_ENOMEM;
        unsigned char *buffer = staging ? staging : data;
        uint32_t length = 0;
        KernelTimespec native_arrival = {.nsec = -1};
        result = kernel_host_net.receive(socket->handle, buffer, capacity, (unsigned)mode, peer, &length,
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
            if (dns && source.port == 53 && !query && !(mode & LINUX_MSG_PEEK) && (size_t)result <= size)
                dns_heard(handler, &source, relay ? buffer + header : data, (size_t)result);
            break;
        }
        // A peeked datagram that is dropped still leaves the queue.
        if (query) {
            result = kernel_host_net.receive(socket->handle, buffer, capacity, 0, NULL, NULL, NULL);
            if (result < 0) break;
        } else if (mode & LINUX_MSG_PEEK) {
            (void)kernel_host_net.receive(socket->handle, buffer, 1, 0, NULL, NULL, NULL);
        }
    }
    kernel_call_free(staging);
    kernel_host_ready_refresh(&socket->readiness);
    return result;
}

// Called with the open description locked. Only packets visible to recv count.
static int64_t socket_queued_datagram(SocketObject *socket) {
    KernelSockaddr peer = {0};
    SocketLength peer_size = 0;
    int64_t result = receive_packet(NULL, socket, NULL, 0, &peer, &peer_size, LINUX_MSG_PEEK, 0, NULL);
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

enum SocketPacketOperation { PACKET_READ, PACKET_RECV, PACKET_SEND };

static int packet_receive_policy(SocketObject *socket) {
    int error = socket_policy(KERNEL_POLICY_SOCKET_RECEIVE, NULL, policy_transport(socket));
    if (!error || udp_connected(socket)) return 0;
    if (socket->family == LINUX_AF_UNIX) {
        KernelSockaddr peer;
        SocketLength length = sizeof(peer);
        if (!kernel_host_net.name(socket->handle, 1, socket->family, &peer, &length)) return 0;
    }
    return error;
}

// Classify the original guest address, before the gateway or proxy rewrites it.
static unsigned packet_interface(const SocketObject *socket, const KernelSockaddr *peer, SocketLength size) {
    KernelNetAddress address;
    if (size) {
        KernelNetEndpoint endpoint = {0};
        endpoint_of(peer, &endpoint);
        address = kernel_net_endpoint_address(&endpoint);
    } else if (socket->state->net.connected) {
        address = socket->state->net.peer.address;
    } else {
        return KNET_UPLINK;
    }
    KernelNetClass where = kernel_net_classify(&address);
    return where == KERNEL_NET_ANY || where == KERNEL_NET_LOOPBACK || where == KERNEL_NET_GUEST ? KNET_LO : KNET_UPLINK;
}

static int64_t transfer_packet(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                               KernelSockaddr *peer, SocketLength *peer_size,
                               unsigned flags, enum SocketPacketOperation operation, SocketReceiveTimestamp *timestamp) {
    int writing = operation == PACKET_SEND;
    int mode = flags & LINUX_MSG_PEEK;
    socket_state_lock(socket);
    // Darwin applies the receive rule to recv* on unconnected datagram sockets.
    // An ordinary read or a receive from an established peer uses the existing descriptor.
    if (operation == PACKET_RECV) {
        int error = packet_receive_policy(socket);
        if (error) {
            socket_state_unlock(socket);
            return error;
        }
    }
    int64_t deadline = socket_deadline(socket, writing, (flags & LINUX_MSG_DONTWAIT) != 0);
    KernelTimespec arrival = {.nsec = -1};
    int pending = writing ? 0 : socket_take_pending_error(socket);
    unsigned link = writing ? packet_interface(socket, peer, *peer_size) : KNET_UPLINK;
    int64_t result = writing ? send_packet(sockets, socket, data, size, peer, peer_size, mode, deadline) : -pending;
    if (!writing && !pending)
        result = receive_packet(sockets, socket, data, size, peer, peer_size, mode, deadline, &arrival);
    if (socket_is_udp(socket) && result >= 0 && (writing || (!mode && *peer_size))) {
        if (!writing) link = packet_interface(socket, peer, *peer_size);
        kernel_net_charge(account_instance(socket), &socket->state->account, link, KNET_UDP, writing, (uint64_t)result);
    }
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

// Puts `fresh` in the place of the socket's host socket. Where the host can move a socket
// (KernelHostNet.move: POSIX's dup2) the guest's host handle stays the same. `relay_locked`: from the readiness relay's prepare hook, which holds
// the relay's lock.
static int replace_handle_in(SocketObject *object, NativeSocket fresh, int relay_locked) {
    int error = apply_tcp_options(object, fresh);
    if (error) {
        close_socket(fresh);
        return error;
    }
    if (!kernel_host_net.move) {
        if (relay_locked) kernel_host_ready_replace_locked(&object->readiness, (uintptr_t)fresh);
        else kernel_host_ready_replace(&object->readiness, (uintptr_t)fresh);
        kernel_host_net.close(object->handle);
        object->handle = fresh;
        return 0;
    }
    int moved = kernel_host_net.move(fresh, object->handle);
    close_socket(fresh);
    return moved;
}

static int replace_handle(SocketObject *object, NativeSocket fresh) { return replace_handle_in(object, fresh, 0); }

// The relay's KernelHostReadyPrepare of a TCP socket (socket_watch_ready).
static int tcp_prepare_transport(void *context) {
    int taken = dial_replace(context, 1);
    return taken < 0 ? taken : 0;
}

static int tcp_sync_transport(SocketObject *socket) {
    return dial_state(socket) == KERNEL_SOCKET_DIAL_READY ? dial_take(socket) : 0;
}

// Two connected host stream sockets, configured.
static int stream_pair(NativeSocket pair[2]) { return kernel_host_net.pair(pair); }

// ---- The stream answer path -----------------------------------------------------------------------
// A guest TCP connection to port 53 of a name server outside, when the handler has a DNS hook, is
// answered here: connect succeeds at once, and the socket's host socket is one end of a host stream
// pair whose other end (SocketEgress.replies) the kernel keeps. Each message the guest writes (a
// query, with its 2-byte length in front) goes to the DNS hook, as a UDP query does; the reply,
// framed alike, goes in at the other end, and the guest reads it as from the server. A query the
// hook passes on, or forwards, is exchanged with the name server over TCP (dns_exchange). Reading,
// readiness and closing are the pair's own.

static int dns_stream_open(SocketObject *socket, const KernelSockaddr *address) {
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
    int verdict = handler && handler->dns_query ? dns_ask(sockets, socket, handler, query, size, &dns, 0)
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
        length = dns_exchange(sockets, socket, &dns.server, &dns.route, query, size, reply + 2, DNS_MESSAGE_MAX, 0);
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

static int connect_routed(const GuestSockets *sockets, SocketObject *socket, const KernelSockaddr *address,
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
        int error;
        if (route.action == KERNEL_EGRESS_PROXY && route.proxy->kind == KERNEL_PROXY_WISP) {
            error = kernel_host_net.connect_relay
                        ? kernel_host_net.connect_relay(socket->handle, route.proxy, &destination)
                        : -LINUX_ENETUNREACH;
            if (error == -LINUX_EINPROGRESS) error = 0;
        } else if (route.action == KERNEL_EGRESS_PROXY) {
            error = associate(sockets, socket, route.proxy, guest_socket_timeout_deadline(socket->state->send_timeout));
        } else {
            error = kernel_host_net.connect(socket->handle, address, size);
        }
        if (error) return error;
        if (route.action == KERNEL_EGRESS_DIRECT) socket->state->udp_native_connected = 1;
        else if (socket->state->udp_native_connected) disconnect_udp_host(socket);
        // The peer, for the datagrams the socket sends without an address and the ones it accepts.
        set_routed_peer(socket, address, route.action == KERNEL_EGRESS_DIRECT);
        return 0;
    }
    if (egress && egress->state == EGRESS_PENDING)
        return socket_deadline(socket, 1, 0) ? connect_proxied_settle(sockets, socket) : -LINUX_EALREADY;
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
        if (kernel_host_net.quirks & KERNEL_NET_HANGUP_NEEDS_READ) {
            if (socket_is_udp(object) && !(requested & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))) {
                // An error also wakes native read interest. If genuine input is already ready,
                // resample on the poll interval instead of spinning on the unread datagram.
                if (!kernel_host_net.udp_has_input(object->handle)) requested |= GUEST_EVENT_IN;
                else if (recheck) *recheck = 1;
            }
            // Darwin only exposes TCP hangup with read interest. Sample it separately when
            // the guest waits for other events, so queued data does not keep waking the wait.
            if (recheck && !(requested & read_events) && socket_is_tcp(object) && !object->state->listening)
                *recheck = 1;
        }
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
    return handshake_events(egress);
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

static uint32_t socket_poll_result(SocketObject *object, uint32_t events, uint32_t returned) {
    uint32_t dialed;
    if (dial_readiness(object, &dialed)) return dialed;
    SocketEgress *egress = object->egress;
    int queued = object->watch.point ? kernel_udp_pending(object->instance, object->description)
                                         : egress && egress->answers;
    uint32_t pending = object->state->pending_error ? GUEST_EVENT_ERR : 0;
    uint32_t flags = 0;
    if (returned & GUEST_EVENT_OUT) {
        flags |= GUEST_EVENT_OUT;
        if (object->state->connecting && !object->state->connected_stream && native_stream_connected(object))
            object->state->connected_stream = 1;
    }
    if (returned & (GUEST_EVENT_ERR | KERNEL_NET_POLL_NVAL)) {
        flags |= GUEST_EVENT_ERR;
        if (object->state->connecting && !object->state->connected_stream) {
            // Failed nonblocking connect on Windows reports POLLERR without POLLOUT/POLLHUP;
            // Linux reports EPOLLOUT | EPOLLERR | EPOLLHUP.
            flags |= GUEST_EVENT_OUT | GUEST_EVENT_HUP;
            object->state->connecting = 0;
        }
    }
    if (returned & GUEST_EVENT_HUP) flags |= GUEST_EVENT_HUP | GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    if (socket_is_tcp(object) && !object->state->listening && stream_read_ended(returned))
        flags |= GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    if (returned & GUEST_EVENT_IN) {
        flags |= GUEST_EVENT_IN;
        if ((events & GUEST_EVENT_RDHUP) && !(flags & GUEST_EVENT_ERR) && object->type == LINUX_STREAM &&
            !socket_is_tcp(object) && !object->state->listening && !peek_byte(object->handle))
            flags |= GUEST_EVENT_RDHUP;
    }
    if (socket_is_tcp(object) && !object->state->listening)
        flags = filter_stream_readiness((uintptr_t)object->handle, flags, object->state);
    if (socket_is_udp(object)) flags = udp_readiness(object, (uintptr_t)object->handle, flags, 1);
    return flags | pending | (queued ? GUEST_EVENT_IN : 0);
}

static uint32_t socket_poll(SocketObject *object, uint32_t events) {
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
    uint32_t returned;
    uint32_t requested = ((events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_RDHUP))
                          ? (socket_is_tcp(object) && !object->state->listening ? stream_read_interest() : GUEST_EVENT_IN)
                          : 0) |
                         ((events & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM)) ? GUEST_EVENT_OUT : 0);
    // This sample is nonblocking. Darwin can report TCP hangup or UDP error as readable.
    if ((kernel_host_net.quirks & KERNEL_NET_HANGUP_NEEDS_READ) &&
        ((socket_is_tcp(object) && !object->state->listening) || socket_is_udp(object)))
        requested |= GUEST_EVENT_IN;
    if (poll_handle(object->handle, requested, &returned)) return GUEST_EVENT_ERR;
    return socket_poll_result(object, events, returned);
}

uint32_t guest_socket_poll(GuestFdResource resource, uint32_t events) {
    SocketObject *object = resource.metadata;
    if (socket_is_local(object)) {
        KernelInetLocalFile *file = socket_local_file(object, 0);
        return file ? kernel_inet_local_file_poll(file) : GUEST_EVENT_ERR;
    }
    socket_state_lock(object);
    uint32_t ready = socket_poll(object, events);
    socket_state_unlock(object);
    if (object->state->dual_listener) { // and its endpoint's connections
        KernelInetLocalFile *file = socket_local_file(object, 0);
        if (file) ready |= kernel_inet_local_file_poll(file) & GUEST_EVENT_IN;
    }
    return guest_poll_with_normal(ready);
}

int guest_socket_is_connected(GuestFdResource resource) {
    if (!guest_socket_resource(resource)) return 0;
    SocketObject *object = resource.metadata;
    if (!object || object->type != LINUX_STREAM) return 0;
    if (socket_is_local(object)) {
        KernelInetLocalFile *file = socket_local_file(object, 0);
        if (!file) return 0;
        uint32_t m = kernel_inet_local_file_poll(file);
        return (m & GUEST_EVENT_OUT) && !(m & (GUEST_EVENT_HUP | GUEST_EVENT_ERR));
    }
    socket_state_lock(object);
    int connected = object->state->connected_stream;
    int connecting = object->state->connecting;
    if (!connected && connecting) {
        if (object->egress)
            connected = object->egress->state == EGRESS_READY;
        else
            connected = native_stream_connected(object);
        if (connected) {
            object->state->connected_stream = 1;
            object->state->connecting = 0;
        }
    }
    socket_state_unlock(object);
    return connected;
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
        uint32_t revents;
        socket_before_wait(sockets, object);
        int error = wait_socket_events(handle, stream_read_interest(), deadline, -1, &revents);
        socket_after_wait(sockets, object);
        if (error == -LINUX_EINTR && may_wait()) continue;
        if (error) return error;
        if (!revents) continue;
        if ((revents & GUEST_EVENT_ERR) || stream_read_ended(revents) ||
            atomic_load(&object->state->receive_low_water) <= 1 ||
            (filter_stream_readiness((uintptr_t)handle, GUEST_EVENT_IN, object->state) & GUEST_EVENT_IN))
            return 0;
        error = wait_stream_recheck(sockets, object, deadline);
        if (error) return error;
    }
}

// Peeking leaves the bytes in place. Check FIN before sleeping on a host queue already readable.
static int wait_stream_peek(const GuestSockets *sockets, SocketObject *object, int64_t deadline) {
    uint32_t revents;
    int error = poll_handle(object->handle, stream_read_interest(), &revents);
    if (error || (revents & (GUEST_EVENT_ERR | KERNEL_NET_POLL_NVAL)) || stream_read_ended(revents) ||
        kernel_host_net.stream_fin(object->handle))
        return error ? error : 1;
    return wait_stream_recheck(sockets, object, deadline);
}

static int host_take_socket_error(NativeSocket handle) { return kernel_host_net.take_error(handle); }

static int reset_taken(void) { return (kernel_host_net.quirks & KERNEL_NET_RESET_TAKEN) != 0; }

static int observe_tcp_end(SocketObject *socket) {
    int result = kernel_host_net.stream_end(socket->handle);
    if (result == 1) atomic_fetch_or(&socket->state->tcp_close, KERNEL_TCP_PEER_FIN);
    return result;
}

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
    // Darwin send reports EPIPE while leaving the socket's reset pending for a later call.
    if ((kernel_host_net.quirks & KERNEL_NET_IO_TAKES_ERROR) && writing && result == -LINUX_EPIPE &&
        !(terminal & KERNEL_TCP_RESET_REPORTED)) {
        int error = host_take_socket_error(socket->handle);
        if (error > 0) result = -error;
    }
    if (!reset_taken())
        return result == -LINUX_ECONNRESET && (terminal & KERNEL_TCP_RESET_PENDING) ? -take_tcp_reset(socket) : result;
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
    int64_t queued = kernel_host_net.stream_queued(handle);
    if (queued <= GUEST_STREAM_CHUNK) return GUEST_STREAM_CHUNK;
    return (uint64_t)queued < remaining ? (size_t)queued : remaining;
}

static int64_t transfer_stream(const GuestSockets *sockets, SocketObject *object, void *buffer,
                                size_t size, unsigned flags, int writing, SocketReceiveTimestamp *timestamp,
                                SocketReadCursor *output) {
    // Reading urgent data never waits on Linux (tcp_recv_urg): without any, it fails at once.
    int urgent = !writing && (flags & LINUX_MSG_OOB);
    int error = tcp_sync_transport(object);
    if (error) return error;
    int64_t deadline = socket_deadline(object, writing, urgent || (flags & LINUX_MSG_DONTWAIT));
    int64_t result = stream_ready(sockets, object, deadline, writing);
    if (result) return result;
    if (writing && object->egress && object->egress->replies != BAD_SOCKET) {
        result = dns_stream_write(sockets, object, buffer, size);
        if (result > 0) kernel_net_charge(account_instance(object), &object->state->account,
                                          KNET_UPLINK, KNET_TCP, KNET_TX, (uint64_t)result);
        return result;
    }
    int peek = (flags & LINUX_MSG_PEEK) != 0;
    int tcp = socket_is_tcp(object);
    int discard = tcp && !writing && (flags & LINUX_MSG_TRUNC);
    int staged_read = discard || output;
    // A zero-length TCP receive still observes readiness, errors and EOF. Probe one byte
    // privately with peek so the host cannot advance the stream when no bytes were requested.
    int probe = tcp && !writing && !urgent && !size;
    char probe_byte;
    // A staged receive's window, the task's transfer buffer where it fits (kernel_transfer_take).
    KernelTransfer scratch_hold = {0};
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
    unsigned mode = flags & (LINUX_MSG_PEEK | LINUX_MSG_OOB);
    if (probe) mode |= LINUX_MSG_PEEK;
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
                // What a smaller window held is not needed: a pass's bytes are copied out before
                // the next, and a peek receives from the queue's head again.
                kernel_transfer_give(scratch_hold);
                scratch_hold = kernel_transfer_take(span);
                scratch = (char *)scratch_hold.bytes;
                scratch_size = scratch ? span : 0;
                if (!scratch) {
                    result = -LINUX_ENOMEM;
                    break;
                }
            }
        }
        unsigned timestamp_option = timestamp ? object->state->receive_timestamp : 0;
        KernelTimespec arrival = {.nsec = -1};
        if (reset_taken() && tcp && writing && !atomic_load(&object->state->tcp_close)) {
            // A successful send following FIN can elicit the reset, hiding FIN from later probes.
            observe_tcp_end(object);
        }
        int unlocked = 1;
        // A nonblocking Darwin receive can consume the host error. Publish its guest
        // disposition before another holder can read SO_ERROR or attempt a write.
        if (kernel_host_net.quirks & KERNEL_NET_IO_TAKES_ERROR) unlocked = !tcp || urgent;
        // A continuation of a Linux receive may have to defer a consumed error.
        else if (!reset_taken()) unlocked = !tcp || !moved;
        // Keep mappings stable between validating a window and committing its receive.
        // The native socket is nonblocking. Only the wait below drops the process locks.
        if (output) unlocked = 0;
        if (unlocked) socket_before_wait(sockets, object);
        if (writing) {
            result = kernel_host_net.send(handle, buffer, size, mode, NULL, 0);
        } else {
            void *destination = probe || !span ? &probe_byte
                                : staged_read ? scratch : (char *)buffer + offset;
            result = kernel_host_net.receive(handle, destination, probe ? 1 : span, mode, NULL, NULL,
                                             timestamp_option ? &arrival : NULL);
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
            if (tcp && !peek)
                kernel_net_charge(account_instance(object), &object->state->account, KNET_UPLINK,
                                  KNET_TCP, writing, (uint64_t)result);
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
        if (!deadline || result != -LINUX_EAGAIN || (staged_read && moved && moved >= target)) break;
        if (tcp && !writing) {
            // A receive parks before it has taken anything, and only when one byte wakes it: one
            // that waits for its watermark resamples the queue in place (wait_stream_receive).
            result = !moved && atomic_load(&object->state->receive_low_water) <= 1
                   ? socket_park(object, object->handle, stream_read_interest(), NULL, 0, deadline, deadline, 0) : 1;
            if (result == 1) result = wait_stream_receive(sockets, object, deadline);
            if (result == -LINUX_EAGAIN) {
                // A timed receive can still copy bytes queued below the watermark at expiry.
                deadline = 0;
                continue;
            }
        } else {
            handle = object->handle;
            result = moved ? 1 : socket_park(object, handle, writing ? GUEST_EVENT_OUT : GUEST_EVENT_IN, NULL, 0,
                                             deadline, deadline, 0);
            if (result == 1) {
                socket_before_wait(sockets, object);
                result = wait_socket(handle, writing, deadline);
                socket_after_wait(sockets, object);
            }
        }
        if (result) break;
    }
    if (output && peek && moved) {
        moved = socket_read_window(output, scratch, moved);
        if (!moved) result = -LINUX_EFAULT;
    }
    kernel_transfer_give(scratch_hold);
    if (moved) result = (int64_t)moved;
    if (result >= 0 && !(mode & LINUX_MSG_PEEK)) kernel_host_ready_refresh(&object->readiness);
    return result;
}

static int64_t transfer(const void *context, GuestFdResource resource, void *buffer, size_t size, int writing) {
    const SocketTransfer *transfer = context;
    SocketObject *object = resource.metadata;
    if (object->type == LINUX_DGRAM) {
        KernelSockaddr peer;
        SocketLength peer_size = 0;
        return transfer_packet(transfer->sockets, object, buffer, size, &peer, &peer_size, transfer->flags,
                               writing ? PACKET_SEND : PACKET_READ, NULL);
    }
    socket_state_lock(object);
    int64_t result = transfer_stream(transfer->sockets, object, buffer, size, transfer->flags, writing, NULL, NULL);
    socket_state_unlock(object);
    return result;
}

static int64_t datagram(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6],
                        enum SocketPacketOperation operation) {
    int writing = operation == PACKET_SEND;
    uint64_t flags = args[3];
    unsigned allowed = LINUX_MSG_DONTWAIT |
                       (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK | LINUX_MSG_TRUNC | LINUX_MSG_WAITALL);
    // The error queue (IP_RECVERR) is always empty, as recvmsg finds it (inet_socket_message).
    if (!writing && (flags & LINUX_MSG_ERRQUEUE)) return -LINUX_EAGAIN;
    if (flags & ~(uint64_t)allowed) return -95;
    if (writing && args[2] > GUEST_STREAM_CHUNK) return -90;
    size_t size = (size_t)(args[2] <= GUEST_STREAM_CHUNK ? args[2] : GUEST_STREAM_CHUNK);
    GuestAddress buffer = {args[1]};
    unsigned access = writing ? GUEST_READ : GUEST_WRITE;
    if (guest_memory_prefix(sockets->memory, buffer, size, access) != size) return -14;

    KernelSockaddr peer = {0};
    SocketLength peer_size = 0;
    uint32_t capacity = 0;
    if (args[4]) {
        int error;
        if (writing) {
            if (args[5] > sizeof(peer)) return -22;
            error = read_address(sockets, args[4], (uint32_t)args[5], &peer, &peer_size);
            if (!error) error = udp6_mapped_peer(socket, &peer, &peer_size, LINUX_ENETUNREACH);
            if (!error) error = socket_policy(KERNEL_POLICY_SOCKET_CONNECT, NULL, policy_transport(socket));
        } else {
            error = output_capacity(sockets, args[5], LINUX_INET6_BYTES, &capacity);
            if (!error && !writable(sockets, args[4], capacity)) error = -14;
        }
        if (error) return error;
    }
    size_t staging_size = writing ? size : GUEST_STREAM_CHUNK;
    KernelTransfer staging = kernel_transfer_take(staging_size);
    unsigned char *staged = staging.bytes;
    if (!staged) return -12;
    if (writing && size) guest_memory_read(sockets->memory, buffer.value, staged, size);
    int64_t result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size,
                                     (unsigned)flags, operation, NULL);
    if (!writing && result >= 0) {
        size_t count = (size_t)result < size ? (size_t)result : size;
        if (guest_memory_prefix(sockets->memory, buffer, count, GUEST_WRITE) != count) result = -14;
        if (result >= 0 && args[4]) {
            int error = peer_size ? write_address(sockets, args[4], args[5], capacity, &peer)
                                  : write_output(sockets, args[4], args[5], capacity, &peer, 0);
            if (error) result = error;
        }
        if (result >= 0) {
            if (count) guest_memory_write(sockets->memory, buffer.value, staged, count);
            if (!(flags & LINUX_MSG_TRUNC)) result = (int64_t)count;
        }
    }
    kernel_transfer_give(staging);
    return result;
}

static int32_t tcp_inq_hint(SocketObject *socket) {
    uintptr_t native = (uintptr_t)socket->handle;
    int64_t queued = kernel_host_net.stream_queued(native);
    if (queued < 0) queued = 0;
    uint8_t terminal = atomic_load(&socket->state->tcp_close);
    if (!terminal && kernel_host_net.stream_received_fin(native))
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
    guest_memory_write(sockets->memory, address, &header, sizeof(header));
    guest_memory_write(sockets->memory, address + sizeof(header), value, copied - sizeof(header));
    size_t aligned = (length + 7) & ~(size_t)7;
    uint64_t used = control->available < aligned ? control->available : aligned;
    control->used += used;
    control->available -= used;
}

int guest_socket_message_ready(const GuestMemory *memory, const GuestSocketMessage *message) {
    const GuestIOVec outputs[] = {{{message->name}, message->name ? message->name_length : 0},
                                  {{message->control}, message->control ? message->control_length : 0}};
    return guest_memory_vectors_ready(memory, outputs, 2, GUEST_STREAM_CHUNK);
}

void guest_socket_receive_control(const GuestSockets *sockets, GuestSocketMessage *message, uint32_t output_flags,
                                  SocketReceiveTimestamp timestamp, int32_t inq) {
    GuestSocketControl control = {.address = message->control,
        .available = message->control ? message->control_length : 0, .flags = output_flags};
    if (timestamp.option) {
        int64_t value[2] = {timestamp.value.sec, timestamp.value.nsec};
        if (timestamp.option == LINUX_SO_TIMESTAMP || timestamp.option == LINUX_SO_TIMESTAMP_NEW)
            value[1] /= 1000;
        append_socket_control(sockets, &control, LINUX_SOL_SOCKET, (int32_t)timestamp.option,
                              value, sizeof(value));
    }
    if (inq >= 0) append_socket_control(sockets, &control, LINUX_TCP, LINUX_TCP_INQ, &inq, sizeof(inq));
    message->control_length = control.used;
    message->flags = control.flags;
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
    if (!writing) allowed |= LINUX_MSG_ERRQUEUE;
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
    size_t vector_bytes = (size_t)message.vector_count * sizeof(*vectors);
    assert(!message.vector_count || vector_bytes); // bounded above: no vector is lost to an overflow
    error = read_value(sockets, message.vectors, vectors, vector_bytes);
    if (error) return error;

    KernelSockaddr peer = {0};
    SocketLength peer_size = 0;
    uint32_t capacity = message.name_length < LINUX_INET6_BYTES ? message.name_length : LINUX_INET6_BYTES;
    if (message.name && packet) {
        if (writing) {
            error = read_address(sockets, message.name, message.name_length, &peer, &peer_size);
            if (!error) error = udp6_mapped_peer(socket, &peer, &peer_size, LINUX_ENETUNREACH);
            if (!error) error = socket_policy(KERNEL_POLICY_SOCKET_CONNECT, NULL, policy_transport(socket));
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
    if (!writing && (guest_memory_vectors_ready(sockets->memory, vectors, count, size) ||
                     guest_socket_message_ready(sockets->memory, &message)))
        return -LINUX_EFAULT;

    size_t staging_size = !writing && packet ? GUEST_STREAM_CHUNK : size;
    if (!packet && !writing && (flags & LINUX_MSG_OOB) && !size) staging_size = 1;
    SocketReadCursor cursor = {.memory = sockets->memory, .vectors = vectors, .count = count};
    SocketReadCursor *output = stream_read && !discard && size ? &cursor : NULL;
    KernelTransfer staging = {0};
    if (!discard && !output) staging = kernel_transfer_take(staging_size ? staging_size : 1);
    unsigned char *staged = staging.bytes;
    if (!discard && !output && !staged) return -12;
    if (writing) {
        size_t offset = 0;
        for (size_t i = 0; i < count; ++i) {
            size_t length = (size_t)vectors[i].length;
            if (length) guest_memory_read(sockets->memory, vectors[i].base.value, staged + offset, length);
            offset += length;
        }
    }
    int64_t result;
    int32_t inq = -1;
    SocketReceiveTimestamp timestamp = {0};
    if (packet) {
        result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size, (unsigned)flags,
                                 writing ? PACKET_SEND : PACKET_RECV, writing ? NULL : &timestamp);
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
            else if (length) guest_memory_write(sockets->memory, vectors[i].base.value, staged + offset, length);
            offset += length;
        }
        if (result >= 0 && packet && message.name && peer_size) {
            error = write_address(sockets, message.name, address + offsetof(GuestSocketMessage, name_length),
                                  capacity, &peer);
            if (error) result = error;
        }
        if (result >= 0) {
            uint32_t output_flags = (uint32_t)flags & LINUX_MSG_CMSG_CLOEXEC;
            if ((size_t)result > size) output_flags |= LINUX_MSG_TRUNC;
            if (!packet && result > 0 && (flags & LINUX_MSG_OOB)) output_flags |= LINUX_MSG_OOB;
            guest_socket_receive_control(sockets, &message, output_flags, timestamp, inq);
            uint32_t no_name = 0;
            if (packet ? !message.name || !peer_size : message.name != 0)
                guest_memory_write(sockets->memory, address + offsetof(GuestSocketMessage, name_length), &no_name, sizeof(no_name));
            guest_memory_write(sockets->memory, address + offsetof(GuestSocketMessage, control_length), &message.control_length, sizeof(message.control_length));
            guest_memory_write(sockets->memory, address + offsetof(GuestSocketMessage, flags), &message.flags, sizeof(message.flags));
            if (info) info->received_flags = message.flags;
            if (!packet || !(flags & LINUX_MSG_TRUNC)) result = (int64_t)received;
        }
    }
    kernel_transfer_give(staging);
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
        return datagram(sockets, socket, (const uint64_t[6]){0, address.value, size, flags},
                        writing ? PACKET_SEND : PACKET_READ);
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

// ---- TCP on the instance's loopback network ----------------------------------------------------
// (refactor/38-loopback.md, section 4.) A TCP socket that listens on the instance's own addresses,
// one that connects to such a listener, and one that such a listener accepts are connections of
// the instance's own TCP (core/net/inet_local.h): state->lo names the socket's endpoint, which its
// description holds (kernel_transport_own), and core/net/inet_local_socket.c moves its bytes and
// waits. The host socket stays idle. Names are the instance's (core/net/loopback.h), in state->net.

#define LOCAL_PASS INT64_MIN // local_operation: the call is the host socket's as for any other

static int write_endpoint(const GuestSockets *sockets, const SocketObject *socket, uint64_t buffer, uint64_t length,
                          uint32_t capacity, const KernelNetSockaddr *endpoint);
static KernelNetAddress source_for(const KernelNetAddress *bound, const KernelNetAddress *destination);
static int64_t loopback_call(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                             KernelLoopbackName *other);

static KernelTransport *socket_transport(const SocketObject *socket) {
    return socket->instance ? socket->instance->unix_sockets : NULL;
}

// A published port's listener is not: its host socket is the one waiters and pollers see, its
// endpoint a second source (kernel_listener_queued).
static int socket_is_local(const SocketObject *socket) {
    return socket->type == LINUX_STREAM && atomic_load(&socket->state->lo) != 0 && !socket->state->dual_listener;
}

// What this process has of the socket's endpoint, made at its first use (`locked`: the caller
// holds the description's lock); NULL without an instance.
static KernelInetLocalFile *socket_local_file(SocketObject *socket, int locked) {
    uint32_t ref = atomic_load(&socket->state->lo);
    if (atomic_load_explicit(&socket->lo_ref, memory_order_acquire) != ref) {
        if (!locked) socket_state_lock(socket);
        KernelTransport *view = socket_transport(socket);
        if (!atomic_load(&socket->lo_ref) && view) {
            kernel_inet_local_file_init(&socket->lo, view, ref);
            socket->lo.instance = socket->instance;
            socket->lo.account = &socket->state->account;
            atomic_store_explicit(&socket->lo_ref, ref, memory_order_release);
        }
        if (!locked) socket_state_unlock(socket);
        if (atomic_load(&socket->lo_ref) != ref) return NULL;
    }
    return &socket->lo;
}

// How a call of the socket waits: its description's O_NONBLOCK and timeouts, or MSG_DONTWAIT.
static KernelInetLocalWait local_wait(const SocketObject *socket, int writing, unsigned flags) {
    const KernelSocketState *state = socket->state;
    return (KernelInetLocalWait){
        .nonblock = (socket_flags(socket) & GUEST_EVENT_NONBLOCK) || (flags & LINUX_MSG_DONTWAIT),
        .timeout = writing ? state->send_timeout : state->receive_timeout,
        .low_water = guest_socket_receive_low_water(atomic_load(&state->receive_low_water)),
    };
}

// The options a socket had before it had an endpoint, which the endpoint takes.
static KernelInetLocalOptions local_options(const SocketObject *socket) {
    const KernelSocketState *state = socket->state;
    KernelInetLocalOptions options = {
        .initial_send = state->tcp_initial_send, .initial_receive = state->tcp_initial_receive,
        .sndbuf = state->sndbuf, .rcvbuf = state->rcvbuf,
        .receive_low_water = guest_socket_receive_low_water(atomic_load(&state->receive_low_water)),
        .maxseg = (uint32_t)state->tcp_maxseg,
        .timestamp = state->receive_timestamp != 0,
        .oobinline = (state->options.flags >> LINUX_SO_OOBINLINE) & 1,
        .abortive = state->linger.enabled && !state->linger.seconds,
    };
    if (socket->file) options.async = *guest_file_async(socket->file);
    return options;
}

// The options the endpoint keeps too, after a setsockopt of the socket changed them.
static void local_mirror(SocketObject *socket) {
    KernelInetLocalFile *file = socket_local_file(socket, 1);
    if (!file) return;
    const KernelSocketState *state = socket->state;
    kernel_inet_local_set(file->view, file->ref, KERNEL_INET_OPTION_TIMESTAMP, state->receive_timestamp != 0);
    kernel_inet_local_set(file->view, file->ref, KERNEL_INET_OPTION_OOBINLINE,
                          (state->options.flags >> LINUX_SO_OOBINLINE) & 1);
    kernel_inet_local_set(file->view, file->ref, KERNEL_INET_OPTION_RCVLOWAT,
                          guest_socket_receive_low_water(atomic_load(&state->receive_low_water)));
    kernel_inet_local_set(file->view, file->ref, KERNEL_INET_OPTION_LINGER,
                          state->linger.enabled && !state->linger.seconds);
}

// A new endpoint for the description: held by it, not by this process. Description locked.
static int local_endpoint(SocketObject *socket, uint32_t *out) {
    KernelTransport *view = socket_transport(socket);
    if (!view || !socket->status) return -LINUX_ENOBUFS;
    KernelInetLocalOptions options = local_options(socket);
    uint32_t ref;
    int error = kernel_inet_local_open(view, &options, &ref);
    if (error) return error;
    if ((error = kernel_transport_own(view, ref, view->table->self, socket->description))) {
        kernel_transport_drop(view, ref, view->table->self);
        return error;
    }
    *out = ref;
    return 0;
}

// listen(2) of a socket bound in the loopback network: its listening endpoint. Description locked.
static int local_listen(SocketObject *socket, int backlog, uint32_t *out) {
    int error = local_endpoint(socket, out);
    if (error) return error;
    error = kernel_inet_local_listen(socket_transport(socket), *out, backlog);
    if (error) kernel_transport_disown(socket_transport(socket), *out);
    return error;
}

// A connect that failed lets go of its port lease (even when explicitly bound), while keeping
// `net.local` so getsockname still reports the old address, as Linux's tcp_set_state(TCP_CLOSE).
static void local_refused(SocketObject *socket, Instance *instance) {
    KernelSocketState *state = socket->state;
    state->net.connected = 0;
    state->connected_stream = 0;
    if (!state->net.id) return;
    KernelLoopbackName name = {.id = state->net.id};
    loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
    state->net.id = 0;
    state->net.bound = 0;
    state->net.published = 0;
    state->net.unhashed = 1;
    state->net.host = (KernelNetSockaddr){0};
}

// connect(2) to the listener `target` (the loopback table's): description locked, let go while
// the connect waits.
static int local_connect(SocketObject *socket, Instance *instance, const KernelNetSockaddr *destination,
                         const KernelLoopbackName *target) {
    KernelSocketState *state = socket->state;
    uint32_t ref = atomic_load(&state->lo);
    if (!ref) {
        int error = local_endpoint(socket, &ref);
        if (error) return error;
        atomic_store(&state->lo, ref);
        kernel_shared_epoll_socket_local(instance, socket->description, ref);
    }
    KernelInetLocalFile *file = socket_local_file(socket, 1);
    if (!file) return -LINUX_ENOMEM;
    KernelNetSockaddr local = state->net.local;
    local.address = source_for(&local.address, &destination->address);
    KernelInetLocalWait how = local_wait(socket, 1, 0);
    state->net.local = local;
    state->net.peer = *destination;
    state->net.connected = 1;
    state->connected_stream = 1;
    socket_state_unlock(socket);
    int error = kernel_inet_local_file_connect(file, target->endpoint, &local, destination, &how);
    socket_state_lock(socket);
    if (error == -LINUX_ECONNREFUSED ||
        (error == -LINUX_EINPROGRESS && target->endpoint == KERNEL_INET_NO_LISTENER))
        local_refused(socket, instance);
    return error;
}

// accept(2) on a listener of the loopback network.
static int64_t local_accept(const GuestSockets *sockets, SocketObject *listener, KernelInetLocalFile *file,
                            const uint64_t args[6], int nonblock) {
    if (args[3] & ~(uint64_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -LINUX_EINVAL;
    uint32_t capacity = 0;
    int error = args[1] ? output_capacity(sockets, args[2], LINUX_INET6_BYTES, &capacity) : 0;
    if (error) return error;
    uint32_t ref;
    KernelNetSockaddr local, peer;
    KernelInetLocalWait how = local_wait(listener, 0, 0);
    if (nonblock) how.nonblock = 1;
    int64_t result = kernel_inet_local_file_accept(file, &how, &ref, &local, &peer);
    if (result < 0) return result;
    KernelTransport *view = file->view;
    NativeSocket handle;
    error = open_inet_handle(listener->family, LINUX_STREAM, &handle);
    if (!error && (error = configure_handle(handle))) close_socket(handle);
    int fd = error ? error : install_socket(sockets, handle, (unsigned)args[3], listener->family, LINUX_STREAM);
    if (fd < 0) {
        kernel_transport_drop(view, ref, view->table->self);
        return fd;
    }
    SocketObject *socket = guest_fd_get(sockets->files, fd)->metadata;
    int shared = publish_socket_state(socket, listener->instance);
    if (shared > 0) error = kernel_transport_own(view, ref, view->table->self, socket->description);
    else error = shared ? shared : -LINUX_ENOBUFS;
    if (error) {
        kernel_transport_drop(view, ref, view->table->self);
        guest_fd_close(sockets->files, fd);
        return error;
    }
    KernelSocketState *state = socket->state;
    socket_state_lock(listener);
    state->connected_stream = 1;
    atomic_store(&state->account.mark, atomic_load(&listener->state->account.mark));
    atomic_store(&state->bound_if, atomic_load(&listener->state->bound_if));
    state->linger = listener->state->linger;
    state->receive_inq = listener->state->receive_inq;
    state->receive_timestamp = listener->state->receive_timestamp;
    atomic_store(&state->receive_low_water, atomic_load(&listener->state->receive_low_water));
    state->tcp_initial_send = listener->state->tcp_initial_send;
    state->tcp_initial_receive = listener->state->tcp_initial_receive;
    state->sndbuf = listener->state->sndbuf;
    state->rcvbuf = listener->state->rcvbuf;
    state->tcp_maxseg = listener->state->tcp_maxseg;
    state->receive_timeout = listener->state->receive_timeout;
    state->send_timeout = listener->state->send_timeout;
    kernel_inet_options_clone(&state->options, &listener->state->options);
    // Its name is its listener's port, with the listener's SO_REUSEADDR (its TIME_WAIT's).
    state->net = (KernelInetNames){.bound = 1, .connected = 1, .local = local, .peer = peer,
                                   .options = listener->state->net.options};
    socket_state_unlock(listener);
    atomic_store(&state->lo, ref);
    if (args[1] && (error = write_endpoint(sockets, socket, args[1], args[2], capacity, &peer))) {
        guest_fd_close(sockets->files, fd);
        return error;
    }
    return fd;
}

// The options of a socket on the transport that its endpoint answers: LOCAL_PASS for the others.
static int64_t local_option(const GuestSockets *sockets, SocketObject *socket, KernelInetLocalFile *file,
                            int reading, const uint64_t args[6]) {
    KernelInetOption option;
    if (args[1] == LINUX_SOL_SOCKET && args[2] == LINUX_SO_ERROR) option = KERNEL_INET_OPTION_ERROR;
    else if (args[1] == LINUX_SOL_SOCKET && args[2] == LINUX_SO_ACCEPTCONN) option = KERNEL_INET_OPTION_ACCEPTCONN;
    else if (args[1] == LINUX_SOL_SOCKET && args[2] == LINUX_SO_SNDBUF) option = KERNEL_INET_OPTION_SNDBUF;
    else if (args[1] == LINUX_SOL_SOCKET && args[2] == LINUX_SO_RCVBUF) option = KERNEL_INET_OPTION_RCVBUF;
    else if (args[1] == LINUX_TCP && args[2] == LINUX_TCP_MAXSEG) option = KERNEL_INET_OPTION_MAXSEG;
    else if (args[1] == LINUX_TCP && args[2] == LINUX_TCP_INFO && reading) {
        uint8_t info[KERNEL_INET_TCP_INFO_BYTES];
        uint32_t capacity;
        int error = output_capacity(sockets, args[4], sizeof(info), &capacity);
        if (error) return error;
        int size = kernel_inet_local_info(file->view, file->ref, info, capacity);
        return size < 0 ? size : write_output(sockets, args[3], args[4], capacity, info, (uint32_t)size);
    } else return LOCAL_PASS;
    if (reading) {
        if (option == KERNEL_INET_OPTION_ERROR && socket->state->pending_error) {
            // A receive batch's error comes first (socket_take_pending_error).
            int value = socket->state->pending_error;
            socket->state->pending_error = 0;
            uint32_t capacity;
            int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
            return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
        }
        int64_t stored;
        int error = kernel_inet_local_get(file->view, file->ref, option, &stored);
        if (error) return error;
        int32_t value = (int32_t)stored;
        uint32_t capacity;
        error = output_capacity(sockets, args[4], sizeof(value), &capacity);
        return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
    }
    if (option == KERNEL_INET_OPTION_ERROR || option == KERNEL_INET_OPTION_ACCEPTCONN) return LOCAL_PASS;
    int32_t value;
    if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
    int error = read_value(sockets, args[3], &value, sizeof(value));
    if (error) return error;
    if (option == KERNEL_INET_OPTION_MAXSEG && value && (value < LINUX_TCP_MIN_MSS || value > LINUX_MAX_TCP_WINDOW))
        return -LINUX_EINVAL;
    error = kernel_inet_local_set(file->view, file->ref, option, value);
    if (error) return error;
    socket_state_lock(socket);
    if (option == KERNEL_INET_OPTION_MAXSEG) socket->state->tcp_maxseg = value;
    socket_state_unlock(socket);
    return 0;
}

// The socket calls of a socket on the transport: LOCAL_PASS for those its host socket answers as
// any other's (most options).
static int64_t local_operation(const GuestSockets *sockets, SocketObject *socket, KernelSocketCall op,
                               const uint64_t args[6]) {
    KernelInetLocalFile *file = socket_local_file(socket, 0);
    if (!file) return -LINUX_ENOMEM;
    KernelSocketState *state = socket->state;
    switch (op) {
    case KSOCK_BIND: return -LINUX_EINVAL;
    case KSOCK_CONNECT: {
        uint16_t family = 0;
        if (args[2] >= sizeof(family) && !read_value(sockets, args[1], &family, sizeof(family)) && family == 0) {
            int error = kernel_inet_local_disconnect(file->view, file->ref);
            if (!error) {
                socket_state_lock(socket);
                local_refused(socket, socket->instance);
                socket_state_unlock(socket);
            }
            return error;
        }
        // One that connected, or waits to: Linux's answer. One that has a connect to make (its
        // last one failed) makes it as any other socket.
        int error = kernel_inet_local_connect(file->view, file->ref, 0, NULL, NULL, 0);
        if (error == -LINUX_EALREADY) { // a blocking one waits for it (one a signal cut, run again)
            KernelInetLocalWait how = local_wait(socket, 1, 0);
            if (!how.nonblock) error = kernel_inet_local_file_connect(file, 0, NULL, NULL, &how);
        }
        return error == 1 ? LOCAL_PASS : error;
    }
    case KSOCK_LISTEN: {
        socket_state_lock(socket);
        int error = kernel_inet_local_listen(file->view, file->ref, (int)(uint32_t)args[1]);
        if (!error && !state->listening && state->net.id) {
            // Listening again (after shutdown(SHUT_RD)): the name listens again.
            KernelLoopbackName name = {.id = state->net.id, .endpoint = file->ref};
            loopback_call(socket->instance, KERNEL_LOOPBACK_LISTEN, &name, NULL);
        }
        if (!error) state->listening = 1;
        socket_state_unlock(socket);
        return error;
    }
    case KSOCK_ACCEPT4: return local_accept(sockets, socket, file, args, 0);
    case KSOCK_GETSOCKNAME: case KSOCK_GETPEERNAME: {
        uint32_t capacity;
        int error = output_capacity(sockets, args[2], LINUX_INET6_BYTES, &capacity);
        if (error) return error;
        if (op == KSOCK_GETPEERNAME) {
            int64_t tcp = 0;
            kernel_inet_local_get(file->view, file->ref, KERNEL_INET_OPTION_STATE, &tcp);
            if (tcp == 2 || tcp == 7 || tcp == 10) return -LINUX_ENOTCONN; // SYN_SENT, CLOSE, LISTEN
        }
        socket_state_lock(socket);
        KernelNetSockaddr name = op == KSOCK_GETPEERNAME ? state->net.peer : state->net.local;
        socket_state_unlock(socket);
        return write_endpoint(sockets, socket, args[1], args[2], capacity, &name);
    }
    case KSOCK_SHUTDOWN: {
        if (args[1] > 2) return -LINUX_EINVAL;
        int error = kernel_inet_local_shutdown(file->view, file->ref, (int)args[1]);
        int64_t listening = 0;
        kernel_inet_local_get(file->view, file->ref, KERNEL_INET_OPTION_ACCEPTCONN, &listening);
        if (!listening) state->listening = 0;
        return error;
    }
    case KSOCK_GETSOCKOPT: case KSOCK_SETSOCKOPT:
        return local_option(sockets, socket, file, op == KSOCK_GETSOCKOPT, args);
    case KSOCK_SENDTO: case KSOCK_RECVFROM: {
        // A connected TCP socket's destination is ignored; a receive gives no address.
        int writing = op == KSOCK_SENDTO;
        GuestIOVec vector = {.base = {args[1]}, .length = args[2]};
        KernelInetLocalData data = {.memory = sockets->memory, .vectors = &vector, .count = 1,
                                    .total = args[2] > INT32_MAX ? INT32_MAX : (size_t)args[2]};
        KernelInetLocalWait how = local_wait(socket, writing, (unsigned)args[3]);
        int64_t result = writing ? kernel_inet_local_file_send(file, &data, (unsigned)args[3], &how)
                                 : kernel_inet_local_file_receive(file, &data, (unsigned)args[3], &how);
        if (!writing && result >= 0 && args[4]) {
            uint32_t capacity;
            int error = output_capacity(sockets, args[5], 0, &capacity);
            if (!error) error = write_output(sockets, args[4], args[5], capacity, NULL, 0);
            if (error) return error;
        }
        return result;
    }
    case KSOCK_SENDMSG: {
        KernelInetLocalWait how = local_wait(socket, 1, (unsigned)args[2]);
        return kernel_inet_local_file_sendmsg(file, sockets, args[1], (unsigned)args[2], &how, NULL);
    }
    case KSOCK_RECVMSG: {
        KernelInetLocalWait how = local_wait(socket, 0, (unsigned)args[2]);
        return kernel_inet_local_file_recvmsg(file, sockets, args[1], (unsigned)args[2], &how, state->receive_inq,
                                               state->receive_timestamp);
    }
    default: return LOCAL_PASS;
    }
}

static int64_t socket_transfer(SocketObject *socket, void *buffer, size_t size, int writing) {
    SocketTransfer context = {&socket->waits, 0};
    return transfer(&context, (GuestFdResource){.metadata = socket}, buffer, size, writing);
}

// read and write of a socket on the transport: recv and send without flags.
static int64_t local_transfer(SocketObject *socket, const GuestMemory *memory, const GuestIOVec *vectors, size_t count,
                              void *buffer, size_t size, unsigned open_flags, int writing) {
    KernelInetLocalFile *file = socket_local_file(socket, 0);
    if (!file) return -LINUX_ENOMEM;
    KernelInetLocalData data = {.memory = memory, .vectors = vectors, .count = count, .buffer = buffer,
                                .total = size > INT32_MAX ? INT32_MAX : size};
    KernelInetLocalWait how = local_wait(socket, writing, open_flags & KOPEN_NONBLOCK ? LINUX_MSG_DONTWAIT : 0);
    return writing ? kernel_inet_local_file_send(file, &data, 0, &how) : kernel_inet_local_file_receive(file, &data, 0, &how);
}

static int64_t socket_read(void *obj, void *buffer, size_t size, unsigned flags) {
    if (!size && socket_is_tcp(obj)) return 0;
    if (socket_is_local(obj)) return local_transfer(obj, NULL, NULL, 0, buffer, size, flags, 0);
    return socket_transfer(obj, buffer, size, 0);
}

static int socket_read_guest(void *obj, const GuestMemory *memory, const GuestIOVec *vectors,
                             size_t count, int64_t *result) {
    SocketObject *socket = obj;
    if (!socket_is_tcp(socket)) return 0;
    if (socket_is_local(socket)) {
        size_t total = 0;
        for (size_t index = 0; index < count; ++index) total += (size_t)vectors[index].length;
        *result = total ? local_transfer(socket, memory, vectors, count, NULL, total, 0, 0) : 0;
        return 1;
    }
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
    if (socket_is_local(socket)) return local_transfer(socket, NULL, NULL, 0, (void *)buffer, size, flags, 1);
    return socket_transfer(socket, (void *)buffer, size, 1);
}

static KernelWaiterQueue *socket_wait_queue(void *obj, int writing) {
    (void)writing;
    SocketObject *socket = obj;
    if (socket_is_local(socket)) {
        KernelInetLocalFile *file = socket_local_file(socket, 0);
        return file ? kernel_inet_local_file_queue(file) : NULL;
    }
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
    SocketObject *socket = obj;
    *out = (KernelStat){.ino = socket->inode, .mode = 0140777, .nlink = 1,
                        .uid = atomic_load(&socket->state->account.owner),
                        .gid = atomic_load(&socket->state->group), .blksize = 4096};
    return 0;
}

// sys_fchown has resolved unchanged IDs and checked CAP_CHOWN and group membership.
// Linux sockfs also updates sk_uid, used by UID-range routing and socket accounting.
static int socket_chown(void *obj, uint32_t uid, uint32_t gid, uint32_t mode) {
    (void)mode;
    SocketObject *socket = obj;
    atomic_store(&socket->state->group, gid);
    atomic_store(&socket->state->account.owner, uid);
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
    if (socket_is_local(socket) &&
        (request == KERNEL_FIONREAD || request == KERNEL_TIOCOUTQ || request == KERNEL_SIOCATMARK)) {
        KernelInetLocalFile *file = socket_local_file(socket, 0);
        if (!file) return -LINUX_ENOMEM;
        int64_t value = 0;
        int error = kernel_inet_local_get(file->view, file->ref,
                                          request == KERNEL_FIONREAD    ? KERNEL_INET_OPTION_INQ
                                          : request == KERNEL_TIOCOUTQ ? KERNEL_INET_OPTION_OUTQ
                                                                       : KERNEL_INET_OPTION_ATMARK,
                                          &value);
        if (error) return error;
        int32_t bytes = (int32_t)value;
        memcpy(arg, &bytes, sizeof(bytes));
        return 0;
    }
    if (udp && request == KERNEL_TIOCOUTQ) {
        // SIOCOUTQ: what of its sends the host has not sent yet (sk_wmem_alloc), none once a send
        // has returned: the loopback delivers at once, and a host's UDP send does not wait either.
        int32_t none = 0;
        memcpy(arg, &none, sizeof(none));
        return 0;
    }
    if (request != KERNEL_FIONREAD || (!udp && !socket_is_tcp(socket))) return -LINUX_ENOTTY;

    socket_state_lock(socket);
    int64_t queued = 0;
    if (udp) queued = socket_queued_datagram(socket);
    else if (socket->state->listening) queued = -LINUX_EINVAL;
    else if (!socket->egress || socket->egress->state == EGRESS_READY) {
        queued = tcp_sync_transport(socket);
        if (!queued) queued = kernel_host_net.stream_queued(socket->handle);
    }
    socket_state_unlock(socket);
    if (queued < 0) return queued;

    int32_t bytes = queued > INT32_MAX ? INT32_MAX : (int32_t)queued;
    memcpy(arg, &bytes, sizeof(bytes));
    return 0;
}

// Called with the socket description locked. A latched guest error precedes the host's error.
static int socket_take_error(SocketObject *socket) {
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
    if (reset_taken() && tcp && value == LINUX_ECONNRESET) return take_tcp_reset(socket);
    if ((kernel_host_net.quirks & KERNEL_NET_RESET_NOT_IN_ERROR) && tcp && !value &&
        observe_tcp_end(socket) == -LINUX_ECONNRESET)
        return take_tcp_reset(socket);
    if (kernel_host_net.quirks & KERNEL_NET_ERROR_STICKY) {
        // Some Winsock providers retain a failed connect error after SO_ERROR.
        int previous = socket->state->reported_error;
        socket->state->reported_error = value;
        if (value == previous) value = 0;
    }
    return value;
}

static int native_socket_error(void *obj, int error) {
    SocketObject *socket = obj;
    if (socket_is_local(socket)) {
        KernelInetLocalFile *file = socket_local_file(socket, 0);
        if (!file) return -LINUX_ENOMEM;
        if (error) return kernel_inet_local_set(file->view, file->ref, KERNEL_INET_OPTION_ERROR, error);
        int64_t pending = 0;
        int result = kernel_inet_local_get(file->view, file->ref, KERNEL_INET_OPTION_ERROR, &pending);
        return result ? result : (int)pending;
    }
    socket_state_lock(socket);
    int result = 0;
    if (error) socket->state->pending_error = error;
    else result = socket_take_error(socket);
    socket_state_unlock(socket);
    return result;
}

// A socket on the transport sends its own signal-driven I/O (core/net/inet_local.c): its endpoint
// keeps its open file's owner.
static int socket_async_changed(void *obj, const GuestFileAsync *state) {
    SocketObject *socket = obj;
    if (!socket_is_local(socket)) return 0;
    KernelInetLocalFile *file = state ? socket_local_file(socket, 0) : NULL;
    if (file) kernel_transport_set_async(file->view, file->ref, state);
    return 1;
}

static int socket_snapshot(void *obj, SnapshotWriter *out);

static const KernelFileOps socket_file_ops = {
    .snapshot = socket_snapshot,
    .description_created = socket_description_created,
    .async_changed = socket_async_changed,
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
    .chown = socket_chown,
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

static uint8_t loopback_protocol(const SocketObject *socket) {
    return socket->type == LINUX_DGRAM ? KERNEL_LOOPBACK_UDP : KERNEL_LOOPBACK_TCP;
}

static int64_t loopback_call(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                             KernelLoopbackName *other) {
    KernelLoopbackName unused;
    return instance->loopback(instance, operation, name, other ? other : &unused);
}

// A host sockaddr as the guest's socket address; returns its Linux family, 0 for another.
static unsigned sockaddr_of(const KernelSockaddr *native, KernelNetSockaddr *out) {
    KernelNetEndpoint endpoint;
    endpoint_of(native, &endpoint);
    if (!endpoint.family) return 0;
    *out = (KernelNetSockaddr){kernel_net_endpoint_address(&endpoint), endpoint.port};
    return native->family == LINUX_AF_INET ? LINUX_AF_INET : LINUX_AF_INET6;
}

// The host socket's own address (`peer` 0) or its peer's, as a socket of Linux `family`: 0 or a
// negative errno.
static int host_name(NativeSocket handle, int peer, unsigned family, KernelSockaddr *out) {
    SocketLength size;
    return kernel_host_net.name(handle, peer, family, out, &size);
}

// A socket address as a host sockaddr of a socket of Linux family `family` (IPv4 v4-mapped in an
// IPv6 one). Returns its size, 0 when an IPv4 socket cannot hold it.
static SocketLength native_sockaddr(const KernelNetSockaddr *name, unsigned family, KernelSockaddr *out) {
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

// Ingress admission belongs to the receive queue. Producers read this configuration under
// the queue lock, since they can already hold a different socket description's lock.
static void udp_update_ingress(SocketObject *socket) {
    KernelSocketState *state = socket->state;
    if (!socket->instance || !state->net.bound) return;
    KernelNetSockaddr peer = state->net.peer;
    int connected = udp_connected(socket);
    if (!state->net.connected && state->routed_peer.family) peer = state->routed_peer.address;
    else if (!state->net.connected && state->udp_native_connected) {
        KernelSockaddr native;
        if (!host_name(socket->handle, 1, socket->family, &native) && sockaddr_of(&native, &peer) &&
            kernel_net_classify(&peer.address) == KERNEL_NET_LOOPBACK)
            peer.address = kernel_net_gateway_address();
    }
    // Linux's budget is SO_RCVBUF as it reads back (sk_rcvbuf): net.core.rmem_default unless set.
    int bytes = state->rcvbuf > 0 ? state->rcvbuf : KERNEL_INET_BUFFER_MAX;
    // Its receive queue on the instance's transport, held by its description (core/net/inet_local_udp.c).
    KernelTransport *view = socket_transport(socket);
    uint32_t lo = 0;
    if (!atomic_load(&state->lo) && view && !kernel_inet_udp_open(view, &lo)) {
        if (kernel_transport_own(view, lo, view->table->self, socket->description)) kernel_transport_drop(view, lo, view->table->self);
        else atomic_store(&state->lo, lo);
    }
    kernel_udp_ingress_set(socket->instance, socket->description, peer, connected, (size_t)bytes);
}

// Whether nothing on the host holds `host` any more: the host socket that did is closed in every
// process of the instance. It binds the address itself to find out; with SO_REUSEADDR on POSIX
// hosts, which gets past connections in TIME_WAIT that a listener left, not past a live socket.
// A name whose open file description ended without telling the table (its processes died).
static int loopback_name_gone(Instance *instance, const KernelLoopbackName *name) {
    return kernel_object_valid(name->description) && !kernel_object_live(instance->objects, name->description);
}

// Frees the names in the table whose sockets are gone: those of processes that ended without
// closing them (close_socket_description tells the table when it can).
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

// A published name's host socket: bound at the published host address, which the host's clients
// reach (refactor/38-loopback.md, section 6). The instance's own sockets never use it.
static int loopback_bind_transport(SocketObject *socket, KernelLoopbackName *name) {
    KernelSockaddr native;
    SocketLength size = native_sockaddr(&name->host, socket->family, &native);
    // A published TCP port is a well-known host port, which the previous holder's connections may
    // still hold in TIME_WAIT.
    if ((kernel_host_net.quirks & KERNEL_NET_REUSEADDR_LINUX) && name->protocol == KERNEL_LOOPBACK_TCP)
        (void)kernel_host_net.set_option(socket->handle, LINUX_SOL_SOCKET, LINUX_SO_REUSEADDR, 1);
    if (!size) return -LINUX_EAFNOSUPPORT;
    return kernel_host_net.bind(socket->handle, &native, size);
}

static int is_ipv4_multicast(const KernelNetSockaddr *destination) {
    return kernel_net_is_ipv4(&destination->address) && (destination->address.bytes[12] & 0xF0u) == 0xE0u;
}

static uint32_t ipv4_group_key(const uint8_t bytes[4]) {
    uint32_t key;
    memcpy(&key, bytes, sizeof(key));
    return key;
}

static int socket_route(SocketObject *socket, Instance *instance, const KernelNetAddress *address) {
    int v4 = kernel_net_is_ipv4(address);
    KernelFlow flow = {.family = v4 ? KRT_V4 : KRT_V6, .iif = 1, .oif = atomic_load(&socket->state->bound_if),
                       .uid = atomic_load(&socket->state->account.owner), .mark = atomic_load(&socket->state->account.mark)};
    memcpy(flow.dst, address->bytes + (v4 ? 12 : 0), v4 ? 4 : 16);
    if (kernel_net_classify(address) == KERNEL_NET_ANY) flow.dst[v4 ? 0 : 15] = v4 ? 127 : 1;
    const KernelNetAddress *src = &socket->state->net.local.address;
    if (socket->state->net.bound && kernel_net_is_ipv4(src) == v4)
        memcpy(flow.src, src->bytes + (v4 ? 12 : 0), v4 ? 4 : 16);
    return kernel_route_output(instance, &flow);
}

// A private TCP bind reserves a guest name. Attach a host address when a
// connection or listener needs a transport. UDP and published ports bind now.
static int loopback_bind(SocketObject *socket, Instance *instance, KernelNetSockaddr wanted) {
    if (socket->state->net.bound) return -LINUX_EINVAL;
    if (kernel_net_classify(&wanted.address) == KERNEL_NET_GUEST && !kernel_net_uplink_assigned(instance))
        return -LINUX_EADDRNOTAVAIL;
    if (kernel_net_classify(&wanted.address) == KERNEL_NET_OUTSIDE &&
        !(loopback_protocol(socket) == KERNEL_LOOPBACK_UDP && is_ipv4_multicast(&wanted)))
        return -LINUX_EADDRNOTAVAIL;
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
    for (unsigned i = 0; i < socket->state->options.mcast_count && i < KERNEL_LOOPBACK_MCAST_MAX; ++i)
        name.mcast_groups[name.mcast_count++] = socket->state->options.mcast_groups[i];
    int result = (int)loopback_claim(instance, KERNEL_LOOPBACK_BIND, &name);
    if (result) return result;
    if (name.flags & KERNEL_LOOPBACK_PUBLISHED) {
        result = loopback_bind_transport(socket, &name);
        if (result) {
            loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
            return result;
        }
    }
    socket->state->net.id = name.id;
    socket->state->net.published = (name.flags & KERNEL_LOOPBACK_PUBLISHED) != 0;
    socket->state->net.bound = 1;
    socket->state->net.unhashed = 0;
    socket->state->net.bound_flags = name.flags;
    socket->state->net.local = name.guest;
    socket->state->net.host = name.host;
    if (name.protocol == KERNEL_LOOPBACK_UDP) udp_update_ingress(socket);
    return 0;
}

// ---- In a snapshot (refactor/11-snapshot.md, "INET") ----------------------------------------------
// A TCP socket whose connection, if any, is the instance's own goes on after a restore: its names,
// its options, its endpoint with the bytes not read yet, and a listener's queues. A connection the
// host makes does not: its socket is saved closed, and so is a UDP one.

enum { INET_SNAPSHOT_VERSION = 0 };

// What comes first in the record; `async` is read again once the file is there (link).
typedef struct {
    uint8_t family, has_async;
    uint32_t flags; // GUEST_EVENT_NONBLOCK
    GuestFileAsync async;
} InetSnapshotHeader;

static int read_inet_header(SnapshotReader *in, InetSnapshotHeader *header) {
    *header = (InetSnapshotHeader){.family = snapshot_get_u8(in), .flags = snapshot_get_u32(in)};
    header->has_async = snapshot_get_u8(in);
    if (header->has_async) {
        uint8_t record[KERNEL_FASYNC_RECORD];
        snapshot_get_bytes(in, record, sizeof(record));
        int error = in->error ? in->error : kernel_fasync_decode(record, 1, &header->async);
        if (error) return error;
    }
    if (header->family != LINUX_AF_INET && header->family != LINUX_AF_INET6) return -LINUX_EINVAL;
    return in->error;
}

static int socket_goes_on(const SocketObject *socket) {
    const KernelSocketState *state = socket->state;
    if (!socket_is_tcp(socket) || (socket->family != LINUX_AF_INET && socket->family != LINUX_AF_INET6)) return 0;
    if (atomic_load(&state->lo)) return 1;
    // Nothing of it is on the host yet.
    return !socket->egress && !state->listening && !state->connecting && !state->connected_stream &&
           !state->routed_peer.family && atomic_load(&state->dial.state) == KERNEL_SOCKET_DIAL_NONE;
}

static int socket_snapshot(void *obj, SnapshotWriter *out) {
    SocketObject *socket = obj;
    socket_state_lock(socket);
    if (!socket_goes_on(socket)) {
        socket_state_unlock(socket);
        kernel_snapshot_put_closed_socket(out, (uint32_t)socket_get_flags(socket));
        return out->error;
    }
    snapshot_put_u32(out, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_INET, INET_SNAPSHOT_VERSION));
    snapshot_put_u8(out, (uint8_t)socket->family);
    snapshot_put_u32(out, socket_flags(socket) & GUEST_EVENT_NONBLOCK);
    const GuestFileAsync *async = socket->file ? guest_file_async(socket->file) : NULL;
    int has_async = async && kernel_fasync_set_up(async);
    snapshot_put_u8(out, (uint8_t)has_async);
    if (has_async) {
        uint8_t record[KERNEL_FASYNC_RECORD];
        kernel_fasync_encode(async, record);
        snapshot_put_bytes(out, record, sizeof(record));
    }
    uint8_t named = socket->state->net.id != 0;
    kernel_socket_state_walk(socket->state, &named, &(SnapshotWalk){.out = out});
    uint32_t lo = atomic_load(&socket->state->lo);
    snapshot_put_u8(out, lo != 0);
    int error = lo ? kernel_inet_local_snapshot(socket_transport(socket), lo, out) : out->error;
    socket_state_unlock(socket);
    return error;
}

// Its name in the loopback table again, and with it, of a published port, its host address.
static int rename_restored(SocketObject *socket, Instance *instance, uint32_t lo) {
    KernelSocketState *state = socket->state;
    KernelLoopbackName name = {.protocol = KERNEL_LOOPBACK_TCP, .flags = state->net.bound_flags, .guest = state->net.local,
                               .family = (uint8_t)socket->family, .description = socket->description};
    int error = (int)loopback_call(instance, KERNEL_LOOPBACK_REBIND, &name, NULL);
    if (error) return error;
    state->net.id = name.id;
    state->net.bound_flags = name.flags;
    state->net.host = name.host;
    state->net.published = (name.flags & KERNEL_LOOPBACK_PUBLISHED) != 0;
    if (state->net.published && (error = loopback_bind_transport(socket, &name))) return error;
    if (!state->listening || !lo) return 0;
    KernelLoopbackName listening = {.id = name.id, .endpoint = lo};
    if ((error = (int)loopback_call(instance, KERNEL_LOOPBACK_LISTEN, &listening, NULL))) return error;
    if (!state->net.published) return 0;
    state->dual_listener = 1;
    int64_t backlog;
    error = kernel_inet_local_get(instance->unix_sockets, lo, KERNEL_INET_OPTION_BACKLOG, &backlog);
    return error ? error : kernel_host_net.listen(socket->handle, (int)backlog);
}

static void reapply_option(void *context, const KernelSockApply *apply) {
    (void)kernel_host_net.apply(((SocketObject *)context)->handle, apply);
}

// Its host socket is a new one: what the guest set is said to it again, as the socket may connect
// outside yet.
static void configure_restored(SocketObject *socket) {
    const KernelSocketState *state = socket->state;
    kernel_inet_options_reapply(&state->options, reapply_option, socket);
    const struct { int level, option, value; } others[] = {
        {LINUX_SOL_SOCKET, LINUX_SO_SNDBUF, state->sndbuf / 2}, // as asked for: Linux reports twice that
        {LINUX_SOL_SOCKET, LINUX_SO_RCVBUF, state->rcvbuf / 2},
        {LINUX_IPV6, LINUX_IPV6_V6ONLY, state->v6only},
    };
    for (size_t i = 0; i < sizeof(others) / sizeof(others[0]); ++i)
        if (others[i].value > 0)
            (void)kernel_host_net.set_option(socket->handle, others[i].level, others[i].option, others[i].value);
}

static int inet_snapshot_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                 GuestFdResource *out) {
    (void)version; // only version 0 so far
    Instance *instance = restore->process->instance;
    if (!instance || !instance->loopback || !instance->unix_sockets) return -LINUX_ENODEV;
    InetSnapshotHeader header;
    int error = read_inet_header(in, &header);
    if (error) return error;
    const GuestSockets sockets = {.unlock = kernel_block_begin_current, .lock = kernel_block_end_current};
    NativeSocket handle;
    if ((error = open_inet_handle(header.family, LINUX_STREAM, &handle))) return error;
    if ((error = wrap_socket(&sockets, handle, header.flags & GUEST_EVENT_NONBLOCK, header.family, LINUX_STREAM, out)))
        return error;
    SocketObject *socket = out->metadata;
    uint8_t named = 0;
    kernel_socket_state_walk(&socket->local_state, &named, &(SnapshotWalk){.in = in});
    int has_endpoint = snapshot_get_u8(in);
    uint32_t lo = 0;
    if (!(error = in->error) && (error = publish_socket_state(socket, instance)) >= 0) {
        KernelObjectId owner = socket->description;
        error = !error ? -LINUX_ENOBUFS
                : has_endpoint ? kernel_inet_local_restore(instance->unix_sockets, in, &owner, &lo) : 0;
        if (error > 0) { // another member of the session has the description: this process opens it too
            close_guest_socket(*out);
            *out = (GuestFdResource){0};
            if ((error = open_inet_handle(header.family, LINUX_STREAM, &handle))) return error;
            if (!(error = configure_handle(handle)))
                error = kernel_object_hold(instance->objects, owner, instance->objects->processes->self, 0);
            if (error) {
                close_socket(handle);
                return error;
            }
            KernelSocketState *state = kernel_socket_state_of(instance, owner);
            SocketHandoffState shared = {.description = owner, .inode = state ? state->inode : 0,
                                         .family = header.family, .type = LINUX_STREAM};
            error = adopt_socket(&sockets, instance, (uintptr_t)handle, shared, out);
            if (error) kernel_object_put(instance->objects, owner);
            return error;
        }
    }
    if (!error) {
        atomic_store(&socket->state->lo, lo);
        if (!lo) configure_restored(socket);
        if (named) error = rename_restored(socket, instance, lo);
    }
    if (error) close_guest_socket(*out);
    return error;
}

static int inet_snapshot_link(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, int fd) {
    (void)version;
    InetSnapshotHeader header;
    int error = read_inet_header(in, &header);
    GuestFileDescription *file = guest_fd_file(restore->files->table, fd);
    if (error || !header.has_async || !file) return error;
    kernel_fasync_restore_owner(restore->process->instance->processes, &header.async, 0);
    *guest_file_async(file) = header.async;
    socket_async_changed(guest_file_resource(file)->metadata, &header.async);
    return 0;
}

const KernelSnapshotFileKind kernel_inet_snapshot_kind = {
    KERNEL_SNAPSHOT_FILE_INET, INET_SNAPSHOT_VERSION, inet_snapshot_restore, inet_snapshot_link,
};

static int udp_autobind(SocketObject *socket) {
    Instance *instance = loopback_of(socket);
    if (!instance) return bind_any(socket);
    if (socket->state->net.bound) return 0;
    // Disconnected from a port it did not ask for: a new one, on the address it kept.
    if (socket->state->net.unhashed)
        return loopback_bind(socket, instance, (KernelNetSockaddr){.address = socket->state->net.local.address});
    KernelSockaddr native;
    int error = host_name(socket->handle, 0, socket->family, &native);
    if (error) return error;
    KernelNetSockaddr local;
    if (sockaddr_of(&native, &local) && local.port) return 0;
    return loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
}

// Forgets the socket's name when its open file description ends.
static void loopback_release(SocketObject *socket, const KernelInetNames *names) {
    Instance *instance = socket->instance ? socket->instance : loopback_of(socket);
    if (!instance || !instance->loopback || !names->id) return;
    KernelLoopbackName name = {.id = names->id};
    loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
}

// A connection that closed first keeps its name (Linux's TIME_WAIT): the one it bound, or, for one
// a listener accepted, its listener's port.
static void loopback_time_wait(SocketObject *socket, const KernelInetNames *names) {
    Instance *instance = socket->instance;
    if (!instance || !instance->loopback) return;
    KernelLoopbackName name = {.id = names->id, .guest = names->local,
                               .flags = (uint8_t)(names->options & KERNEL_LOOPBACK_REUSEADDR),
                               .expires = kernel_clock_monotonic_ns() + KERNEL_LOOPBACK_TIME_WAIT_NS};
    if (loopback_call(instance, KERNEL_LOOPBACK_TIME_WAIT, &name, NULL)) loopback_release(socket, names);
}

// bind(2) on a socket of the instance.
static int loopback_bind_guest(SocketObject *socket, Instance *instance, const KernelSockaddr *address) {
    KernelNetSockaddr wanted;
    unsigned family = sockaddr_of(address, &wanted);
    if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
    int result = loopback_bind(socket, instance, wanted);
    if (!result && socket_is_tcp(socket)) socket->state->net.explicit_bind = 1;
    if (!result)
        socket->state->net.bind_locks = (uint8_t)((wanted.port ? KERNEL_INET_BIND_PORT : 0) |
                                                  (kernel_net_classify(&wanted.address) != KERNEL_NET_ANY
                                                       ? KERNEL_INET_BIND_ADDRESS : 0));
    return result;
}

static int loopback_listen(SocketObject *socket, Instance *instance, int backlog) {
    if (socket->type != LINUX_STREAM) return -LINUX_EOPNOTSUPP;
    int error = socket->state->net.bound ? 0 : loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
    if (error) return error;
    if (socket->state->net.id) {
        // On the instance's transport, but a published port's, which the host reaches.
        // A published port's also on the host, which the host's clients reach (section 6).
        uint32_t lo = 0;
        int published = socket->state->net.published;
        if (!instance->unix_sockets) return -LINUX_ENOBUFS;
        error = local_listen(socket, backlog, &lo);
        if (error) return error;
        KernelLoopbackName name = {.id = socket->state->net.id, .endpoint = lo};
        int64_t result = loopback_claim(instance, KERNEL_LOOPBACK_LISTEN, &name);
        if (result) kernel_transport_disown(instance->unix_sockets, lo);
        if (result) return (int)result;
        socket->state->dual_listener = (uint8_t)published;
        atomic_store(&socket->state->lo, lo);
        if (!published) {
            kernel_shared_epoll_socket_local(instance, socket->description, lo);
            return 0;
        }
        // Connections this listener accepts inherit it, so that their TIME_WAIT does not keep the
        // published host address taken once it closes.
        if (kernel_host_net.quirks & KERNEL_NET_REUSEADDR_LINUX)
            (void)kernel_host_net.set_option(socket->handle, LINUX_SOL_SOCKET, LINUX_SO_REUSEADDR, 1);
    }
    return 0;
}

// A TCP socket bound in the loopback network that connects outside lets go of its guest name;
// getsockname then reports the guest's own address with the port the host picks. A private name
// never touched the host socket; a published one's host socket, bound at the published address,
// is replaced by a fresh one.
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

static int connect_host(const GuestSockets *sockets, GuestFdResource resource, const KernelSockaddr *address,
                        SocketLength size);
static int loopback_disconnect(SocketObject *socket);

static void disconnect_udp_host(SocketObject *socket) {
    (void)kernel_host_net.disconnect(socket->handle);
    socket->state->udp_native_connected = 0;
}

static int udp_connect_zero_port(SocketObject *socket, const KernelSockaddr *address) {
    if (socket->state->udp_native_connected) disconnect_udp_host(socket);
    int error = udp_autobind(socket);
    if (!error) set_routed_peer(socket, address, 0);
    return error;
}

// connect(2) on a socket of the instance: LOOPBACK_OUTSIDE when the destination is outside, which
// the host connects to as it is (egress).
static int loopback_connect(const GuestSockets *sockets, GuestFdResource resource, Instance *instance,
                            const KernelSockaddr *address) {
    SocketObject *socket = resource.metadata;
    KernelNetSockaddr destination;
    unsigned family = sockaddr_of(address, &destination);
    if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
    KernelNetClass where = kernel_net_classify(&destination.address);
    int route = socket_route(socket, instance, &destination.address);
    if (route) return route;
    // Linux accepts UDP port zero for source-address discovery. No packet goes out and
    // there is no peer for getpeername. A host connect would impose the host's port rules.
    if (socket_is_udp(socket) && !destination.port) {
        int error = udp_connect_zero_port(socket, address);
        if (!error) socket->state->net.connected = 0;
        return error;
    }
    if (where == KERNEL_NET_OUTSIDE || where == KERNEL_NET_HOST) {
        int error = socket->state->net.id ? loopback_leave(socket, instance) : 0;
        socket->state->net.connected = 0;
        if (error || where == KERNEL_NET_OUTSIDE) return error ? error : LOOPBACK_OUTSIDE;
        // The gateway is the host's loopback, at the same port; never through egress.
        KernelSockaddr native;
        destination.address = loopback_address(0);
        SocketLength size = native_sockaddr(&destination, socket->family, &native);
        socket->state->routed_peer = (KernelSocketPeer){0};
        socket->state->net.host_peers = 1;
        error = connect_host(sockets, resource, &native, size);
        if (!error && socket_is_udp(socket)) socket->state->net.peer = (KernelNetSockaddr){
            .address = kernel_net_gateway_address(), .port = destination.port};
        return error;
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
    KernelLoopbackName target, query = {.protocol = KERNEL_LOOPBACK_TCP, .guest = destination};
    if (!loopback_call(instance, KERNEL_LOOPBACK_CONNECT, &query, &target) && target.endpoint) {
        int result = local_connect(socket, instance, &destination, &target);
        // A published port's listener hears of it as of a host client (section 6).
        if ((!result || result == -LINUX_EINPROGRESS) && (target.flags & KERNEL_LOOPBACK_PUBLISHED))
            kernel_listener_queued(instance, target.description);
        return result;
    }
    // No listener has that name: its SYN meets an RST (section 4.1).
    KernelLoopbackName none = {.endpoint = KERNEL_INET_NO_LISTENER};
    return local_connect(socket, instance, &destination, &none);
}

// connect(2) to AF_UNSPEC: a datagram socket forgets its peer.
static int loopback_disconnect(SocketObject *socket) {
    if (socket->type == LINUX_STREAM) return socket->state->net.connected ? -LINUX_EISCONN : 0;
    socket->state->net.connected = 0;
    socket->state->routed_peer = (KernelSocketPeer){0};
    disconnect_udp_host(socket);
    // udp_disconnect: the address goes back to the wildcard and the port to the system unless
    // bind(2) asked for them.
    KernelInetNames *names = &socket->state->net;
    Instance *instance = loopback_of(socket);
    if (names->bound && instance && !(names->bind_locks & KERNEL_INET_BIND_PORT)) {
        KernelLoopbackName name = {.id = names->id};
        loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
        names->id = 0;
        names->bound = 0;
        names->unhashed = 1;
        names->local.port = 0;
    }
    if (!(names->bind_locks & KERNEL_INET_BIND_ADDRESS)) names->local.address = wildcard(socket->family);
    udp_update_ingress(socket);
    return 0;
}

static int is_limited_broadcast(const KernelNetSockaddr *destination) {
    static const uint8_t all[4] = {255, 255, 255, 255};
    KernelNetAddress broadcast = kernel_net_ipv4(all);
    return kernel_net_address_equal(&destination->address, &broadcast);
}

// The limited broadcast (255.255.255.255): Linux sends it only with SO_BROADCAST (EACCES), and
// loops it back to every socket of its port bound to the wildcard or to the broadcast address,
// IPv6 ones that take IPv4 included. In the instance it goes no further.
static int loopback_broadcast(SocketObject *socket, Instance *instance, const KernelNetSockaddr *destination,
                              const void *bytes, size_t length) {
    int allowed = 0;
    if (kernel_host_net.get_option(socket->handle, LINUX_SOL_SOCKET, LINUX_SO_BROADCAST, &allowed) || !allowed)
        return -LINUX_EACCES;
    if (!socket->state->net.bound) {
        int error = loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
        if (error) return error;
    }
    if (length > 65507u) return -LINUX_EMSGSIZE;
    KernelSocketPeer sender = {.address = socket->state->net.local};
    sender.address.address = source_for(&sender.address.address, &destination->address);
    KernelLoopbackName cursor = {0}, name;
    while (!loopback_call(instance, KERNEL_LOOPBACK_NEXT, &cursor, &name)) {
        cursor.id = name.id;
        if (name.protocol != KERNEL_LOOPBACK_UDP || name.guest.port != destination->port ||
            !kernel_object_valid(name.description))
            continue;
        int v4_wildcard = kernel_net_is_ipv4(&name.guest.address) &&
                          kernel_net_classify(&name.guest.address) == KERNEL_NET_ANY;
        int v6_wildcard = !kernel_net_is_ipv4(&name.guest.address) &&
                          kernel_net_classify(&name.guest.address) == KERNEL_NET_ANY &&
                          !(name.flags & KERNEL_LOOPBACK_V6ONLY);
        if (!v4_wildcard && !v6_wildcard && !kernel_net_address_equal(&name.guest.address, &destination->address))
            continue;
        sender.family = name.family;
        (void)kernel_udp_loopback_enqueue(instance, name.description, sender, bytes, length, udp_arrival());
    }
    return LOOPBACK_QUEUED;
}

// In-instance IPv4 multicast loopback (refactor/38-loopback.md, section 5): delivers to every
// UDP socket on destination->port that joined the group (or bound it directly) when
// IP_MULTICAST_LOOP is enabled, with zero overhead on unicast traffic.
static int loopback_multicast(SocketObject *socket, Instance *instance, const KernelNetSockaddr *destination,
                              const void *bytes, size_t length) {
    int local_only = socket->state->options.multicast_ttl == 0 || socket->state->options.multicast_if[0] == 127;
    if (!socket->state->options.multicast_loop) return local_only ? LOOPBACK_QUEUED : LOOPBACK_OUTSIDE;
    if (length > 65507u) return -LINUX_EMSGSIZE;
    if (!socket->state->net.bound) {
        int error = loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
        if (error) return error;
    }
    uint32_t group = ipv4_group_key(destination->address.bytes + 12);
    KernelSocketPeer sender = {.address = socket->state->net.local};
    sender.address.address = source_for(&sender.address.address, &destination->address);
    int delivered = 0;
    KernelLoopbackName cursor = {0}, name;
    while (!loopback_call(instance, KERNEL_LOOPBACK_NEXT, &cursor, &name)) {
        cursor.id = name.id;
        if (name.protocol != KERNEL_LOOPBACK_UDP || name.guest.port != destination->port ||
            !kernel_object_valid(name.description))
            continue;
        int member = kernel_net_address_equal(&name.guest.address, &destination->address);
        for (unsigned i = 0; !member && i < name.mcast_count && i < KERNEL_LOOPBACK_MCAST_MAX; ++i)
            if (name.mcast_groups[i] == group) member = 1;
        if (!member) continue;
        sender.family = name.family;
        (void)kernel_udp_loopback_enqueue(instance, name.description, sender, bytes, length, udp_arrival());
        delivered = 1;
    }
    return (delivered || local_only) ? LOOPBACK_QUEUED : LOOPBACK_OUTSIDE;
}

// Admit an instance datagram to the destination queue. Native forwarding covers the host
// gateway and instances without a queue for the destination. Outside traffic goes to egress.
static int loopback_destination(SocketObject *socket, KernelSockaddr *peer, SocketLength *size,
                                const void *bytes, size_t length) {
    Instance *instance = loopback_of(socket);
    if (!instance) return LOOPBACK_OUTSIDE;
    KernelNetSockaddr destination;
    if (*size) {
        unsigned family = sockaddr_of(peer, &destination);
        if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
        if (is_limited_broadcast(&destination)) return loopback_broadcast(socket, instance, &destination, bytes, length);
        if (is_ipv4_multicast(&destination)) return loopback_multicast(socket, instance, &destination, bytes, length);
        KernelNetClass where = kernel_net_classify(&destination.address);
        int route = socket_route(socket, instance, &destination.address);
        if (route) return route;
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
        if (socket->state->routed_peer.family || socket->state->udp_native_connected) {
            const KernelNetSockaddr *remote = socket->state->routed_peer.family
                ? &socket->state->routed_peer.address : &socket->state->net.peer;
            int route = socket_route(socket, instance, &remote->address);
            if (route) return route;
        }
        return LOOPBACK_OUTSIDE; // the peer egress connected it to, or EDESTADDRREQ
    }
    if (!socket->state->net.bound) {
        int error = loopback_bind(socket, instance, (KernelNetSockaddr){.address = wildcard(socket->family)});
        if (error) return error;
    }
    if (length > (kernel_net_is_ipv4(&destination.address) ? 65507u : 65527u)) return -LINUX_EMSGSIZE;
    // To a socket of the instance only: no host socket carries it (section 5).
    if (kernel_net_classify(&destination.address) == KERNEL_NET_ANY)
        destination.address = loopback_address(!kernel_net_is_ipv4(&destination.address));
    KernelLoopbackName target, query = {.protocol = KERNEL_LOOPBACK_UDP, .guest = destination};
    int result = LOOPBACK_DROP;
    if (!loopback_call(instance, KERNEL_LOOPBACK_CONNECT, &query, &target) && kernel_object_valid(target.description)) {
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
// sockaddr of the socket's family: 1, or 0 when it may not reach the socket. The instance's own
// sockets never come through the host: a peer on the host's loopback is a host process, which
// reaches a published port, or answers a UDP socket that sent to the gateway (the gateway is then
// its address); one outside is egress traffic and keeps its address.
static int loopback_admit(uint8_t protocol, const KernelInetNames *names, unsigned family,
                          KernelSockaddr *peer, KernelNetSockaddr *guest_peer, KernelNetSockaddr *local) {
    KernelLoopbackName name = {.protocol = protocol};
    if (!sockaddr_of(peer, &name.host)) return 0;
    KernelNetClass kind = kernel_net_classify(&name.host.address);
    if (kind == KERNEL_NET_OUTSIDE || kind == KERNEL_NET_GUEST) {
        if (!names->published && (protocol == KERNEL_LOOPBACK_TCP || names->connected)) return 0;
        *guest_peer = name.host;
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
static int loopback_received(SocketObject *socket, KernelSockaddr *peer) {
    Instance *instance = loopback_of(socket);
    KernelNetSockaddr guest_peer;
    return !instance || loopback_admit(KERNEL_LOOPBACK_UDP, &socket->state->net, socket->family, peer, &guest_peer,
                                       NULL);
}

// getsockname and getpeername of a socket of the instance: 0 with *out, or an error.
static void udp_zero_peer_local(const SocketObject *socket, KernelNetSockaddr *local) {
    const KernelNetSockaddr *peer = udp_zero_peer(socket);
    if (!peer) return;
    KernelNetClass kind = kernel_net_classify(&peer->address);
    if (kind == KERNEL_NET_LOOPBACK || kind == KERNEL_NET_ANY || kind == KERNEL_NET_GUEST)
        local->address = source_for(&local->address, &peer->address);
    else if (kernel_net_is_ipv4(&peer->address) && kernel_net_classify(&local->address) == KERNEL_NET_ANY)
        local->address = kernel_net_guest_address();
}

static int loopback_name(SocketObject *socket, int peer, KernelNetSockaddr *out) {
    KernelSockaddr native;
    if (peer) {
        // A TCP socket has its peer once the host connection is up (ENOTCONN before).
        if (socket->type == LINUX_STREAM || !socket->state->net.connected) {
            int error = host_name(socket->handle, 1, socket->family, &native);
            if (error) return error;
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
    if (socket->state->net.bound || socket->state->net.unhashed) {
        *out = socket->state->net.local;
        udp_zero_peer_local(socket, out);
        // A connected UDP socket bound to the wildcard has the address it sends from (Linux's
        // ip4_datagram_connect sets inet_rcv_saddr).
        if (socket->type == LINUX_DGRAM && socket->state->net.connected &&
            kernel_net_classify(&out->address) == KERNEL_NET_ANY)
            out->address = source_for(&out->address, &socket->state->net.peer.address);
        return 0;
    }
    // Outside, or not bound: the host's port, on the guest's own address rather than the host's.
    int error = host_name(socket->handle, 0, socket->family, &native);
    if (error) return error;
    if (!sockaddr_of(&native, out)) return -LINUX_EINVAL;
    if (kernel_net_classify(&out->address) != KERNEL_NET_ANY)
        out->address = kernel_net_is_ipv4(&out->address) ? kernel_net_guest_address() : wildcard(LINUX_AF_INET6);
    else
        out->address = wildcard(socket->family);
    udp_zero_peer_local(socket, out);
    return 0;
}

// What sock_diag reports of the calling process's own internet socket: its state's, with the names
// getsockname and getpeername give, which a socket connected outside the instance has on the host.
int guest_socket_diag(GuestFdResource resource, KernelSocketDiag *out) {
    if (!guest_socket_resource(resource)) return -LINUX_ENOENT;
    SocketObject *socket = resource.metadata;
    if (socket->family != LINUX_AF_INET && socket->family != LINUX_AF_INET6) return -LINUX_ENOENT;
    socket_state_lock(socket);
    KernelNetSockaddr name;
    // A UDP socket may have a port the host gave it when it first sent outside the instance.
    int port = socket->type == LINUX_DGRAM && !loopback_name(socket, 0, &name) && name.port;
    int error = kernel_socket_state_diag(socket->instance, socket->state, port, out);
    if (!error) {
        if (!loopback_name(socket, 0, &name)) out->local = name;
        if (out->state != 10 && out->state != 7 && !loopback_name(socket, 1, &name)) out->peer = name;
    }
    socket_state_unlock(socket);
    return error;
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
    KernelSockaddr native;
    if (!native_sockaddr(endpoint, socket->family, &native)) return -LINUX_EINVAL;
    return write_address(sockets, buffer, length, capacity, &native);
}

static int connect_guest(const GuestSockets *sockets, GuestFdResource resource,
                         const KernelSockaddr *address, SocketLength size) {
    SocketObject *object = resource.metadata;
    if (object->egress || egress_handler()) {
        int routed = connect_routed(sockets, object, address, size);
        if (routed != CONNECT_DIRECTLY) {
            if (socket_is_tcp(object) && !routed) {
                object->state->connecting = 0;
                object->state->connected_stream = 1;
            }
            return routed;
        }
    }
    return connect_host(sockets, resource, address, size);
}

// connect of the host socket to `address` itself, waiting as a blocking socket does.
static int connect_host(const GuestSockets *sockets, GuestFdResource resource, const KernelSockaddr *address,
                        SocketLength size) {
    SocketObject *object = resource.metadata;
    NativeSocket handle = object->handle;
    int64_t deadline = socket_deadline(object, 1, 0);
    int error = kernel_host_net.connect(handle, address, size);
    if (!error) {
        if (object->type == LINUX_STREAM) {
            object->state->connecting = 0;
            object->state->connected_stream = 1;
        }
        if (socket_is_tcp(object)) atomic_store(&object->state->tcp_close, 0);
        if (socket_is_udp(object)) object->state->udp_native_connected = 1;
        return 0;
    }
    error = -error;
    if (error == LINUX_EISCONN && socket_is_tcp(object) && object->state->connecting) {
        object->state->connecting = 0;
        object->state->connected_stream = 1;
        return 0;
    }
    // A blocking connect while the connection is in progress (one a signal cut short, or a call
    // that parked and runs again) waits for it, as Linux's (__inet_stream_connect); a nonblocking
    // one says EALREADY.
    int pending = error == LINUX_EALREADY && deadline && object->type == LINUX_STREAM && object->state->connecting;
    if (error != LINUX_EAGAIN && error != LINUX_EINPROGRESS && !pending) return -error;
    if (socket_is_tcp(object)) atomic_store(&object->state->tcp_close, 0);
    object->state->reported_error = 0;
    object->state->connecting = object->type == LINUX_STREAM;
    if (!deadline) return -LINUX_EINPROGRESS;
    int64_t parked = socket_park(object, handle, GUEST_EVENT_OUT, NULL, 0, deadline, deadline, 0);
    if (parked != 1) return parked == -LINUX_EAGAIN ? -LINUX_EINPROGRESS : (int)parked;
    socket_before_wait(sockets, object);
    int result = wait_socket(handle, 1, deadline);
    if (!result) {
        error = kernel_host_net.take_error(handle);
        result = error < 0 ? error : -error;
    }
    socket_after_wait(sockets, object);
    if (result == -LINUX_EAGAIN) return -LINUX_EINPROGRESS;
    if (result != -LINUX_EINTR) object->state->connecting = 0;
    if (!result && object->type == LINUX_STREAM) object->state->connected_stream = 1;
    if (!result && socket_is_udp(object)) object->state->udp_native_connected = 1;
    if (result < 0 && result != -LINUX_EINTR) object->state->reported_error = (int)-result;
    return result;
}

static int accept_guest(const GuestSockets *sockets, GuestFdResource resource, const uint64_t args[6]) {
    if (args[3] & ~(uint64_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -22;
    SocketObject *object = resource.metadata;
    uint32_t limit = LINUX_INET6_BYTES;
    uint32_t capacity;
    int error = args[1] ? output_capacity(sockets, args[2], limit, &capacity) : 0;
    if (error) return error;
    int64_t deadline = socket_deadline(object, 0, 0);
    NativeSocket listener = object->handle, handle;
    KernelSockaddr address = {0};
    // In the instance's loopback network, a connection comes from one of its sockets or to a
    // published port; any other host process's is closed as it comes.
    Instance *instance = object->state->net.id ? loopback_of(object) : NULL;
    KernelInetNames listening = object->state->net, accepted = {0};
    // A published port's listener: the instance's connections on its endpoint first (section 6).
    KernelInetLocalFile *local = object->state->dual_listener ? socket_local_file(object, 1) : NULL;
    if (local) dial_watch(object);
    socket_before_wait(sockets, object);
    for (;;) {
        if (local) {
            sockets->lock();
            int64_t got = local_accept(sockets, object, local, args, 1);
            if (got != -LINUX_EAGAIN) {
                kernel_listener_drained(object->instance, object->description, local->ref);
                socket_state_lock(object);
                return got;
            }
            sockets->unlock();
        }
        SocketLength size;
        handle = BAD_SOCKET;
        error = kernel_host_net.accept(listener, &address, &size, &handle);
        if (!error) {
            if (!instance || loopback_admit(KERNEL_LOOPBACK_TCP, &listening, object->family, &address,
                                             &accepted.peer, &accepted.local))
                break;
            close_socket(handle);
            handle = BAD_SOCKET;
            continue;
        }
        if (!deadline || error != -LINUX_EAGAIN) break;
        int64_t parked = socket_park(object, listener, GUEST_EVENT_IN, local ? &object->watch : NULL, GUEST_EVENT_IN,
                                     deadline, deadline, 0);
        error = parked != 1 ? (int)parked : local ? wait_listener(object, listener, local, deadline)
                                                  : wait_socket(listener, 0, deadline);
        if (error) break;
    }
    socket_after_wait(sockets, object);
    if (handle == BAD_SOCKET) return error;
    kernel_host_ready_refresh(&object->readiness);
    error = args[1] ? write_address(sockets, args[1], args[2], capacity, &address) : 0;
    if (!error) error = apply_tcp_options(object, handle);
    if (error) { close_socket(handle); return error; }
    int fd = install_socket(sockets, handle, (unsigned)args[3], object->family, LINUX_STREAM);
    if (fd >= 0) {
        SocketObject *socket = guest_fd_get(sockets->files, fd)->metadata;
        socket->state->connected_stream = 1;
        atomic_store(&socket->state->account.mark, atomic_load(&object->state->account.mark));
        atomic_store(&socket->state->bound_if, atomic_load(&object->state->bound_if));
        socket->state->linger = object->state->linger;
        atomic_store(&socket->state->receive_low_water, atomic_load(&object->state->receive_low_water));
        socket->state->tcp_initial_send = object->state->tcp_initial_send;
        socket->state->tcp_initial_receive = object->state->tcp_initial_receive;
        socket->state->sndbuf = object->state->sndbuf;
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
    return fd;
}

// A published port's listener waits for its host socket and for its endpoint (`changed` tells).
static int wait_listener(SocketObject *object, NativeSocket listener, KernelInetLocalFile *local, int64_t deadline) {
    if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_EAGAIN;
    if (!may_wait()) return -LINUX_EINTR;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN};
    kernel_wq_add(&object->watch.queue, &waiter);
    kernel_wake_arm(object->instance->wake, object->watch.point);
    uint32_t ready = 0;
    kernel_transport_poll_state(local->view, local->ref, &ready, NULL, NULL);
    if (!(ready & GUEST_EVENT_IN)) {
        KernelHostWait wait = {.resource = {.kind = GUEST_FILE_SOCKET, .handle = listener}, .events = GUEST_EVENT_IN};
        kernel_host_net.wait(&wait, 1, &blocker, deadline);
    }
    kernel_wq_remove(&object->watch.queue, &waiter);
    kernel_blocker_destroy(&blocker);
    return may_wait() ? 0 : -LINUX_EINTR;
}

static int tcp_receive_capacity(NativeSocket handle) { return kernel_host_net.receive_capacity(handle); }

static int tcp_receive_low_water(const SocketObject *socket, NativeSocket handle, int threshold) {
    if (threshold == 1) return 1;
    int capacity = tcp_receive_capacity(handle);
    if (socket->state->rcvbuf > 0) {
        int explicit_limit = socket->state->rcvbuf / 2;
        if (!capacity || explicit_limit < capacity) capacity = explicit_limit;
    } else if (capacity && threshold > capacity) {
        // A read watermark needs room in the host receive queue. Grow an unfixed buffer
        // where possible and use the capacity the host granted.
        (void)kernel_host_net.set_option(handle, LINUX_SOL_SOCKET, LINUX_SO_RCVBUF, threshold);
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

static int host_apply(NativeSocket handle, const KernelSockApply *apply) { return kernel_host_net.apply(handle, apply); }

// TCP_INFO: a Linux host's own; elsewhere what the socket knows of its state (TCP_ESTABLISHED,
// TCP_SYN_SENT, TCP_LISTEN, TCP_CLOSE), the host's segment size and Linux's initial window
// (refactor/90-known-defects.md).
static int tcp_info(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle, const uint64_t args[6]) {
    enum { LINUX_TCP_INFO_BYTES = 232, STATE = 0, CA_STATE = 1, SND_MSS = 16, RCV_MSS = 20, SND_CWND = 80 };
    uint8_t info[512] = {0};
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(info), &capacity);
    if (error) return error;
    if (kernel_host_net.tcp_info) {
        uint32_t size = capacity;
        error = kernel_host_net.tcp_info(handle, info, &size);
        return error ? error : write_output(sockets, args[3], args[4], capacity, info, size);
    }
    KernelSockaddr peer;
    info[STATE] = socket->state->listening ? 10
                : !host_name(handle, 1, socket->family, &peer) ? 1
                : socket->state->connecting ? 2 : 7;
    info[CA_STATE] = 0; // TCP_CA_Open
    int32_t mss = 0;
    if (info[STATE] == 1 && kernel_host_net.get_option(handle, LINUX_TCP, LINUX_TCP_MAXSEG, &mss)) mss = 0;
    if (info[STATE] != 1 || mss <= 0) mss = 536; // TCP_MSS_DEFAULT
    uint32_t window = 10; // TCP_INIT_CWND
    memcpy(info + SND_MSS, &mss, 4);
    memcpy(info + RCV_MSS, &mss, 4);
    memcpy(info + SND_CWND, &window, 4);
    return write_output(sockets, args[3], args[4], capacity, info,
                        capacity < LINUX_TCP_INFO_BYTES ? capacity : LINUX_TCP_INFO_BYTES);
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
        int mcast_op = apply.what == KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP ||
                       apply.what == KERNEL_SOCKOPT_APPLY_IP_DROP_MEMBERSHIP;
        int error = host_apply(handle, &apply);
        if (error && apply.strict && !(mcast_op && loopback_of(socket))) {
            socket->state->options = kept;
            *result = error;
        } else if (mcast_op) {
            uint32_t group = ipv4_group_key(apply.group);
            KernelInetOptions *opt = &socket->state->options;
            if (apply.what == KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP) {
                int has = 0;
                for (unsigned i = 0; i < opt->mcast_count; ++i)
                    if (opt->mcast_groups[i] == group) has = 1;
                if (!has && opt->mcast_count < 8) opt->mcast_groups[opt->mcast_count++] = group;
            } else {
                for (unsigned i = 0; i < opt->mcast_count; ++i) {
                    if (opt->mcast_groups[i] == group) {
                        opt->mcast_groups[i] = opt->mcast_groups[--opt->mcast_count];
                        opt->mcast_groups[opt->mcast_count] = 0;
                        break;
                    }
                }
            }
            Instance *inst = loopback_of(socket);
            if (inst && socket->state->net.id) {
                KernelLoopbackName mname = {.id = socket->state->net.id};
                mname.mcast_groups[0] = group;
                (void)loopback_call(inst,
                                    apply.what == KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP
                                        ? KERNEL_LOOPBACK_MCAST_JOIN
                                        : KERNEL_LOOPBACK_MCAST_LEAVE,
                                    &mname, NULL);
            }
        }
    }
    return 1;
}

static int socket_option(const GuestSockets *sockets, SocketObject *socket, NativeSocket handle,
                         const uint64_t args[6], int reading) {
    if (args[1] == LINUX_SOL_SOCKET && args[2] == LINUX_SO_BINDTODEVICE) {
        char name[16] = {0};
        unsigned index = atomic_load(&socket->state->bound_if);
        if (reading) {
            uint32_t capacity;
            int err = output_capacity(sockets, args[4], sizeof(name), &capacity);
            if (err) return err;
            if (index && capacity < sizeof(name)) return -LINUX_EINVAL;
            const KernelNetInterface *dev = index ? kernel_net_interface(NULL, index) : NULL;
            if (dev) strcpy(name, dev->name);
            return write_output(sockets, args[3], args[4], capacity, name, dev ? strlen(name) + 1 : 0);
        }
        if ((int32_t)args[4] < 0) return -LINUX_EINVAL;
        if (index && !kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_NET_RAW)) return -LINUX_EPERM;
        unsigned len = args[4] > 15 ? 15 : (unsigned)args[4];
        int err = len ? read_value(sockets, args[3], name, len) : 0;
        if (err) return err;
        const KernelNetInterface *dev = name[0] ? kernel_net_interface(name, 0) : NULL;
        if (name[0] && !dev) return -LINUX_ENODEV;
        atomic_store(&socket->state->bound_if, dev ? dev->index : 0);
        return 0;
    }
    if (args[1] == LINUX_SOL_SOCKET && args[2] == LINUX_SO_MARK) {
        // Keep the mark on the shared description. In particular, netd receives a socket
        // via SCM_RIGHTS and marks it on behalf of the original process.
        uint32_t value;
        if (reading) {
            uint32_t capacity;
            int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
            if (error) return error;
            value = atomic_load(&socket->state->account.mark);
            return write_output(sockets, args[3], args[4], capacity, &value, capacity);
        }
        if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
        int error = read_value(sockets, args[3], &value, sizeof(value));
        if (error) return error;
        const KernelCredentials *cred = kernel_cred_current();
        if (!kernel_cred_capable(cred, KERNEL_CAP_NET_ADMIN) && !kernel_cred_capable(cred, KERNEL_CAP_NET_RAW))
            return -LINUX_EPERM;
        atomic_store(&socket->state->account.mark, value);
        return 0;
    }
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
    if (!kept_here) {
        if (inet_option(sockets, socket, handle, args, reading, &result)) return result;
        if (args[1] == LINUX_TCP && args[2] == LINUX_TCP_INFO)
            return reading ? tcp_info(sockets, socket, handle, args) : -LINUX_ENOPROTOOPT;
    }
    int level, option;
    if (args[1] == LINUX_SOL_SOCKET) {
        level = LINUX_SOL_SOCKET;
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
            if (!udp && !socket_is_local(socket)) {
                error = kernel_host_net.set_receive_timestamp(handle, value != 0, 0);
                // Before connect the instance may supply TCP itself. A later native connection
                // still has to apply the requested option to its own provider.
                if (error == -LINUX_ENOPROTOOPT && !socket->state->connected_stream && loopback_of(socket))
                    error = 0;
            }
            // UDP selects the guest format independently of the native provider. The
            // instance receive queue already carries timestamps for loopback and DNS.
            if (!error) socket->state->receive_timestamp = value ? (uint8_t)args[2] : 0;
            return error;
        }
        case LINUX_SO_REUSEADDR: case LINUX_SO_TYPE: case LINUX_SO_ERROR: case LINUX_SO_BROADCAST:
        case LINUX_SO_SNDBUF: case LINUX_SO_RCVBUF: case LINUX_SO_KEEPALIVE: case LINUX_SO_ACCEPTCONN:
            option = (int)args[2];
            break;
        case LINUX_SO_LINGER: {
            if (reading) return guest_socket_linger_write(sockets, args, socket->state->linger);
            KernelSocketLinger requested;
            int error = guest_socket_linger_read(sockets, args, &requested);
            if (error) return error;
            KernelSocketLinger updated = kernel_socket_linger_set(socket->state->linger, requested);
            if (socket_is_tcp(socket)) {
                error = kernel_host_net.set_linger(handle, updated);
                if (error) return error;
            }
            socket->state->linger = updated;
            return 0;
        }
        case LINUX_SO_REUSEPORT: { // the host's; kept here where the host has none (Winsock)
            int v = 0;
            if (!kernel_host_net.get_option(handle, LINUX_SOL_SOCKET, LINUX_SO_REUSEPORT, &v)) {
                option = LINUX_SO_REUSEPORT;
                break;
            }
            if (!reading) {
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
        }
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
        case LINUX_SO_DOMAIN: case LINUX_SO_PROTOCOL: {
            // The two supported Internet transport types have a single effective protocol.
            int32_t protocol = inet_protocol(socket->type);
            return guest_socket_identity_option(sockets, args, reading, (int32_t)socket->family, protocol);
        }
        default: return -LINUX_ENOPROTOOPT;
        }
    } else if (args[1] == LINUX_TCP && args[2] == LINUX_TCP_MAXSEG) {
        // What was asked for (TCP_MSS_DEFAULT before), until a connection has its own: the host's.
        if (!socket_is_tcp(socket)) return -LINUX_ENOPROTOOPT;
        int32_t value;
        if (!reading) {
            if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
            int error = read_value(sockets, args[3], &value, sizeof(value));
            if (error) return error;
            if (value && (value < LINUX_TCP_MIN_MSS || value > LINUX_MAX_TCP_WINDOW)) return -LINUX_EINVAL;
            (void)kernel_host_net.set_option(handle, LINUX_TCP, LINUX_TCP_MAXSEG, value);
            socket->state->tcp_maxseg = value;
            return 0;
        }
        int32_t host = 0;
        value = socket->state->tcp_maxseg ? socket->state->tcp_maxseg : 536;
        if (socket->state->connected_stream && !kernel_host_net.get_option(handle, LINUX_TCP, LINUX_TCP_MAXSEG, &host) &&
            host > 0)
            value = host;
        uint32_t capacity;
        int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
        return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
    } else if (args[1] == LINUX_TCP && args[2] == LINUX_TCP_NOTSENT_LOWAT) {
        if (!socket_is_tcp(socket)) return -LINUX_ENOPROTOOPT;
        uint32_t value;
        if (!reading) {
            if ((int32_t)args[4] < (int32_t)sizeof(value)) return -LINUX_EINVAL;
            int error = read_value(sockets, args[3], &value, sizeof(value));
            if (error) return error;
            if (handle != BAD_SOCKET) {
                int host_error = kernel_host_net.set_option(handle, LINUX_TCP, LINUX_TCP_NOTSENT_LOWAT, (int)value);
                if (host_error && host_error != -LINUX_ENOPROTOOPT) return host_error;
            }
            socket->state->tcp_notsent_lowat = value;
            return 0;
        }
        int host_value = 0;
        if (handle != BAD_SOCKET && !kernel_host_net.get_option(handle, LINUX_TCP, LINUX_TCP_NOTSENT_LOWAT, &host_value))
            value = (uint32_t)host_value;
        else
            value = socket->state->tcp_notsent_lowat;
        uint32_t capacity;
        int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
        return error ? error : write_output(sockets, args[3], args[4], capacity, &value, capacity);
    } else if (args[1] == LINUX_TCP && (args[2] == 4 || args[2] == 5 || args[2] == 6)) {
        // TCP_KEEPIDLE / TCP_KEEPINTVL / TCP_KEEPCNT: accept as no-op for Go/Rust/Node tuning
        return reading ? -LINUX_ENOPROTOOPT : 0;
    } else if (args[1] == LINUX_IPV6 && args[2] == LINUX_IPV6_V6ONLY) {
        level = LINUX_IPV6;
        option = LINUX_IPV6_V6ONLY;
    } else return -LINUX_ENOPROTOOPT;

    int value;
    if (!reading) {
        if (args[4] < sizeof(value)) return -LINUX_EINVAL;
        int error = read_value(sockets, args[3], &value, sizeof(value));
        if (error) return error;
        if (level == LINUX_SOL_SOCKET && option == LINUX_SO_RCVBUF && socket_is_udp(socket)) {
            enum { LINUX_UDP_RCVBUF_MIN = 2304 };
            int budget = value <= LINUX_UDP_RCVBUF_MIN / 2 ? LINUX_UDP_RCVBUF_MIN
                         : value <= INT_MAX / 2 ? value * 2 : INT_MAX;
            error = kernel_host_net.set_udp_receive_buffer(handle, value, &budget);
            if (!error) socket->state->rcvbuf = budget;
            return error;
        }
        error = kernel_host_net.set_option(handle, level, option, value);
        if (error) return error;
        // A TCP socket's are the instance's Linux's (the loopback's endpoint takes them over).
        if (args[1] == LINUX_SOL_SOCKET && args[2] == 7)
            socket->state->sndbuf = socket_is_tcp(socket) ? (int)kernel_inet_buffer_size(value, 0, 1) : value * 2;
        if (args[1] == LINUX_SOL_SOCKET && args[2] == 8)
            socket->state->rcvbuf = socket_is_tcp(socket)  ? (int)kernel_inet_buffer_size(value, 0, 0)
                                    : value <= 0           ? 0
                                    : value <= INT_MAX / 2 ? value * 2
                                                           : INT_MAX;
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
    if (socket_is_udp(socket) && level == LINUX_SOL_SOCKET && (option == LINUX_SO_SNDBUF || option == LINUX_SO_RCVBUF)) {
        value = KERNEL_INET_BUFFER_MAX;
        return write_output(sockets, args[3], args[4], capacity, &value, capacity);
    }
    if (socket_is_tcp(socket) && level == LINUX_SOL_SOCKET && (option == LINUX_SO_SNDBUF || option == LINUX_SO_RCVBUF)) {
        value = option == LINUX_SO_SNDBUF ? socket->state->tcp_initial_send : socket->state->tcp_initial_receive;
        return write_output(sockets, args[3], args[4], capacity, &value, capacity);
    }
    if ((error = kernel_host_net.get_option(handle, level, option, &value))) return error;
    // The native provider may return the option's bitmask instead of 0 or 1.
    if (level == LINUX_SOL_SOCKET && option == LINUX_SO_KEEPALIVE) value = value != 0;
    // Linux reports twice the buffer size asked for (the bookkeeping it adds).
    if (level == LINUX_SOL_SOCKET && (option == LINUX_SO_SNDBUF || option == LINUX_SO_RCVBUF))
        value = value <= INT_MAX / 2 ? value * 2 : INT_MAX;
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
                                NativeSocket handle, KernelSocketCall op, const uint64_t args[6]) {
    SocketObject *object = resource.metadata;
    KernelSockaddr address = {0};
    SocketLength size = sizeof(address);
    uint32_t capacity;
    int error;
    switch (op) {
    case KSOCK_BIND: case KSOCK_CONNECT: {
        Instance *instance = loopback_of(object);
        uint16_t family = 0;
        if ((instance || socket_is_udp(object)) && op == KSOCK_CONNECT && args[2] >= sizeof(family) &&
            !read_value(sockets, args[1], &family, sizeof(family)) && family == 0)
            return loopback_disconnect(object);
        error = read_address(sockets, args[1], (uint32_t)args[2], &address, &size);
        if (!error && op == KSOCK_CONNECT) error = udp6_mapped_peer(object, &address, &size, LINUX_EAFNOSUPPORT);
        if (error) return error;
        error = socket_policy(op == KSOCK_BIND ? KERNEL_POLICY_SOCKET_BIND : KERNEL_POLICY_SOCKET_CONNECT,
                               NULL, policy_transport(object));
        if (error) return error;
        if (op == KSOCK_CONNECT && socket_is_tcp(object)) {
            error = tcp_connect_retry(object);
            if (error != CONNECT_DIRECTLY) return error;
        }
        if (instance && op == KSOCK_BIND) return loopback_bind_guest(object, instance, &address);
        if (instance) {
            error = loopback_connect(sockets, resource, instance, &address);
            if (error != LOOPBACK_OUTSIDE) return error;
        }
        if (op == KSOCK_CONNECT) {
            if (socket_is_tcp(object)) return connect_guest(sockets, resource, &address, size);
            if (!socket_is_udp(object)) return connect_guest(sockets, resource, &address, size);
            KernelNetSockaddr peer;
            if (sockaddr_of(&address, &peer) == object->family && !peer.port) {
                KernelNetClass kind = kernel_net_classify(&peer.address);
                if (kind == KERNEL_NET_ANY || kind == KERNEL_NET_LOOPBACK)
                    return udp_connect_zero_port(object, &address);
            }
            error = connect_guest(sockets, resource, &address, size);
            if (!error && instance) object->state->net.peer = peer;
            if (!error && udp_zero_peer(object) && !object->state->routed_peer.direct)
                object->state->routed_peer = (KernelSocketPeer){0};
            return error;
        }
        return kernel_host_net.bind(handle, &address, size);
    }
    case KSOCK_LISTEN: {
        if (object->state->connected_stream || object->state->connecting) return -LINUX_EINVAL;
        KernelPolicyTransport transport = policy_transport(object);
        if (transport != KERNEL_POLICY_SOCKET_OTHER) {
            error = socket_policy(KERNEL_POLICY_SOCKET_RECEIVE, NULL, transport);
            if (error) return error;
        }
        Instance *instance = loopback_of(object);
        if (instance && (error = loopback_listen(object, instance, (int)(uint32_t)args[1]))) return error;
        if (atomic_load(&object->state->lo) && !object->state->dual_listener) {
            object->state->listening = 1;
            return 0;
        }
        if ((error = kernel_host_net.listen(handle, (int)(uint32_t)args[1]))) return error;
        object->state->listening = 1;
        kernel_host_ready_refresh(&object->readiness);
        return 0;
    }
    case KSOCK_ACCEPT4: return accept_guest(sockets, resource, args);
    case KSOCK_GETSOCKNAME: case KSOCK_GETPEERNAME: {
        uint32_t limit = LINUX_INET6_BYTES;
        error = output_capacity(sockets, args[2], limit, &capacity);
        if (error) return error;
        const SocketEgress *egress = object->egress;
        if (op == KSOCK_GETPEERNAME) {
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
                return write_address(sockets, args[1], args[2], capacity, &address);
        }
        if (egress && egress->replies != BAD_SOCKET) { // answered by the stream answer path: no host port
            KernelNetSockaddr name = {.address = object->family == LINUX_AF_INET ? kernel_net_guest_address()
                                                                                 : wildcard(LINUX_AF_INET6)};
            return write_endpoint(sockets, object, args[1], args[2], capacity, &name);
        }
        if (loopback_of(object)) {
            KernelNetSockaddr name;
            error = loopback_name(object, op == KSOCK_GETPEERNAME, &name);
            return error ? error : write_endpoint(sockets, object, args[1], args[2], capacity, &name);
        }
        if (op == KSOCK_GETSOCKNAME && socket_is_udp(object)) {
            error = host_name(handle, 0, object->family, &address);
            if (error) return error;
            KernelNetSockaddr local;
            if (udp_zero_peer(object) && sockaddr_of(&address, &local)) {
                udp_zero_peer_local(object, &local);
                return write_endpoint(sockets, object, args[1], args[2], capacity, &local);
            }
            return write_address(sockets, args[1], args[2], capacity, &address);
        }
        error = host_name(handle, op == KSOCK_GETPEERNAME, object->family, &address);
        return error ? error : write_address(sockets, args[1], args[2], capacity, &address);
    }
    case KSOCK_SHUTDOWN:
        if (args[1] > 2) return -22;
        if (socket_is_udp(object)) return udp_shutdown(object, (unsigned)args[1]);
        return kernel_host_net.shutdown(handle, (int)args[1]);
    case KSOCK_SETSOCKOPT: case KSOCK_GETSOCKOPT:
        if (loopback_of(object) && loopback_option(sockets, object, args, op == KSOCK_GETSOCKOPT, &error)) return error;
        return socket_option(sockets, object, handle, args, op == KSOCK_GETSOCKOPT);
    case KSOCK_SENDMSG: case KSOCK_RECVMSG:
        if (object->type != LINUX_DGRAM &&
            (object->type != LINUX_STREAM || (object->family != LINUX_AF_INET && object->family != LINUX_AF_INET6)))
            return -LINUX_EOPNOTSUPP;
        return inet_socket_message(sockets, object, args, op == KSOCK_SENDMSG, NULL);
    case KSOCK_SENDTO: case KSOCK_RECVFROM: {
        int writing = op == KSOCK_SENDTO;
        if (object->type == LINUX_DGRAM) return datagram(sockets, object, args, writing ? PACKET_SEND : PACKET_RECV);
        uint64_t flags = args[3];
        // Out-of-band data goes out as the host's, whose receiver's owner gets SIGURG (core/fd/fasync.h),
        // and comes in as the host's too (transfer).
        unsigned allowed = LINUX_MSG_DONTWAIT | LINUX_MSG_OOB |
                           (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK | LINUX_MSG_WAITALL);
        int stream_read = !writing && socket_is_tcp(object);
        if (stream_read) allowed |= LINUX_MSG_TRUNC | LINUX_MSG_CTRUNC;
        // An internet socket's error queue (IP_RECVERR) is never filled here: reading it finds it
        // empty, which Linux answers with EAGAIN without waiting.
        if (!writing && (flags & LINUX_MSG_ERRQUEUE)) return -LINUX_EAGAIN;
        if (flags & ~((uint64_t)allowed)) return -95;
        if (writing && args[4]) {
            uint32_t length = (uint32_t)args[5];
            if (length > sizeof(KernelSockaddr)) return -22;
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
                                KernelSocketCall op, const uint64_t args[6], SocketMessageInfo *info) {
    const KernelFileOps *ops = resource.ops;
    int flags = guest_resource_open_flags(&resource);
    if (flags >= 0 && (flags & KOPEN_PATH)) return -LINUX_EBADF;
    // A socket call on any other file (a device, a pipe, an eventfd) is ENOTSOCK, as Linux's
    // sockfd_lookup answers; a socket without the operation is EOPNOTSUPP below.
    if (!guest_socket_kernel(resource)) return -LINUX_ENOTSOCK;
    if ((op == KSOCK_GETSOCKOPT || op == KSOCK_SETSOCKOPT) && args[1] == LINUX_SOL_SOCKET &&
        (args[2] == LINUX_SO_DOMAIN || args[2] == LINUX_SO_PROTOCOL)) {
        int protocol = kernel_netlink_protocol(&resource);
        return protocol < 0 ? protocol :
               guest_socket_identity_option(sockets, args, op == KSOCK_GETSOCKOPT, LINUX_AF_NETLINK, protocol);
    }
    switch (op) {
    case KSOCK_CONNECT: case KSOCK_BIND: {
        int bind = op == KSOCK_BIND;
        if (bind ? !ops->bind : !ops->connect) return -LINUX_EOPNOTSUPP;
        unsigned char buf[128];
        uint32_t len = (uint32_t)args[2];
        if (len > sizeof(buf)) return -LINUX_EINVAL;
        int err = read_value(sockets, args[1], buf, len);
        if (!err) err = guest_socket_policy_address(bind, NULL);
        return err ? err : (bind ? ops->bind : ops->connect)(resource.metadata, buf, len);
    }
    case KSOCK_GETSOCKNAME: {
        if (!ops->getsockname) return -LINUX_EOPNOTSUPP;
        uint32_t cap = 0;
        int err = output_capacity(sockets, args[2], 128, &cap);
        if (err) return err;
        unsigned char buf[128];
        uint32_t out_len = cap;
        err = ops->getsockname(resource.metadata, buf, &out_len);
        return err ? err : write_output(sockets, args[1], args[2], cap, buf, out_len);
    }
    case KSOCK_SENDTO: {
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
            if (!err) err = guest_socket_policy_address(0, NULL);
            if (err) return err;
        }
        // The payload where it lies on the host in one piece, else gathered first.
        const void *payload = guest_memory_span(sockets->memory, args[1], len);
        void *gathered = NULL;
        if (!payload) {
            if (!(gathered = malloc(len))) return -LINUX_ENOMEM;
            guest_memory_read(sockets->memory, args[1], gathered, len);
            payload = gathered;
        }
        int64_t sent = ops->sendto(resource.metadata, payload, len, (uint32_t)args[3], args[4] ? addr : NULL, alen);
        free(gathered);
        return sent;
    }
    case KSOCK_RECVFROM: {
        if (!ops->recvfrom) return -LINUX_EOPNOTSUPP;
        int error = guest_socket_policy_inbound();
        if (error) return error;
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
        // Into guest memory where it lies on the host in one piece, else received apart and scattered.
        void *into = guest_memory_span(sockets->memory, args[1], len), *apart = NULL;
        if (!into && !(into = apart = malloc(len ? len : 1))) return -LINUX_ENOMEM;
        int64_t n = ops->recvfrom(resource.metadata, into, len, (uint32_t)args[3], args[4] ? addr : NULL,
                                  args[4] ? &out_alen : NULL);
        if (apart && n > 0) guest_memory_write(sockets->memory, args[1], apart, (size_t)n);
        free(apart);
        if (n >= 0 && args[4]) {
            int err = write_output(sockets, args[4], args[5], cap, addr, out_alen);
            if (err) return err;
        }
        return n;
    }
    case KSOCK_SENDMSG:
    case KSOCK_RECVMSG: {
        int writing = (op == KSOCK_SENDMSG);
        if (writing ? !ops->sendto : !ops->recvfrom) return -LINUX_EOPNOTSUPP;
        if (!writing) {
            int error = guest_socket_policy_inbound();
            if (error) return error;
        }
        GuestSocketMessage msg;
        int err = read_value(sockets, args[1], &msg, sizeof(msg));
        if (err) return err;
        if (!writing && (!writable(sockets, args[1], sizeof(msg)) ||
                         guest_socket_message_ready(sockets->memory, &msg)))
            return -LINUX_EFAULT;
        if (msg.vector_count > 64) return -LINUX_EINVAL;
        GuestIOVec vecs[64];
        if (msg.vector_count) {
            size_t vector_bytes = (size_t)msg.vector_count * sizeof(*vecs);
            assert(vector_bytes); // bounded above: no vector is lost to an overflow
            err = read_value(sockets, msg.vectors, vecs, vector_bytes);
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
        // CMSG_LEN(ucred) is enough for the complete record. The last 4 bytes are optional padding.
        size_t cred_size = msg.control_length < sizeof(credentials) ? (size_t)msg.control_length : sizeof(credentials);
        bool copy_credentials = kernel_credentials && cred_size >= 28;
        if (copy_credentials && !writable(sockets, msg.control, cred_size)) return -LINUX_EFAULT;
        unsigned char addr[128];
        if (writing && msg.name) {
            if (msg.name_length > sizeof(addr)) return -LINUX_EINVAL;
            err = read_value(sockets, msg.name, addr, msg.name_length);
            if (!err) err = guest_socket_policy_address(0, NULL);
            if (err) return err;
        }
        void *direct = (msg.vector_count == 1 && total)
                           ? guest_memory_span(sockets->memory, vecs[0].base.value, total)
                           : NULL;
        unsigned char stack_tmp[4096];
        unsigned char *heap_tmp = (!direct && total > sizeof(stack_tmp)) ? kernel_call_alloc(total) : NULL;
        if (!direct && total > sizeof(stack_tmp) && !heap_tmp) return -LINUX_ENOMEM;
        unsigned char *tmp = direct ? (unsigned char *)direct : (heap_tmp ? heap_tmp : stack_tmp);
        if (writing) {
            if (!direct) {
                size_t off = 0;
                for (size_t i = 0; i < msg.vector_count; ++i) {
                    if (vecs[i].length) guest_memory_read(sockets->memory, vecs[i].base.value, tmp + off, (size_t)vecs[i].length);
                    off += (size_t)vecs[i].length;
                }
            }
            int64_t r = ops->sendto(resource.metadata, tmp, total, (uint32_t)args[2],
                                    msg.name ? addr : NULL, msg.name ? msg.name_length : 0);
            if (heap_tmp) kernel_call_free(heap_tmp);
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
            if (!direct) {
                size_t got = (size_t)n < total ? (size_t)n : total;
                size_t off = 0;
                for (size_t i = 0; i < msg.vector_count && off < got; ++i) {
                    size_t chunk = (size_t)vecs[i].length;
                    if (chunk > got - off) chunk = got - off;
                    if (chunk) guest_memory_write(sockets->memory, vecs[i].base.value, tmp + off, chunk);
                    off += chunk;
                }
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
                guest_memory_write(sockets->memory, msg.control, credentials, cred_size);
                control_size = cred_size;
            } else if (kernel_credentials) out_flags |= 8u; // MSG_CTRUNC
            guest_memory_write(sockets->memory, args[1] + offsetof(GuestSocketMessage, control_length), &control_size, 8);
            guest_memory_write(sockets->memory, args[1] + offsetof(GuestSocketMessage, flags), &out_flags, 4);
        }
        if (heap_tmp) kernel_call_free(heap_tmp);
        return n;
    }
    case KSOCK_SHUTDOWN:
        return ops->shutdown ? ops->shutdown(resource.metadata, (int)args[1]) : -LINUX_EOPNOTSUPP;
    case KSOCK_SETSOCKOPT:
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
    case KSOCK_GETSOCKOPT: {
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

static void release_parked_file(void *file) { guest_file_release(file); }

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

static int socket_batch_entry(const GuestSockets *sockets, const GuestFdResource *resource, KernelSocketCall op,
                              const uint64_t args[6], uint32_t index, uint32_t flags, SocketMessageInfo *info) {
    uint64_t address, length_address;
    if (__builtin_add_overflow(args[1], index * (uint64_t)sizeof(GuestSocketBatchEntry), &address) ||
        __builtin_add_overflow(address, offsetof(GuestSocketBatchEntry, length), &length_address))
        return -LINUX_EFAULT;

    const uint64_t entry_args[6] = {args[0], address, flags};
    const KernelFileOps *ops = resource->ops;
    int64_t result;
    SocketObject *object = guest_socket_resource(*resource) ? resource->metadata : NULL;
    KernelInetLocalFile *local = object && socket_is_local(object) ? socket_local_file(object, 0) : NULL;
    if (local && op == KSOCK_RECVMSG) {
        KernelInetLocalWait how = local_wait(object, 0, flags);
        result = kernel_inet_local_file_recvmsg(local, sockets, address, flags, &how, object->state->receive_inq,
                                                object->state->receive_timestamp);
        if (result >= 0 && (flags & LINUX_MSG_OOB)) info->received_flags |= LINUX_MSG_OOB;
    } else if (local) {
        KernelInetLocalWait how = local_wait(object, 1, flags);
        result = kernel_inet_local_file_sendmsg(local, sockets, address, flags, &how, &info->short_send);
    }
    else if (guest_socket_resource(*resource))
        result = inet_socket_message(sockets, resource->metadata, entry_args, op == KSOCK_SENDMSG, info);
    else if (op == KSOCK_RECVMSG)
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

// A batch parks where one of its messages waits (an AF_UNIX socket's, core/net/unix_socket.c):
// the messages before it are done for good, and the run again goes on with the one that waited
// (kernel_park_parts), as Linux's batch goes on from the message its wait was in. A message that
// begins after another ended is a part of its own (kernel_park_part): its waits are a first run's.
static uint32_t batch_resumed(int64_t *started) {
    KernelTask *task = kernel_current;
    if (task && kernel_park_may(task)) return kernel_park_parts(task, started);
    if (started) *started = kernel_clock_monotonic_ns();
    return 0;
}

static void batch_next(uint32_t index, uint32_t first) {
    KernelTask *task = kernel_current;
    if (index > first && task && kernel_park_may(task)) kernel_park_part(task, index);
}

static int64_t send_socket_batch(const GuestSockets *sockets, const GuestFdResource *resource, const uint64_t args[6]) {
    int error = socket_batch_check(resource, 1);
    if (error) return error;
    uint32_t count = (uint32_t)args[2];
    if (count > GUEST_SOCKET_IOV_MAX) count = GUEST_SOCKET_IOV_MAX;
    uint32_t first = batch_resumed(NULL), sent = first;
    while (sent < count) {
        SocketMessageInfo info = {0};
        batch_next(sent, first);
        error = socket_batch_entry(sockets, resource, KSOCK_SENDMSG, args, sent, (uint32_t)args[3], &info);
        if (error) break;
        ++sent;
        if (info.short_send) break;
    }
    if (error == KERNEL_PARK) return KERNEL_PARK;
    return sent ? (int64_t)sent : error;
}

static int64_t receive_socket_batch(const GuestSockets *sockets, const GuestFdResource *resource,
                                    const uint64_t args[6], KernelTimespec timeout) {
    int result = socket_batch_check(resource, 0);
    if (result) return result;
    const KernelFileOps *ops = resource->ops;
    uint32_t flags = (uint32_t)args[3];
    int64_t started;
    uint32_t first = batch_resumed(&started), received = first;
    if (!first && !(flags & LINUX_MSG_ERRQUEUE)) {
        int pending = ops->socket_error(resource->metadata, 0);
        if (pending) return pending > 0 ? -pending : pending;
    }

    uint32_t capacity = (uint32_t)args[2];
    KernelTimespec remaining = timeout;
    while (received < capacity) {
        SocketMessageInfo info = {0};
        if (received && (flags & LINUX_MSG_WAITFORONE)) flags |= LINUX_MSG_DONTWAIT;
        batch_next(received, first);
        result = socket_batch_entry(sockets, resource, KSOCK_RECVMSG, args, received,
                                    flags & ~(uint32_t)LINUX_MSG_WAITFORONE, &info);
        if (result) break;
        ++received;
        // Linux checks the deadline between messages, after counting a successful receive.
        if (args[4]) {
            remaining = batch_time_left(timeout, started);
            if (!remaining.sec && !remaining.nsec) break;
        }
        if (info.received_flags & LINUX_MSG_OOB) break;
    }
    if (result == KERNEL_PARK) return KERNEL_PARK;
    if (!received) return result;
    if (result < 0 && result != -LINUX_EAGAIN) ops->socket_error(resource->metadata, (int)-result);
    if (args[4] && guest_copy_out(sockets->memory, args[4], &remaining, sizeof(remaining))) return -LINUX_EFAULT;
    return received;
}

// What Linux's __sock_create checks before any family sees the call: the family is one Linux
// numbers (< NPROTO), the type's flags are SOCK_NONBLOCK and SOCK_CLOEXEC alone, and its kind is
// below SOCK_MAX.
static int socket_create_valid(uint64_t family, uint64_t type) {
    if (family >= 46u) return -LINUX_EAFNOSUPPORT; // NPROTO
    if ((uint32_t)type & ~(0xfu | GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -LINUX_EINVAL;
    if (((uint32_t)type & 0xfu) >= 11u) return -LINUX_EINVAL; // SOCK_MAX
    return 0;
}

int64_t guest_socket_operation(const GuestSockets *sockets, KernelSocketCall op, const uint64_t args[6]) {
    if (op == KSOCK_SOCKET || op == KSOCK_SOCKETPAIR) {
        int invalid = socket_create_valid(args[0], args[1]);
        if (invalid) return invalid;
    }
    KernelUnix *local = (op == KSOCK_SOCKET || op == KSOCK_SOCKETPAIR) && args[0] == LINUX_AF_UNIX ? unix_sockets() : NULL;
    if (op == KSOCK_SOCKET)
        return local ? kernel_unix_socket(sockets, local, (uint32_t)args[1], (uint32_t)args[2])
                     : make_socket(sockets, args[0], args[1], args[2]);
    if (op == KSOCK_SOCKETPAIR) return local ? kernel_unix_socketpair(sockets, local, args) : -LINUX_EAFNOSUPPORT;
    KernelTimespec timeout = {0};
    if ((op == KSOCK_RECVMMSG || op == KSOCK_SENDMMSG) && ((uint32_t)args[3] & UINT32_C(0x80000000)))
        return -LINUX_EINVAL; // MSG_CMSG_COMPAT
    if (op == KSOCK_RECVMMSG) {
        if (args[4]) {
            int error = read_value(sockets, args[4], &timeout, sizeof(timeout));
            if (error) return error;
            if (timeout.sec < 0 || timeout.nsec < 0 || timeout.nsec >= INT64_C(1000000000)) return -LINUX_EINVAL;
        }
    }
    // Under KSYS_LOCK_FILE for the calls that move data or look at the socket (core/syscall_table.c):
    // a socket that is not KernelFileOps.concurrent sends the call back to run holding the
    // process's tables alone.
    GuestFileDescription *file;
    int64_t result = guest_fd_use(sockets->files, (int)(uint32_t)args[0], &file);
    int64_t answered;
    if (result) return result;
    GuestFdResource resource = *guest_file_resource(file);
    if ((op == KSOCK_GETSOCKOPT || op == KSOCK_SETSOCKOPT) &&
        (guest_socket_resource(resource) || guest_socket_kernel(resource))) {
        result = socket_policy(op == KSOCK_GETSOCKOPT ? KERNEL_POLICY_SOCKET_GETOPT : KERNEL_POLICY_SOCKET_SETOPT, NULL, KERNEL_POLICY_SOCKET_OTHER);
        if (result) {
            guest_file_release(file);
            return result;
        }
    }
    if (op == KSOCK_RECVMMSG) result = receive_socket_batch(sockets, &resource, args, timeout);
    else if (op == KSOCK_SENDMMSG) result = send_socket_batch(sockets, &resource, args);
    else if (guest_socket_resource(resource) && socket_is_local(resource.metadata) &&
             (answered = local_operation(sockets, resource.metadata, op, args)) != LOCAL_PASS) {
        result = answered; // a socket on the instance's transport took the call
    } else if (guest_socket_resource(resource)) {
        SocketObject *socket = resource.metadata;
        int data = op == KSOCK_SENDTO || op == KSOCK_RECVFROM || op == KSOCK_SENDMSG || op == KSOCK_RECVMSG;
        if (!data) socket_state_lock(socket);
        int set_socket_option = op == KSOCK_SETSOCKOPT && args[1] == LINUX_SOL_SOCKET;
        NativeSocket handle = socket->handle;
        result = data ? 0 : tcp_sync_transport(socket);
        if (!result) result = socket_operation(sockets, resource, handle, op, args);
        if (socket_is_udp(socket) &&
            (op == KSOCK_CONNECT || (!result && set_socket_option && args[2] == 8)))
            udp_update_ingress(socket);
        // The options its endpoint keeps too, when the socket has one.
        if (!result && op == KSOCK_SETSOCKOPT && socket_is_local(socket)) local_mirror(socket);
        if (!data) socket_state_unlock(socket);
    }
    else if (resource.kind != GUEST_FILE_KERNEL) result = -88;
    else if (resource.ops && resource.ops->socket_call) // the file takes the call whole
        result = resource.ops->socket_call(resource.metadata, sockets, op, args);
    else result = kernel_socket_op(sockets, resource, op, args, NULL);
    // A call that parks on the socket's queue (an AF_UNIX one's) keeps its open file until it runs
    // again, whatever a close beside it does (core/event/park.h), as read and write do.
    if (result == KERNEL_PARK) {
        int error = kernel_park_keep(kernel_current, guest_file_retain(file), release_parked_file, NULL);
        if (error) result = error;
    }
    guest_file_release(file);
    return result;
}

int64_t guest_socket_dns_exchange(const GuestSockets *sockets, const uint8_t nameserver_ipv4[4],
                                  const uint8_t *query, size_t query_len,
                                  uint8_t *reply, size_t reply_cap) {
    if (!nameserver_ipv4 || !query || !query_len || !reply || reply_cap < 12) return -LINUX_EINVAL;
    KernelNetEndpoint dest = {
        .family = KERNEL_NET_INET,
        .port = 53,
    };
    memcpy(dest.address, nameserver_ipv4, 4);
    const KernelEgress *handler = egress_handler();
    if (handler && handler->dns_query) {
        KernelEgressDns dns = {
            .server = dest,
            .transport = KERNEL_EGRESS_DATAGRAM,
            .answer = reply,
            .capacity = reply_cap,
            .now = kernel_clock_monotonic_ns(),
        };
        int verdict = handler->dns_query(handler, query, query_len, &dns);
        if (verdict < 0) return verdict;
        if (verdict == KERNEL_EGRESS_DNS_ANSWER) return (int64_t)dns.size;
        if (verdict == KERNEL_EGRESS_DNS_DROP || dns.route.action == KERNEL_EGRESS_REFUSE)
            return dns.route.error ? dns.route.error : -LINUX_EACCES;
        if (dns.server.family == KERNEL_NET_INET) dest = dns.server;
    } else if (handler && handler->route) {
        KernelEgressRoute route = {0};
        handler->route(handler, KERNEL_EGRESS_DATAGRAM, &dest, &route);
        if (route.action == KERNEL_EGRESS_REFUSE) return route.error ? route.error : -LINUX_EACCES;
    }
    NativeSocket handle = 0;
    int err = kernel_host_net.open(LINUX_AF_INET, LINUX_DGRAM, &handle);
    if (err) return err;
    KernelSockaddr peer = {0};
    peer.in.family = LINUX_AF_INET;
    peer.in.port[0] = (uint8_t)(dest.port >> 8);
    peer.in.port[1] = (uint8_t)(dest.port & 0xff);
    memcpy(peer.in.address, dest.address, 4);
    if (sockets && sockets->unlock) sockets->unlock();
    int64_t sent = kernel_host_net.send(handle, query, query_len, 0, &peer, 16);
    int64_t got = sent < 0 ? sent : -LINUX_ETIMEDOUT;
    if (sent >= 0) {
        int64_t deadline = kernel_clock_monotonic_ns() + 2500000000LL;
        for (;;) {
            int64_t ready = kernel_host_net.poll(handle, GUEST_EVENT_IN | GUEST_EVENT_ERR);
            if (ready > 0 && (ready & (GUEST_EVENT_IN | GUEST_EVENT_ERR))) {
                got = kernel_host_net.receive(handle, reply, reply_cap, 0, NULL, NULL, NULL);
                if (got != -LINUX_EAGAIN) break;
            }
            if (kernel_clock_monotonic_ns() >= deadline) { got = -LINUX_ETIMEDOUT; break; }
            host_sleep(handle, GUEST_EVENT_IN | GUEST_EVENT_ERR, deadline);
        }
    }
    kernel_host_net.close(handle);
    if (sockets && sockets->lock) sockets->lock();
    return got;
}
