#ifndef ELF_RUNTIME_CORE_NET_UNIX_SOCKET_H
#define ELF_RUNTIME_CORE_NET_UNIX_SOCKET_H

// AF_UNIX sockets as the guest sees them (refactor/14-unix-sockets.md): open files over the
// instance's endpoints (core/net/unix.h), the socket calls with their guest memory, control
// messages (SCM_RIGHTS, SCM_CREDENTIALS), blocking, poll and epoll, SIGPIPE. core/net/socket.c sends
// every AF_UNIX call here when the process has an instance's AF_UNIX sockets (Instance.unix_sockets).

#include "core/fd/files.h"
#include "unix.h"

struct GuestSockets;

// A pathname socket is found by inode. Bind makes the inode with the caller's mode and owner.
int kernel_unix_path_node(const KernelPath *path, uint32_t umask, int bind, KernelStat *status);
void kernel_unix_path_rollback(const KernelPath *path, const KernelStat *created);

// socket(AF_UNIX, type, protocol) and socketpair(AF_UNIX, ...) with Linux's arguments (args[3]:
// where socketpair's two descriptors go).
int64_t kernel_unix_socket(const struct GuestSockets *sockets, KernelUnix *view, uint32_t type, uint32_t protocol);
int64_t kernel_unix_socketpair(const struct GuestSockets *sockets, KernelUnix *view, const uint64_t args[6]);
// The same pair, given as descriptors of `files` (`type` with SOCK_NONBLOCK and SOCK_CLOEXEC).
int kernel_unix_socketpair_files(KernelUnix *view, GuestFdTable *files, uint32_t type, int fds[2]);

// Whether `resource` is an AF_UNIX socket of this module, with its endpoint and status flags.
int kernel_unix_file(const GuestFdResource *resource, uint32_t *ref, unsigned *open_flags);
int kernel_unix_is_dgram(const GuestFdResource *resource);
// The view an AF_UNIX socket of this module is a file of; NULL for any other file.
KernelUnix *kernel_unix_file_view(const GuestFdResource *resource);
// An open file of endpoint `ref`, which this process already holds (a Windows fork child's copy
// of its parent's, whose hold the parent took for it before it ran).
int kernel_unix_file_adopt(KernelUnix *view, uint32_t ref, unsigned open_flags, GuestFdResource *out);
// Install a new descriptor while the transport keeps the endpoint alive in flight.
int kernel_unix_install_right(KernelUnix *view, GuestFdTable *files, uint32_t ref, unsigned open_flags,
                              int cloexec);

// A fork child whose memory the host's fork copied: the module's process-local state, which a
// thread of the parent may have held at the fork.
void kernel_unix_forked(KernelUnix *view);

// A service the instance runs beside its guests, on its sockets (the Wayland compositor of a host
// whose sockets are the instance's, display/wayland_kernel.c): it holds endpoints as no process
// does, its descriptors are in `files`, and it calls from the instance's own thread, with no task,
// and never waits: a call that would returns -EAGAIN. Received files are installed in `files`.
typedef struct {
    struct Instance *instance;
    KernelUnix *view;
    GuestFdTable *files;
} KernelUnixService;

// A listening stream socket bound to `path`, a name resolved in `names` as its current task would
// (the node is made there): its descriptor, or a negative Linux errno.
int64_t kernel_unix_service_listen(const KernelUnixService *service, KernelFiles *names, const char *path);
// The descriptor of a connection that is waiting on `listener`, or -EAGAIN.
int64_t kernel_unix_service_accept(const KernelUnixService *service, int listener);
// sendmsg with `count` descriptors of `files` as SCM_RIGHTS: the bytes taken, or a negative errno.
int64_t kernel_unix_service_send(const KernelUnixService *service, int fd, const void *buffer, size_t length,
                                 const int32_t *fds, unsigned count);
// recvmsg: the bytes (0 at the end), with at most `capacity` descriptors (*count of them) in `files`.
int64_t kernel_unix_service_receive(const KernelUnixService *service, int fd, void *buffer, size_t length,
                                    int32_t *fds, unsigned capacity, unsigned *count);

// Snapshot support (core/snapshot/snapshot.h, KERNEL_SNAPSHOT_FILE_UNIX).
struct KernelSnapshotFileKind;
struct KernelSnapshotObject;
struct SnapshotReader;
struct SnapshotWriter;
extern const struct KernelSnapshotFileKind kernel_unix_snapshot_kind;

int kernel_unix_service_snapshot_save(const KernelUnixService *service, int fd, struct SnapshotWriter *out);
int kernel_unix_service_snapshot_restore(const KernelUnixService *service,
                                         struct KernelSnapshotObject **shared_objects,
                                         struct SnapshotReader *in, int *out_fd);

#endif
