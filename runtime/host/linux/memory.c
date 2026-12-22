#include "memory.h"
#include "broker.h"
#include "host/posix/errno_map.h"
#include "abi/guest_abi.h"
#include "core/task/vdso.h"
#include "core/mm/mm.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

static const uint64_t low_2g = UINT64_C(0x80000000);
enum { PAGE_BYTES = 4096 }; // the host's, which /proc/self/pagemap counts in

void linux_memory_init(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t high, uint64_t shared_low,
                       KernelRwLock *lock) {
    *space = (LinuxAddressSpace){.memory = {.page_size = page_size}, .low = low, .high = high,
                                 .shared_low = shared_low, .lock = lock};
}

void linux_memory_set_compat32(LinuxAddressSpace *space, GuestMachine compat32) {
    if (compat32 == space->compat32) return;
    if (compat32 && !space->compat32) {
        space->wide.high = space->high;
        space->wide.arena_low = space->arena_low;
        space->wide.arena_end = space->arena_end;
        space->wide.lib_hint_low = space->lib_hint_low;
        space->wide.lib_hint_high = space->lib_hint_high;
        space->arena_low = space->low;
        space->lib_hint_low = space->lib_hint_high = 0;
    } else if (!compat32) {
        space->high = space->wide.high;
        space->arena_low = space->wide.arena_low;
        space->arena_end = space->wide.arena_end;
        space->lib_hint_low = space->wide.lib_hint_low;
        space->lib_hint_high = space->wide.lib_hint_high;
    }
    if (compat32) {
        space->high = compat32 == GUEST_ARM ? GUEST_ARM_TASK_SIZE : LINUX_IA32_TASK_SIZE;
        space->arena_end = space->high - LINUX_COMPAT32_STACK_GAP;
    }
    space->compat32 = compat32;
}

void linux_memory_read_lock(LinuxAddressSpace *space) { kernel_rwlock_read_lock(space->lock); }
void linux_memory_read_unlock(LinuxAddressSpace *space) { kernel_rwlock_read_unlock(space->lock); }
int linux_memory_try_read_lock(LinuxAddressSpace *space) { return kernel_rwlock_try_read_lock(space->lock); }
// The caller holds `lock` already: the dispatcher takes KernelLocks.mm for writing for the calls
// that change the address space (KSYS_LOCK_MM_WRITE and KSYS_LOCK_ALL), and for reading, or
// `files`, which stands in for it, for those that only read it (core/event/kernel_lock.h, fine
// mode).
static void change_begin(LinuxAddressSpace *space) { (void)space; }
static void change_end(LinuxAddressSpace *space) { (void)space; }

// ---- The host's side of core/mm/mm.h: guest mappings are host mappings at the same addresses -------

