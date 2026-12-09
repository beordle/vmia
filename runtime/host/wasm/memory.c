// Guest memory in a WebAssembly memory (memory.h), and the pool of windows it is in.

#include "host/wasm/memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "host/nommu/map_file.h"
#include "host/nommu/memory_object.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// 64 MiB sparse bands for 47-bit guest addresses >= WASM_SPACE_BYTES (28 KiB of tables each).
enum { WASM_HIGH_BAND_SHIFT = 26 };
#define WASM_HIGH_BAND_BYTES (UINT64_C(1) << WASM_HIGH_BAND_SHIFT)

struct WasmHighBand {
    uint64_t base;
    GuestPaged paged;
    void *tables;
};

static WasmSpace *space_of(const MmSpace *view) { return view->context; }

// ---- The chunks ----------------------------------------------------------------------------------
//
// A wasm memory only grows: a page the guest touched stays the browser's to count until the module
// ends. What is ours is not to touch a page that does not need it, and to use the touched ones again.
// So a chunk is never given back to the allocator: one no window holds any more goes to the pool, and
// the next copy of any process takes it, with what is known of each of its pages: whether it may hold
// something other than zero (`dirty`, a bit a page, by the chunk's place in the memory). A fresh
// chunk's pages are all zero (memory.grow's are) and stay so until a window says they may not be
// (GuestPagedHost.dirty: the guest may write them, or the window wrote them). A copy of zeroes then
// clears only the pages that may not be zero, and a copy of a chunk copies only the pages that may
// not be zero: what the browser counts follows what the guests wrote, not what they mapped.
//
// Memory never written is the chunk of zeroes (`zero`), which every window shares and nothing writes;
// a fork shares the parent's chunks with the child (core/mm/guest_paged.h). Each chunk has a count of
// the windows that hold it (`holders`). A window's slot may also be an image file's bytes, lent in
// place (guest_paged_borrow), or a memory object's bytes (guest_paged_map_bytes; memory.h): no chunk,
// which `lent` tells apart; a window's hold of an object's chunk is a hold of the object.
//
// The memory grows a batch of chunks at a time (GROW_CHUNKS): growing is slow in a browser, which may
// move the buffer and has every view of it made again.

enum {
    PAGE = 4096,
    PAGES = WASM_CHUNK_BYTES / PAGE,       // a chunk's
    GROW_CHUNKS = 16,                      // 1 MiB
    MEMORY_CHUNKS = 1 << (32 - WASM_CHUNK_SHIFT), // the most a wasm32 memory has
};
_Static_assert(PAGES <= 16, "a chunk's dirty bits are 16");

// Each chunk's pages that may not be zero, and how many windows hold it; zero in .bss, which costs
// nothing until written.
static uint16_t dirty[MEMORY_CHUNKS];
static uint32_t holders[MEMORY_CHUNKS];
static uint8_t chunk_bits[MEMORY_CHUNKS / 8]; // which numbers are chunks
static uintptr_t *free_chunks; // the pool
static size_t free_count, free_capacity;

static size_t number(uintptr_t chunk) { return chunk >> WASM_CHUNK_SHIFT; }

// Whether a window's slot is bytes lent (a file's) rather than a chunk.
static int lent(uintptr_t slot) {
    return (slot & (WASM_CHUNK_BYTES - 1)) || !(chunk_bits[number(slot) / 8] >> (number(slot) % 8) & 1);
}

static int pool_chunk(uintptr_t chunk) {
    if (free_count == free_capacity) {
        size_t capacity = free_capacity ? 2 * free_capacity : 256;
        uintptr_t *grown = realloc(free_chunks, capacity * sizeof *grown);
        if (!grown) return -1;
        free_chunks = grown, free_capacity = capacity;
    }
    free_chunks[free_count++] = chunk;
    return 0;
}

