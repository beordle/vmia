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
// An open file of endpoint `ref`, which this process already holds (a Windows fork child's copy
// of its parent's, whose hold the parent took for it before it ran).
int kernel_unix_file_adopt(KernelUnix *view, uint32_t ref, unsigned open_flags, GuestFdResource *out);

// An AF_INET socket's endpoint (core/net/socket.c): an open file of `ref` for this process that
// holds nothing (its description holds the endpoint), and its end; connect to the endpoint named
// `name`, waiting while its listener's queue is full; accept, the new endpoint held once by this
// process.
int kernel_unix_file_borrow(KernelUnix *view, uint32_t ref, GuestFdResource *out);
void kernel_unix_file_unborrow(const GuestFdResource *resource);
int64_t kernel_unix_file_connect_name(const GuestFdResource *resource, const KernelUnixName *name, int nonblock);
int64_t kernel_unix_file_accept(const GuestFdResource *resource, int nonblock, uint32_t *accepted);

// A fork child whose memory the host's fork copied: the module's process-local state, which a
// thread of the parent may have held at the fork.
void kernel_unix_forked(KernelUnix *view);

#endif
