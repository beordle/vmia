#ifndef ELF_RUNTIME_DARWIN_IPC_H
#define ELF_RUNTIME_DARWIN_IPC_H

#include <stddef.h>
#include <sys/types.h>

enum { IPC_FD_LIMIT = 32 };

int ipc_send(int socket, const void *data, size_t size, const int *fds, size_t count, int flags);
ssize_t ipc_receive(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count, int flags);
ssize_t ipc_send_some(int socket, const void *data, size_t size, const int *fds, size_t count, int flags);
ssize_t ipc_receive_some(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count,
                         int flags, int *message_flags);
int ipc_call(int socket, const void *request, size_t request_size, int argument,
             void *reply, size_t reply_size, int *file);

int ipc_call_fds(int socket, const void *request, size_t request_size, const int *arguments,
                 size_t argument_count, void *response, size_t response_size, int *file);

#endif
