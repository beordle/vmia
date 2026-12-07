// A guest address space in a guest window on a Linux host (arch/window.h; memory.h,
// linux_memory_init_window, linux_memory_init_chunked): the host's side of core/mm/mm.h, with every
// host mapping where the window puts the guest's address.
//
// A linear window is one host reservation, made as the space starts: PROT_NONE, MAP_NORESERVE, which
// costs neither memory nor commit charge. A guest mapping replaces part of it (MAP_FIXED: the window
// is the guest's alone, and core/mm/mm.c places a mapping only where the guest has none), and what
// the guest unmaps, or moves away, is reserved again, so that the host never puts memory of its own
// in the window.
//
// A chunked window keeps the same rule for each chunk's host slot, a reservation of its own: the
// arena's chunks, where what the kernel places goes, are one reservation from the start, at deltas
// that are all the same; any other chunk gets one as the guest first maps in it, with the chunks
// next to it in the same mapping, and the delta of the chunk before it where the host has room there
// (so that a guest mapping lies on the host in one piece, as core/'s copies like to find it). A run
// of slots takes the chunk after it too, at its delta, so that the end of a mapping (a stack's top)
// converts as its last byte does. Slots stay once given: a chunk the guest leaves goes back to the
// slot's reservation.

#include "memory.h"
#include "../../core/errno_map.h"

#include <errno.h>
#include <sys/mman.h>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

static LinuxAddressSpace *owner(const MmSpace *space) { return space->context; }

