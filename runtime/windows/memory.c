#include "memory.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

struct WindowsAllocation {
    uintptr_t base;
    size_t size;
    WindowsAllocation *next;
};

static unsigned guest_permissions(uint64_t protection) {
    return (protection & 1 ? GUEST_READ : 0) | (protection & 2 ? GUEST_READ | GUEST_WRITE : 0) |
           (protection & 4 ? GUEST_EXEC : 0);
}

static DWORD host_protection(uint64_t protection) {
    if (protection & 4) {
        if (protection & 2) return PAGE_EXECUTE_READWRITE;
        return protection & 1 ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    }
    if (protection & 2) return PAGE_READWRITE;
    return protection & 1 ? PAGE_READONLY : PAGE_NOACCESS;
}

static int protect_memory(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection, int replace);

int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]) {
    if (args[2] & ~UINT64_C(7)) return -13;
    uint64_t flags = args[3] & ~UINT64_C(0x24000);
    if ((flags != 0x22 && flags != 0x32) || args[5]) return -38;
    size_t mask = memory->page_size - 1;
    if (!args[1] || args[1] > SIZE_MAX - mask) return -22;
    size_t size = (args[1] + mask) & ~mask;
    if (flags == 0x32) {
        if ((args[0] & mask) || !args[0] || size > UINT64_MAX - args[0]) return -22;
        if (args[2] & 4) return -13;
        for (WindowsAllocation *entry = *allocations; entry; entry = entry->next) {
            uint64_t offset = args[0] - entry->base;
            if (offset >= entry->size || size > entry->size - offset) continue;
            int result = protect_memory(memory, args[0], size, args[2], 1);
            return result ? result : (int64_t)args[0];
        }
        return -12;
    }
    if (memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -12;
    WindowsAllocation *allocation = malloc(sizeof(*allocation));
    if (!allocation) return -12;
    GuestRegion *regions = realloc(memory->regions, (memory->region_count + 1) * sizeof(*regions));
    if (!regions) { free(allocation); return -12; }
    memory->regions = regions;
    DWORD allocation_type = args[2] ? MEM_RESERVE | MEM_COMMIT : MEM_RESERVE;
    void *base = NULL;
    if (args[0]) {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        size_t alignment_mask = system.dwAllocationGranularity - 1;
        if (args[0] <= UINTPTR_MAX - alignment_mask) {
            uintptr_t address = (args[0] + alignment_mask) & ~alignment_mask;
            base = VirtualAlloc((void *)address, size, allocation_type, host_protection(args[2]));
        }
    }
    if (!base) base = VirtualAlloc(NULL, size, allocation_type, host_protection(args[2]));
    if (!base) { free(allocation); return -12; }
    *allocation = (WindowsAllocation){(uintptr_t)base, size, *allocations};
    *allocations = allocation;
    memory->regions[memory->region_count++] = (GuestRegion){{(uintptr_t)base}, size,
        guest_permissions(args[2]) | GUEST_ANONYMOUS};
    return (intptr_t)base;
}

static int protect_memory(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection, int replace) {
    uint64_t mask = memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    if (protection & ~UINT64_C(7)) return -13;
    if (!size) return 0;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    uint64_t end = start + size;
    GuestMemory without_stack = *memory;
    without_stack.stack.size = 0;
    if (guest_memory_prefix(&without_stack, (GuestAddress){start}, (size_t)size,
                            replace ? GUEST_ANONYMOUS : 0) != size)
        return -12;
    size_t count = memory->region_count;
    if (count >= SIZE_MAX / sizeof(GuestRegion) - 2) return -12;
    GuestRegion *updated = malloc((count + 2) * sizeof(*updated));
    if (!updated) return -12;
    size_t used = 0;
    int needs_commit = 0, has_access = 0;
    for (size_t index = 0; index < count; ++index) {
        GuestRegion region = memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) {
            updated[used++] = region;
            continue;
        }
        if (!(region.permissions & GUEST_ANONYMOUS) &&
            ((region.permissions & GUEST_EXEC) || (protection & 4))) {
            free(updated);
            return -13;
        }
        if (replace && region.permissions & GUEST_EXEC) {
            free(updated);
            return -13;
        }
        if (region.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC)) has_access = 1;
        else if (region.permissions & GUEST_ANONYMOUS) needs_commit = 1;
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        if (low < from) updated[used++] = (GuestRegion){{low}, from - low, region.permissions};
        updated[used++] = (GuestRegion){{from}, to - from,
            guest_permissions(protection) | (region.permissions & GUEST_ANONYMOUS)};
        if (high > to) updated[used++] = (GuestRegion){{to}, high - to, region.permissions};
    }
    void *address = (void *)(uintptr_t)start;
    DWORD previous;
    if ((protection & 4) &&
        !FlushInstructionCache(GetCurrentProcess(), address, (size_t)size)) {
        free(updated);
        return -5;
    }
    if (replace) {
        if (VirtualAlloc(address, (size_t)size, MEM_COMMIT, PAGE_READWRITE) != address) {
            free(updated);
            return -12;
        }
        if (!VirtualProtect(address, (size_t)size, PAGE_READWRITE, &previous)) {
            if (needs_commit) ExitProcess(125);
            free(updated);
            return -12;
        }
        memset(address, 0, (size_t)size);
        if (protection != 3 && !VirtualProtect(address, (size_t)size, host_protection(protection), &previous))
            ExitProcess(125);
    } else if (protection || has_access) {
        DWORD native = host_protection(protection);
        if (needs_commit && VirtualAlloc(address, (size_t)size, MEM_COMMIT, native) != address) {
            free(updated);
            return -12;
        }
        if (!VirtualProtect(address, (size_t)size, native, &previous)) {
            if (needs_commit) ExitProcess(125);
            free(updated);
            return -12;
        }
    }
    free(memory->regions);
    memory->regions = updated;
    memory->region_count = used;
    return 0;
}

