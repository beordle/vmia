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

unsigned mm_linux_prot_from_perms(unsigned perms) {
    return ((perms & GUEST_READ) ? 1u : 0u) |
           ((perms & GUEST_WRITE) ? 2u : 0u) |
           ((perms & GUEST_EXEC) ? 4u : 0u);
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

    GuestMemory without_stack = *memory;
    without_stack.stack.size = 0;
    if (guest_memory_prefix(&without_stack, (GuestAddress){old_addr}, (size_t)a_old, GUEST_ANONYMOUS) != a_old)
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

enum { RECORD_MAP, RECORD_UNMAP, RECORD_PROTECT };

// Rebuilds the region list with [start, end) changed by `mode`. A region that straddles a bound
// splits in two, so the new list has at most two more entries than the old one.
static int record(GuestMemory *memory, uint64_t start, uint64_t size, int mode, unsigned bits) {
    if (!size || size > UINT64_MAX - start) return -LINUX_EINVAL;
    uint64_t end = start + size;
    size_t count = memory->region_count;
    if (count > SIZE_MAX / sizeof(GuestRegion) - 3) return -LINUX_ENOMEM;
    GuestRegion *updated = malloc((count + 3) * sizeof(*updated));
    if (!updated) return -LINUX_ENOMEM;
    const unsigned access = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        GuestRegion r = memory->regions[i];
        uint64_t low = r.start.value, high = low + r.size;
        if (low >= end || high <= start) {
            updated[used++] = r;
            continue;
        }
        uint64_t from = low > start ? low : start, to = high < end ? high : end;
        if (low < from) updated[used++] = (GuestRegion){{low}, from - low, r.permissions};
        if (mode == RECORD_PROTECT)
            updated[used++] = (GuestRegion){{from}, to - from, (r.permissions & ~access) | (bits & access)};
        if (high > to) updated[used++] = (GuestRegion){{to}, high - to, r.permissions};
    }
    if (mode == RECORD_MAP) updated[used++] = (GuestRegion){{start}, size, bits};
    free(memory->regions);
    memory->regions = updated;
    memory->region_count = used;
    return 0;
}

int mm_record_map(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions) {
    return record(memory, start, size, RECORD_MAP, permissions);
}

int mm_record_unmap(GuestMemory *memory, uint64_t start, uint64_t size) {
    return record(memory, start, size, RECORD_UNMAP, 0);
}

int mm_record_protect(GuestMemory *memory, uint64_t start, uint64_t size, unsigned access) {
    return record(memory, start, size, RECORD_PROTECT, access);
}

static int overlaps(GuestRegion region, uint64_t start, uint64_t end) {
    return region.size && region.start.value < end && region.start.value + region.size > start;
}

uint64_t mm_find_free(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t size) {
    if (!size || high < low || size > high - low) return 0;
    uint64_t candidate = high - size;
    for (;;) {
        // Move below the lowest mapping that overlaps the candidate; every step lowers it.
        uint64_t limit = candidate + size;
        uint64_t lowest = limit;
        if (overlaps(memory->stack, candidate, limit)) lowest = memory->stack.start.value;
        for (size_t i = 0; i < memory->region_count; ++i)
            if (overlaps(memory->regions[i], candidate, limit) && memory->regions[i].start.value < lowest)
                lowest = memory->regions[i].start.value;
        if (lowest == limit) return candidate;
        uint64_t mask = memory->page_size - 1;
        lowest &= ~mask;
        if (lowest < low || lowest - low < size) return 0;
        candidate = lowest - size;
    }
}
