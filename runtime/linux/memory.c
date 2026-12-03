#include "memory.h"
#include "../core/errno_map.h"
#include "../core/exec_hooks.h"
#include "../core/mm.h"

#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

enum { PROT_MASK = PROT_READ | PROT_WRITE | PROT_EXEC };
static const uint64_t low_2g = UINT64_C(0x80000000);

void linux_memory_init(LinuxAddressSpace *space, uint64_t low, uint64_t high) {
    *space = (LinuxAddressSpace){.memory = {.page_size = 4096}, .low = low, .high = high};
    pthread_rwlock_init(&space->lock, NULL);
}

void linux_memory_read_lock(LinuxAddressSpace *space) { pthread_rwlock_rdlock(&space->lock); }
void linux_memory_read_unlock(LinuxAddressSpace *space) { pthread_rwlock_unlock(&space->lock); }
static void change_begin(LinuxAddressSpace *space) { pthread_rwlock_wrlock(&space->lock); }
static void change_end(LinuxAddressSpace *space) { pthread_rwlock_unlock(&space->lock); }

static uint64_t page_mask(const LinuxAddressSpace *space) { return space->memory.page_size - 1; }

// x86-64 has no write-only or execute-only pages: both are also readable.
static unsigned guest_permissions(uint64_t protection) {
    return (protection & PROT_MASK ? GUEST_READ : 0) | (protection & PROT_WRITE ? GUEST_WRITE : 0) |
           (protection & PROT_EXEC ? GUEST_EXEC : 0);
}

static int in_window(const LinuxAddressSpace *space, uint64_t start, uint64_t size) {
    return start >= space->low && start <= space->high && size <= space->high - start;
}

// How [start, start + size) meets the main thread's stack, which GuestMemory keeps outside the
// region list: 0 not at all, 1 it covers the whole stack, -1 it covers part of it.
static int stack_overlap(const LinuxAddressSpace *space, uint64_t start, uint64_t size) {
    GuestRegion stack = space->memory.stack;
    uint64_t end = start + size, stack_end = stack.start.value + stack.size;
    if (!stack.size || stack.start.value >= end || stack_end <= start) return 0;
    return start <= stack.start.value && end >= stack_end ? 1 : -1;
}

// Guest memory in [start, start + size) is about to be replaced, freed or re-protected: the
// execution engine drops what it derived from it (exec_hooks.h). Called before the host change,
// so the protection the guest asks for is the one that stays.
static void discard_code(uint64_t start, uint64_t size) { exec_invalidate(start, (size_t)size); }

static int64_t host_map(uint64_t address, uint64_t size, uint64_t protection, uint64_t flags, int fd,
                        uint64_t offset) {
    void *result = mmap((void *)(uintptr_t)address, (size_t)size, (int)protection, (int)flags, fd,
                        (off_t)offset);
    return result == MAP_FAILED ? -(int64_t)errno : (int64_t)(uintptr_t)result;
}

// Maps without replacing anything, at `hint` when that range is free and else as high as
// possible in [low, high). The guest window holds only guest mappings, so a range the region
// list shows free is free on the host too; MAP_FIXED_NOREPLACE makes sure of it.
static int64_t place(LinuxAddressSpace *space, uint64_t hint, uint64_t low, uint64_t high, uint64_t size,
                     uint64_t protection, uint64_t flags, int fd, uint64_t offset) {
    flags = (flags & ~(uint64_t)(MAP_FIXED | MAP_32BIT)) | MAP_FIXED_NOREPLACE;
    hint &= ~page_mask(space);
    if (hint >= low && hint <= high && size <= high - hint && mm_range_free(&space->memory, hint, size)) {
        int64_t address = host_map(hint, size, protection, flags, fd, offset);
        if (address != -EEXIST) return address;
    }
    for (;;) {
        uint64_t address = mm_find_free(&space->memory, low, high, size);
        if (!address) return -LINUX_ENOMEM;
        int64_t result = host_map(address, size, protection, flags, fd, offset);
        if (result != -EEXIST) return result;
        high = address;
    }
}

static int64_t record_mapping(LinuxAddressSpace *space, int64_t address, uint64_t size, unsigned permissions) {
    if (address < 0) return address;
    int error = mm_record_map(&space->memory, (uint64_t)address, size, permissions);
    if (error) {
        munmap((void *)(uintptr_t)address, (size_t)size);
        return error;
    }
    return address;
}

