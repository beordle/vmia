#include "core/fd/file_io.h"
#include "core/task/call_memory.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum { LINUX_ENOMEM = 12, LINUX_EFAULT = 14 };

// A transfer may block, and a thread blocked in one is not in the child when another thread
// forks: its buffer is the task's (kernel_transfer_take), which has an owner there.
_Static_assert((size_t)GUEST_STREAM_CHUNK <= (size_t)KERNEL_TRANSFER_KEPT, "a chunk fits the task's transfer buffer");

size_t guest_stream_limit(GuestFdResource resource) {
    const KernelFileOps *ops = resource.ops;
    size_t limit = ops && ops->transfer_limit ? ops->transfer_limit : GUEST_STREAM_CHUNK;
    // A pipe's read takes all it holds and a write fills what it has room for (Linux's pipe_read and
    // pipe_write), which an F_SETPIPE_SZ beyond the chunk makes more than one chunk.
    int64_t capacity = ops && ops->pipe_capacity ? ops->pipe_capacity(resource.metadata, 0) : 0;
    return capacity > 0 && (size_t)capacity > limit ? (size_t)capacity : limit;
}

// A write of nothing is nothing, but to a socket that takes socket calls (an AF_UNIX socket): there it
// is a record of its own, as Linux's sock_write_iter sends an empty seqpacket or datagram.
static int64_t write_nothing(GuestFdResource resource, GuestStreamTransfer transfer, const void *context) {
    static unsigned char none;
    return resource.ops && resource.ops->socket_call ? transfer(context, resource, &none, 0, 1) : 0;
}

int64_t guest_stream_rw(const GuestMemory *memory, GuestFdResource resource,
                        GuestAddress address, size_t count, int writing,
                        GuestStreamTransfer transfer, const void *context) {
    if (!count) return writing ? write_nothing(resource, transfer, context) : 0;
    size_t limit = guest_stream_limit(resource);
    if (count > limit) count = limit;
    KernelTransfer taken = kernel_transfer_take(count);
    unsigned char *buffer = taken.bytes;
    if (!buffer) return -LINUX_ENOMEM;
    if (writing) {
        if (guest_memory_ready(memory, address.value, count) < 0) {
            kernel_transfer_give(taken);
            return -LINUX_EFAULT;
        }
        guest_memory_read(memory, address.value, buffer, count);
    }
    int64_t result = transfer(context, resource, buffer, count, writing);
    if (!writing && result > 0) {
        size_t received = (size_t)result;
        if (guest_memory_prefix(memory, address, received, GUEST_WRITE) == received)
            guest_memory_write(memory, address.value, buffer, received);
        else
            result = -LINUX_EFAULT;
    }
    kernel_transfer_give(taken);
    return result;
}

int guest_write_held(const GuestMemory *memory, GuestFdResource resource, GuestAddress address, size_t length,
                     int64_t offset, int64_t *result) {
    if (!length || !resource.ops || !resource.ops->write_held) return 0;
    size_t readable = guest_memory_prefix(memory, address, length, GUEST_READ);
    if (!readable || guest_memory_piece(memory, address.value, readable) != readable) return 0;
    if (guest_memory_ready(memory, address.value, readable) < 0) return 0;
    if (!resource.ops->write_held(resource.metadata, guest_memory_data(memory, address.value), readable, offset,
                                  result))
        return 0;
    return *result != -LINUX_EFAULT;
}

int64_t guest_stream_writev(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors, size_t count,
                            GuestStreamTransfer transfer, const void *context) {
    int64_t held;
    if (count == 1 && vectors[0].length &&
        guest_write_held(memory, resource, vectors[0].base, (size_t)vectors[0].length, -1, &held))
        return held;
    // Gathered into one buffer of the exact size, so that a message written with writev arrives
    // whole, as one write.
    size_t limit = guest_stream_limit(resource), total = 0;
    for (size_t index = 0; index < count && total < limit; ++index) {
        size_t available = limit - total;
        total += vectors[index].length < available ? (size_t)vectors[index].length : available;
    }
    if (!total) return write_nothing(resource, transfer, context);
    KernelTransfer taken = kernel_transfer_take(total);
    unsigned char *buffer = taken.bytes;
    if (!buffer) return -LINUX_ENOMEM;
    size_t used = 0;
    for (size_t index = 0; index < count && used < total; ++index) {
        size_t available = total - used;
        size_t length = vectors[index].length < available ? (size_t)vectors[index].length : available;
        if (length) guest_memory_read(memory, vectors[index].base.value, buffer + used, length);
        used += length;
    }
    int64_t result = transfer(context, resource, buffer, used, 1);
    kernel_transfer_give(taken);
    return result;
}

int guest_read_held(const GuestMemory *memory, GuestFdResource resource, GuestAddress address, size_t length,
                    int64_t offset, int64_t *result) {
    if (!length || !resource.ops || !resource.ops->read_held || !guest_memory_plain_stores(memory)) return 0;
    size_t writable = guest_memory_prefix(memory, address, length, GUEST_WRITE);
    // Straight into guest memory only where it lies on the host in one piece; the caller's staged
    // copy reads the rest whole.
    if (!writable || guest_memory_piece(memory, address.value, writable) != writable) return 0;
    if (guest_memory_ready(memory, address.value, writable) < 0) return 0;
    if (!resource.ops->read_held(resource.metadata, guest_memory_data(memory, address.value), writable, offset,
                                 result))
        return 0;
    // A page the backend watches (it translated code there): staged, the copy faults and the
    // backend sees it.
    return *result != -LINUX_EFAULT;
}

int64_t guest_stream_readv(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                           size_t count, GuestStreamTransfer transfer, const void *context) {
    int64_t result;
    if (resource.ops && resource.ops->read_guest &&
        resource.ops->read_guest(resource.metadata, memory, vectors, count, &result)) return result;
    // One vector: one host read (several would be as many reads, not one readv).
    if (count == 1 && guest_read_held(memory, resource, vectors[0].base, (size_t)vectors[0].length, -1, &result))
        return result;
    size_t bytes = 0, limit = guest_stream_limit(resource);
    for (size_t index = 0; index < count && bytes < limit; ++index) {
        size_t remaining = limit - bytes;
        bytes += vectors[index].length < remaining ? (size_t)vectors[index].length : remaining;
    }
    if (!bytes) return 0;
    KernelTransfer taken = kernel_transfer_take(bytes);
    unsigned char *buffer = taken.bytes;
    if (!buffer) return -LINUX_ENOMEM;
    result = transfer(context, resource, buffer, bytes, 0);
    size_t copied = 0;
    for (size_t index = 0; result > 0 && copied < (size_t)result && index < count; ++index) {
        size_t remaining = (size_t)result - copied;
        size_t length = vectors[index].length < remaining ? (size_t)vectors[index].length : remaining;
        if (!length) continue;
        GuestAddress address = vectors[index].base;
        size_t written = guest_copy_out_prefix(memory, address, buffer + copied, length);
        copied += written;
        if (written != length) { result = copied ? (int64_t)copied : -LINUX_EFAULT; break; }
    }
    kernel_transfer_give(taken);
    return result;
}
