#include "memory_x86_64.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdlib.h>
#include <sys/mman.h>

#include "core/errno_map.h"
#include "host/posix/host_file.h"

static int protection(unsigned access) {
    return (access & GUEST_READ ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// A reservation may be reused by its guest, including holes left by munmap.
static int reserved(uint64_t start, uint64_t end, uint64_t low, uint64_t high) {
    if (end <= low || start >= high || low == high) return 0;
    return start >= low && end <= high ? 1 : -1;
}

static int map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
               const MmSource *source, uint64_t offset) {
    if (start < space->low || start >= space->high || size > space->high - start) return -LINUX_ENOMEM;
    if (offset > INT64_MAX) return -LINUX_EOVERFLOW;
    const DarwinX86Memory *address_space = space->context;
    const MmSpace *arena = &address_space->space;
    uint64_t end = start + size;
    int arena_range = reserved(start, end, arena->low, arena->high);
    int fixed_range = reserved(start, end, address_space->fixed_start,
                               address_space->fixed_start + address_space->fixed_size);
    if (arena_range < 0 || fixed_range < 0) return -LINUX_ENOMEM;
    int outside = !arena_range && !fixed_range;
    // Outside the placement arena a new range needs a non-overwriting reservation.
    int unowned = outside && mm_range_free(space->memory, start, size);
    if (unowned) {
        mach_vm_address_t address = start;
        if (mach_vm_allocate(mach_task_self(), &address, size, VM_FLAGS_FIXED))
            return -LINUX_EEXIST;
    } else if (outside) {
        uint64_t cursor = start;
        while (cursor < end) {
            size_t index;
            if (!mm_find_region(space->memory, cursor, &index)) return -LINUX_ENOMEM;
            GuestRegion region = space->memory->regions[index];
            cursor = region.start.value + region.size;
        }
    }
    int map_flags = MAP_FIXED | (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (source ? 0 : MAP_ANON);
    void *mapped = mmap((void *)(uintptr_t)start, size, protection(access), map_flags,
                        source ? (int)source->host_file : -1, (off_t)offset);
    if (mapped != MAP_FAILED) return 0;
    int error = -linux_errno_from_posix(errno);
    if (unowned) munmap((void *)(uintptr_t)start, size);
    return error;
}

static int unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    const DarwinX86Memory *address_space = space->context;
    const MmSpace *arena = &address_space->space;
    uint64_t end = start + size;
    int arena_range = reserved(start, end, arena->low, arena->high);
    int fixed_range = reserved(start, end, address_space->fixed_start,
                               address_space->fixed_start + address_space->fixed_size);
    if (arena_range < 0 || fixed_range < 0) return -LINUX_EINVAL;
    if (arena_range || fixed_range) return map(space, start, size, 0, 0, NULL, 0);
    for (size_t i = 0; i < space->memory->region_count; ++i) {
        GuestRegion region = space->memory->regions[i];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end) break;
        if (high <= start) continue;
        if (low < start) low = start;
        if (high > end) high = end;
        if (munmap((void *)(uintptr_t)low, high - low)) return -linux_errno_from_posix(errno);
    }
    GuestRegion stack = space->memory->stack;
    if (stack.size && start <= stack.start.value && end >= stack.start.value + stack.size)
        munmap((void *)(uintptr_t)(stack.start.value - space->memory->page_size),
               stack.size + space->memory->page_size);
    return 0;
}

static int protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)space;
    return mprotect((void *)(uintptr_t)start, size, protection(access)) ? -linux_errno_from_posix(errno) : 0;
}

static int advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    static const int hints[] = {MADV_NORMAL, MADV_RANDOM, MADV_SEQUENTIAL, MADV_WILLNEED};
    if (advice < sizeof(hints) / sizeof(*hints))
        return madvise((void *)(uintptr_t)start, size, hints[advice]) ? -linux_errno_from_posix(errno) : 0;

    enum { DONTNEED = 4, FREE = 8, DONTNEED_LOCKED = 24 };
    if (advice != DONTNEED && advice != FREE && advice != DONTNEED_LOCKED) return -LINUX_EINVAL;
    uint64_t end = start + size;
    while (start < end) {
        size_t index;
        if (!mm_find_region(space->memory, start, &index)) return -LINUX_ENOMEM;
        GuestRegion region = space->memory->regions[index];
        uint64_t limit = region.start.value + region.size;
        uint64_t length = (end < limit ? end : limit) - start;
        if ((region.permissions & (GUEST_ANONYMOUS | GUEST_SHARED)) == GUEST_ANONYMOUS) {
            // Darwin's MADV_DONTNEED is a paging hint. Linux requires zeroes for private anonymous memory.
            int error = map(space, start, length, mm_host_access(region.permissions), 0, NULL, 0);
            if (error) return error;
        } else {
            if (!(region.permissions & GUEST_SHARED) || advice == FREE) return -LINUX_EINVAL;
            if (madvise((void *)(uintptr_t)start, length, MADV_DONTNEED)) return -linux_errno_from_posix(errno);
        }
        start += length;
    }
    return 0;
}

