// Guest memory in a WebAssembly memory (memory.h), and the pool of windows it is in.

#include "host/wasm/memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "host/wasm/memory_object.h"

#include <stdlib.h>
#include <string.h>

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

// [start, start + size) of a mapping holds `bytes` (whose end is the file's, or as far as the mapping
// goes): a chunk the mapping covers whole, of bytes that stay (MmSource.lasting), reads them in place
// until written; the rest are copied now. 0 or -ENOMEM.
static int fill(WasmSpace *space, uint64_t start, uint64_t size, const unsigned char *bytes, int lasting) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = WASM_CHUNK_BYTES - (at & (WASM_CHUNK_BYTES - 1));
        if (piece > size - done) piece = size - done;
        if (lasting && piece == WASM_CHUNK_BYTES) {
            guest_paged_borrow(&space->paged, at, (uintptr_t)(bytes + done));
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
    int error = in ? guest_paged_map_bytes(&space->paged, start, in, access, (uintptr_t)object->bytes + offset) : 0;
    if (!error && in < size) error = guest_paged_map(&space->paged, start + in, size - in, access | GUEST_PAGED_SHARED);
    if (error) guest_paged_unmap(&space->paged, start, size);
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
    // A memory object's handle is the only host file this host has (the worker copies the rest).
    if (source && source->host_file >= 0) {
        if (!(flags & MM_SHARED)) return -LINUX_ENODEV; // a private copy is the caller's to make
        changed(view, start, size);
        return map_object(space, start, size, page_access(access), wasm_object(source->host_file), offset);
    }
    if (source && ((flags & MM_SHARED) || !source->contents)) return -LINUX_ENODEV; // memory.h
    unsigned kind = !source && (flags & MM_SHARED) ? GUEST_PAGED_SHARED : 0;
    int error = guest_paged_map(&space->paged, start, size, page_access(access) | kind);
    if (error) return error;
    changed(view, start, size);
    if (source && offset < source->length) {
        uint64_t length = source->length - offset < size ? source->length - offset : size;
        if (fill(space, start, length, (const unsigned char *)source->contents + offset, source->lasting)) {
            guest_paged_unmap(&space->paged, start, size);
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
    guest_paged_unmap(&space_of(view)->paged, start, size);
    return 0;
}

static int host_protect(const MmSpace *view, uint64_t start, uint64_t size, unsigned access) {
    if (access & GUEST_WRITE) changed(view, start, size); // code that may be written is not known
    guest_paged_protect(&space_of(view)->paged, start, size, page_access(access));
    return 0;
}

// Linux's discarding advice: private memory reads as zero again (a private file mapping, which this
// host copied, as well: it keeps no file to read again).
static int discard(const MmSpace *view, uint64_t start, uint64_t size, unsigned kind, unsigned access, void *context) {
    (void)kind, (void)access, (void)context;
    changed(view, start, size);
    return guest_paged_zero(&space_of(view)->paged, start, size);
}

static int host_advise(const MmSpace *view, uint64_t start, uint64_t size, uint64_t advice) {
    return mm_advise_discarding(view, start, size, advice, discard, NULL);
}

// A fork's copy: the parent's chunks, shared until one of the two writes them.
static int host_copy(const MmSpace *view, uint64_t start, uint64_t size, const MmSpace *from) {
    return guest_paged_fork(&space_of(view)->paged, &space_of(from)->paged, start, size);
}

// A fork's shared memory: the parent's chunks, which both write.
static int host_share(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                      uint64_t from_start) {
    if (from_start != start) return -LINUX_EINVAL; // a fork's is at the same place
    return guest_paged_share(&space_of(view)->paged, &space_of(from)->paged, start, size, page_access(access));
}

// mremap: the mapping's chunks go over to their new place where they can (guest_paged_move), and what
// it grows by is new memory of its kind; a mapping of a memory object maps the object's bytes at its
// new place and size (map_object), nothing to move.
static int host_move(const MmSpace *view, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    GuestPaged *paged = &space_of(view)->paged;
    uint8_t first = paged->pages[old / PAGE];
    unsigned access = first & (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
    unsigned kind = first & GUEST_PAGED_SHARED;
    uint64_t kept = old_size < new_size ? old_size : new_size;
    changed(view, old, old_size);
    changed(view, to, new_size);
    uintptr_t bytes = kind ? guest_window_paged_host(&paged->view, old) : 0; // where its first page's bytes are
    const WasmObject *object = bytes ? wasm_object_at(bytes) : NULL;
    if (object) {
        uint64_t offset = bytes - (uintptr_t)object->bytes;
        if (to == old) return map_object(space_of(view), old + old_size, new_size - old_size, access, object, offset + old_size);
        int error = map_object(space_of(view), to, new_size, access, object, offset);
        if (!error) guest_paged_unmap(paged, old, old_size); // MM_KEEP_OLD is for private memory
        return error;
    }
    if (to == old) return guest_paged_map(paged, old + old_size, new_size - old_size, access | kind);
    // The new place first, so that only a copy that finds no memory can fail once bytes have moved.
    int error = guest_paged_map(paged, to, kept, access | kind);
    if (!error && new_size > kept && (error = guest_paged_map(paged, to + kept, new_size - kept, access | kind)))
        guest_paged_unmap(paged, to, kept);
    if (!error && (error = guest_paged_move(paged, old, to, kept))) guest_paged_unmap(paged, to, new_size);
    if (error) return error;
    if (flags & MM_KEEP_OLD) return guest_paged_zero(paged, old, old_size);
    guest_paged_unmap(paged, old, old_size);
    return 0;
}

static const MmHost wasm_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise, .move = host_move,
    .share = host_share, .copy = host_copy, .file_granule = 4096, .reads_in_place = 1,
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
    space->memory = (GuestMemory){.page_size = page_size, .window = &space->paged.view, .paged = &space->paged};
    space->low = WASM_SPACE_LOW;
    space->high = WASM_SPACE_BYTES;
    return 0;
}

MmSpace wasm_space_view(WasmSpace *space) {
    return (MmSpace){.memory = &space->memory, .low = space->low, .high = space->high, .shared_low = space->high,
                     .use_window_arena = 1, .host = &wasm_host, .context = space};
}

void wasm_space_reset(WasmSpace *space) {
    MmSpace view = wasm_space_view(space);
    mm_unmap(&view, space->low, space->high - space->low);
    guest_paged_clear(&space->paged); // the stack, which the region list does not have
    space->memory.stack = (GuestRegion){0};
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
