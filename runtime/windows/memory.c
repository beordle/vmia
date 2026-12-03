#include "memory.h"
#include "../core/errno_map.h"
#include "../core/mm.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

struct WindowsAllocation {
    uintptr_t base;
    size_t size;
    WindowsAllocation *next;
};

#if defined(__x86_64__)
// MAP_32BIT asks for memory below 2 GiB, which is outside the arena: such a mmap fails with
// ENOMEM, as it does on Linux when the low 2 GiB are full.
static const uint64_t map_32bit_limit = UINT64_C(0x80000000);
#else
static const uint64_t map_32bit_limit = 0; // the guest ABI has no MAP_32BIT
#endif

static uint64_t granularity(void) {
    static volatile uint64_t unit;
    if (!unit) {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        unit = system.dwAllocationGranularity;
    }
    return unit;
}

// A loader's reservation, for mm_place_with: VirtualAlloc's arguments and result.
typedef struct {
    unsigned long type, protection;
    void *base;
} LoaderAllocation;

// Reserves whole units, so that guest mappings the layout puts in the rest of the last one can
// use it (reserve below).
static int take_reservation(void *context, uint64_t start, uint64_t size) {
    LoaderAllocation *allocation = context;
    uint64_t unit = granularity(), span = (size + unit - 1) & ~(unit - 1);
    void *base = VirtualAlloc((void *)(uintptr_t)start, (size_t)span, MEM_RESERVE, PAGE_NOACCESS);
    if (!base) return -LINUX_EEXIST; // the host's memory, or the program an execve replaces
    if ((allocation->type & MEM_COMMIT) && VirtualAlloc(base, (size_t)size, MEM_COMMIT, allocation->protection) != base) {
        VirtualFree(base, 0, MEM_RELEASE);
        return -LINUX_ENOMEM;
    }
    allocation->base = base;
    return 0;
}

void *windows_guest_alloc(const GuestMemory *memory, uint64_t hint, size_t size, unsigned long type,
                          unsigned long protection) {
    LoaderAllocation allocation = {type, protection, NULL};
    return mm_place_with(memory, hint, size, take_reservation, &allocation) < 0 ? NULL : allocation.base;
}

int windows_reservation_of(uint64_t address, uint64_t reservation[2]) {
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery((void *)(uintptr_t)address, &info, sizeof(info)) || info.State == MEM_FREE) return 0;
    uintptr_t base = (uintptr_t)info.AllocationBase, end = base;
    while (VirtualQuery((void *)end, &info, sizeof(info)) && (uintptr_t)info.AllocationBase == base &&
           info.State != MEM_FREE)
        end = (uintptr_t)info.BaseAddress + info.RegionSize;
    reservation[0] = base;
    reservation[1] = end - base;
    return end > base;
}

// Each pass below walks [start, end) in runs, the pages VirtualQuery describes alike (one
// allocation, or one free block; one state and protection), because VirtualAlloc, VirtualFree
// and VirtualProtect each work inside one allocation. `run` describes the pages from `at` to
// `*to`, which is clipped to `end`.
static int next_run(uint64_t at, uint64_t end, MEMORY_BASIC_INFORMATION *run, uint64_t *to) {
    if (!VirtualQuery((void *)(uintptr_t)at, run, sizeof(*run))) return -LINUX_ENOMEM;
    uint64_t run_end = (uintptr_t)run->BaseAddress + run->RegionSize;
    *to = run_end < end ? run_end : end;
    return 0;
}

// Unmaps the file views in [start, end). A view that reaches outside the range cannot be cut,
// and an executable image is not the guest's: both are -LINUX_EINVAL.
static int unmap_views(uint64_t start, uint64_t end) {
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State == MEM_FREE || run.Type == MEM_PRIVATE) continue;
        uint64_t view[2];
        if (run.Type != MEM_MAPPED || !windows_reservation_of(at, view) || view[0] < start ||
            view[1] > end - view[0] || !UnmapViewOfFile((void *)(uintptr_t)view[0]))
            return -LINUX_EINVAL;
    }
    return 0;
}

