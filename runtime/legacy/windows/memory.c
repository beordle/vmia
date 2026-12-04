#include "memory.h"
#include "../core/mm.h"
#include "../core/errno_map.h"
#include "../core/types.h"

#include <stdlib.h>
#include <string.h>

static int fork_layout;

void windows_memory_use_fork_layout(void) { fork_layout = 1; }

void *windows_allocate_guest(size_t size, DWORD allocation_type, DWORD protection) {
    return VirtualAlloc(NULL, size, allocation_type | (fork_layout ? MEM_TOP_DOWN : 0), protection);
}

GuestBacking windows_file_backing(HANDLE file) {
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(file, &info)) return (GuestBacking){0};
    return (GuestBacking){info.dwVolumeSerialNumber,
        ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow};
}

static unsigned guest_permissions(uint64_t protection) {
    unsigned permissions = mm_perms_from_linux_prot(protection);
    return permissions | ((permissions & GUEST_WRITE) ? GUEST_READ : 0);
}

static DWORD host_protection(uint64_t protection) {
    if (protection & 4) {
        if (protection & 2) return PAGE_EXECUTE_READWRITE;
        return protection & 1 ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    }
    if (protection & 2) return PAGE_READWRITE;
    return protection & 1 ? PAGE_READONLY : PAGE_NOACCESS;
}

static int replace_within_allocation(GuestMemory *memory, uint64_t start, size_t size, uint64_t protection) {
    uint64_t end = start + size;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        if (region.start.value >= end || region.start.value + region.size <= start) continue;
        if (!(region.flags & GUEST_MAP_ANONYMOUS) || (region.permissions & GUEST_EXEC))
            return -LINUX_EACCES;
    }
    int error = mm_reserve_regions(memory, 2);
    if (error) return error;
    void *address = (void *)(uintptr_t)start;
    if (protection) {
        if (VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) != address) return -LINUX_ENOMEM;
        DWORD previous;
        // MEM_COMMIT leaves existing committed pages' protection unchanged.
        if (!VirtualProtect(address, size, PAGE_READWRITE, &previous)) ExitProcess(125);
        memset(address, 0, size);
        if (protection != 3 && !VirtualProtect(address, size, host_protection(protection), &previous))
            ExitProcess(125);
    } else if (!VirtualFree(address, size, MEM_DECOMMIT)) {
        return -linux_errno_from_win32(GetLastError());
    }
    mm_replace_region(memory, (GuestRegion){.start = {start}, .size = size,
        .permissions = guest_permissions(protection), .flags = GUEST_MAP_ANONYMOUS});
    return 0;
}

