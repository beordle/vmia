#ifndef ELF_RUNTIME_CORE_PIPE_H
#define ELF_RUNTIME_CORE_PIPE_H

#include "fd_table.h"
#include "waiter.h"

enum {
    KERNEL_PIPE_CAP = 65536,
    KERNEL_PIPE_BUF = 4096,
};

// Create an in-memory 64 KiB Linux pipe pair and install into `table`.
// `flags` uses canonical KOPEN_NONBLOCK / KOPEN_CLOEXEC.
int kernel_pipe_create(GuestFdTable *table, uint64_t flags, int out_fds[2]);

// Create an in-memory AF_UNIX socketpair (SOCK_STREAM=1 or SOCK_DGRAM=2) and install into `table`.
int kernel_socketpair_create(GuestFdTable *table, int sock_type, uint64_t flags, int out_fds[2]);

// Read and write of any open file with KernelFileOps. When the file answers EAGAIN and is not
// non-blocking, waits on its wait queue (kernel objects); a file without one, such as a host file
// that blocks in the host itself, gets EAGAIN back.
int64_t kernel_file_read(GuestFdResource resource, void *buf, size_t len, const KernelBlockHooks *hooks);
int64_t kernel_file_write(GuestFdResource resource, const void *buf, size_t len, const KernelBlockHooks *hooks);

#endif