static const MmHost darwin_host = {.map = map, .unmap = unmap, .protect = protect, .advise = advise};

int darwin_x86_memory_init(DarwinX86Memory *address_space, GuestMemory *memory) {
    // Leave room near the image for the shadow engine's code banks.
    const size_t size = 512u << 20;
    uint64_t start = 0;
    for (size_t i = 0; i < 32; ++i) {
        mach_vm_address_t candidate = MM_ARENA_PROGRAMS + i * (UINT64_C(1) << 30);
        if (!mach_vm_allocate(mach_task_self(), &candidate, size, VM_FLAGS_FIXED)) {
            start = candidate;
            break;
        }
    }
    if (!start) return -LINUX_ENOMEM;
    if (mprotect((void *)(uintptr_t)start, size, PROT_NONE)) {
        int error = -linux_errno_from_posix(errno);
        munmap((void *)(uintptr_t)start, size);
        return error;
    }
    *address_space = (DarwinX86Memory){
        .space = {.memory = memory, .low = start, .high = start + size, .use_window_arena = 1,
                  .map_32bit_limit = UINT64_C(0x80000000), .host = &darwin_host, .context = address_space},
    };
    return 0;
}

void darwin_x86_memory_destroy(DarwinX86Memory *address_space) {
    const MmSpace *space = &address_space->space;
    GuestMemory *memory = space->memory;
    if (!memory) return;
    if (memory->stack.size) {
        uint64_t guard = memory->stack.start.value - memory->page_size;
        munmap((void *)(uintptr_t)guard, memory->stack.size + memory->page_size);
    }
    uint64_t fixed_start = address_space->fixed_start;
    uint64_t fixed_end = fixed_start + address_space->fixed_size;
    unsigned fixed_index = fixed_start > space->low;
    uint64_t reserved_start[2], reserved_end[2];
    reserved_start[fixed_index] = fixed_start;
    reserved_end[fixed_index] = fixed_end;
    reserved_start[!fixed_index] = space->low;
    reserved_end[!fixed_index] = space->high;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        uint64_t start = region.start.value, end = start + region.size;
        // Region bookkeeping can coalesce adjacent mappings across reservation boundaries.
        for (size_t j = 0; j < 2 && start < end; ++j) {
            if (!reserved(start, end, reserved_start[j], reserved_end[j])) continue;
            if (start < reserved_start[j])
                munmap((void *)(uintptr_t)start, reserved_start[j] - start);
            start = reserved_end[j];
        }
        if (start < end) munmap((void *)(uintptr_t)start, end - start);
    }
    if (address_space->fixed_size)
        munmap((void *)(uintptr_t)address_space->fixed_start, address_space->fixed_size);
    if (space->high > space->low)
        munmap((void *)(uintptr_t)space->low, space->high - space->low);
    free(memory->regions);
    *memory = (GuestMemory){.page_size = memory->page_size};
    *address_space = (DarwinX86Memory){0};
}

static int64_t map_guest(const MmSpace *space, const GuestFdTable *files, const uint64_t args[6]) {
    if (args[3] & LINUX_MAP_ANONYMOUS) return mm_map(space, args, NULL);
    const GuestFdResource *resource = guest_fd_get(files, (int)(uint32_t)args[4]);
    if (!resource) return -LINUX_EBADF;
    int fd = host_file_fd(guest_resource_host_file(resource));
    if (fd < 0) return -LINUX_ENODEV;
    MmSource source = {.host_file = fd};
    return mm_map(space, args, &source);
}

int64_t darwin_x86_memory_call(DarwinX86Memory *address_space, const GuestFdTable *files,
                              GuestOperation op, const uint64_t args[6]) {
    const MmSpace *space = &address_space->space;
    MmSpace full = *space;
    full.low = UINT64_C(0x1000);
    full.high = UINT64_C(1) << 47;
    switch (op) {
    case GUEST_MMAP: {
        enum { MAP_FIXED_LINUX = 0x10, MAP_FIXED_NOREPLACE_LINUX = 0x100000, MAP_32BIT_LINUX = 0x40 };
        if (args[3] & (MAP_FIXED_LINUX | MAP_FIXED_NOREPLACE_LINUX)) return map_guest(&full, files, args);
        if (args[3] & MAP_32BIT_LINUX) {
            MmSpace low = full;
            low.low = UINT64_C(0x40000000);
            low.high = low.map_32bit_limit;
            return map_guest(&low, files, args);
        }
        return map_guest(space, files, args);
    }
    case GUEST_MUNMAP: return mm_unmap(&full, args[0], args[1]);
    case GUEST_MPROTECT: return mm_protect(&full, args[0], args[1], args[2]);
    case GUEST_MREMAP: return mm_remap(space, args);
    case GUEST_MSYNC: return mm_sync(&full, args[0], args[1], args[2]);
    case GUEST_MADVISE: return mm_advise(&full, args[0], args[1], args[2]);
    case GUEST_MINCORE: return mm_mincore(&full, args[0], args[1], args[2]);
    case GUEST_BRK: return (int64_t)mm_brk(space, address_space->heap_start, &address_space->brk, args[0]);
    default: return -LINUX_ENOSYS;
    }
}
