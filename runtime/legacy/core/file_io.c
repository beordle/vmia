#include "file_io.h"

#include <stdlib.h>
#include <string.h>

enum { LINUX_ENOMEM = 12, LINUX_EFAULT = 14 };

int64_t guest_stream_rw(const GuestMemory *memory, GuestFdResource resource,
                        GuestAddress address, size_t count, int writing,
                        GuestStreamTransfer transfer, const void *context) {
    if (!count) return 0;
    if (count > GUEST_STREAM_CHUNK) count = GUEST_STREAM_CHUNK;
    void *buffer = malloc(count);
    if (!buffer) return -LINUX_ENOMEM;
    void *guest = guest_memory_data(memory, address.value);
    if (writing) memcpy(buffer, guest, count);
    int64_t result = transfer(context, resource, buffer, count, writing);
    if (!writing && result > 0) {
        size_t received = (size_t)result;
        if (guest_memory_access_prefix(memory, address, received, GUEST_WRITE) == received)
            memcpy(guest, buffer, received);
        else
            result = -LINUX_EFAULT;
    }
    free(buffer);
    return result;
}

int64_t guest_stream_writev(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors, size_t count,
                            GuestStreamTransfer transfer, const void *context) {
    unsigned char *buffer = malloc(GUEST_STREAM_CHUNK);
    if (!buffer) return -LINUX_ENOMEM;
    size_t used = 0;
    for (size_t index = 0; index < count && used < GUEST_STREAM_CHUNK; ++index) {
        size_t available = GUEST_STREAM_CHUNK - used;
        size_t length = vectors[index].length < available ? (size_t)vectors[index].length : available;
        if (length) memcpy(buffer + used, guest_memory_data(memory, vectors[index].base.value), length);
        used += length;
    }
    int64_t result = used ? transfer(context, resource, buffer, used, 1) : 0;
    free(buffer);
    return result;
}

int64_t guest_stream_readv(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                           size_t count, GuestStreamTransfer transfer, const void *context) {
    size_t bytes = 0;
    for (size_t index = 0; index < count && bytes < GUEST_STREAM_CHUNK; ++index) {
        size_t remaining = GUEST_STREAM_CHUNK - bytes;
        bytes += vectors[index].length < remaining ? (size_t)vectors[index].length : remaining;
    }
    if (!bytes) return 0;
    unsigned char *buffer = malloc(bytes);
    if (!buffer) return -LINUX_ENOMEM;
    int64_t result = transfer(context, resource, buffer, bytes, 0);
    size_t copied = 0;
    for (size_t index = 0; result > 0 && copied < (size_t)result && index < count; ++index) {
        size_t remaining = (size_t)result - copied;
        size_t length = vectors[index].length < remaining ? (size_t)vectors[index].length : remaining;
        if (!length) continue;
        GuestAddress address = vectors[index].base;
        size_t valid = guest_memory_access_prefix(memory, address, length, GUEST_WRITE);
        if (valid) memcpy(guest_memory_data(memory, address.value), buffer + copied, valid);
        copied += valid;
        if (valid != length) { result = copied ? (int64_t)copied : -LINUX_EFAULT; break; }
    }
    free(buffer);
    return result;
}