int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]) {
    enum { MAP_FIXED_NOREPLACE = 0x100000 };
    uint64_t size = args[1];
    int error = mm_prepare_map(memory, args[2], args[5], &size);
    if (error) return error;
    uint64_t flags = args[3] & ~UINT64_C(0x24000);
    int no_replace = (flags & MAP_FIXED_NOREPLACE) != 0;
    flags &= ~(uint64_t)MAP_FIXED_NOREPLACE;
    if ((flags != 0x22 && flags != 0x32) || args[5]) return -38;
    size_t mask = memory->page_size - 1;
    if (flags == 0x32 || no_replace) {
        if ((args[0] & mask) || !args[0] || size > UINT64_MAX - args[0]) return -22;
        if (no_replace && !mm_range_free(memory, args[0], size)) return -LINUX_EEXIST;
        if (!no_replace && (args[2] & 4)) return -13;
        for (WindowsAllocation *entry = *allocations; entry; entry = entry->next) {
            uint64_t offset = args[0] - entry->base;
            if (entry->view || offset >= entry->size || size > entry->size - offset) continue;
            int result = replace_within_allocation(memory, args[0], size, args[2]);
            return result ? result : (int64_t)args[0];
        }
        if (!no_replace) return -12;
    }
    error = mm_reserve_regions(memory, 1);
    if (error) return error;
    WindowsAllocation *allocation = malloc(sizeof(*allocation));
    if (!allocation) return -LINUX_ENOMEM;
    DWORD allocation_type = args[2] ? MEM_RESERVE | MEM_COMMIT : MEM_RESERVE;
    void *base = NULL;
    size_t reservation_size = size;
    uintptr_t address = 0;
    if (args[0]) {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        size_t alignment_mask = system.dwAllocationGranularity - 1;
        if (no_replace) {
            address = (uintptr_t)args[0];
            uintptr_t start = address & ~alignment_mask;
            uintptr_t maximum = (uintptr_t)system.lpMaximumApplicationAddress;
            if (start < (uintptr_t)system.lpMinimumApplicationAddress || address > maximum ||
                size - 1 > maximum - address) {
                free(allocation);
                return -LINUX_ENOMEM;
            }
            reservation_size = (address - start) + size;
            base = VirtualAlloc((void *)start, reservation_size, MEM_RESERVE, PAGE_NOACCESS);
            if (!base) {
                DWORD failure = GetLastError();
                free(allocation);
                return failure == ERROR_INVALID_ADDRESS ? -LINUX_EEXIST : -linux_errno_from_win32(failure);
            }
            if (args[2] && !VirtualAlloc((void *)address, size, MEM_COMMIT, host_protection(args[2]))) {
                DWORD failure = GetLastError();
                VirtualFree(base, 0, MEM_RELEASE);
                free(allocation);
                return -linux_errno_from_win32(failure);
            }
        } else if (args[0] <= UINTPTR_MAX - alignment_mask) {
            uintptr_t hint = (args[0] + alignment_mask) & ~alignment_mask;
            base = VirtualAlloc((void *)hint, size, allocation_type, host_protection(args[2]));
        }
    }
    if (!base) base = windows_allocate_guest(size, allocation_type, host_protection(args[2]));
    if (!base) { free(allocation); return -12; }
    if (!no_replace) address = (uintptr_t)base;
    *allocation = (WindowsAllocation){.base = (uintptr_t)base, .size = reservation_size, .next = *allocations};
    *allocations = allocation;
    mm_add_region(memory, (GuestRegion){.start = {address}, .size = size,
        .permissions = guest_permissions(args[2]), .flags = GUEST_MAP_ANONYMOUS});
    return (intptr_t)address;
}