static int64_t map(LinuxAddressSpace *space, const uint64_t args[6], int host_fd) {
    uint64_t start = args[0], length = args[1], protection = args[2], flags = args[3], offset = args[5];
    uint64_t mask = page_mask(space);
    if (!(flags & (MAP_SHARED | MAP_PRIVATE)) || !length || length > UINT64_MAX - mask || (offset & mask))
        return -LINUX_EINVAL;
    if (protection & ~(uint64_t)PROT_MASK) return -LINUX_EINVAL;
    int anonymous = (flags & MAP_ANONYMOUS) != 0;
    if (anonymous) host_fd = -1;
    else if (host_fd < 0) return -LINUX_EBADF;
    uint64_t size = (length + mask) & ~mask;
    unsigned permissions = guest_permissions(protection) | (anonymous ? GUEST_ANONYMOUS : 0);
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (start & mask) return -LINUX_EINVAL;
        if (!in_window(space, start, size) || stack_overlap(space, start, size)) return -LINUX_ENOMEM;
        if ((flags & MAP_FIXED_NOREPLACE) && !(flags & MAP_FIXED) && !mm_range_free(&space->memory, start, size))
            return -LINUX_EEXIST;
        if (flags & MAP_FIXED) discard_code(start, size);
        int64_t address = host_map(start, size, protection, flags & ~(uint64_t)MAP_32BIT, host_fd, offset);
        return record_mapping(space, address, size, permissions);
    }
    uint64_t high = flags & MAP_32BIT && space->high > low_2g ? low_2g : space->high;
    int64_t address = place(space, start, space->low, high, size, protection, flags, host_fd, offset);
    return record_mapping(space, address, size, permissions);
}

static int unmap(LinuxAddressSpace *space, uint64_t start, uint64_t size) {
    uint64_t mask = page_mask(space);
    if ((start & mask) || !size || size > UINT64_MAX - mask) return -LINUX_EINVAL;
    size = (size + mask) & ~mask;
    if (!in_window(space, start, size)) return -LINUX_EINVAL;
    int stack = stack_overlap(space, start, size);
    if (stack < 0) return -LINUX_EINVAL; // part of the stack: GuestMemory cannot record it
    discard_code(start, size);
    if (munmap((void *)(uintptr_t)start, (size_t)size)) return -errno;
    if (stack) space->memory.stack.size = 0;
    return mm_record_unmap(&space->memory, start, size);
}

static int protect(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t protection) {
    uint64_t mask = page_mask(space);
    if ((start & mask) || size > UINT64_MAX - mask) return -LINUX_EINVAL;
    if (protection & ~(uint64_t)PROT_MASK) return -LINUX_EINVAL;
    if (!size) return 0;
    size = (size + mask) & ~mask;
    if (!in_window(space, start, size) ||
        guest_memory_prefix(&space->memory, (GuestAddress){start}, (size_t)size, 0) != size)
        return -LINUX_ENOMEM;
    int stack = stack_overlap(space, start, size);
    if (stack < 0) return -LINUX_EINVAL;
    discard_code(start, size);
    if (mprotect((void *)(uintptr_t)start, (size_t)size, (int)protection)) return -errno;
    unsigned permissions = guest_permissions(protection);
    if (stack) space->memory.stack.permissions = permissions;
    return mm_record_protect(&space->memory, start, size, permissions);
}

