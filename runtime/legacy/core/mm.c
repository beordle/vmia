#include "mm.h"
#include "errno_map.h"

#include <stdlib.h>
#include <string.h>

int mm_find_region(const GuestMemory *memory, uint64_t addr, size_t *out_index) {
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        if (addr >= r.start.value && addr - r.start.value < r.size) {
            if (out_index) *out_index = i;
            return 1;
        }
    }
    return 0;
}

int mm_range_free(const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!size || size > UINT64_MAX - start) return 0;
    uint64_t end = start + size;
    if (memory->stack.size) {
        uint64_t sl = memory->stack.start.value;
        uint64_t sh = sl + memory->stack.size;
        if (sl < end && sh > start) return 0;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        uint64_t rl = memory->regions[i].start.value;
        uint64_t rh = rl + memory->regions[i].size;
        if (rl < end && rh > start) return 0;
    }
    return 1;
}

uint64_t mm_mapped_bytes(const GuestMemory *memory) {
    uint64_t bytes = memory->stack.size;
    for (size_t i = 0; i < memory->region_count; ++i) bytes += memory->regions[i].size;
    return bytes;
}

int mm_reserve_regions(GuestMemory *memory, size_t extra) {
    const size_t limit = SIZE_MAX / sizeof(*memory->regions);
    if (memory->region_count > limit || extra > limit - memory->region_count) return -LINUX_ENOMEM;
    size_t needed = memory->region_count + extra;
    if (needed <= memory->region_capacity) return 0;
    size_t capacity = memory->region_capacity ? memory->region_capacity : 16;
    while (capacity < needed) {
        if (capacity > limit / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    GuestRegion *regions = realloc(memory->regions, capacity * sizeof(*regions));
    if (!regions) return -LINUX_ENOMEM;
    memory->regions = regions;
    memory->region_capacity = capacity;
    return 0;
}

void mm_clear_regions(GuestMemory *memory) {
    free(memory->regions);
    memory->regions = NULL;
    memory->region_count = 0;
    memory->region_capacity = 0;
}

static void insert_region(GuestMemory *memory, size_t index, GuestRegion region) {
    GuestRegion *regions = memory->regions;
    memmove(regions + index + 1, regions + index,
            (memory->region_count - index) * sizeof(*regions));
    regions[index] = region;
    ++memory->region_count;
}

void mm_add_region(GuestMemory *memory, GuestRegion region) {
    size_t index = 0;
    while (index < memory->region_count && memory->regions[index].start.value < region.start.value)
        ++index;
    insert_region(memory, index, region);
}

static void split_region(GuestMemory *memory, uint64_t address) {
    size_t index;
    if (!mm_find_region(memory, address, &index)) return;
    GuestRegion *left = &memory->regions[index];
    uint64_t delta = address - left->start.value;
    if (!delta) return;
    GuestRegion right = *left;
    right.start.value = address;
    right.size -= delta;
    if (right.flags & GUEST_MAP_FILE) right.offset += delta;
    left->size = delta;
    insert_region(memory, index + 1, right);
}

void mm_remove_range(GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!size) return;
    uint64_t end = start + size;
    split_region(memory, start);
    split_region(memory, end);
    size_t used = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        if (region.start.value < start || region.start.value >= end) memory->regions[used++] = region;
    }
    memory->region_count = used;
}

void mm_protect_range(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions) {
    if (!size) return;
    uint64_t end = start + size;
    split_region(memory, start);
    split_region(memory, end);
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion *region = &memory->regions[i];
        if (region->start.value >= start && region->start.value < end) region->permissions = permissions;
    }
}

void mm_replace_region(GuestMemory *memory, GuestRegion region) {
    mm_remove_range(memory, region.start.value, region.size);
    mm_add_region(memory, region);
}

size_t mm_mapping_prefix(const GuestMemory *memory, GuestAddress start, size_t size,
                         unsigned permissions, unsigned flags) {
    size_t covered = 0;
    while (covered < size && covered <= UINT64_MAX - start.value) {
        uint64_t address = start.value + covered;
        size_t index;
        if (!mm_find_region(memory, address, &index)) break;
        GuestRegion region = memory->regions[index];
        if ((region.permissions & permissions) != permissions || (region.flags & flags) != flags) break;
        uint64_t available = region.size - (address - region.start.value);
        if (available >= size - covered) return size;
        covered += (size_t)available;
    }
    return covered;
}

