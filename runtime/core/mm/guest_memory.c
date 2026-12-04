// Bounds-checked access to guest memory, shared by every part of core/.

#include "core/guest.h"
#include "core/errno_map.h"

#include <string.h>

static uint64_t available(GuestRegion region, uint64_t address, unsigned required) {
    if ((region.permissions & required) != required || address < region.start.value) return 0;
    uint64_t displacement = address - region.start.value;
    return displacement < region.size ? region.size - displacement : 0;
}

size_t guest_memory_prefix(const GuestMemory *memory, GuestAddress start, size_t requested,
                           unsigned required) {
    uint64_t address = start.value;
    if (memory->fixed_backing && address < memory->fixed_end) {
        uint64_t limit = address < memory->fixed_start ? memory->fixed_start : memory->fixed_end;
        if (requested > limit - address) requested = (size_t)(limit - address);
    }
    size_t count = 0;
    while (count < requested) {
        uint64_t bytes = available(memory->stack, address, required);
        for (size_t index = 0; !bytes && index < memory->region_count; ++index)
            bytes = available(memory->regions[index], address, required);
        if (!bytes) break;
        if (bytes >= requested - count) return requested;
        count += (size_t)bytes;
        address += bytes;
    }
    return count;
}

int guest_copy_in(const GuestMemory *memory, uint64_t address, void *out, size_t size) {
    if (guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_READ) != size) return -LINUX_EFAULT;
    if (size) memcpy(out, guest_memory_data(memory, address), size);
    return 0;
}

int guest_copy_out(const GuestMemory *memory, uint64_t address, const void *data, size_t size) {
    if (guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_WRITE) != size) return -LINUX_EFAULT;
    if (size) memcpy(guest_memory_data(memory, address), data, size);
    return 0;
}

int guest_copy_string(const GuestMemory *memory, uint64_t address, char *out, size_t capacity) {
    size_t size = guest_memory_prefix(memory, (GuestAddress){address}, capacity, GUEST_READ);
    const char *bytes = guest_memory_data(memory, address);
    const char *end = size ? memchr(bytes, 0, size) : NULL;
    if (!end) return size == capacity ? -LINUX_ENAMETOOLONG : -LINUX_EFAULT;
    memcpy(out, bytes, (size_t)(end - bytes) + 1);
    return 0;
}

int guest_copy_string_vector(const GuestMemory *memory, uint64_t address, char **vector, size_t slots,
                             char **cursor, size_t *remaining, size_t *count) {
    *count = 0;
    if (!address) return 0;
    for (size_t index = 0; index < slots; ++index) {
        uint64_t pointer;
        GuestAddress item = {address + index * sizeof(pointer)};
        if (item.value < address ||
            guest_memory_prefix(memory, item, sizeof(pointer), GUEST_READ) != sizeof(pointer))
            return -LINUX_EFAULT;
        memcpy(&pointer, guest_memory_data(memory, item.value), sizeof(pointer));
        if (!pointer) {
            *count = index;
            return 0;
        }
        if (!*remaining || index + 1 == slots) return -LINUX_E2BIG;
        int error = guest_copy_string(memory, pointer, *cursor, *remaining);
        if (error) return error == -LINUX_ENAMETOOLONG ? -LINUX_E2BIG : error;
        vector[index] = *cursor;
        size_t size = strlen(*cursor) + 1;
        *cursor += size;
        *remaining -= size;
    }
    return -LINUX_E2BIG;
}
