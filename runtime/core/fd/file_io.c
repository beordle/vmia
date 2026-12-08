#include "core/fd/file_io.h"
#include "core/task/call_memory.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum { LINUX_ENOMEM = 12, LINUX_EFAULT = 14 };

// The buffer of one transfer: the calling task's own (KernelTask.transfer_buffer) where it can be,
// else one of this call's. A transfer may block, and a thread blocked in one is not in the child
// when another thread forks: a buffer only its stack frame knew of would have no owner there. The
// task's has one, which lets go of it (kernel_task_release). Tasks keep at most GUEST_STREAM_CHUNK
// bytes; a larger transfer and one nested in another of the same task (the buffer is in use) take
// a buffer of the call's, which is the task's too (core/task/call_memory.h).
typedef struct {
    unsigned char *bytes;
    KernelTask *owner; // the task whose buffer it is, or NULL
} TransferBuffer;

static TransferBuffer take_buffer(size_t size) {
    KernelTask *task = kernel_current;
    if (task && !task->transfer_busy && size <= GUEST_STREAM_CHUNK) {
        if (task->transfer_capacity < size) {
            // Grown by powers of two from a page: the few sizes a thread uses settle soon.
            size_t capacity = 4096;
            while (capacity < size) capacity *= 2;
            unsigned char *grown = malloc(capacity);
            if (!grown) return (TransferBuffer){0};
            free(task->transfer_buffer);
            task->transfer_buffer = grown;
            task->transfer_capacity = capacity;
        }
        task->transfer_busy = 1;
        return (TransferBuffer){task->transfer_buffer, task};
    }
    return (TransferBuffer){kernel_call_alloc(size), NULL};
}

static void give_back(TransferBuffer buffer) {
    if (buffer.owner) buffer.owner->transfer_busy = 0;
    else kernel_call_free(buffer.bytes);
}

size_t guest_stream_limit(GuestFdResource resource) {
    return resource.ops && resource.ops->transfer_limit ? resource.ops->transfer_limit : GUEST_STREAM_CHUNK;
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
    TransferBuffer taken = take_buffer(count);
    unsigned char *buffer = taken.bytes;
    if (!buffer) return -LINUX_ENOMEM;
    if (writing) guest_memory_read(memory, address.value, buffer, count);
    int64_t result = transfer(context, resource, buffer, count, writing);
    if (!writing && result > 0) {
        size_t received = (size_t)result;
        if (guest_memory_prefix(memory, address, received, GUEST_WRITE) == received)
            guest_memory_write(memory, address.value, buffer, received);
        else
            result = -LINUX_EFAULT;
    }
    give_back(taken);
    return result;
}

int64_t guest_stream_writev(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors, size_t count,
                            GuestStreamTransfer transfer, const void *context) {
    // Gathered into one buffer of the exact size, so that a message written with writev arrives
    // whole, as one write.
    size_t limit = guest_stream_limit(resource), total = 0;
    for (size_t index = 0; index < count && total < limit; ++index) {
        size_t available = limit - total;
        total += vectors[index].length < available ? (size_t)vectors[index].length : available;
    }
    if (!total) return write_nothing(resource, transfer, context);
    TransferBuffer taken = take_buffer(total);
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
    give_back(taken);
    return result;
}

int guest_read_held(const GuestMemory *memory, GuestFdResource resource, GuestAddress address, size_t length,
                    int64_t offset, int64_t *result) {
    if (!length || !resource.ops || !resource.ops->read_held || !guest_memory_plain_stores(memory)) return 0;
    size_t writable = guest_memory_prefix(memory, address, length, GUEST_WRITE);
    // Straight into guest memory only where it lies on the host in one piece; the caller's staged
    // copy reads the rest whole.
    if (!writable || guest_memory_piece(memory, address.value, writable) != writable) return 0;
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
    TransferBuffer taken = take_buffer(bytes);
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
    give_back(taken);
    return result;
}