// Guest memory is never executable on the host: both engines run guest code only from their
// translations (host/linux/engine.h), so a guest branch that left them (a far jump, say) would fault
// rather than run the guest's code as it is. core/mm/mm.h drops GUEST_EXEC once the engine's hooks are
// set, but the program, its interpreter and the vDSO are mapped before that.
static int host_protection(unsigned access) {
    return (access & GUEST_READ ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

int linux_memory_copy_in(void *host, uint64_t size, int protection, const MmSource *source, uint64_t offset) {
    void *result = mmap(host, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (result == MAP_FAILED) return -errno;
    if (offset < source->length)
        memcpy(host, (const unsigned char *)source->contents + offset,
               (size_t)(source->length - offset < size ? source->length - offset : size));
    return mprotect(host, (size_t)size, protection) ? -errno : 0;
}

int linux_memory_zero_tail(void *host, uint64_t size, int protection, int fd, uint64_t offset, uint64_t guest_page) {
    long host_page = sysconf(_SC_PAGESIZE);
    struct stat status;
    if (host_page <= 0 || guest_page <= (uint64_t)host_page || fstat(fd, &status) || !S_ISREG(status.st_mode))
        return 0;
    uint64_t end = (uint64_t)status.st_size, mask = (uint64_t)host_page - 1, guest_mask = guest_page - 1;
    // The file's offsets from the first host page past its end to the end of the guest page that
    // holds it, within the mapping.
    uint64_t from = (end + mask) & ~mask, to = (end + guest_mask) & ~guest_mask;
    if (from < offset) from = offset;
    if (to > offset + size) to = offset + size;
    if (from >= to) return 0;
    void *at = (unsigned char *)host + (from - offset);
    void *result = mmap(at, (size_t)(to - from), protection, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return result == MAP_FAILED ? -errno : 0;
}

static int host_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    void *want = (void *)(uintptr_t)start;
    if (source && source->contents) {
        // A copy, which MM_REPLACE alone may put over what is there.
        if (!(flags & MM_REPLACE)) {
            void *placed = mmap(want, (size_t)size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (placed == MAP_FAILED) return -errno;
            if (placed != want) {
                munmap(placed, (size_t)size);
                return -LINUX_EEXIST;
            }
        }
        return linux_memory_copy_in(want, size, host_protection(access), source, offset);
    }
    int map_flags = (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (source ? 0 : MAP_ANONYMOUS) |
                    (flags & MM_REPLACE ? MAP_FIXED : MAP_FIXED_NOREPLACE);
    void *result = mmap(want, (size_t)size, host_protection(access), map_flags, source ? (int)source->host_file : -1,
                        (off_t)offset);
    if (result == MAP_FAILED) return -errno;
    if (result == want)
        return source ? linux_memory_zero_tail(want, size, host_protection(access), (int)source->host_file, offset,
                                               space->memory->page_size)
                      : 0;
    // Kernels before 4.17 take MAP_FIXED_NOREPLACE for a hint and map elsewhere.
    munmap(result, (size_t)size);
    return -LINUX_EEXIST;
}

static int host_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    return munmap((void *)(uintptr_t)start, (size_t)size) ? -errno : 0;
}

static int host_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)space;
    return mprotect((void *)(uintptr_t)start, (size_t)size, host_protection(access)) ? -errno : 0;
}

static int host_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    (void)space;
    return madvise((void *)(uintptr_t)start, (size_t)size, (int)advice) ? -errno : 0;
}

static int host_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    (void)space;
    void *from = (void *)(uintptr_t)old, *want = (void *)(uintptr_t)to, *result;
    if (to == old)
        result = mremap(from, (size_t)old_size, (size_t)new_size, 0);
    else
        result = mremap(from, (size_t)old_size, (size_t)new_size,
                        MREMAP_MAYMOVE | MREMAP_FIXED | (flags & MM_KEEP_OLD ? MREMAP_DONTUNMAP : 0), want);
    if (result == MAP_FAILED) return -errno;
    return result == want ? 0 : -LINUX_ENOMEM;
}

static int host_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    (void)space;
    return msync((void *)(uintptr_t)start, (size_t)size, (int)flags) ? -errno : 0;
}

// MmHost.held: the guest's pages are the host's, in one piece.
static int host_held(const MmSpace *space, uint64_t start, uint64_t size, uint64_t *first, uint64_t *length) {
    uint64_t offset = 0;
    int error = linux_memory_held((uintptr_t)guest_memory_data(space->memory, start), size, &offset, length);
    *first = start + offset;
    return error;
}

static const MmHost linux_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise, .move = host_move,
    .sync = host_sync, .held = host_held, .file_granule = PAGE_BYTES,
    .move_grows_files = 1, // mremap of a mapping of the file's descriptor goes on in the file
};

static MmSpace view(LinuxAddressSpace *space) {
    if (guest_window_active(&space->window.view)) // a guest window: the window_memory.c host
        return (MmSpace){.memory = &space->memory, .low = space->low, .high = space->high,
                         .shared_low = space->shared_low, .map_32bit_limit = low_2g, .use_window_arena = 1,
                         .arena_end = space->window.arena_end, .host = &linux_window_host, .context = space};
    if (space->arena_end)
        return (MmSpace){.memory = &space->memory, .low = space->low, .high = space->high,
                         .shared_low = space->shared_low, .map_32bit_limit = low_2g, .use_window_arena = 1,
                         .arena_low = space->arena_low, .arena_end = space->arena_end,
                         .lib_hint_low = space->lib_hint_low, .lib_hint_high = space->lib_hint_high,
                         .host = &linux_host};
    return (MmSpace){.memory = &space->memory, .low = space->low, .high = space->high, .shared_low = space->shared_low,
                     .map_32bit_limit = low_2g, .lib_hint_low = space->lib_hint_low,
                     .lib_hint_high = space->lib_hint_high, .host = &linux_host};
}

MmSpace linux_memory_view(LinuxAddressSpace *space) { return view(space); }