// Reserves the free address space in [start, end), in whole allocation units, and lists the new
// reservations in `allocations`. Reserved private memory there is taken as the guest's.
// -LINUX_EEXIST when part of the range belongs to something else.
static int reserve(WindowsAllocation **allocations, uint64_t start, uint64_t end) {
    uint64_t unit = granularity();
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State != MEM_FREE) {
            if (run.Type != MEM_PRIVATE) return -LINUX_EEXIST;
            continue;
        }
        // VirtualQuery describes the free block from `at`'s page on, wherever the block starts.
        uint64_t free_high = (uintptr_t)run.BaseAddress + run.RegionSize;
        uint64_t low = at & ~(unit - 1), high = (to + unit - 1) & ~(unit - 1);
        // The unit's start belongs to a reservation that ends inside it: nothing can start there.
        MEMORY_BASIC_INFORMATION head;
        if (low < at && (!VirtualQuery((void *)(uintptr_t)low, &head, sizeof(head)) || head.State != MEM_FREE ||
                         (uintptr_t)head.BaseAddress + head.RegionSize < at))
            return -LINUX_EEXIST;
        if (high > free_high) high = free_high;
        WindowsAllocation *allocation = malloc(sizeof(*allocation));
        if (!allocation) return -LINUX_ENOMEM;
        if (VirtualAlloc((void *)(uintptr_t)low, (size_t)(high - low), MEM_RESERVE, PAGE_NOACCESS) !=
            (void *)(uintptr_t)low) {
            free(allocation);
            return -LINUX_EEXIST;
        }
        *allocation = (WindowsAllocation){(uintptr_t)low, (size_t)(high - low), *allocations};
        *allocations = allocation;
    }
    return 0;
}

// Gives the reserved range [start, end) new zero-filled pages with `protection`, or leaves it
// uncommitted when `protection` is 0.
static int renew(uint64_t start, uint64_t end, DWORD protection) {
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(at, end, &run, &to)) return -LINUX_ENOMEM;
        void *address = (void *)(uintptr_t)at;
        if (run.State == MEM_COMMIT && !VirtualFree(address, (size_t)(to - at), MEM_DECOMMIT)) return -LINUX_ENOMEM;
        if (protection && VirtualAlloc(address, (size_t)(to - at), MEM_COMMIT, protection) != address)
            return -LINUX_ENOMEM;
    }
    return 0;
}

// Sets `protection` on the reserved range [start, end), committing what is not committed yet;
// uncommitted pages only read as zero, as fresh pages do. With `lazy`, pages that stay without
// access are left uncommitted.
static int set_protection(uint64_t start, uint64_t end, DWORD protection, int lazy) {
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(at, end, &run, &to)) return -LINUX_ENOMEM;
        void *address = (void *)(uintptr_t)at;
        DWORD previous;
        if (run.State == MEM_FREE) return -LINUX_ENOMEM;
        if (run.State == MEM_RESERVE) {
            if (lazy && protection == PAGE_NOACCESS) continue;
            if (VirtualAlloc(address, (size_t)(to - at), MEM_COMMIT, protection) != address) return -LINUX_ENOMEM;
        } else if (!VirtualProtect(address, (size_t)(to - at), protection, &previous)) {
            return -LINUX_ENOMEM;
        }
    }
    return 0;
}

int windows_commit(uint64_t start, uint64_t size, unsigned long protection) {
    return set_protection(start, start + size, protection, 0);
}

// Private memory in [start, end) reads as zero afterwards and keeps its protection.
static int discard(uint64_t start, uint64_t end) {
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State != MEM_COMMIT) continue;
        if (run.Type != MEM_PRIVATE) return -LINUX_EINVAL;
        void *address = (void *)(uintptr_t)at;
        size_t size = (size_t)(to - at);
        // Clearing a small writable run in place is cheaper than giving its pages back.
        if ((run.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) && size < ((size_t)1 << 20)) {
            memset(address, 0, size);
            continue;
        }
        if (!VirtualFree(address, size, MEM_DECOMMIT)) return -LINUX_ENOMEM;
        if (run.Protect != PAGE_NOACCESS && VirtualAlloc(address, size, MEM_COMMIT, run.Protect) != address)
            return -LINUX_ENOMEM;
    }
    return 0;
}