int64_t windows_mmap_file(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6],
                          HANDLE file, unsigned open_flags) {
    enum { MAP_SHARED = 1, MAP_PRIVATE = 2, MAP_FIXED_NOREPLACE = 0x100000 };
    uint64_t flags = args[3] & ~UINT64_C(0x24000);
    BOOL fixed = (flags & MAP_FIXED_NOREPLACE) != 0;
    flags &= ~(uint64_t)MAP_FIXED_NOREPLACE;
    if (flags != MAP_SHARED && flags != MAP_PRIVATE) return -LINUX_EOPNOTSUPP;
    uint64_t mask = memory->page_size - 1;
    uint64_t size = args[1];
    int error = mm_prepare_map(memory, args[2], args[5], &size);
    if (error) return error;
    if (fixed && (!args[0] || (args[0] & mask))) return -LINUX_EINVAL;
    unsigned mode = open_flags & KOPEN_ACCMODE;
    if ((args[2] & ~UINT64_C(3)) || mode == KOPEN_WRONLY ||
        (flags == MAP_SHARED && (args[2] & 2) && mode != KOPEN_RDWR)) return -LINUX_EACCES;
    LARGE_INTEGER length;
    if (!GetFileSizeEx(file, &length)) return -linux_errno_from_win32(GetLastError());
    if (args[5] >= (uint64_t)length.QuadPart || args[1] > (uint64_t)length.QuadPart - args[5])
        return -LINUX_EINVAL;
    GuestBacking backing = windows_file_backing(file);
    error = mm_reserve_regions(memory, 1);
    if (error) return error;
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    uint64_t offset = args[5] & ~((uint64_t)system.dwAllocationGranularity - 1);
    size_t delta = args[5] - offset;
    if (size > SIZE_MAX - delta) return -LINUX_ENOMEM;
    DWORD access = flags == MAP_PRIVATE ? FILE_MAP_COPY : mode == KOPEN_RDWR ? FILE_MAP_WRITE : FILE_MAP_READ;
    DWORD protect = access == FILE_MAP_COPY ? PAGE_WRITECOPY : access == FILE_MAP_WRITE ? PAGE_READWRITE : PAGE_READONLY;
    HANDLE section = CreateFileMappingW(file, NULL, protect, 0, 0, NULL);
    if (!section) return -linux_errno_from_win32(GetLastError());
    void *wanted = args[0] >= delta ? (void *)(uintptr_t)(args[0] - delta) : NULL;
    if ((uintptr_t)wanted & (system.dwAllocationGranularity - 1)) wanted = NULL;
    if (fixed && !wanted) { CloseHandle(section); return -LINUX_EINVAL; }
    if (!wanted && fork_layout) {
        // The child loads its runtime and snapshot before restoring guest mappings.
        wanted = VirtualAlloc(NULL, delta + size, MEM_RESERVE | MEM_TOP_DOWN, PAGE_NOACCESS);
        if (wanted && !VirtualFree(wanted, 0, MEM_RELEASE)) wanted = NULL;
    }
    void *view = MapViewOfFileEx(section, access, (DWORD)(offset >> 32), (DWORD)offset,
                                 delta + (size_t)args[1], wanted);
    if (!view && wanted && !fixed)
        view = MapViewOfFile(section, access, (DWORD)(offset >> 32), (DWORD)offset, delta + (size_t)args[1]);
    if (!view) {
        DWORD error = GetLastError();
        CloseHandle(section);
        return fixed && error == ERROR_INVALID_ADDRESS ? -LINUX_EEXIST : -linux_errno_from_win32(error);
    }
    void *base = (char *)view + delta;
    DWORD previous;
    DWORD desired = access == FILE_MAP_COPY && (args[2] & 2) ? PAGE_WRITECOPY : host_protection(args[2]);
    if (protect != desired && !VirtualProtect(base, size, desired, &previous)) {
        int error = -linux_errno_from_win32(GetLastError());
        UnmapViewOfFile(view);
        CloseHandle(section);
        return error;
    }
    WindowsAllocation *allocation = malloc(sizeof(*allocation));
    if (!allocation) {
        UnmapViewOfFile(view);
        CloseHandle(section);
        return -LINUX_ENOMEM;
    }
    *allocation = (WindowsAllocation){.base = (uintptr_t)base, .size = size, .next = *allocations,
                                      .view = view, .section = section, .view_offset = offset,
                                      .view_size = delta + (size_t)args[1], .view_access = access};
    *allocations = allocation;
    mm_add_region(memory, (GuestRegion){.start = {(uintptr_t)base}, .size = size,
        .permissions = guest_permissions(args[2]),
        .flags = GUEST_MAP_FILE | (flags == MAP_SHARED ? GUEST_MAP_SHARED : 0),
        .backing = backing, .offset = args[5]});
    return (intptr_t)base;
}

int windows_mprotect(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection) {
    int error = mm_prepare_protect(memory, start, protection, &size);
    if (error || !size) return error;
    uint64_t end = start + size;
    if (mm_mapping_prefix(memory, (GuestAddress){start}, (size_t)size, 0, 0) != size)
        return -LINUX_ENOMEM;
    int needs_commit = 0, has_access = 0;
    for (size_t index = 0; index < memory->region_count; ++index) {
        GuestRegion region = memory->regions[index];
        if (region.start.value >= end || region.start.value + region.size <= start) continue;
        if (!(region.flags & GUEST_MAP_ANONYMOUS) &&
            ((region.permissions & GUEST_EXEC) || (protection & 4))) return -LINUX_EACCES;
        if ((region.flags & GUEST_MAP_SHARED) && region.backing.device == GUEST_BACKING_ARCHIVE_DEVICE &&
            (protection & 2)) return -LINUX_EACCES;
        if (region.permissions) has_access = 1;
        else if (region.flags & GUEST_MAP_ANONYMOUS) needs_commit = 1;
    }
    error = mm_reserve_regions(memory, 2);
    if (error) return error;
    void *address = (void *)(uintptr_t)start;
    DWORD previous;
    if ((protection & 4) && !FlushInstructionCache(GetCurrentProcess(), address, (size_t)size))
        return -LINUX_EIO;
    if (protection || has_access) {
        DWORD native = host_protection(protection);
        if (needs_commit && VirtualAlloc(address, (size_t)size, MEM_COMMIT, native) != address)
            return -LINUX_ENOMEM;
        if (!VirtualProtect(address, (size_t)size, native, &previous)) {
            if (needs_commit) ExitProcess(125);
            return -LINUX_ENOMEM;
        }
    }
    mm_protect_range(memory, start, size, guest_permissions(protection));
    return 0;
}