unsigned mm_linux_prot_from_perms(unsigned perms) {
    return ((perms & GUEST_READ) ? 1u : 0u) |
           ((perms & GUEST_WRITE) ? 2u : 0u) |
           ((perms & GUEST_EXEC) ? 4u : 0u);
}

unsigned mm_perms_from_linux_prot(uint64_t protection) {
    return ((protection & 1u) ? GUEST_READ : 0u) |
           ((protection & 2u) ? GUEST_WRITE : 0u) |
           ((protection & 4u) ? GUEST_EXEC : 0u);
}

static int page_range(const GuestMemory *memory, uint64_t address, uint64_t length, uint64_t *rounded) {
    uint64_t mask = memory->page_size - 1;
    if (address & mask) return -LINUX_EINVAL;
    if (length > SIZE_MAX - mask) return -LINUX_ENOMEM;
    length = (length + mask) & ~mask;
    if (length > UINT64_MAX - address) return -LINUX_ENOMEM;
    *rounded = length;
    return 0;
}

int mm_prepare_map(const GuestMemory *memory, uint64_t protection, uint64_t offset, uint64_t *length) {
    if (!*length || (protection & ~UINT64_C(7)) ||
        (offset & (memory->page_size - 1)) || offset > INT64_MAX) return -LINUX_EINVAL;
    return page_range(memory, 0, *length, length) ? -LINUX_EINVAL : 0;
}

int mm_prepare_protect(const GuestMemory *memory, uint64_t address, uint64_t protection, uint64_t *length) {
    uint64_t rounded;
    int error = page_range(memory, address, *length, &rounded);
    if (error) return error;
    if (rounded && (protection & ~UINT64_C(7))) return -LINUX_EINVAL;
    *length = rounded;
    return 0;
}

int mm_prepare_unmap(const GuestMemory *memory, uint64_t address, uint64_t *length) {
    if (!*length || page_range(memory, address, *length, length)) return -LINUX_EINVAL;
    return 0;
}

int mm_validate_mremap(const GuestMemory *memory,
                       uint64_t old_addr, uint64_t old_size, uint64_t new_size,
                       uint64_t flags, uint64_t new_addr,
                       uint64_t *aligned_old, uint64_t *aligned_new,
                       unsigned *out_perms) {
    uint64_t mask = (uint64_t)(memory->page_size - 1);
    if ((old_addr & mask) || !old_size || !new_size) return -LINUX_EINVAL;
    if (flags & ~(uint64_t)(LINUX_MREMAP_MAYMOVE | LINUX_MREMAP_FIXED)) return -LINUX_EINVAL;
    if ((flags & LINUX_MREMAP_FIXED) && !(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_EINVAL;
    if (old_size > SIZE_MAX - mask || new_size > SIZE_MAX - mask) return -LINUX_ENOMEM;

    uint64_t a_old = (old_size + mask) & ~mask;
    uint64_t a_new = (new_size + mask) & ~mask;
    if (a_old > UINT64_MAX - old_addr) return -LINUX_EFAULT;

    if (flags & LINUX_MREMAP_FIXED) {
        if ((new_addr & mask) || !new_addr || a_new > UINT64_MAX - new_addr) return -LINUX_EINVAL;
        // Linux rejects overlapping source and MREMAP_FIXED destination ranges.
        if (new_addr < old_addr + a_old && new_addr + a_new > old_addr) return -LINUX_EINVAL;
    }

    if (mm_mapping_prefix(memory, (GuestAddress){old_addr}, (size_t)a_old, 0, GUEST_MAP_ANONYMOUS) != a_old)
        return -LINUX_EFAULT;

    size_t idx = 0;
    if (!mm_find_region(memory, old_addr, &idx)) return -LINUX_EFAULT;
    if (aligned_old) *aligned_old = a_old;
    if (aligned_new) *aligned_new = a_new;
    if (out_perms) *out_perms = memory->regions[idx].permissions;
    return 0;
}

void mm_copy_readable(const GuestMemory *memory, void *dst_host, uint64_t src_guest, uint64_t bytes) {
    unsigned char *dst = (unsigned char *)dst_host;
    uint64_t end = src_guest + bytes;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        if (!(r.permissions & GUEST_READ)) continue;
        uint64_t rl = r.start.value, rh = rl + r.size;
        if (rl >= end || rh <= src_guest) continue;
        uint64_t from = rl > src_guest ? rl : src_guest;
        uint64_t to = rh < end ? rh : end;
        memcpy(dst + (from - src_guest), guest_memory_data(memory, from), (size_t)(to - from));
    }
}