int windows_mprotect(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection) {
    return protect_memory(memory, start, size, protection, 0);
}

int windows_madvise(const GuestMemory *memory, uint64_t start, uint64_t size, uint64_t advice) {
    uint64_t mask = memory->page_size - 1;
    if ((start & mask) || size > UINT64_MAX - mask) return -22;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    if (guest_memory_prefix(memory, (GuestAddress){start}, size, GUEST_ANONYMOUS) != size) return -12;
    if (advice == 10 || advice == 11) return 0; // There are no inheriting guest processes.
    if (advice != 4) return -38;
    if (!size) return 0;
    uint64_t end = start + size;
    const unsigned access = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    for (size_t index = 0; index < memory->region_count; ++index) {
        GuestRegion region = memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low < end && high > start && (region.permissions & access) &&
            ((region.permissions & (GUEST_WRITE | GUEST_EXEC)) != GUEST_WRITE)) return -13;
    }
    for (size_t index = 0; index < memory->region_count; ++index) {
        GuestRegion region = memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) continue;
        uint64_t from = low > start ? low : start, to = high < end ? high : end;
        void *address = (void *)(uintptr_t)from;
        if (region.permissions & GUEST_WRITE) memset(address, 0, to - from);
        else if (!VirtualFree(address, to - from, MEM_DECOMMIT)) return -12;
    }
    return 0;
}

int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size) {
    uint64_t mask = memory->page_size - 1;
    if ((start & mask) || !size || size > SIZE_MAX - mask) return -22;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    WindowsAllocation **slot = allocations;
    while (*slot && (start < (*slot)->base || start - (*slot)->base >= (*slot)->size))
        slot = &(*slot)->next;
    WindowsAllocation *allocation = *slot;
    if (!allocation || size > allocation->size - (start - allocation->base)) return -22;
    uint64_t end = start + size;
    size_t count = memory->region_count;
    if (count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -12;
    GuestRegion *updated = malloc((count + 1) * sizeof(*updated));
    if (!updated) return -12;
    size_t used = 0;
    int retained = 0;
    for (size_t index = 0; index < count; ++index) {
        GuestRegion region = memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) updated[used++] = region;
        else {
            if (low < start) updated[used++] = (GuestRegion){{low}, start - low, region.permissions};
            if (high > end) updated[used++] = (GuestRegion){{end}, high - end, region.permissions};
            if (low < start || high > end) retained = 1;
            continue;
        }
        if (low - allocation->base < allocation->size) retained = 1;
    }
    BOOL success;
    if (retained) success = VirtualFree((void *)(uintptr_t)start, (size_t)size, MEM_DECOMMIT);
    else success = VirtualFree((void *)allocation->base, 0, MEM_RELEASE);
    if (!success) {
        free(updated);
        return -22;
    }
    if (!retained) {
        *slot = allocation->next;
        free(allocation);
    }
    free(memory->regions);
    memory->regions = updated;
    memory->region_count = used;
    return 0;
}

void windows_release_allocations(WindowsAllocation *allocations) {
    while (allocations) {
        WindowsAllocation *next = allocations->next;
        VirtualFree((void *)allocations->base, 0, MEM_RELEASE);
        free(allocations);
        allocations = next;
    }
}