// A chunk from the pool, or new from the memory; 0 when the memory cannot grow.
static uintptr_t fresh_chunk(void) {
    if (!free_count) {
        int count = GROW_CHUNKS;
        unsigned char *fresh = wasm_memory_fresh((size_t)count * WASM_CHUNK_BYTES);
        if (!fresh) fresh = wasm_memory_fresh(WASM_CHUNK_BYTES), count = 1; // what room is left
        if (!fresh) return 0;
        for (int i = 0; i < count; ++i) {
            size_t n = number((uintptr_t)fresh) + (size_t)i;
            chunk_bits[n / 8] |= (uint8_t)(1u << (n % 8));
        }
        // The batch's other chunks to the pool, from the top, so that the next takes go up through it
        // and a mapping's chunks lie next to each other, one piece for core's copies.
        for (int i = count - 1; i > 0; --i)
            if (pool_chunk((uintptr_t)fresh + (uintptr_t)i * WASM_CHUNK_BYTES)) break;
        return (uintptr_t)fresh;
    }
    return free_chunks[--free_count];
}

static void clear_pages(uintptr_t chunk, unsigned mask) {
    for (unsigned page = 0; page < PAGES; ++page)
        if (mask >> page & 1) memset((void *)(chunk + page * PAGE), 0, PAGE);
    dirty[number(chunk)] &= (uint16_t)~mask;
}

static GuestPagedHost chunks; // `zero` is the first space's to set (zero_chunk)

static uintptr_t copy_chunk(void *context, uintptr_t from) {
    (void)context;
    uintptr_t chunk = fresh_chunk();
    if (!chunk) return 0;
    uint16_t theirs = from == chunks.zero ? 0 : lent(from) ? (uint16_t)((1u << PAGES) - 1) : dirty[number(from)];
    uint16_t ours = dirty[number(chunk)];
    clear_pages(chunk, ours & (uint16_t)~theirs);
    for (unsigned page = 0; page < PAGES; ++page)
        if (theirs >> page & 1) memcpy((void *)(chunk + page * PAGE), (const void *)(from + page * PAGE), PAGE);
    dirty[number(chunk)] = theirs;
    holders[number(chunk)] = 1;
    return chunk;
}

static void hold_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (!lent(chunk)) {
        ++holders[number(chunk)];
        return;
    }
    WasmObject *object = wasm_object_at(chunk); // else an image's file, which outlives every window
    if (object) wasm_object_hold(object);
}

static void give_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (lent(chunk)) {
        WasmObject *object = wasm_object_at(chunk);
        if (object) wasm_object_give(object);
        return;
    }
    if (--holders[number(chunk)]) return;
    pool_chunk(chunk); // without room in the pool's list, the chunk stays out of use
}

static int shared_chunk(void *context, uintptr_t chunk) {
    (void)context;
    return lent(chunk) || holders[number(chunk)] > 1;
}

// The pages of [at, at + size) of a chunk, as a mask.
static unsigned pages_of(uintptr_t at, size_t size) {
    unsigned first = (unsigned)((at & (WASM_CHUNK_BYTES - 1)) / PAGE), count = (unsigned)((size + PAGE - 1) / PAGE);
    return ((1u << count) - 1) << first;
}

static void clear_range(void *context, uintptr_t at, size_t size) {
    (void)context;
    clear_pages(at & ~(uintptr_t)(WASM_CHUNK_BYTES - 1), pages_of(at, size) & dirty[number(at)]);
}

static void dirty_range(void *context, uintptr_t at, size_t size) {
    (void)context;
    if (!lent(at & ~(uintptr_t)(WASM_CHUNK_BYTES - 1))) dirty[number(at)] |= (uint16_t)pages_of(at, size); // the pool's
}

// The chunk of zeroes: one from the memory, never written. 0 or -ENOMEM.
static int zero_chunk(void) {
    if (chunks.zero) return 0;
    uintptr_t zero = fresh_chunk();
    if (!zero) return -LINUX_ENOMEM;
    clear_pages(zero, dirty[number(zero)]);
    chunks = (GuestPagedHost){.zero = zero, .copy = copy_chunk, .hold = hold_chunk, .give = give_chunk,
                              .shared = shared_chunk, .clear = clear_range, .dirty = dirty_range};
    return 0;
}