static int64_t remap(LinuxAddressSpace *space, const uint64_t args[6]) {
    uint64_t old = args[0], old_length = args[1], new_length = args[2], flags = args[3], target = args[4];
    uint64_t mask = page_mask(space);
    if ((old & mask) || !old_length || !new_length || old_length > UINT64_MAX - mask ||
        new_length > UINT64_MAX - mask)
        return -LINUX_EINVAL;
    if (flags & ~(uint64_t)(MREMAP_MAYMOVE | MREMAP_FIXED)) return -LINUX_EINVAL;
    if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE)) return -LINUX_EINVAL;
    uint64_t old_size = (old_length + mask) & ~mask, new_size = (new_length + mask) & ~mask;
    size_t index;
    if (!in_window(space, old, old_size) || stack_overlap(space, old, old_size) ||
        !mm_find_region(&space->memory, old, &index) ||
        guest_memory_prefix(&space->memory, (GuestAddress){old}, (size_t)old_size, 0) != old_size)
        return -LINUX_EFAULT;
    unsigned permissions = space->memory.regions[index].permissions;
    discard_code(old, old_size);
    void *from = (void *)(uintptr_t)old;
    uint64_t destination;
    if (flags & MREMAP_FIXED) {
        if ((target & mask) || !in_window(space, target, new_size) || stack_overlap(space, target, new_size))
            return -LINUX_EINVAL;
        destination = target;
        discard_code(destination, new_size);
    } else {
        // In place: shrinking always works; growing needs the pages after the mapping.
        uint64_t tail = old + old_size;
        int fits = new_size <= old_size ||
            (in_window(space, old, new_size) && mm_range_free(&space->memory, tail, new_size - old_size));
        if (fits && mremap(from, (size_t)old_size, (size_t)new_size, 0) != MAP_FAILED) {
            int error = 0;
            if (new_size < old_size) error = mm_record_unmap(&space->memory, old + new_size, old_size - new_size);
            if (new_size > old_size) error = mm_record_map(&space->memory, tail, new_size - old_size, permissions);
            return error ? error : (int64_t)old;
        }
        if (!(flags & MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
        destination = mm_find_free(&space->memory, space->low, space->high, new_size);
        if (!destination) return -LINUX_ENOMEM;
    }
    void *moved = mremap(from, (size_t)old_size, (size_t)new_size, MREMAP_MAYMOVE | MREMAP_FIXED,
                         (void *)(uintptr_t)destination);
    if (moved == MAP_FAILED) return -errno;
    int error = mm_record_unmap(&space->memory, old, old_size);
    if (!error) error = mm_record_map(&space->memory, destination, new_size, permissions);
    return error ? error : (int64_t)destination;
}

static int advise(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    uint64_t mask = page_mask(space);
    if ((start & mask) || size > UINT64_MAX - mask) return -LINUX_EINVAL;
    size = (size + mask) & ~mask;
    if (!size) return 0;
    if (!in_window(space, start, size)) return -LINUX_ENOMEM;
    if (advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_REMOVE) discard_code(start, size);
    return madvise((void *)(uintptr_t)start, (size_t)size, (int)advice) ? -errno : 0;
}

static uint64_t brk(LinuxAddressSpace *space, uint64_t request) {
    uint64_t mask = page_mask(space);
    if (request < space->brk_start || request > space->high) return space->brk;
    uint64_t current_end = (space->brk + mask) & ~mask, wanted_end = (request + mask) & ~mask;
    if (wanted_end > current_end) {
        uint64_t size = wanted_end - current_end;
        if (!mm_range_free(&space->memory, current_end, size)) return space->brk;
        int64_t address = host_map(current_end, size, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (record_mapping(space, address, size, GUEST_READ | GUEST_WRITE | GUEST_ANONYMOUS) < 0)
            return space->brk;
    } else if (wanted_end < current_end && unmap(space, wanted_end, current_end - wanted_end)) {
        return space->brk;
    }
    space->brk = request;
    return request;
}

static int64_t reserve(LinuxAddressSpace *space, uint64_t start, uint64_t size, int fixed) {
    const uint64_t protection = PROT_READ | PROT_WRITE, flags = MAP_PRIVATE | MAP_ANONYMOUS;
    int64_t address;
    if (fixed) {
        if (!in_window(space, start, size)) return -LINUX_ENOMEM;
        address = host_map(start, size, protection, flags | MAP_FIXED_NOREPLACE, -1, 0);
    } else {
        address = place(space, start, space->low, space->high, size, protection, flags, -1, 0);
    }
    // Recorded like a file mapping: the loader fills it with ELF segments.
    return record_mapping(space, address, size, GUEST_READ | GUEST_WRITE);
}

static int64_t map_stack(LinuxAddressSpace *space, uint64_t size) {
    int64_t address = place(space, 0, space->low, space->high, size, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (address >= 0)
        space->memory.stack = (GuestRegion){{(uint64_t)address}, size, GUEST_READ | GUEST_WRITE};
    return address;
}

// The interface: each change to the address space happens whole under the write lock, so that a
// reader never sees a mapping the host has changed but GuestMemory has not, or the reverse.

int64_t linux_memory_map(LinuxAddressSpace *space, const uint64_t args[6], int host_fd) {
    change_begin(space);
    int64_t result = map(space, args, host_fd);
    change_end(space);
    return result;
}

int linux_memory_unmap(LinuxAddressSpace *space, uint64_t start, uint64_t size) {
    change_begin(space);
    int result = unmap(space, start, size);
    change_end(space);
    return result;
}

void linux_memory_reset(LinuxAddressSpace *space) {
    change_begin(space);
    unmap(space, space->low, space->high - space->low);
    space->brk_start = space->brk = 0;
    change_end(space);
}

int linux_memory_protect(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t protection) {
    change_begin(space);
    int result = protect(space, start, size, protection);
    change_end(space);
    return result;
}

int64_t linux_memory_remap(LinuxAddressSpace *space, const uint64_t args[6]) {
    change_begin(space);
    int64_t result = remap(space, args);
    change_end(space);
    return result;
}

int linux_memory_advise(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    change_begin(space);
    int result = advise(space, start, size, advice);
    change_end(space);
    return result;
}

uint64_t linux_memory_brk(LinuxAddressSpace *space, uint64_t request) {
    change_begin(space);
    uint64_t result = brk(space, request);
    change_end(space);
    return result;
}

int64_t linux_memory_reserve(LinuxAddressSpace *space, uint64_t start, uint64_t size, int fixed) {
    change_begin(space);
    int64_t result = reserve(space, start, size, fixed);
    change_end(space);
    return result;
}

int64_t linux_memory_map_stack(LinuxAddressSpace *space, uint64_t size) {
    change_begin(space);
    int64_t result = map_stack(space, size);
    change_end(space);
    return result;
}
