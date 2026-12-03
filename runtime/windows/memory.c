#include "memory.h"
#include "../core/mm.h"
#include "../core/errno_map.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

struct WindowsAllocation {
    uintptr_t base;
    size_t size;
    WindowsAllocation *next;
};

// Where the guest's memory goes: from 16 TiB up, which Windows leaves to programs that ask for it.
// The cursor only moves forward, past what is taken.
enum { GUEST_ARENA = 0x100000000000ull, GUEST_ARENA_END = 0x700000000000ull };
static volatile LONG64 arena_cursor = GUEST_ARENA;

void *windows_guest_alloc(size_t size, unsigned long type, unsigned long protection) {
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    uint64_t granularity = system.dwAllocationGranularity;
    uint64_t span = (size + granularity - 1) & ~(granularity - 1);
    for (;;) {
        uint64_t address = (uint64_t)InterlockedExchangeAdd64(&arena_cursor, (LONG64)span);
        if (address + span > GUEST_ARENA_END) return VirtualAlloc(NULL, size, type, protection);
        void *base = VirtualAlloc((void *)(uintptr_t)address, size, type, protection);
        if (base) return base;
    }
}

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

static int replace_within_allocation(GuestMemory *memory, uint64_t start, size_t size, uint64_t protection) {
    uint64_t end = start + size;
    size_t count = memory->region_count;
    if (count >= SIZE_MAX / sizeof(GuestRegion) - 3) return -LINUX_ENOMEM;
    GuestRegion *updated = malloc((count + 3) * sizeof(*updated));
    if (!updated) return -LINUX_ENOMEM;
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        GuestRegion r = memory->regions[i];
        uint64_t low = r.start.value, high = low + r.size;
        if (low >= end || high <= start) {
            updated[used++] = r;
            continue;
        }
        if (!(r.permissions & GUEST_ANONYMOUS) || (r.permissions & GUEST_EXEC)) {
            free(updated);
            return -LINUX_EACCES;
        }
        if (low < start) updated[used++] = (GuestRegion){{low}, start - low, r.permissions};
        if (high > end) updated[used++] = (GuestRegion){{end}, high - end, r.permissions};
    }
    void *address = (void *)(uintptr_t)start;
    if (protection) {
        if (VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) != address) {
            free(updated);
            return -LINUX_ENOMEM;
        }
        memset(address, 0, size);
        DWORD previous;
        if (protection != 3 && !VirtualProtect(address, size, host_protection(protection), &previous)) {
            free(updated);
            return -LINUX_ENOMEM;
        }
    } else {
        // PROT_NONE: decommit the hole so reads/writes fault cleanly while keeping reservation.
        VirtualFree(address, size, MEM_DECOMMIT);
    }
    updated[used++] = (GuestRegion){{start}, size, guest_permissions(protection) | GUEST_ANONYMOUS};
    free(memory->regions);
    memory->regions = updated;
    memory->region_count = used;
    return 0;
}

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
            int result = replace_within_allocation(memory, args[0], size, args[2]);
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
    if (!base) base = windows_guest_alloc(size, allocation_type, host_protection(args[2]));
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
#ifdef ELF_RUNTIME_X86_SHADOW
        if (low < end && high > start && (region.permissions & access) &&
            !(region.permissions & GUEST_WRITE)) return -13;
#else
        if (low < end && high > start && (region.permissions & access) &&
            ((region.permissions & (GUEST_WRITE | GUEST_EXEC)) != GUEST_WRITE)) return -13;
#endif
    }
    for (size_t index = 0; index < memory->region_count; ++index) {
        GuestRegion region = memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) continue;
        uint64_t from = low > start ? low : start, to = high < end ? high : end;
        void *address = (void *)(uintptr_t)from;
        size_t span = (size_t)(to - from);
        if (region.permissions & GUEST_WRITE) {
#ifdef ELF_RUNTIME_X86_SHADOW
            if (span >= (1u << 20)) {
                DWORD prot = (region.permissions & GUEST_EXEC) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
                if (!VirtualFree(address, span, MEM_DECOMMIT) ||
                    VirtualAlloc(address, span, MEM_COMMIT, prot) != address)
                    return -12;
            } else {
                memset(address, 0, span);
            }
#else
            memset(address, 0, span);
#endif
        } else if (!VirtualFree(address, span, MEM_DECOMMIT)) return -12;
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