int windows_madvise(const GuestMemory *memory, uint64_t start, uint64_t size, uint64_t advice) {
    uint64_t mask = memory->page_size - 1;
    if ((start & mask) || size > UINT64_MAX - mask) return -22;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    if (mm_mapping_prefix(memory, (GuestAddress){start}, size, 0, GUEST_MAP_ANONYMOUS) != size) return -12;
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
    int error = mm_prepare_unmap(memory, start, &size);
    if (error) return error;
    WindowsAllocation **slot = allocations;
    while (*slot && (start < (*slot)->base || start - (*slot)->base >= (*slot)->size))
        slot = &(*slot)->next;
    WindowsAllocation *allocation = *slot;
    if (!allocation || size > allocation->size - (start - allocation->base)) return -22;
    uint64_t end = start + size;
    int retained = 0;
    for (size_t index = 0; index < memory->region_count; ++index) {
        GuestRegion region = memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low - allocation->base < allocation->size && (low < start || high > end)) {
            retained = 1;
            break;
        }
    }
    error = mm_reserve_regions(memory, 2);
    if (error) return error;
    BOOL success;
    if (allocation->view) {
        DWORD previous;
        success = retained ? VirtualProtect((void *)(uintptr_t)start, (size_t)size, PAGE_NOACCESS, &previous)
                           : UnmapViewOfFile(allocation->view);
    } else if (retained) success = VirtualFree((void *)(uintptr_t)start, (size_t)size, MEM_DECOMMIT);
    else success = VirtualFree((void *)allocation->base, 0, MEM_RELEASE);
    if (!success) return -LINUX_EINVAL;
    if (!retained) {
        *slot = allocation->next;
        if (allocation->section) CloseHandle(allocation->section);
        free(allocation);
    }
    mm_remove_range(memory, start, size);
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
            if (!entry->view && tail >= entry->base && tail - entry->base < entry->size &&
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
            if (!entry->view && new_addr >= entry->base && new_addr - entry->base < entry->size &&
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
            err = mm_reserve_regions(memory, 1);
            if (err) return err;
            WindowsAllocation *allocation = malloc(sizeof(*allocation));
            if (!allocation) return -LINUX_ENOMEM;
            void *base = VirtualAlloc((void *)(uintptr_t)new_addr, (size_t)a_new,
                                      MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (base != (void *)(uintptr_t)new_addr) {
                if (base) VirtualFree(base, 0, MEM_RELEASE);
                free(allocation);
                return -LINUX_ENOMEM;
            }
            *allocation = (WindowsAllocation){.base = (uintptr_t)base, .size = a_new, .next = *allocations};
            *allocations = allocation;
            mm_add_region(memory, (GuestRegion){.start = {(uintptr_t)base}, .size = a_new,
                .permissions = guest_permissions(3), .flags = GUEST_MAP_ANONYMOUS});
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
        if (allocations->view) {
            UnmapViewOfFile(allocations->view);
            CloseHandle(allocations->section);
        } else VirtualFree((void *)allocations->base, 0, MEM_RELEASE);
        free(allocations);
        allocations = next;
    }
}
