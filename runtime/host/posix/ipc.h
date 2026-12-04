#ifndef ELF_RUNTIME_POSIX_IPC_H
#define ELF_RUNTIME_POSIX_IPC_H

// Messages with descriptors over Unix domain sockets (SCM_RIGHTS): the channel between an
// instance's processes and its broker (refactor/13-broker.md), on macOS and Linux hosts.

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum { IPC_FD_LIMIT = 32 };

int ipc_send(int socket, const void *data, size_t size, const int *fds, size_t count, int flags);
ssize_t ipc_receive(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count, int flags);
ssize_t ipc_send_some(int socket, const void *data, size_t size, const int *fds, size_t count, int flags);
ssize_t ipc_receive_some(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count,
                         int flags, int *message_flags);
// ipc_receive that also reports the sending process as the host kernel attests it: on Linux the
// pid of the message's SCM_CREDENTIALS (the socket needs SO_PASSCRED), elsewhere -1. *sender is
// -1 too when the message came without credentials.
ssize_t ipc_receive_from(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count, int flags,
                         int64_t *sender);
int ipc_call(int socket, const void *request, size_t request_size, int argument,
             void *reply, size_t reply_size, int *file);

// Sends `request` with the descriptors `arguments` and a reply socket of its own, and reads the
// reply, with at most one descriptor (*file, -1 for none), from it. 0, or -1 with errno.
int ipc_call_fds(int socket, const void *request, size_t request_size, const int *arguments,
                 size_t argument_count, void *response, size_t response_size, int *file);

#endif
