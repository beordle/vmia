#ifndef ELF_RUNTIME_SOCKET_H
#define ELF_RUNTIME_SOCKET_H

#include "core/guest.h"
#include "core/net/socket_options.h"
#include "core/task/clock.h"

enum GuestLocalOperation { GUEST_LOCAL_BIND, GUEST_LOCAL_CONNECT, GUEST_LOCAL_NAME };
enum { GUEST_UNIX_PATH = 108, GUEST_SOCKET_IOV_MAX = 1024 };
enum {
    LINUX_SO_LINGER = 13,
    LINUX_SO_RCVLOWAT = 18, LINUX_SO_SNDLOWAT = 19,
    LINUX_SO_RCVTIMEO_OLD = 20, LINUX_SO_SNDTIMEO_OLD = 21,
    LINUX_SO_PROTOCOL = 38, LINUX_SO_DOMAIN = 39,
    LINUX_SO_RCVTIMEO_NEW = 66, LINUX_SO_SNDTIMEO_NEW = 67,
};

typedef struct {
    uint64_t name;
    uint32_t name_length, padding;
    uint64_t vectors, vector_count, control, control_length;
    uint32_t flags, end_padding;
} GuestSocketMessage;

_Static_assert(sizeof(GuestSocketMessage) == 56, "Linux socket message ABI");

struct KernelMount;

typedef struct GuestSockets {
    GuestMemory *memory;
    GuestFdTable *files;
    // The process's mount table, where AF_UNIX path names are (core/net/unix_socket.c); NULL
    // leaves them unsupported (ENOENT).
    struct KernelFiles *kernel_files;
    // Called with the guest memory and FD tables held. Blocking operations lease
    // the open socket and stage data before dropping these locks.
    void (*unlock)(void);
    void (*lock)(void);
    // Resolve pathname operations in the current instance.
    int (*local_path)(enum GuestLocalOperation op, int socket, const char *path, char *name);
    // Carry a native connection for a socket inode on a core-owned filesystem.
    int (*local_inode)(enum GuestLocalOperation op, int socket, const char *path, uint64_t device, uint64_t inode);
    // With local_inode: whether a socket at a path of `mount` is the host's by that path
    // (local_path). Otherwise core makes the socket's node in the mount's file system and the host
    // keeps it by its inode (local_inode), as for tmpfs or an overlay. NULL: tmpfs's by inode, the
    // rest by path.
    int (*local_by_path)(const struct KernelMount *mount);
} GuestSockets;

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
// Whether a kernel file (GUEST_FILE_KERNEL) is a socket: a netlink socket, an end of a socketpair
// that core keeps, a socket a snapshot restored closed. Its stat says S_IFSOCK.
int guest_socket_kernel(GuestFdResource resource);
int guest_socket_is_local(GuestFdResource resource);
uintptr_t guest_socket_handle(GuestFdResource resource);
int64_t guest_socket_export_native(GuestFdResource resource);
int guest_socket_passcred(GuestFdResource resource);
int guest_socket_import(const GuestSockets *sockets, uintptr_t handle, unsigned flags);
int guest_socket_wrap_native(const GuestSockets *sockets, uintptr_t handle, unsigned flags, GuestFdResource *out);
struct Instance;
struct SnapshotReader;
// Same-build process handoff. The host transfers the native socket separately.
int guest_socket_handoff_put(const GuestFdResource *resource, struct SnapshotWriter *out, uintptr_t *handle);
// Publish the description before fork copies the native socket wrapper.
int guest_socket_prepare_native_fork(GuestFdResource resource);
int guest_socket_handoff_get(const GuestSockets *sockets, struct Instance *instance, uintptr_t handle,
                             struct SnapshotReader *in, GuestFdResource *out);
// AF_UNIX transport. Export is called while the sender holds its local file. Install is
// called under the receiver's FD lock and while the receive operation holds its receipt.
int guest_socket_right_export(const GuestFdResource *resource, KernelObjectId *description);
int guest_socket_right_install(const GuestSockets *sockets, struct Instance *instance, KernelObjectId description,
                               unsigned fd_flags);