// What of [start, start + size) the code watch knew is no longer so (memory.h).
static void changed(const MmSpace *view, uint64_t start, uint64_t size) {
    const WasmSpace *space = space_of(view);
    if (space->watch) space->watch->changed(space->watch_context, start, size);
}

static unsigned page_access(unsigned access) {
    return (access & GUEST_READ ? GUEST_WINDOW_PAGE_READ : 0) | (access & GUEST_WRITE ? GUEST_WINDOW_PAGE_WRITE : 0);
}

static GuestPaged *band_for(WasmSpace *space, uint64_t guest, int create, uint64_t *base) {
    if (guest < WASM_SPACE_BYTES) {
        *base = 0;
        return &space->paged;
    }
    uint64_t band_base = guest & ~(WASM_HIGH_BAND_BYTES - 1);
    for (size_t i = 0; i < space->high_band_count; ++i) {
        if (space->high_bands[i].base == band_base) {
            *base = band_base;
            return &space->high_bands[i].paged;
        }
    }
    if (!create) return NULL;
    if (space->high_band_count == space->high_band_capacity) {
        size_t cap = space->high_band_capacity ? space->high_band_capacity * 2 : 4;
        WasmHighBand *grown = realloc(space->high_bands, cap * sizeof(*grown));
        if (!grown) return NULL;
        space->high_bands = grown;
        space->high_band_capacity = cap;
    }
    size_t tbytes = guest_paged_table_bytes(WASM_CHUNK_SHIFT, WASM_HIGH_BAND_BYTES);
    void *tables = calloc(1, tbytes);
    if (!tables) return NULL;
    WasmHighBand *band = &space->high_bands[space->high_band_count++];
    band->base = band_base;
    band->tables = tables;
    guest_paged_init(&band->paged, &chunks, WASM_CHUNK_SHIFT, WASM_HIGH_BAND_BYTES, tables);
    *base = band_base;
    return &band->paged;
}

static const GuestWindow *high_window_cb(const GuestWindow *window, uint64_t guest, uint64_t *base) {
    const GuestPaged *paged = (const GuestPaged *)window;
    WasmSpace *space = (WasmSpace *)((char *)paged - offsetof(WasmSpace, paged));
    GuestPaged *sub = band_for(space, guest, 0, base);
    return sub ? &sub->view : NULL;
}

static GuestPaged *high_paged_cb(GuestPaged *paged, uint64_t guest, uint64_t *base) {
    WasmSpace *space = (WasmSpace *)((char *)paged - offsetof(WasmSpace, paged));
    return band_for(space, guest, 0, base);
}

static uint64_t band_piece(uint64_t at, uint64_t remaining) {
    uint64_t limit = at < WASM_SPACE_BYTES ? WASM_SPACE_BYTES : (at & ~(WASM_HIGH_BAND_BYTES - 1)) + WASM_HIGH_BAND_BYTES;
    uint64_t avail = limit - at;
    return remaining < avail ? remaining : avail;
}

static int paged_map(WasmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 1, &base);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map(band, at - base, piece, access);
        if (error) return error;
        done += piece;
    }
    return 0;
}

static int paged_map_bytes(WasmSpace *space, uint64_t start, uint64_t size, unsigned access, uintptr_t bytes) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 1, &base);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map_bytes(band, at - base, piece, access, bytes + (uintptr_t)done);
        if (error) return error;
        done += piece;
    }
    return 0;
}

static void paged_unmap(WasmSpace *space, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) guest_paged_unmap(band, at - base, piece);
        done += piece;
    }
}

static void paged_protect(WasmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) guest_paged_protect(band, at - base, piece, access);
        done += piece;
    }
}

static int paged_zero(WasmSpace *space, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) {
            int error = guest_paged_zero(band, at - base, piece);
            if (error) return error;
        }
        done += piece;
    }
    return 0;
}

