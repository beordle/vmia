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

// A named pipe (FIFO), as a file system's FIFO node holds it: every open of the node is an end of
// one pipe, which lasts while any end is open. kernel_fifo_new returns it with the node's
// reference, which kernel_fifo_release gives back; open ends keep it as long as they need it.
typedef struct KernelFifo KernelFifo;
KernelFifo *kernel_fifo_new(void);
void kernel_fifo_release(KernelFifo *fifo);
// Opens an end as Linux opens a FIFO, by the access mode of `open_flags` (KOPEN_*): KOPEN_RDONLY
// waits until there is a writer and KOPEN_WRONLY until there is a reader, unless KOPEN_NONBLOCK
// (a non-blocking KOPEN_WRONLY without a reader is ENXIO); KOPEN_RDWR waits for nothing. A wait
// sleeps with `hooks` and ends with EINTR for a signal. Returns 0 or a negative errno.
int kernel_fifo_open(KernelFifo *fifo, unsigned open_flags, const KernelBlockHooks *hooks, GuestFdResource *out);

// Read and write of any open file with KernelFileOps. When the file answers EAGAIN and is not
// non-blocking, waits on its wait queue (kernel objects); a file without one, such as a host file
// that blocks in the host itself, gets EAGAIN back.
int64_t kernel_file_read(GuestFdResource resource, void *buf, size_t len, const KernelBlockHooks *hooks);
int64_t kernel_file_write(GuestFdResource resource, const void *buf, size_t len, const KernelBlockHooks *hooks);

#endif