int guest_socket_fcntl(GuestFdResource resource, unsigned command, uint64_t value);
// Readiness (GUEST_EVENT_*) of a socket for `events`. A connection the instance's egress handler
// sends through a proxy (core/net/egress.h) moves its handshake along here, and is not ready
// until the proxy has answered.
uint32_t guest_socket_poll(GuestFdResource resource, uint32_t events);
// Interpret the native poll result of an AF_UNIX socket sampled with other host descriptors.
uint32_t guest_socket_poll_local_result(GuestFdResource resource, uint32_t events, short returned);
// The host events (GUEST_EVENT_*) a wait for `requested` sleeps on with the socket's host handle:
// `requested`, or while a proxy handshake goes on, what the handshake waits for.
// With a recheck flag, guest-only thresholds can defer native read interest to a timed resample.
uint32_t guest_socket_wait_events(GuestFdResource resource, uint32_t requested, int *recheck);
// Host queue facts for FIONREAD and readiness. A negative count is a guest errno. A host
// whose poll already reports a read half-close with queued data can leave the FIN probe empty.
int64_t host_socket_stream_queued(uintptr_t native);
// Payload bytes in the first native datagram, or zero if the queue is empty.
int64_t host_socket_datagram_queued(uintptr_t native);
// Native UDP local address, including the wildcard and port zero before binding.
int host_socket_udp_local(uintptr_t native, int family, void *address, uint32_t capacity);
// Wait for native socket readiness, a core notification, an interrupt, or the deadline.
struct KernelThreadBlocker;
void host_socket_wait(GuestFdResource resource, uint32_t events, struct KernelThreadBlocker *blocker,
                      int64_t deadline);
int host_socket_stream_fin(uintptr_t native);
// A peer FIN can still be observed even when the receive queue contains data.
int host_socket_stream_received_fin(uintptr_t native);
#if defined(_WIN32) || defined(__APPLE__)
// Probe a nonblocking stream without consuming bytes or its error: 1 for peer FIN, a
// negative Linux errno for an observed reset, or 0 when neither is visible.
int host_socket_stream_end(uintptr_t native);
#endif
#ifdef __APPLE__
// Darwin poll can report only hangup when the socket also has a pending error.
int host_socket_stream_hangup_error(uintptr_t native);
int host_socket_stream_close_wait(uintptr_t native);
// Darwin can signal a UDP error with read interest. Readiness with no datagrams can
// be cleared from the sample. Taking the native error requires the description lock.
int host_socket_udp_poll(uintptr_t native, uint32_t *ready, int take_error);
int host_socket_udp_has_input(uintptr_t native);
#endif
int host_socket_set_linger(uintptr_t native, KernelSocketLinger linger);
// Program the host queue using the guest request and its normalized receive budget.
// A Linux host can report the effective guest budget after applying its own limits.
int host_socket_set_udp_receive_buffer(uintptr_t native, int requested, int *budget);
// A provider that cannot report arrival timestamps for this transport returns -ENOPROTOOPT.
int host_socket_set_receive_timestamp(uintptr_t native, int enabled, int datagram);
// A timestamp, when present, is a native arrival time from the realtime clock.
// The caller initializes nsec to -1 to distinguish a read with no timestamp.
int64_t host_socket_receive(uintptr_t native, void *buffer, size_t size, int flags,
                            void *peer, uint32_t *peer_size, KernelTimespec *timestamp);
int64_t host_socket_send_packet(uintptr_t native, const void *buffer, size_t size, int flags,
                                const void *peer, uint32_t peer_size);
void host_socket_close(uintptr_t native);
int64_t guest_socket_rw(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                        size_t size, int writing);
int64_t guest_socket_writev(const GuestSockets *sockets, GuestFdResource resource,
                            const GuestIOVec *vectors, size_t count);
int64_t guest_socket_readv(const GuestSockets *sockets, GuestFdResource resource,
                           const GuestIOVec *vectors, size_t count);
int64_t guest_socket_operation(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]);

#endif