static int paged_fork(WasmSpace *child, WasmSpace *parent, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), cb = 0, pb = 0;
        GuestPaged *pband = band_for(parent, at, 0, &pb);
        GuestPaged *cband = band_for(child, at, 1, &cb);
        if (!cband) return -LINUX_ENOMEM;
        if (pband) {
            int error = guest_paged_fork(cband, pband, at - cb, piece);
            if (error) return error;
        }
        done += piece;
    }
    return 0;
}

static int paged_share(WasmSpace *child, WasmSpace *parent, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), cb = 0, pb = 0;
        GuestPaged *pband = band_for(parent, at, 0, &pb);
        GuestPaged *cband = band_for(child, at, 1, &cb);
        if (!pband) return -LINUX_EFAULT;
        if (!cband) return -LINUX_ENOMEM;
        int error = guest_paged_share(cband, pband, at - cb, piece, access);
        if (error) return error;
        done += piece;
    }
    return 0;
}

// [start, start + size) of a mapping holds `bytes` (whose end is the file's, or as far as the mapping
// goes): a chunk the mapping covers whole, of bytes that stay (MmSource.lasting), reads them in place
// until written; the rest are copied now. 0 or -ENOMEM.
static int fill(WasmSpace *space, uint64_t start, uint64_t size, const unsigned char *bytes, int lasting) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = WASM_CHUNK_BYTES - (at & (WASM_CHUNK_BYTES - 1));
        if (piece > size - done) piece = size - done;
        if (lasting && piece == WASM_CHUNK_BYTES) {
            uint64_t base = 0;
            GuestPaged *band = band_for(space, at, 0, &base);
            if (band) guest_paged_borrow(band, at - base, (uintptr_t)(bytes + done));
        } else {
            if (guest_paged_own(&space->paged, at, piece) != piece) return -LINUX_ENOMEM;
            unsigned char *into = guest_memory_data(&space->memory, at);
            memcpy(into, bytes + done, (size_t)piece);
            dirty_range(NULL, (uintptr_t)into, (size_t)piece);
        }
        done += piece;
    }
    return 0;
}

// [start, start + size) of the window maps `object` from `offset` from now on: its bytes, in place
// (memory.h, "Shared mappings of memory objects"); past its capacity, zeroes. 0 or -ENOMEM.
static int map_object(WasmSpace *space, uint64_t start, uint64_t size, unsigned access, const WasmObject *object,
                      uint64_t offset) {
    uint64_t held = offset < object->capacity ? object->capacity - offset : 0, in = size < held ? size : held;
    int error = in ? paged_map_bytes(space, start, in, access, (uintptr_t)object->bytes + offset) : 0;
    if (!error && in < size) error = paged_map(space, start + in, size - in, access | GUEST_PAGED_SHARED);
    if (error) paged_unmap(space, start, size);
    return error;
}

// New memory: zeroes (the chunk of zeroes, until written), shared memory (MM_SHARED without a file:
// chunks the windows that hold it write in place), a memory object's bytes (MM_SHARED of the object,
// MmSource.host_file: map_object), or the file's bytes from `offset` on (zero past its end), read in
// place where they last and copied otherwise (fill). The window is the guest's alone, so there is
// never memory of the host's to keep (-EEXIST).
static int host_map(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    WasmSpace *space = space_of(view);
    // A memory object's handle is the only host file this host maps directly for shared mappings.
    if (source && source->host_file >= 0 && (flags & MM_SHARED)) {
        changed(view, start, size);
        return map_object(space, start, size, page_access(access), wasm_object(source->host_file), offset);
    }
    if (source && !source->contents) return -LINUX_ENODEV;
    if (source && (flags & MM_SHARED)) {
        if (!(source->lasting && source->shared_no_write)) return -LINUX_ENODEV;
        if (access & GUEST_WRITE) return -LINUX_EACCES;
    }
    unsigned kind = !source && (flags & MM_SHARED) ? GUEST_PAGED_SHARED : 0;
    int error = paged_map(space, start, size, page_access(access) | kind);
    if (error) return error;
    changed(view, start, size);
    if (source && offset < source->length) {
        uint64_t length = source->length - offset < size ? source->length - offset : size;
        if (fill(space, start, length, (const unsigned char *)source->contents + offset, source->lasting)) {
            paged_unmap(space, start, size);
            return -LINUX_ENOMEM;
        }
    }
    // Execute permission is not the host's to see (mm_host_access): every private mapping of a file's
    // bytes that cannot be written may be code.
    if (source && space->watch && !(access & GUEST_WRITE))
        space->watch->mapped(space->watch_context, start, size, source->contents, source->length, offset);
    return 0;
}