static int host_protection(unsigned access) {
    return (access & GUEST_READ ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// Back to the window's reservation.
static int reserve(void *address, size_t size) {
    void *result = mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return result == MAP_FAILED ? -errno : 0;
}

// A new reservation of `size` bytes aligned to `alignment`, or 0.
static uintptr_t reserve_aligned(uint64_t size, uint64_t alignment) {
    size_t span = (size_t)(size + alignment);
    unsigned char *reserved = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reserved == MAP_FAILED) return 0;
    uintptr_t start = ((uintptr_t)reserved + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (start > (uintptr_t)reserved) munmap(reserved, start - (uintptr_t)reserved);
    unsigned char *end = (unsigned char *)start + size, *reserved_end = reserved + span;
    if (reserved_end > end) munmap(end, (size_t)(reserved_end - end));
    return start;
}

// ---- Chunks --------------------------------------------------------------------------------------

static uint64_t chunk_bytes(const LinuxAddressSpace *own) { return UINT64_C(1) << own->window.shift; }
static uint64_t chunk_count(const LinuxAddressSpace *own) {
    return UINT64_C(1) << (GUEST_WINDOW_ADDRESS_BITS - own->window.shift);
}

static int64_t fault_delta(const LinuxAddressSpace *own, uint64_t chunk) {
    return (int64_t)own->fault_slot - (int64_t)(chunk << own->window.shift);
}

static int has_slot(const LinuxAddressSpace *own, uint64_t chunk) {
    return own->chunk_delta[chunk] != fault_delta(own, chunk);
}

static void give_slot(LinuxAddressSpace *own, uint64_t chunk, uintptr_t host) {
    int64_t delta = (int64_t)host - (int64_t)(chunk << own->window.shift);
    own->chunk_reverse[host >> own->window.shift] = -delta;
    __atomic_store_n(&own->chunk_delta[chunk], delta, __ATOMIC_RELEASE); // translated code reads it unlocked
}

// Slots for every chunk of [start, start + size) that has none. 0 or a negative Linux errno.
static int give_slots(LinuxAddressSpace *own, uint64_t start, uint64_t size) {
    if (!guest_window_chunked(&own->window) || !size) return 0;
    uint64_t last = (start + size - 1) >> own->window.shift, chunks = chunk_count(own), chunk = chunk_bytes(own);
    if (last >= chunks) return -LINUX_ENOMEM;
    for (uint64_t c = start >> own->window.shift; c <= last; ++c) {
        if (has_slot(own, c)) continue;
        uint64_t end = c;
        while (end <= last && !has_slot(own, end)) ++end;
        uint64_t count = end - c + (end < chunks && !has_slot(own, end) ? 1 : 0);
        uint64_t bytes = count * chunk;
        uintptr_t host = 0;
        if (c && has_slot(own, c - 1)) { // after the chunk before it, at its delta
            uintptr_t want = (uintptr_t)(own->chunk_delta[c - 1] + (int64_t)(c << own->window.shift));
            void *got = mmap((void *)want, (size_t)bytes, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
            if (got == (void *)want) host = want;
            else if (got != MAP_FAILED) munmap(got, (size_t)bytes);
        }
        if (!host && !(host = reserve_aligned(bytes, chunk))) return -LINUX_ENOMEM;
        for (uint64_t i = 0; i < count; ++i) give_slot(own, c + i, host + i * chunk);
        c = end - 1;
    }
    return 0;
}

// Calls `each` on each piece of [start, start + size) that lies on the host in one piece, with its
// host address; stops at the first that fails, with its result.
typedef int (*EachPiece)(void *host, uint64_t guest, uint64_t size, void *context);
static int each_piece(const LinuxAddressSpace *own, uint64_t start, uint64_t size, EachPiece each, void *context) {
    while (size) {
        uint64_t piece = size;
        if (guest_window_chunked(&own->window)) {
            uint64_t c = start >> own->window.shift, chunk = chunk_bytes(own);
            uint64_t end = (c + 1) * chunk;
            while (end - start < size && own->chunk_delta[end >> own->window.shift] == own->chunk_delta[c])
                end += chunk;
            if (end - start < size) piece = end - start;
        }
        int error = each((void *)guest_window_host(&own->window, start), start, piece, context);
        if (error) return error;
        start += piece;
        size -= piece;
    }
    return 0;
}

// Whether [start, start + size) lies on the host in one piece; *host its host address.
static int one_piece(const LinuxAddressSpace *own, uint64_t start, uint64_t size, unsigned char **host) {
    *host = (unsigned char *)guest_window_host(&own->window, start);
    if (!guest_window_chunked(&own->window) || !size) return 1;
    for (uint64_t c = start >> own->window.shift; c <= (start + size - 1) >> own->window.shift; ++c)
        if (own->chunk_delta[c] != own->chunk_delta[start >> own->window.shift]) return 0;
    return 1;
}

// ---- MmHost --------------------------------------------------------------------------------------

typedef struct {
    unsigned access, flags;
    const MmSource *source;
    uint64_t start, offset;
} MapPiece;

static int map_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    const MapPiece *map = context;
    int map_flags = (map->flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (map->source ? 0 : MAP_ANONYMOUS) | MAP_FIXED;
    void *result = mmap(host, (size_t)size, host_protection(map->access), map_flags,
                        map->source ? (int)map->source->host_file : -1, (off_t)(map->offset + (guest - map->start)));
    return result == MAP_FAILED ? -errno : 0;
}

static int window_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                      const MmSource *source, uint64_t offset) {
    int error = give_slots(owner(space), start, size);
    if (error) return error;
    MapPiece map = {access, flags, source, start, offset};
    return each_piece(owner(space), start, size, map_piece, &map);
}

static int unmap_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest, (void)context;
    return reserve(host, (size_t)size);
}

static int window_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    return each_piece(owner(space), start, size, unmap_piece, NULL);
}

static int protect_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    return mprotect(host, (size_t)size, host_protection(*(const unsigned *)context)) ? -errno : 0;
}

static int window_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    return each_piece(owner(space), start, size, protect_piece, &access);
}

static int advise_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    return madvise(host, (size_t)size, (int)*(const uint64_t *)context) ? -errno : 0;
}