// `count` (at most PAGEMAP_BATCH) of this process's /proc/self/pagemap entries from host page `first`:
// read here, or by the broker for a caged worker (which opens no /proc path). 0 or -errno.
enum { PAGEMAP_BATCH = 512 };
// A failed call's -errno; never 0, which would read as entries that were not written.
static int pagemap_failure(void) { return errno ? -errno : -LINUX_EIO; }

int linux_memory_pagemap(uint64_t first, size_t count, uint64_t *entries) {
    if (linux_broker_is_caged()) return linux_broker_pagemap(first, count, entries) ? pagemap_failure() : 0;
    int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return pagemap_failure();
    ssize_t got;
    do got = pread(fd, entries, count * sizeof(uint64_t), (off_t)(first * sizeof(uint64_t)));
    while (got < 0 && errno == EINTR);
    int error = got < 0 ? pagemap_failure() : (size_t)got != count * sizeof(uint64_t) ? -LINUX_EIO : 0;
    close(fd);
    return error;
}

// /proc/self/pagemap's entries of the space's [start, start + size): map[i] is 1 for page i when it is
// neither present nor swapped out, and, with `file`, also when it is present and a page of the file's
// own (bit 61: a file's page cache, or shared memory), not one the process copied on a write.
static int pagemap(const LinuxAddressSpace *space, uint64_t start, uint64_t size, unsigned char *map, int file) {
    enum { FILE_PAGE = 1, PRESENT = 4, SWAPPED = 2 };
    start = (uint64_t)(uintptr_t)guest_memory_data(&space->memory, start); // the host's pages
    uint64_t pages = size / PAGE_BYTES, entries[PAGEMAP_BATCH];
    int error = 0;
    for (uint64_t done = 0; done < pages && !error;) {
        uint64_t count = pages - done < PAGEMAP_BATCH ? pages - done : PAGEMAP_BATCH;
        if ((error = linux_memory_pagemap(start / PAGE_BYTES + done, (size_t)count, entries))) break;
        for (uint64_t i = 0; i < count; ++i) {
            unsigned bits = (unsigned)(entries[i] >> 61); // 61 file page, 62 swapped, 63 present
            map[done + i] = !(bits & (PRESENT | SWAPPED)) || (file && bits == (PRESENT | FILE_PAGE));
        }
        done += count;
    }
    return error;
}

int linux_memory_untouched(const LinuxAddressSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    return pagemap(space, start, size, map, 0);
}

int linux_memory_unwritten(const LinuxAddressSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    return pagemap(space, start, size, map, 1);
}

int linux_memory_held(uintptr_t host, uint64_t size, uint64_t *offset, uint64_t *bytes) {
    uint64_t first = host / PAGE_BYTES, run_first = first, run_pages = 0;
    int caged = linux_broker_is_caged(), fd = -1, error = 0;
    if (!caged && (fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC)) < 0) return pagemap_failure();
    // A part at a time where the scan is bounded (linux_pagemap_held): the first run is the first part's
    // that has one, and goes on into the next while that one's starts where it ended.
    for (uint64_t at = first, left = size / PAGE_BYTES; left;) {
        uint64_t part_first = at, part_pages = 0, looked = 0;
        error = caged ? linux_broker_held(at, left, &part_first, &part_pages, &looked) ? pagemap_failure() : 0
                      : linux_pagemap_held(fd, at, left, &part_first, &part_pages, &looked);
        if (!error && (!looked || looked > left)) error = -LINUX_EIO;
        if (error) break;
        if (run_pages && (!part_pages || part_first != at)) break; // it ended where the last part did
        if (!run_pages) run_first = part_first;
        run_pages += part_pages;
        if (part_pages && part_first + part_pages < at + looked) break; // it ended in this part
        at += looked;
        left -= looked;
    }
    if (fd >= 0) close(fd);
    if (error) return error;
    *offset = run_pages ? (run_first - first) * PAGE_BYTES : 0;
    *bytes = run_pages * PAGE_BYTES;
    return 0;
}

// The interface: each change to the address space happens whole under the write lock, which the
// caller holds, so that a reader never sees a mapping the host has changed but GuestMemory has
// not, or the reverse.

int64_t linux_memory_map(LinuxAddressSpace *space, const uint64_t args[6], const MmSource *source) {
    change_begin(space);
    MmSpace memory = view(space);
    int64_t result = mm_map(&memory, args, source);
    change_end(space);
    return result;
}