static int host_unmap(const MmSpace *view, uint64_t start, uint64_t size) {
    changed(view, start, size);
    paged_unmap(space_of(view), start, size);
    return 0;
}

static int host_protect(const MmSpace *view, uint64_t start, uint64_t size, unsigned access) {
    if (access & GUEST_WRITE) changed(view, start, size); // code that may be written is not known
    paged_protect(space_of(view), start, size, page_access(access));
    return 0;
}

static int wasm_zero_cb(const MmSpace *view, uint64_t start, uint64_t size) {
    return paged_zero(space_of(view), start, size);
}

static int wasm_fill_cb(const MmSpace *view, uint64_t start, uint64_t length, const unsigned char *bytes, int lasting) {
    return fill(space_of(view), start, length, bytes, lasting);
}

// Linux's discarding advice: anonymous memory reads as zero again; private file mappings reload
// their backing file bytes (zero-copy re-borrow for imagefs, live WasmObject bytes for tmpfs).
static int discard(const MmSpace *view, uint64_t start, uint64_t size, unsigned kind, unsigned access, void *context) {
    (void)access, (void)context;
    changed(view, start, size);
    return nommu_advise_discard(view, start, size, kind, wasm_zero_cb, wasm_fill_cb);
}

static int host_advise(const MmSpace *view, uint64_t start, uint64_t size, uint64_t advice) {
    return mm_advise_discarding(view, start, size, advice, discard, NULL);
}

// A fork's copy: the parent's chunks, shared until one of the two writes them.
static int host_copy(const MmSpace *view, uint64_t start, uint64_t size, const MmSpace *from) {
    return paged_fork(space_of(view), space_of(from), start, size);
}

// A fork's shared memory: the parent's chunks, which both write.
static int host_share(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                      uint64_t from_start) {
    if (from_start != start) return -LINUX_EINVAL; // a fork's is at the same place
    return paged_share(space_of(view), space_of(from), start, size, page_access(access));
}