int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]) {
    uint64_t old_addr = args[0], old_size = args[1], new_size = args[2], flags = args[3], new_addr = args[4];
    uint64_t a_old = 0, a_new = 0;
    unsigned perms = 0;
    int err = mm_validate_mremap(memory, old_addr, old_size, new_size, flags, new_addr, &a_old, &a_new, &perms);
    if (err) return err;

    unsigned prot = mm_linux_prot_from_perms(perms);
    int fixed = (flags & LINUX_MREMAP_FIXED) != 0;

    if (!fixed && a_new == a_old) return (int64_t)old_addr;

    if (!fixed && a_new < a_old) {
        int uerr = windows_munmap(memory, allocations, old_addr + a_new, a_old - a_new);
        return uerr ? uerr : (int64_t)old_addr;
    }

    if (!fixed && a_new > a_old) {
        uint64_t tail = old_addr + a_old;
        uint64_t grow = a_new - a_old;
        for (WindowsAllocation *entry = *allocations; entry; entry = entry->next) {
            if (tail >= entry->base && tail - entry->base < entry->size &&
                grow <= entry->size - (tail - entry->base) &&
                mm_range_free(memory, tail, grow)) {
                int rerr = replace_within_allocation(memory, tail, (size_t)grow, prot);
                if (!rerr) return (int64_t)old_addr;
                break;
            }
        }
        if (!(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
    }

    uint64_t copy_len = a_old < a_new ? a_old : a_new;
    int64_t dest = 0;
    if (fixed) {
        // Support MREMAP_FIXED into an existing allocation or a fresh VirtualAlloc at exact new_addr.
        int in_alloc = 0;
        for (WindowsAllocation *entry = *allocations; entry; entry = entry->next) {
            if (new_addr >= entry->base && new_addr - entry->base < entry->size &&
                a_new <= entry->size - (new_addr - entry->base)) {
                in_alloc = 1;
                break;
            }
        }
        if (in_alloc) {
            err = replace_within_allocation(memory, new_addr, (size_t)a_new, 3);
            if (err) return err;
            dest = (int64_t)new_addr;
        } else {
            if (!mm_range_free(memory, new_addr, a_new)) return -LINUX_ENOMEM;
            WindowsAllocation *allocation = malloc(sizeof(*allocation));
            if (!allocation) return -LINUX_ENOMEM;
            GuestRegion *regions = realloc(memory->regions, (memory->region_count + 1) * sizeof(*regions));
            if (!regions) { free(allocation); return -LINUX_ENOMEM; }
            memory->regions = regions;
            void *base = VirtualAlloc((void *)(uintptr_t)new_addr, (size_t)a_new,
                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (base != (void *)(uintptr_t)new_addr) {
                if (base) VirtualFree(base, 0, MEM_RELEASE);
                free(allocation);
                return -LINUX_ENOMEM;
            }
            *allocation = (WindowsAllocation){(uintptr_t)base, (size_t)a_new, *allocations};
            *allocations = allocation;
            memory->regions[memory->region_count++] = (GuestRegion){{(uintptr_t)base}, a_new,
                guest_permissions(3) | GUEST_ANONYMOUS};
            dest = (int64_t)(uintptr_t)base;
        }
    } else {
        uint64_t req[6] = {0, a_new, 3, 0x22, 0, 0};
        dest = windows_mmap(memory, allocations, req);
        if (dest < 0) return dest;
    }

    mm_copy_readable(memory, (void *)(uintptr_t)dest, old_addr, copy_len);
    if (prot != 3) {
        err = windows_mprotect(memory, (uint64_t)dest, a_new, prot);
        if (err) {
            windows_munmap(memory, allocations, (uint64_t)dest, a_new);
            return err;
        }
    }
    windows_munmap(memory, allocations, old_addr, a_old);
    return dest;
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
