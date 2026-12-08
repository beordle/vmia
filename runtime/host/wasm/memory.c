// Guest memory in a WebAssembly memory (memory.h), and the pool of windows it is in.

#include "host/wasm/memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"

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
// the windows that hold it (`holders`).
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
static uintptr_t *free_chunks; // the pool
static size_t free_count, free_capacity;

static size_t number(uintptr_t chunk) { return chunk >> WASM_CHUNK_SHIFT; }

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
    uint16_t theirs = from == chunks.zero ? 0 : dirty[number(from)], ours = dirty[number(chunk)];
    clear_pages(chunk, ours & (uint16_t)~theirs);
    for (unsigned page = 0; page < PAGES; ++page)
        if (theirs >> page & 1) memcpy((void *)(chunk + page * PAGE), (const void *)(from + page * PAGE), PAGE);
    dirty[number(chunk)] = theirs;
    holders[number(chunk)] = 1;
    return chunk;
}

static void hold_chunk(void *context, uintptr_t chunk) {
    (void)context;
    ++holders[number(chunk)];
}

static void give_chunk(void *context, uintptr_t chunk) {
    (void)context;
    if (--holders[number(chunk)]) return;
    pool_chunk(chunk); // without room in the pool's list, the chunk stays out of use
}

static int shared_chunk(void *context, uintptr_t chunk) {
    (void)context;
    return holders[number(chunk)] > 1;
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
    dirty[number(at)] |= (uint16_t)pages_of(at, size);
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

// New memory: zeroes (the chunk of zeroes, until written), or the file's bytes from `offset` on (zero
// past its end), which are copied now. The window is the guest's alone, so there is never memory of
// the host's to keep (-EEXIST).
static int host_map(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    if (source && (flags & MM_SHARED)) return -LINUX_ENODEV; // no shared file mappings (memory.h)
    if (source && !source->contents) return -LINUX_ENODEV;   // no host files to map
    WasmSpace *space = space_of(view);
    int error = guest_paged_map(&space->paged, start, size, page_access(access));
    if (error) return error;
    changed(view, start, size);
    if (source && offset < source->length) {
        uint64_t copied = source->length - offset < size ? source->length - offset : size;
        if (guest_paged_own(&space->paged, start, copied) != copied) {
            guest_paged_unmap(&space->paged, start, size);
            return -LINUX_ENOMEM;
        }
        const unsigned char *bytes = (const unsigned char *)source->contents + offset;
        for (uint64_t done = 0; done < copied;) { // the bytes, and the chunks' pages that hold them
            size_t piece = guest_memory_piece(&space->memory, start + done, (size_t)(copied - done));
            unsigned char *at = guest_memory_data(&space->memory, start + done);
            memcpy(at, bytes + done, piece);
            for (size_t marked = 0; marked < piece;) { // a chunk at a time
                uintptr_t here = (uintptr_t)at + marked;
                size_t left = WASM_CHUNK_BYTES - (here & (WASM_CHUNK_BYTES - 1));
                size_t length = piece - marked < left ? piece - marked : left;
                dirty_range(NULL, here, length);
                marked += length;
            }
            done += piece;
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

static const MmHost wasm_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise,
    .copy = host_copy, .file_granule = 4096,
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
