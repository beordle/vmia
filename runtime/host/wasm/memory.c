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
// So a chunk is never given back to the allocator: one no mapping holds goes to the pool, and the
// next mapping of any process takes it, with what is known of each of its pages: whether it may hold
// something other than zero (`dirty`, a bit a page, by the chunk's place in the memory). A fresh
// chunk's pages are all zero (memory.grow's are) and stay so until the guest may have written them:
// until they are mapped. A mapping of zeroes then clears only the pages that may not be zero, and a
// fork copies only the pages that are not (MmHost.untouched): what the browser counts follows what
// the guests wrote, not what they mapped.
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

static uint16_t dirty[MEMORY_CHUNKS]; // each chunk's pages that may not be zero; a page of zeroes in .bss
static uintptr_t *free_chunks;        // the pool
static size_t free_count, free_capacity;

static uint16_t *dirty_of(uintptr_t chunk) { return &dirty[chunk >> WASM_CHUNK_SHIFT]; }

static int give_chunk(uintptr_t chunk) {
    if (free_count == free_capacity) {
        size_t capacity = free_capacity ? 2 * free_capacity : 256;
        uintptr_t *grown = realloc(free_chunks, capacity * sizeof *grown);
        if (!grown) return -1;
        free_chunks = grown, free_capacity = capacity;
    }
    free_chunks[free_count++] = chunk;
    return 0;
}

static uintptr_t take(void *context) {
    (void)context;
    if (!free_count) {
        int count = GROW_CHUNKS;
        unsigned char *fresh = wasm_memory_fresh((size_t)count * WASM_CHUNK_BYTES);
        if (!fresh) fresh = wasm_memory_fresh(WASM_CHUNK_BYTES), count = 1; // what room is left
        if (!fresh) return 0;
        // The batch's other chunks to the pool, from the top, so that the next takes go up through it
        // and a mapping's chunks lie next to each other, one piece for core's copies.
        for (int i = count - 1; i > 0; --i)
            if (give_chunk((uintptr_t)fresh + (uintptr_t)i * WASM_CHUNK_BYTES)) break;
        return (uintptr_t)fresh;
    }
    return free_chunks[--free_count];
}

static void give(void *context, uintptr_t chunk) {
    (void)context;
    give_chunk(chunk); // without room in the pool's list, the chunk stays out of use
}

static const GuestPagedHost chunk_host = {take, give, NULL};

// The window's host address of guest address `guest`, which a mapping holds.
static unsigned char *at(const WasmSpace *space, uint64_t guest) {
    return (unsigned char *)guest_window_paged_host(&space->paged.view, guest);
}

// [start, start + size) of the window may be written by the guest from now on.
static void mark_used(WasmSpace *space, uint64_t start, uint64_t size) {
    for (uint64_t page = start / PAGE, end = (start + size + PAGE - 1) / PAGE; page < end; ++page) {
        uintptr_t host = (uintptr_t)at(space, page * PAGE);
        *dirty_of(host) |= (uint16_t)(1u << ((host & (WASM_CHUNK_BYTES - 1)) / PAGE));
    }
}

static int is_zero_page(const WasmSpace *space, uint64_t guest) {
    uintptr_t host = (uintptr_t)at(space, guest);
    return !(*dirty_of(host) >> ((host & (WASM_CHUNK_BYTES - 1)) / PAGE) & 1);
}

// Makes [start, start + size) zero, writing only the pages that may not be: the guest may write them
// from now on.
static void make_zero(WasmSpace *space, uint64_t start, uint64_t size) {
    uint64_t end = start + size;
    while (start < end) {
        uint64_t next = (start / PAGE + 1) * PAGE;
        if (next > end) next = end;
        if (!is_zero_page(space, start)) memset(at(space, start), 0, (size_t)(next - start));
        start = next;
    }
    mark_used(space, end - size, size);
}

static int all_zero(const unsigned char *bytes, size_t size) {
    const uint64_t *words = (const uint64_t *)bytes;
    for (size_t i = 0; i < size / sizeof(*words); ++i)
        if (words[i]) return 0;
    return 1;
}

// What of [start, start + size) the code watch knew is no longer so (memory.h).
static void changed(const MmSpace *view, uint64_t start, uint64_t size) {
    const WasmSpace *space = space_of(view);
    if (space->watch) space->watch->changed(space->watch_context, start, size);
}

static unsigned page_access(unsigned access) {
    return (access & GUEST_READ ? GUEST_WINDOW_PAGE_READ : 0) | (access & GUEST_WRITE ? GUEST_WINDOW_PAGE_WRITE : 0);
}

// New memory: zeroes, or the file's bytes from `offset` on (zero past its end). The window is the
// guest's alone, so there is never memory of the host's to keep (-EEXIST).
static int host_map(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    if (source && (flags & MM_SHARED)) return -LINUX_ENODEV; // no shared file mappings (memory.h)
    if (source && !source->contents) return -LINUX_ENODEV;   // no host files to map
    WasmSpace *space = space_of(view);
    int error = guest_paged_map(&space->paged, start, size, page_access(access));
    if (error) return error;
    changed(view, start, size);
    uint64_t copied = 0;
    if (source && offset < source->length) {
        copied = source->length - offset < size ? source->length - offset : size;
        guest_memory_write(&space->memory, start, (const unsigned char *)source->contents + offset, (size_t)copied);
        mark_used(space, start, copied);
    }
    make_zero(space, start + copied, size - copied);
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
    make_zero(space_of(view), start, size);
    return 0;
}

static int host_advise(const MmSpace *view, uint64_t start, uint64_t size, uint64_t advice) {
    return mm_advise_discarding(view, start, size, advice, discard, NULL);
}

// The pages of [start, start + size) that read as zero, for a fork, which need not copy them: the
// child's mapping is zero there already (MmHost.untouched). A page the guest never wrote is one; so
// is one it wrote zeroes to, which the child has as the parent does all the same. Reading a page
// the guest never touched does not make the browser count it.
static int host_untouched(const MmSpace *view, uint64_t start, uint64_t size, unsigned char *map) {
    const WasmSpace *space = space_of(view);
    uint64_t page = space->memory.page_size;
    for (uint64_t i = 0; i < size / page; ++i)
        map[i] = (unsigned char)(is_zero_page(space, start + i * page) || all_zero(at(space, start + i * page), (size_t)page));
    return 0;
}

static const MmHost wasm_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise,
    .untouched = host_untouched, .file_granule = 4096,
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
    void *tables = pooled_tables;
    if (tables) {
        pooled_tables = pooled_tables->next;
        memset(tables, 0, sizeof(PooledTables)); // what the pool kept in them
    } else if (!(tables = wasm_memory_fresh(guest_paged_table_bytes(WASM_CHUNK_SHIFT, WASM_SPACE_BYTES)))) {
        return -LINUX_ENOMEM;
    }
    guest_paged_init(&space->paged, &chunk_host, WASM_CHUNK_SHIFT, WASM_SPACE_BYTES, tables);
    space->memory = (GuestMemory){.page_size = page_size, .window = &space->paged.view};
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
    make_zero(space, (uint64_t)address, size); // as a mapping's: what an earlier process left is not the guest's
    space->memory.stack = (GuestRegion){.start = {(uint64_t)address}, .size = size, .permissions = permissions};
    return address;
}

int64_t wasm_space_reserve(WasmSpace *space, uint64_t size) {
    MmSpace view = wasm_space_view(space);
    return mm_place(&view, 0, size, GUEST_READ | GUEST_WRITE, 0);
}
