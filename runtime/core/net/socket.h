#ifndef ELF_RUNTIME_SOCKET_H
#define ELF_RUNTIME_SOCKET_H

#include "core/guest.h"
#include "core/net/socket_options.h"
#include "core/task/clock.h"

enum { GUEST_UNIX_PATH = 108, GUEST_SOCKET_IOV_MAX = 1024 };
enum {
    LINUX_SO_LINGER = 13,
    LINUX_SO_RCVLOWAT = 18, LINUX_SO_SNDLOWAT = 19,
    LINUX_SO_RCVTIMEO_OLD = 20, LINUX_SO_SNDTIMEO_OLD = 21,
    LINUX_SO_BINDTODEVICE = 25, LINUX_SO_MARK = 36, LINUX_SO_PROTOCOL = 38, LINUX_SO_DOMAIN = 39,
    LINUX_SO_RCVTIMEO_NEW = 66, LINUX_SO_SNDTIMEO_NEW = 67,
};

typedef struct {
    uint64_t name;
    uint32_t name_length, padding;
    uint64_t vectors, vector_count, control, control_length;
    uint32_t flags, end_padding;
} GuestSocketMessage;

_Static_assert(sizeof(GuestSocketMessage) == 56, "Linux socket message ABI");

struct KernelPath;

typedef struct GuestSockets {
    GuestMemory *memory;
    GuestFdTable *files;
    // The process's mount table, where AF_UNIX path names are (core/net/unix_socket.c); NULL
    // leaves them unsupported (ENOENT).
    struct KernelFiles *kernel_files;
    // Called with the guest memory and FD tables held. Blocking operations lease
    // the open socket and stage data before dropping these locks. Required: every send and
    // receive drops them around the host's call, a blocking one or not.
    void (*unlock)(void);
    void (*lock)(void);
} GuestSockets;

typedef struct {
    KernelTimespec value;
    unsigned option;
} SocketReceiveTimestamp;

// Loads what is still to be loaded of the memory a receive of `message` writes beside its data (the
// sender's name, the control messages): 0 or -EFAULT. Before the receive takes anything
// (guest_memory_vectors_ready).
int guest_socket_message_ready(const GuestMemory *memory, const GuestSocketMessage *message);
void guest_socket_receive_control(const GuestSockets *sockets, GuestSocketMessage *message, uint32_t output_flags,
                                  SocketReceiveTimestamp timestamp, int32_t inq);

// A NULL path denotes an endpoint with no filesystem name.
int guest_socket_policy_address(int bind, const struct KernelPath *path);
int guest_socket_policy_inbound(void);

// Linux SOL_SOCKET queries for the open socket's domain and protocol.
int guest_socket_identity_option(const GuestSockets *sockets, const uint64_t args[6], int reading,
                                 int32_t family, int32_t protocol);
int guest_socket_linger_read(const GuestSockets *sockets, const uint64_t args[6], KernelSocketLinger *linger);
int guest_socket_linger_write(const GuestSockets *sockets, const uint64_t args[6], KernelSocketLinger linger);
int guest_socket_close_fd(GuestFdTable *table, int fd);

// Both Linux timeval layouts consist of two signed 64-bit fields on our guest ABIs.
// Internally a negative second means one attempt, and a zero timeval means an unbounded wait.
int guest_socket_timeout_read(const GuestSockets *sockets, const uint64_t args[6], KernelTimeval *timeout);
int guest_socket_timeout_write(const GuestSockets *sockets, const uint64_t args[6], KernelTimeval timeout);
// Computes one monotonic deadline and sets the syscall's restart policy for a finite wait.
// Returns 0 for one attempt and -1 for an unbounded wait.
int64_t guest_socket_timeout_deadline(KernelTimeval timeout);

static inline int32_t guest_socket_receive_low_water(int32_t value) {
    if (value < 0) return INT32_MAX;
    return value ? value : 1;
}

