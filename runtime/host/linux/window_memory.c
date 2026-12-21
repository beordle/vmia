// A guest address space in a guest window on a Linux host (arch/window.h; memory.h,
// linux_memory_init_window, linux_memory_init_chunked): the host's side of core/mm/mm.h, with every
// host mapping where the window puts the guest's address, and what core/mm/guest_window.h, which keeps
// the window, asks of the host.
//
// The window's memory is the host's reservations (PROT_NONE, MAP_NORESERVE: neither memory nor
// commit charge): a guest mapping replaces part of one (MAP_FIXED: the window is the guest's alone,
// and core/mm/mm.c places a mapping only where the guest has none), and what the guest unmaps, or
// moves away, is reserved again, so that the host never puts memory of its own there. Each operation
// goes piece by piece, each piece what lies on the host in one piece (guest_window_each_piece).

#include "memory.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

// ---- What core/mm/guest_window.h asks of the host ------------------------------------------------

static uintptr_t host_reserve(uint64_t size, uint64_t alignment) {
    size_t span = (size_t)(size + alignment);
    unsigned char *reserved = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reserved == MAP_FAILED) return 0;
    uintptr_t start = ((uintptr_t)reserved + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (start > (uintptr_t)reserved) munmap(reserved, start - (uintptr_t)reserved);
    unsigned char *end = (unsigned char *)start + size, *reserved_end = reserved + span;
    if (reserved_end > end) munmap(end, (size_t)(reserved_end - end));
    return start;
}

static int host_reserve_at(uintptr_t at, uint64_t size) {
    void *got = mmap((void *)at, (size_t)size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == (void *)at) return 0;
    if (got != MAP_FAILED) munmap(got, (size_t)size); // a kernel without MAP_FIXED_NOREPLACE
    return -1;
}

static void *host_zeroed(uint64_t size) {
    void *memory = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return memory == MAP_FAILED ? NULL : memory;
}

// A fresh page, filled, moved in place at once (mremap replaces the page that was there whole).
static void host_make_page(uintptr_t at, size_t size, int64_t fill) {
    int64_t *fresh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fresh == MAP_FAILED) _exit(70); // no memory for a page of the window's tables
    for (size_t i = 0; i < size / 8; ++i) fresh[i] = fill;
    if (mremap(fresh, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)at) == MAP_FAILED) _exit(70);
}

static void host_yield(void) { sched_yield(); }

static void host_release(uintptr_t at, uint64_t size) { munmap((void *)at, (size_t)size); }

// Address space Linux's x86-64 host has to spare (128 TiB): slots go 64 GiB of the guest's at a time.
static GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed,
    .make_page = host_make_page, .yield = host_yield, .release = host_release, .group_bytes = UINT64_C(64) << 30,
};

// ---- MmHost --------------------------------------------------------------------------------------

static LinuxAddressSpace *owner(const MmSpace *space) { return space->context; }
static const GuestWindow *view_of(const MmSpace *space) { return &owner(space)->window.view; }

static int host_protection(unsigned access) {
    return (access & GUEST_READ ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// Back to the window's reservation.
static int reserve(void *address, size_t size) {
    void *result = mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return result == MAP_FAILED ? -errno : 0;
}

typedef struct {
    unsigned access, flags;
    const MmSource *source;
    uint64_t start, offset, page_size;
} MapPiece;

static int map_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    const MapPiece *map = context;
    const MmSource *source = map->source;
    // A file the host has no descriptor for (an image file): a copy of its bytes.
    if (source && source->contents)
        return linux_memory_copy_in(host, size, host_protection(map->access), source, map->offset + (guest - map->start));
    int map_flags = (map->flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (map->source ? 0 : MAP_ANONYMOUS) | MAP_FIXED;
    uint64_t offset = map->offset + (guest - map->start);
    void *result = mmap(host, (size_t)size, host_protection(map->access), map_flags,
                        map->source ? (int)map->source->host_file : -1, (off_t)offset);
    if (result == MAP_FAILED) return -errno;
    return map->source ? linux_memory_zero_tail(host, size, host_protection(map->access), (int)map->source->host_file,
                                                offset, map->page_size)
                       : 0;
}

static int window_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                      const MmSource *source, uint64_t offset) {
    int error = guest_window_give_slots(&owner(space)->window, start, size);
    if (error) return error;
    MapPiece map = {access, flags, source, start, offset, space->memory->page_size};
    return guest_window_each_piece(view_of(space), start, size, map_piece, &map);
}

static int unmap_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest, (void)context;
    return reserve(host, (size_t)size);
}

static int window_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    return guest_window_each_piece(view_of(space), start, size, unmap_piece, NULL);
}

static int protect_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    return mprotect(host, (size_t)size, host_protection(*(const unsigned *)context)) ? -errno : 0;
}

static int window_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    return guest_window_each_piece(view_of(space), start, size, protect_piece, &access);
}

static int advise_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    return madvise(host, (size_t)size, (int)*(const uint64_t *)context) ? -errno : 0;
}

static int window_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    return guest_window_each_piece(view_of(space), start, size, advise_piece, &advice);
}

static int sync_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    return msync(host, (size_t)size, (int)*(const uint64_t *)context) ? -errno : 0;
}

static int window_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    return guest_window_each_piece(view_of(space), start, size, sync_piece, &flags);
}