// mremap: the mapping's chunks go over to their new place where they can (guest_paged_move), and what
// it grows by is new memory of its kind; a mapping of a memory object maps the object's bytes at its
// new place and size (map_object), nothing to move.
static int host_move(const MmSpace *view, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    WasmSpace *space = space_of(view);
    uint64_t obase = 0;
    GuestPaged *oband = band_for(space, old, 0, &obase);
    if (!oband) return -LINUX_EFAULT;
    uint8_t first = oband->pages[(old - obase) / PAGE];
    unsigned access = first & (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
    unsigned kind = first & GUEST_PAGED_SHARED;
    uint64_t kept = old_size < new_size ? old_size : new_size;
    changed(view, old, old_size);
    changed(view, to, new_size);
    uintptr_t bytes = kind ? guest_window_paged_host(&space->paged.view, old) : 0; // where its first page's bytes are
    const WasmObject *object = bytes ? wasm_object_at(bytes) : NULL;
    if (object) {
        uint64_t offset = bytes - (uintptr_t)object->bytes;
        if (to == old) return map_object(space, old + old_size, new_size - old_size, access, object, offset + old_size);
        int error = map_object(space, to, new_size, access, object, offset);
        if (!error) paged_unmap(space, old, old_size); // MM_KEEP_OLD is for private memory
        return error;
    }
    if (to == old) return paged_map(space, old + old_size, new_size - old_size, access | kind);
    // Fast path when both ranges lie in the same band.
    uint64_t tbase = 0;
    int same_band = (old < WASM_SPACE_BYTES && old + old_size <= WASM_SPACE_BYTES &&
                     to < WASM_SPACE_BYTES && to + new_size <= WASM_SPACE_BYTES) ||
                    (old >= WASM_SPACE_BYTES && to >= WASM_SPACE_BYTES &&
                     (old & ~(WASM_HIGH_BAND_BYTES - 1)) == ((old + old_size - 1) & ~(WASM_HIGH_BAND_BYTES - 1)) &&
                     (to & ~(WASM_HIGH_BAND_BYTES - 1)) == ((to + new_size - 1) & ~(WASM_HIGH_BAND_BYTES - 1)) &&
                     (old & ~(WASM_HIGH_BAND_BYTES - 1)) == (to & ~(WASM_HIGH_BAND_BYTES - 1)));
    if (same_band) {
        GuestPaged *band = band_for(space, to, 1, &tbase);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map(band, to - tbase, kept, access | kind);
        if (!error && new_size > kept &&
            (error = guest_paged_map(band, to - tbase + kept, new_size - kept, access | kind)))
            guest_paged_unmap(band, to - tbase, kept);
        if (!error && (error = guest_paged_move(band, old - obase, to - tbase, kept)))
            guest_paged_unmap(band, to - tbase, new_size);
        if (error) return error;
        if (flags & MM_KEEP_OLD) return guest_paged_zero(band, old - obase, old_size);
        guest_paged_unmap(band, old - obase, old_size);
        return 0;
    }
    // Cross-band move: map destination, copy bytes, then unmap/zero source.
    int error = paged_map(space, to, new_size, access | kind);
    if (error) return error;
    unsigned char *tmp = kept ? malloc((size_t)kept) : NULL;
    if (kept && !tmp) {
        paged_unmap(space, to, new_size);
        return -LINUX_ENOMEM;
    }
    if (kept) {
        guest_memory_read(&space->memory, old, tmp, (size_t)kept);
        guest_memory_write(&space->memory, to, tmp, (size_t)kept);
        free(tmp);
    }
    if (flags & MM_KEEP_OLD) return paged_zero(space, old, old_size);
    paged_unmap(space, old, old_size);
    return 0;
}

static const MmHost wasm_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise, .move = host_move,
    .share = host_share, .copy = host_copy, .file_granule = 4096, .reads_in_place = 1,
    .file_keep = nommu_file_keep, .file_drop = nommu_file_drop, .unwritten = nommu_file_unwritten,
};

void *wasm_memory_fresh(size_t bytes) {
    enum { WASM_PAGE = 65536 };
    size_t pages = bytes / WASM_PAGE + (bytes % WASM_PAGE != 0);
    // The allocator's own growth (sbrk) takes the pages after these: it keeps no assumption that
    // the memory's end is its own.
    size_t old = __builtin_wasm_memory_grow(0, pages);
    return old == (size_t)-1 ? NULL : (void *)(old * WASM_PAGE);
}

// Tables of ended processes' windows, zero (guest_paged.h), for the next.
typedef struct PooledTables {
    struct PooledTables *next;
} PooledTables;
static PooledTables *pooled_tables;

int wasm_space_init(WasmSpace *space, size_t page_size) {
    *space = (WasmSpace){0};
    if (zero_chunk()) return -LINUX_ENOMEM;
    void *tables = pooled_tables;
    if (tables) {
        pooled_tables = pooled_tables->next;
        memset(tables, 0, sizeof(PooledTables)); // what the pool kept in them
    } else if (!(tables = wasm_memory_fresh(guest_paged_table_bytes(WASM_CHUNK_SHIFT, WASM_SPACE_BYTES)))) {
        return -LINUX_ENOMEM;
    }
    guest_paged_init(&space->paged, &chunks, WASM_CHUNK_SHIFT, WASM_SPACE_BYTES, tables);
    space->paged.view.high_window = high_window_cb;
    space->paged.high_paged = high_paged_cb;
    space->memory = (GuestMemory){.page_size = page_size, .window = &space->paged.view, .paged = &space->paged};
    space->low = WASM_SPACE_LOW;
    space->high = WASM_SPACE_BYTES;
    return 0;
}