int guest_socket_resource(GuestFdResource resource);
struct KernelSocketDiag;
// sock_diag's view of an internet socket of the calling process (core/net/socket_state.h): 0 or -ENOENT.
int guest_socket_diag(GuestFdResource resource, struct KernelSocketDiag *out);
int guest_socket_account_tag(GuestFdResource resource, int remove, uint32_t uid, uint32_t tag);
// Whether a socket moves its bytes on the instance's transport (a TCP socket on its loopback,
// refactor/38-loopback.md), with *ref its endpoint: what an epoll watches it by.
int guest_socket_local_endpoint(const GuestFdResource *resource, uint32_t *ref);
// Whether a kernel file (GUEST_FILE_KERNEL) is a socket: a netlink socket, an end of a socketpair
// that core keeps, a socket a snapshot restored closed. Its stat says S_IFSOCK.
int guest_socket_kernel(GuestFdResource resource);
uintptr_t guest_socket_handle(GuestFdResource resource);
int64_t guest_socket_export_native(GuestFdResource resource);
int guest_socket_import(const GuestSockets *sockets, uintptr_t handle, unsigned flags);
int guest_socket_wrap_native(const GuestSockets *sockets, uintptr_t handle, unsigned flags, GuestFdResource *out);
struct Instance;
struct SnapshotReader;
// KERNEL_SNAPSHOT_FILE_INET: a TCP socket whose connection, if any, is the instance's own.
extern const struct KernelSnapshotFileKind kernel_inet_snapshot_kind;
// Same-build process handoff. The host transfers the native socket separately.
int guest_socket_handoff_put(const GuestFdResource *resource, struct SnapshotWriter *out, uintptr_t *handle);
// Publish the description before fork copies the native socket wrapper.
int guest_socket_prepare_native_fork(GuestFdResource resource);
int guest_socket_handoff_get(const GuestSockets *sockets, struct Instance *instance, uintptr_t handle,
                             struct SnapshotReader *in, GuestFdResource *out);
// AF_UNIX transport. Export is called while the sender holds its local file. Install is
// called under the receiver's FD lock and while the receive operation holds its receipt.
// Native-handle SCM_RIGHTS also carries an instance description. Adoption consumes the handle.
int guest_socket_right_adopt(const GuestSockets *sockets, struct Instance *instance, KernelObjectId description,
                              uintptr_t handle, GuestFdResource *out);
int guest_socket_right_export(const GuestFdResource *resource, KernelObjectId *description);
int guest_socket_right_install(const GuestSockets *sockets, struct Instance *instance, KernelObjectId description,
                               unsigned fd_flags);
int guest_socket_fcntl(GuestFdResource resource, unsigned command, uint64_t value);
// Readiness (GUEST_EVENT_*) of a socket for `events`. A connection the instance's egress handler
// sends through a proxy (core/net/egress.h) moves its handshake along here, and is not ready
// until the proxy has answered.
uint32_t guest_socket_poll(GuestFdResource resource, uint32_t events);
// Returns 1 if `resource` is a connected stream socket, 0 if unconnected/connecting/refused.
int guest_socket_is_connected(GuestFdResource resource);
// The host events (GUEST_EVENT_*) a wait for `requested` sleeps on with the socket's host handle:
// `requested`, or while a proxy handshake goes on, what the handshake waits for.
// With a recheck flag, guest-only thresholds can defer native read interest to a timed resample.
uint32_t guest_socket_wait_events(GuestFdResource resource, uint32_t requested, int *recheck);
// The host's sockets behind these are core/net/host_net.h's.
int64_t guest_socket_rw(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                        size_t size, int writing);
int64_t guest_socket_writev(const GuestSockets *sockets, GuestFdResource resource,
                            const GuestIOVec *vectors, size_t count);
int64_t guest_socket_readv(const GuestSockets *sockets, GuestFdResource resource,
                           const GuestIOVec *vectors, size_t count);
// The socket calls, by what guest_socket_operation does; Linux's arguments.
typedef enum {
    KSOCK_SOCKET, KSOCK_BIND, KSOCK_LISTEN, KSOCK_CONNECT, KSOCK_ACCEPT4, KSOCK_GETSOCKNAME,
    KSOCK_GETPEERNAME, KSOCK_SENDTO, KSOCK_RECVFROM, KSOCK_SHUTDOWN, KSOCK_SETSOCKOPT, KSOCK_GETSOCKOPT,
    KSOCK_SOCKETPAIR, KSOCK_SENDMSG, KSOCK_RECVMSG, KSOCK_RECVMMSG, KSOCK_SENDMMSG,
} KernelSocketCall;

int64_t guest_socket_operation(const GuestSockets *sockets, KernelSocketCall op, const uint64_t args[6]);

// Exchange one DNS UDP query with an IPv4 nameserver through the active egress policy and host
// network primitives (works identically on macOS, Linux, Windows, and WebAssembly).
// Returns reply length >= 0, or a negative Linux errno.
int64_t guest_socket_dns_exchange(const GuestSockets *sockets, const uint8_t nameserver_ipv4[4],
                                  const uint8_t *query, size_t query_len,
                                  uint8_t *reply, size_t reply_cap);

#endif
