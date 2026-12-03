#ifndef ELF_RUNTIME_WINDOWS_HOST_PIPE_H
#define ELF_RUNTIME_WINDOWS_HOST_PIPE_H

// pipe2 as a host pipe: a pair of overlapped stream fds (stream.h) over a uniquely named pipe, so
// a child process can inherit either end and its I/O can be interrupted.

#include "../core/guest.h"

// The read end in fds[0], the write end in fds[1]. `flags` takes O_NONBLOCK and O_CLOEXEC.
// 0 or a negative Linux errno.
int windows_pipe_create(GuestFdTable *files, uint64_t flags, int fds[2]);

#endif