// A move takes the old range and the new one each in one piece on the host (a chunked window's
// mremap of a mapping across slots that are not next to each other fails with ENOMEM).
static int window_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                       unsigned flags) {
    int error = guest_window_give_slots(&owner(space)->window, to, new_size);
    if (error) return error;
    const GuestWindow *view = view_of(space);
    if (guest_window_piece(view, old, old_size) != old_size || guest_window_piece(view, to, new_size) != new_size)
        return -LINUX_ENOMEM;
    unsigned char *from = (unsigned char *)guest_window_host(view, old), *want = (unsigned char *)guest_window_host(view, to);
    if (to == old) {
        // In place: a growth takes the reservation after it, which mremap does not replace.
        if (new_size > old_size && munmap(from + old_size, (size_t)(new_size - old_size))) return -errno;
        void *result = mremap(from, (size_t)old_size, (size_t)new_size, 0);
        if (result == MAP_FAILED) {
            int failure = -errno;
            if (new_size > old_size) reserve(from + old_size, (size_t)(new_size - old_size));
            return failure;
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

// MmHost.share: the same pages as `from`'s shared mapping, a second mapping of them (mremap of an old
// size of 0 maps a shared mapping again, where MREMAP_FIXED puts it, over the window's reservation).
// mm_fork_copy hands over one piece that lies in one piece on the host in both windows.
static int window_share(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                        uint64_t from_start) {
    int error = guest_window_give_slots(&owner(space)->window, start, size);
    if (error) return error;
    void *source = (void *)guest_window_host(view_of(from), from_start);
    void *want = (void *)guest_window_host(view_of(space), start);
    void *result = mremap(source, 0, (size_t)size, MREMAP_MAYMOVE | MREMAP_FIXED, want);
    if (result == MAP_FAILED) return -errno;
    if (result != want) return -LINUX_ENOMEM;
    return mprotect(want, (size_t)size, host_protection(access)) ? -errno : 0;
}

// MmHost.untouched: /proc/self/pagemap, as a snapshot reads it (linux_memory_untouched).
static int window_untouched(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    return linux_memory_untouched(owner(space), start, size, map);
}

// MmHost.held: the first run of each piece of the window (guest_window_each_piece: a chunk with no
// slot holds nothing), which goes on into the next piece only where that one's run starts right there.
typedef struct {
    uint64_t first, length;
} HeldRun;

static int held_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    HeldRun *run = context;
    uint64_t offset = 0, bytes = 0;
    int error = linux_memory_held((uintptr_t)host, size, &offset, &bytes);
    if (error) return error;
    if (run->length && (!bytes || run->first + run->length != guest + offset)) return 1; // it ended before
    if (!bytes) return 0;
    if (!run->length) run->first = guest + offset;
    run->length += bytes;
    return offset + bytes < size; // it ends in this piece: 1, the first run found
}

static int window_held(const MmSpace *space, uint64_t start, uint64_t size, uint64_t *first, uint64_t *length) {
    HeldRun run = {start, 0};
    int error = guest_window_each_piece(view_of(space), start, size, held_piece, &run);
    *first = run.first;
    *length = run.length;
    return error < 0 ? error : 0;
}

// MmHost.file_keep, file_drop, unwritten: a descriptor of the worker's own on a private mapping's file
// (its dev and ino say which), which a fork child in another window maps the pages the parent never
// wrote from again; pagemap says which those are.
static int window_file_keep(int64_t host_file, int64_t *handle, uint64_t identity[2]) {
    struct stat status;
    int fd = fcntl((int)host_file, F_DUPFD_CLOEXEC, 3);
    if (fd < 0) return -errno;
    if (fstat(fd, &status)) {
        int error = -errno;
        close(fd);
        return error;
    }
    *handle = fd;
    identity[0] = (uint64_t)status.st_dev;
    identity[1] = (uint64_t)status.st_ino;
    return 0;
}

static void window_file_drop(int64_t handle) { close((int)handle); }

static int window_unwritten(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    return linux_memory_unwritten(owner(space), start, size, map);
}

const MmHost linux_window_host = {
    .map = window_map, .unmap = window_unmap, .protect = window_protect, .advise = window_advise,
    .move = window_move, .sync = window_sync, .share = window_share, .untouched = window_untouched, .held = window_held,
    .file_keep = window_file_keep, .file_drop = window_file_drop, .unwritten = window_unwritten,
    .move_grows_files = 1, // map_piece maps a descriptor's file, which window_move's mremap goes on in
};

// ---- The windows ---------------------------------------------------------------------------------

static void window_host_init(void) { window_host.page_size = (size_t)sysconf(_SC_PAGESIZE); }

int linux_memory_init_window(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t size,
                             KernelRwLock *lock) {
    window_host_init();
    linux_memory_init(space, page_size, low, size, size, lock);
    int error = guest_window_linear(&space->window, &window_host, size);
    if (error) return error;
    space->memory.window = &space->window.view;
    return 0;
}

int linux_memory_init_chunked(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t arena,
                              unsigned shift, KernelRwLock *lock) {
    window_host_init();
    linux_memory_init(space, page_size, low, (UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS) - page_size, 0, lock);
    int error = guest_window_chunked_init(&space->window, &window_host, shift, arena);
    if (error) return error;
    space->memory.window = &space->window.view;
    return 0;
}

void linux_memory_destroy(LinuxAddressSpace *space) {
    if (!guest_window_active(&space->window.view)) return; // none, or given back already
    linux_memory_reset(space);
    // Kept for the next guest process when the guest has nothing mapped there any more, as the
    // reset leaves it (core/mm/guest_window.h, guest_window_close); else given back.
    int empty = !space->memory.region_count && !space->memory.stack.size;
    // What the host could not unmap leaves the list all the same, with the objects and files it names.
    if (!empty) mm_record_unmap(&space->memory, space->low, space->high - space->low);
    mm_regions_release(&space->memory);
    if (empty) guest_window_close(&space->window);
    else guest_window_destroy(&space->window);
    space->memory.window = NULL;
}