void wasm_space_enable_64bit(WasmSpace *space) {
    space->full_64bit = 1;
    space->high = UINT64_C(1) << 47;
}

int wasm_space_find_high_band(const WasmSpace *space, uint64_t guest, uint64_t *base,
                              const uintptr_t **load, const uintptr_t **store) {
    if (!space || guest < WASM_SPACE_BYTES) return 0;
    uint64_t band_base = guest & ~(WASM_HIGH_BAND_BYTES - 1);
    for (size_t i = 0; i < space->high_band_count; ++i) {
        if (space->high_bands[i].base == band_base) {
            if (base) *base = band_base;
            if (load) *load = space->high_bands[i].paged.view.load;
            if (store) *store = space->high_bands[i].paged.view.store;
            return 1;
        }
    }
    return 0;
}

int wasm_space_high_band_at(const WasmSpace *space, size_t index, uint64_t *base,
                            const uintptr_t **load, const uintptr_t **store) {
    if (!space || index >= space->high_band_count) return 0;
    if (base) *base = space->high_bands[index].base;
    if (load) *load = space->high_bands[index].paged.view.load;
    if (store) *store = space->high_bands[index].paged.view.store;
    return 1;
}

MmSpace wasm_space_view(WasmSpace *space) {
    if (space->full_64bit) {
        return (MmSpace){
            .memory = &space->memory,
            .low = space->low,
            .high = space->high,
            .shared_high = MM_ARENA,
            .shared_low = MM_ARENA_END,
            .map_32bit_limit = UINT64_C(0x80000000),
            .use_window_arena = 0,
            .host = &wasm_host,
            .context = space,
        };
    }
    return (MmSpace){.memory = &space->memory, .low = space->low, .high = space->high, .shared_low = space->high,
                     .use_window_arena = 1, .host = &wasm_host, .context = space};
}

static void clear_high_bands(WasmSpace *space) {
    for (size_t i = 0; i < space->high_band_count; ++i) {
        guest_paged_clear(&space->high_bands[i].paged);
        free(space->high_bands[i].tables);
    }
    free(space->high_bands);
    space->high_bands = NULL;
    space->high_band_count = 0;
    space->high_band_capacity = 0;
}

void wasm_space_reset(WasmSpace *space) {
    MmSpace view = wasm_space_view(space);
    mm_reset(&view);
    guest_paged_clear(&space->paged); // the stack, which the region list does not have
    clear_high_bands(space);
    space->brk_start = space->brk = 0;
}

void wasm_space_destroy(WasmSpace *space) {
    if (!space->paged.slot) return;
    wasm_space_reset(space);
    free(space->memory.regions);
    // The tables to the pool, zero again, for the next process (the module's memory never shrinks).
    PooledTables *tables = (PooledTables *)space->paged.slot;
    tables->next = pooled_tables;
    pooled_tables = tables;
    *space = (WasmSpace){0};
}

int64_t wasm_space_map_stack(WasmSpace *space, uint64_t size) {
    MmSpace view = wasm_space_view(space);
    const unsigned permissions = GUEST_READ | GUEST_WRITE;
    int64_t address = mm_place(&view, 0, size, permissions, 0);
    if (address < 0) return address;
    int error = mm_record_unmap(&space->memory, (uint64_t)address, size); // kept apart from the list
    if (error) return error;
    space->memory.stack = (GuestRegion){.start = {(uint64_t)address}, .size = size, .permissions = permissions};
    return address;
}

int64_t wasm_space_reserve(WasmSpace *space, uint64_t size) {
    MmSpace view = wasm_space_view(space);
    int64_t address = mm_place(&view, 0, size, GUEST_READ | GUEST_WRITE, 0);
    if (address >= 0 && guest_paged_own(&space->paged, (uint64_t)address, size) != size) { // the loader writes it
        mm_unmap(&view, (uint64_t)address, size);
        return -LINUX_ENOMEM;
    }
    return address;
}