static int window_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    return each_piece(owner(space), start, size, advise_piece, &advice);
}

static int sync_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    return msync(host, (size_t)size, (int)*(const uint64_t *)context) ? -errno : 0;
}

static int window_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    return each_piece(owner(space), start, size, sync_piece, &flags);
}

// A move takes the old range and the new one each in one piece on the host (a chunked window's
// mremap of a mapping across slots that are not next to each other fails with ENOMEM).
static int window_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                       unsigned flags) {
    LinuxAddressSpace *own = owner(space);
    int error = give_slots(own, to, new_size);
    if (error) return error;
    unsigned char *from, *want;
    if (!one_piece(own, old, old_size, &from) || !one_piece(own, to, new_size, &want)) return -LINUX_ENOMEM;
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

const MmHost linux_window_host = {
    .map = window_map, .unmap = window_unmap, .protect = window_protect, .advise = window_advise,
    .move = window_move, .sync = window_sync,
};

// ---- The windows ---------------------------------------------------------------------------------

int linux_memory_init_window(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t size,
                             KernelRwLock *lock) {
    uintptr_t base = reserve_aligned(size, GUEST_WINDOW_ALIGN);
    if (!base) return -LINUX_ENOMEM;
    linux_memory_init(space, page_size, low, size, size, lock);
    space->window = (GuestWindow){.base = base, .size = size};
    // Guest memory is the window's, all of it at base + its address (core/guest.h).
    space->memory.fixed_start = 0;
    space->memory.fixed_end = size;
    space->memory.fixed_backing = (unsigned char *)base;
    return 0;
}

int linux_memory_init_chunked(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t arena,
                              unsigned shift, KernelRwLock *lock) {
    if (shift < 21 || shift > 40) return -LINUX_EINVAL;
    uint64_t chunk = UINT64_C(1) << shift, chunks = UINT64_C(1) << (GUEST_WINDOW_ADDRESS_BITS - shift);
    uint64_t reverse_bytes = UINT64_C(8) << (GUEST_WINDOW_HOST_BITS - shift);
    uint64_t delta_bytes = GUEST_WINDOW_DELTA_ENTRIES * 8;
    uint64_t used = (reverse_bytes + (chunks + 1) * 8 + page_size - 1) & ~(uint64_t)(page_size - 1);
    unsigned char *tables = mmap(NULL, (size_t)(reverse_bytes + delta_bytes), PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (tables == MAP_FAILED) return -errno;
    if (mprotect(tables, (size_t)used, PROT_READ | PROT_WRITE)) return -errno;
    uintptr_t fault = reserve_aligned(chunk, chunk);
    arena = (arena + chunk - 1) & ~(chunk - 1);
    uintptr_t arena_host = reserve_aligned(arena + chunk, chunk);
    if (!fault || !arena_host) return -LINUX_ENOMEM;

    linux_memory_init(space, page_size, low, (UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS) - page_size, 0, lock);
    space->chunk_reverse = (int64_t *)(void *)tables;
    space->chunk_delta = (int64_t *)(void *)(tables + reverse_bytes);
    space->fault_slot = fault;
    space->arena_end = arena;
    space->window = (GuestWindow){.size = UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS, .delta = space->chunk_delta,
                                  .reverse = space->chunk_reverse, .shift = shift};
    for (uint64_t h = 0; h < reverse_bytes / 8; ++h) space->chunk_reverse[h] = GUEST_WINDOW_NO_CHUNK;
    for (uint64_t c = 0; c <= chunks; ++c) space->chunk_delta[c] = fault_delta(space, c);
    // The arena, and the chunk after it, in one piece.
    for (uint64_t c = 0; c <= arena / chunk; ++c) give_slot(space, c, arena_host + c * chunk);
    space->memory.chunk_delta = space->chunk_delta;
    space->memory.chunk_count = chunks;
    space->memory.chunk_shift = shift;
    return 0;
}
