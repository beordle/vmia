#ifndef ELF_RUNTIME_SOCKET_H
#define ELF_RUNTIME_SOCKET_H

#include "core/guest.h"

enum GuestLocalOperation { GUEST_LOCAL_BIND, GUEST_LOCAL_CONNECT, GUEST_LOCAL_NAME };
enum { GUEST_UNIX_PATH = 108 };

typedef struct {
    uint64_t name;
    uint32_t name_length, padding;
    uint64_t vectors, vector_count, control, control_length;
    uint32_t flags, end_padding;
} GuestSocketMessage;

_Static_assert(sizeof(GuestSocketMessage) == 56, "Linux socket message ABI");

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
} GuestSockets;

int guest_socket_resource(GuestFdResource resource);
// Whether a kernel file (GUEST_FILE_KERNEL) is a socket: a netlink socket, an end of a socketpair
// that core keeps, a socket a snapshot restored closed. Its stat says S_IFSOCK.
int guest_socket_kernel(GuestFdResource resource);
int guest_socket_is_local(GuestFdResource resource);
uintptr_t guest_socket_handle(GuestFdResource resource);
int guest_socket_passcred(GuestFdResource resource);
int guest_socket_import(const GuestSockets *sockets, uintptr_t handle, unsigned flags);
int guest_socket_wrap_native(const GuestSockets *sockets, uintptr_t handle, unsigned flags, GuestFdResource *out);
struct Instance;
struct SnapshotReader;
// Same-build process handoff. The host transfers the native socket separately.
int guest_socket_handoff_put(const GuestFdResource *resource, struct SnapshotWriter *out, uintptr_t *handle);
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
uint32_t guest_socket_wait_events(GuestFdResource resource, uint32_t requested);
int64_t guest_socket_rw(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                        size_t size, int writing);
int64_t guest_socket_writev(const GuestSockets *sockets, GuestFdResource resource,
                            const GuestIOVec *vectors, size_t count);
int64_t guest_socket_readv(const GuestSockets *sockets, GuestFdResource resource,
                           const GuestIOVec *vectors, size_t count);
int64_t guest_socket_operation(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]);

#endif