// Whether a guest mapping other than [start, end) lies in [low, high).
static int holds_mapping(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t start, uint64_t end) {
    for (size_t index = 0; index <= memory->region_count; ++index) {
        GuestRegion region = index < memory->region_count ? memory->regions[index] : memory->stack;
        uint64_t from = region.start.value > low ? region.start.value : low;
        uint64_t to = region.start.value + region.size < high ? region.start.value + region.size : high;
        if (region.size && from < to && (from < start || to > end)) return 1;
    }
    return 0;
}

static DWORD host_protection(unsigned access) {
    if (access & GUEST_EXEC) {
        if (access & GUEST_WRITE) return PAGE_EXECUTE_READWRITE;
        return access & GUEST_READ ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    }
    if (access & GUEST_WRITE) return PAGE_READWRITE;
    return access & GUEST_READ ? PAGE_READONLY : PAGE_NOACCESS;
}

// ---- The host's side of core/mm.h -----------------------------------------------------------------

static int host_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    uint64_t end = start + size;
    int error = unmap_views(start, end);
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; !error && at < end; at = to) {
        if (next_run(at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State == MEM_COMMIT && !VirtualFree((void *)(uintptr_t)at, (size_t)(to - at), MEM_DECOMMIT))
            error = -LINUX_ENOMEM;
    }
    // The region list still has [start, end): a reservation is unused when it holds nothing else.
    for (WindowsAllocation **slot = space->context; *slot;) {
        WindowsAllocation *allocation = *slot;
        uint64_t low = allocation->base, high = low + allocation->size;
        if (low < end && high > start && !holds_mapping(space->memory, low, high, start, end)) {
            VirtualFree((void *)allocation->base, 0, MEM_RELEASE);
            *slot = allocation->next;
            free(allocation);
        } else {
            slot = &allocation->next;
        }
    }
    return error;
}

static int host_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    // A shared mapping would have to be a section to reach a fork child.
    if (flags & MM_SHARED) return -LINUX_ENOSYS;
    if (source && !source->contents) return -LINUX_ENODEV;
    uint64_t end = start + size;
    DWORD protection = host_protection(access);
    int error = flags & MM_REPLACE ? unmap_views(start, end) : 0;
    if (!error) error = reserve(space->context, start, end);
    if (!error) error = renew(start, end, source ? PAGE_READWRITE : access ? protection : 0);
    if (!error && source) {
        if (offset < source->length) {
            uint64_t available = source->length - offset;
            memcpy((void *)(uintptr_t)start, (const unsigned char *)source->contents + offset,
                   (size_t)(available < size ? available : size));
        }
        if (protection != PAGE_READWRITE) error = set_protection(start, end, protection, 0);
    }
    if (error) {
        if (!(flags & MM_REPLACE)) host_unmap(space, start, size);
        return error == -LINUX_EEXIST && (flags & MM_REPLACE) ? -LINUX_ENOMEM : error;
    }
    if ((access & GUEST_EXEC) && !FlushInstructionCache(GetCurrentProcess(), (void *)(uintptr_t)start, (size_t)size))
        return -LINUX_EIO;
    return 0;
}

static int host_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)space;
    int error = set_protection(start, start + size, host_protection(access), 1);
    if (!error && (access & GUEST_EXEC) &&
        !FlushInstructionCache(GetCurrentProcess(), (void *)(uintptr_t)start, (size_t)size))
        error = -LINUX_EIO;
    return error;
}

