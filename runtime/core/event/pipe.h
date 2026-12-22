#ifndef ELF_RUNTIME_CORE_PIPE_H
#define ELF_RUNTIME_CORE_PIPE_H

#include "core/fd/fd_table.h"
#include "core/event/waiter.h"
#include "core/instance/instance_limits.h"

#ifndef HOST_PIPE_MAX_CAPACITY
#define HOST_PIPE_MAX_CAPACITY (1024 * 1024)
#endif

enum {
    KERNEL_PIPE_CAP = 65536,
    KERNEL_PIPE_BUF = 4096,
    KERNEL_PIPE_MAX_CAPACITY = HOST_PIPE_MAX_CAPACITY,
    KERNEL_PIPE_DEFAULT_MODE = 0600,
    KERNEL_PIPEFS_MAGIC = 0x50495045,
    KERNEL_PIPEFS_MOUNT_ID = INT32_MAX, // Anonymous pipes live outside the path mount table.
    KERNEL_PIPE_SETFL_FLAGS = KOPEN_NONBLOCK | KOPEN_APPEND,
};

// Create an in-memory 64 KiB Linux pipe pair and install into `table`.
// `flags` uses canonical KOPEN_NONBLOCK / KOPEN_CLOEXEC.
int kernel_pipe_create(GuestFdTable *table, uint64_t flags, int out_fds[2]);

// The internal pipefs that contains anonymous pipes.
void kernel_pipefs_stat(KernelStatfs *out);

// Query a pipe's capacity, or check a resize request when its buffer cannot be resized.
int64_t kernel_pipe_fixed_capacity(uint32_t capacity, uint32_t size);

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
// A local FIFO end owns its filesystem inode and name reference after a successful open.
void kernel_fifo_set_inode(GuestFdResource *end, GuestFdResource inode);
const GuestFdResource *kernel_fifo_inode(const GuestFdResource *end);

// Read and write of any open file with KernelFileOps. When the file answers EAGAIN and is not
// non-blocking, waits on its wait queue (kernel objects); a file without one, such as a host file
// that blocks in the host itself, gets EAGAIN back. Where the current call may park
// (kernel_park_open, core/event/park.h), the wait is not here: the call gets KERNEL_PARK, with the
// thread's waiter on the queue, and returns it.
int64_t kernel_file_read(GuestFdResource resource, void *buf, size_t len, const KernelBlockHooks *hooks);
int64_t kernel_file_write(GuestFdResource resource, const void *buf, size_t len, const KernelBlockHooks *hooks);

// What kernel_file_transfer does: kernel_file_read's read and kernel_file_write's write, and, of a
// pipe (KernelFileOps.pipe_peek), a peek at its front or a look for room in it (the count of bytes
// a write may put there; `buf` and `len` unused), which wait as a read and a write.
typedef enum {
    KERNEL_FILE_READ,
    KERNEL_FILE_WRITE,
    KERNEL_FILE_PEEK,
    KERNEL_FILE_ROOM,
} KernelFileTransfer;
// One transfer of `how`, waiting as kernel_file_read does where `wait`, else one try (EAGAIN): a
// file that waits in its own operation is given KOPEN_NONBLOCK. A peek or a room of a file that is
// no pipe is EINVAL.
int64_t kernel_file_transfer(GuestFdResource resource, KernelFileTransfer how, void *buf, size_t len, int wait,
                             const KernelBlockHooks *hooks);

#endif
