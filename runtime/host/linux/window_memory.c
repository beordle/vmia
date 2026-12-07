// A guest address space in a guest window on a Linux host (arch/window.h; memory.h,
// linux_memory_init_window): the host's side of core/mm/mm.h, with every host mapping at the
// window's base + the guest's address.
//
// The window is one host reservation, made as the space starts: PROT_NONE, MAP_NORESERVE, which costs
// neither memory nor commit charge. A guest mapping replaces part of it (MAP_FIXED: the window is the
// guest's alone, and core/mm/mm.c places a mapping only where the guest has none), and what the guest
// unmaps, or moves away, is reserved again, so that the host never puts memory of its own in the
// window.

#include "memory.h"
#include "../../core/errno_map.h"

#include <errno.h>
#include <sys/mman.h>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

static const LinuxAddressSpace *owner(const MmSpace *space) { return space->context; }

static void *host_address(const MmSpace *space, uint64_t guest) {
    return (void *)guest_window_host(&owner(space)->window, guest);
}

static int host_protection(unsigned access) {
    return (access & GUEST_READ ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// Back to the window's reservation.
static int reserve(void *address, size_t size) {
    void *result = mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return result == MAP_FAILED ? -errno : 0;
}

static int window_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                      const MmSource *source, uint64_t offset) {
    int map_flags = (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (source ? 0 : MAP_ANONYMOUS) | MAP_FIXED;
    void *want = host_address(space, start);
    void *result = mmap(want, (size_t)size, host_protection(access), map_flags, source ? (int)source->host_file : -1,
                        (off_t)offset);
    return result == MAP_FAILED ? -errno : 0;
}

static int window_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    return reserve(host_address(space, start), (size_t)size);
}

static int window_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    return mprotect(host_address(space, start), (size_t)size, host_protection(access)) ? -errno : 0;
}

static int window_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    return madvise(host_address(space, start), (size_t)size, (int)advice) ? -errno : 0;
}

static int window_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                       unsigned flags) {
    unsigned char *from = host_address(space, old), *want = host_address(space, to);
    if (to == old) {
        // In place: a growth takes the reservation after it, which mremap does not replace.
        if (new_size > old_size && munmap(from + old_size, (size_t)(new_size - old_size))) return -errno;
        void *result = mremap(from, (size_t)old_size, (size_t)new_size, 0);
        if (result == MAP_FAILED) {
            int error = -errno;
            if (new_size > old_size) reserve(from + old_size, (size_t)(new_size - old_size));
            return error;
        }
        return new_size < old_size ? reserve(from + new_size, (size_t)(old_size - new_size)) : 0;
    }
    // Elsewhere: MREMAP_FIXED replaces the reservation there, and the old range is reserved again
    // unless the guest keeps it (MREMAP_DONTUNMAP).
    int keep = flags & MM_KEEP_OLD;
    void *result = mremap(from, (size_t)old_size, (size_t)new_size,
                          MREMAP_MAYMOVE | MREMAP_FIXED | (keep ? MREMAP_DONTUNMAP : 0), want);
    if (result == MAP_FAILED) return -errno;
    if (result != want) return -LINUX_ENOMEM;
    return keep ? 0 : reserve(from, (size_t)old_size);
}

static int window_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    return msync(host_address(space, start), (size_t)size, (int)flags) ? -errno : 0;
}

const MmHost linux_window_host = {
    .map = window_map, .unmap = window_unmap, .protect = window_protect, .advise = window_advise,
    .move = window_move, .sync = window_sync,
};

int linux_memory_init_window(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t size,
                             KernelRwLock *lock) {
    size_t span = (size_t)(size + GUEST_WINDOW_ALIGN);
    unsigned char *reserved = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reserved == MAP_FAILED) return -errno;
    uintptr_t base = ((uintptr_t)reserved + GUEST_WINDOW_ALIGN - 1) & ~(uintptr_t)(GUEST_WINDOW_ALIGN - 1);
    // Only the aligned window stays reserved.
    if (base > (uintptr_t)reserved) munmap(reserved, base - (uintptr_t)reserved);
    unsigned char *end = (unsigned char *)base + size, *reserved_end = reserved + span;
    if (reserved_end > end) munmap(end, (size_t)(reserved_end - end));
    linux_memory_init(space, page_size, low, size, size, lock);
    space->window = (GuestWindow){.base = base, .size = size};
    // Guest memory is the window's, all of it at base + its address (core/guest.h).
    space->memory.fixed_start = 0;
    space->memory.fixed_end = size;
    space->memory.fixed_backing = (unsigned char *)base;
    return 0;
}