static int host_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    (void)space;
    enum { MADV_DONTNEED = 4, MADV_FREE = 8, MADV_REMOVE = 9, MADV_DONTNEED_LOCKED = 24 };
    switch (advice) {
    case MADV_DONTNEED: case MADV_FREE: case MADV_DONTNEED_LOCKED: return discard(start, start + size);
    case MADV_REMOVE: return -LINUX_EINVAL; // it needs shared memory, which there is none of
    default: return 0; // the rest are hints
    }
}

static const MmHost windows_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise,
};

static MmSpace space_of(GuestMemory *memory, WindowsAllocation **allocations) {
    return (MmSpace){.memory = memory, .low = MM_ARENA, .high = MM_ARENA_END,
                     .map_32bit_limit = map_32bit_limit, .host = &windows_host, .context = allocations};
}

MmSpace windows_memory_space(GuestMemory *memory, WindowsAllocation **allocations) {
    return space_of(memory, allocations);
}

int windows_memory_untouched(uint64_t start, uint64_t size, unsigned char *map) {
    uint64_t page = 4096, end = start + size;
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(at, end, &run, &to)) return -LINUX_ENOMEM;
        memset(map + (at - start) / page, run.State != MEM_COMMIT, (size_t)((to - at + page - 1) / page));
    }
    return 0;
}

int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]) {
    enum { MAP_ANONYMOUS = 0x20 };
    if (!(args[3] & MAP_ANONYMOUS)) return -LINUX_ENODEV;
    MmSpace space = space_of(memory, allocations);
    return mm_map(&space, args, NULL);
}

int64_t windows_mmap_copy(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6],
                          const void *contents, uint64_t length) {
    MmSource source = {.host_file = -1, .contents = contents, .length = length};
    MmSpace space = space_of(memory, allocations);
    return mm_map(&space, args, &source);
}

int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]) {
    MmSpace space = space_of(memory, allocations);
    return mm_remap(&space, args);
}

int windows_mprotect(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection) {
    MmSpace space = space_of(memory, NULL);
    return mm_protect(&space, start, size, protection);
}

int windows_madvise(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t advice) {
    MmSpace space = space_of(memory, NULL);
    return mm_advise(&space, start, size, advice);
}

int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size) {
    MmSpace space = space_of(memory, allocations);
    return mm_unmap(&space, start, size);
}

int windows_mincore(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t vector) {
    MmSpace space = space_of(memory, NULL);
    return mm_mincore(&space, start, size, vector);
}

uint64_t windows_brk(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t *brk,
                     uint64_t request) {
    MmSpace space = space_of(memory, allocations);
    return mm_brk(&space, start, brk, request);
}

void windows_release_allocations(WindowsAllocation *allocations) {
    while (allocations) {
        WindowsAllocation *next = allocations->next;
        VirtualFree((void *)allocations->base, 0, MEM_RELEASE);
        free(allocations);
        allocations = next;
    }
}

size_t windows_allocations_list(const WindowsAllocation *allocations, uint64_t (*out)[2], size_t capacity) {
    size_t count = 0;
    for (; allocations; allocations = allocations->next, ++count)
        if (count < capacity) {
            out[count][0] = allocations->base;
            out[count][1] = allocations->size;
        }
    return count;
}

void windows_allocations_keep(WindowsAllocation **allocations, uint64_t start, uint64_t size) {
    for (WindowsAllocation **slot = allocations; *slot;) {
        WindowsAllocation *allocation = *slot;
        if (allocation->base < start + size && allocation->base + allocation->size > start) {
            *slot = allocation->next;
            free(allocation);
        } else {
            slot = &allocation->next;
        }
    }
}

WindowsAllocation *windows_allocations_adopt(const uint64_t (*list)[2], size_t count) {
    WindowsAllocation *allocations = NULL;
    while (count--) {
        WindowsAllocation *allocation = malloc(sizeof(*allocation));
        if (!allocation) break;
        *allocation = (WindowsAllocation){(uintptr_t)list[count][0], (size_t)list[count][1], allocations};
        allocations = allocation;
    }
    return allocations;
}
