#include "memory_x86_64.h"

#include <errno.h>
#include <sys/mman.h>

#include "core/errno_map.h"
#include "host/posix/host_file.h"

static int protection(unsigned access) {
    return (access & GUEST_READ ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

static int map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
               const MmSource *source, uint64_t offset) {
    // core/mm checks Linux replacement rules. The Darwin reservation keeps host allocations out
    // of all the holes that core/mm sees, so MAP_FIXED touches only this worker's guest memory.
    if (start < space->low || start >= space->high || size > space->high - start) return -LINUX_ENOMEM;
    if (offset > INT64_MAX) return -LINUX_EOVERFLOW;
    int map_flags = MAP_FIXED | (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (source ? 0 : MAP_ANON);
    void *mapped = mmap((void *)(uintptr_t)start, size, protection(access), map_flags,
                        source ? (int)source->host_file : -1, (off_t)offset);
    return mapped == MAP_FAILED ? -linux_errno_from_posix(errno) : 0;
}

static int unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    return map(space, start, size, 0, 0, NULL, 0);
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
    void *reservation = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (reservation == MAP_FAILED) return -linux_errno_from_posix(errno);
    uint64_t start = (uintptr_t)reservation;
    *address_space = (DarwinX86Memory){
        .space = {.memory = memory, .low = start, .high = start + size, .use_window_arena = 1,
                  .map_32bit_limit = UINT64_C(0x80000000), .host = &darwin_host},
    };
    return 0;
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
    switch (op) {
    case GUEST_MMAP: return map_guest(space, files, args);
    case GUEST_MUNMAP: return mm_unmap(space, args[0], args[1]);
    case GUEST_MPROTECT: return mm_protect(space, args[0], args[1], args[2]);
    case GUEST_MREMAP: return mm_remap(space, args);
    case GUEST_MADVISE: return mm_advise(space, args[0], args[1], args[2]);
    case GUEST_MINCORE: return mm_mincore(space, args[0], args[1], args[2]);
    case GUEST_BRK: return (int64_t)mm_brk(space, address_space->heap_start, &address_space->brk, args[0]);
    default: return -LINUX_ENOSYS;
    }
}