int linux_memory_unmap(LinuxAddressSpace *space, uint64_t start, uint64_t size) {
    change_begin(space);
    MmSpace memory = view(space);
    int result = mm_unmap(&memory, start, size);
    change_end(space);
    return result;
}

// The window with what the kernel itself keeps above it: an ARM program's vectors page.
static MmSpace whole(LinuxAddressSpace *space) {
    MmSpace memory = view(space);
    if (space->compat32 == GUEST_ARM) memory.high = GUEST_KUSER_BASE + space->memory.page_size;
    return memory;
}

void linux_memory_reset(LinuxAddressSpace *space) {
    change_begin(space);
    MmSpace memory = whole(space);
    mm_unmap(&memory, memory.low, memory.high - memory.low);
    space->brk_start = space->brk = 0;
    change_end(space);
}

int linux_memory_shared(const LinuxAddressSpace *space) {
    for (const GuestRegion *r = guest_region_next(&space->memory, NULL); r; r = guest_region_next(&space->memory, r))
        if (r->permissions & GUEST_SHARED) return 1;
    return 0;
}

int linux_memory_protect(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t protection) {
    change_begin(space);
    MmSpace memory = view(space);
    int result = mm_protect(&memory, start, size, protection);
    change_end(space);
    return result;
}

int64_t linux_memory_remap(LinuxAddressSpace *space, const uint64_t args[6]) {
    change_begin(space);
    MmSpace memory = view(space);
    int64_t result = mm_remap(&memory, args);
    change_end(space);
    return result;
}

int linux_memory_advise(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    change_begin(space);
    MmSpace memory = view(space);
    int result = mm_advise(&memory, start, size, advice);
    change_end(space);
    return result;
}

int linux_memory_mincore(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t vector) {
    MmSpace memory = view(space);
    return mm_mincore(&memory, start, size, vector);
}

int linux_memory_sync(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    MmSpace memory = view(space);
    return mm_sync(&memory, start, size, flags);
}

uint64_t linux_memory_brk(LinuxAddressSpace *space, uint64_t request) {
    change_begin(space);
    MmSpace memory = view(space);
    uint64_t result = mm_brk(&memory, space->brk_start, &space->brk, request);
    change_end(space);
    return result;
}

int64_t linux_memory_reserve(LinuxAddressSpace *space, uint64_t start, uint64_t size, int fixed) {
    change_begin(space);
    MmSpace memory = view(space);
    // Recorded like a file mapping: the loader fills it with ELF segments.
    int64_t result = mm_place(&memory, start, size, GUEST_READ | GUEST_WRITE, fixed);
    change_end(space);
    return result;
}

int linux_memory_map_vectors(LinuxAddressSpace *space) {
    change_begin(space);
    MmSpace memory = whole(space);
    const uint64_t page = memory.high - GUEST_KUSER_BASE;
    int64_t result = mm_place(&memory, GUEST_KUSER_BASE, page, GUEST_READ | GUEST_WRITE, 1);
    if (result >= 0)
        result = guest_kuser_build(guest_memory_data(&space->memory, GUEST_KUSER_BASE), page)
                     ? -LINUX_ENOMEM
                     : mm_protect(&memory, GUEST_KUSER_BASE, page, PROT_READ | PROT_EXEC);
    change_end(space);
    return result < 0 ? (int)result : 0;
}

int64_t linux_memory_map_stack(LinuxAddressSpace *space, uint64_t size) {
    change_begin(space);
    MmSpace memory = view(space);
    const unsigned permissions = GUEST_READ | GUEST_WRITE;
    // A 32-bit program's at the top of its 4 GiB, in the gap above the arena (linux_memory_set_compat32),
    // as Linux's STACK_TOP; others' at the top of the arena.
    int narrow = space->compat32 && space->high - space->arena_end >= size;
    int64_t address = mm_place(&memory, narrow ? space->high - size : 0, size, permissions, narrow);
    // GuestMemory keeps the stack apart from the region list.
    int error = address < 0 ? 0 : mm_record_unmap(&space->memory, (uint64_t)address, size);
    if (error) address = error;
    else if (address >= 0) space->memory.stack = (GuestRegion){.start = {(uint64_t)address}, .size = size, .permissions = permissions};
    change_end(space);
    return address;
}
