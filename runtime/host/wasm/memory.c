// Guest memory in a WebAssembly memory (memory.h), and the pool of windows it is in.

#include "host/wasm/memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"

#include <stdlib.h>
#include <string.h>

static WasmSpace *space_of(const MmSpace *view) { return view->context; }

// ---- The windows' pages ---------------------------------------------------------------------
//
// A wasm memory only grows: a page the guest touched stays the browser's to count until the page
// is gone, and nothing short of the module's end makes it go. What is ours is not to touch a page
// that does not need it, and to use the touched ones again. So a window is never given back: a
// process's goes to a pool when it ends, and the next process takes it, with what is known of each
// of its pages: whether it is zero (WasmSpace.zero, a bit a page). A fresh window's pages are all
// zero (memory.grow's are), and stay so until the guest may have written them: until they are
// mapped. A mapping of zeroes then clears only the pages not known to be zero, and a fork copies
// only the pages that are not zero (MmHost.untouched): what the browser counts follows what the
// guests wrote, not what they mapped.
//
// No page protection (memory.h): a guest that writes where nothing is mapped (which would be a
// SIGSEGV on Linux) may leave a page marked zero that is not; a later mapping there shows what it
// wrote, as such a write already corrupts this process's other memory unseen.

enum { ZERO_PAGE = 4096, ZERO_PAGES = (int)(WASM_SPACE_BYTES / ZERO_PAGE) };

typedef struct PooledWindow {
    struct PooledWindow *next;
    unsigned char *base;
    uint64_t *zero;
} PooledWindow;

static PooledWindow *pool; // windows of ended processes

static int is_zero_page(const WasmSpace *space, uint64_t page) {
    return (int)(space->zero[page / 64] >> (page % 64) & 1);
}

// [start, start + size) of the window may be written by the guest from now on.
static void mark_used(WasmSpace *space, uint64_t start, uint64_t size) {
    for (uint64_t page = start / ZERO_PAGE, end = (start + size + ZERO_PAGE - 1) / ZERO_PAGE; page < end; ++page)
        space->zero[page / 64] &= ~(UINT64_C(1) << (page % 64));
}

// Makes [start, start + size) zero, writing only the pages not known to be: the guest may write
// them from now on.
static void make_zero(WasmSpace *space, uint64_t start, uint64_t size) {
    uint64_t end = start + size;
    while (start < end) {
        uint64_t page = start / ZERO_PAGE, next = (page + 1) * ZERO_PAGE;
        if (next > end) next = end;
        if (!is_zero_page(space, page)) memset(space->base + start, 0, (size_t)(next - start));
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

static unsigned char *at(const MmSpace *view, uint64_t guest) { return space_of(view)->base + guest; }

// What of [start, start + size) the code watch knew is no longer so (memory.h).
static void changed(const MmSpace *view, uint64_t start, uint64_t size) {
    const WasmSpace *space = space_of(view);
    if (space->watch) space->watch->changed(space->watch_context, start, size);
}

// New memory: zeroes, or the file's bytes from `offset` on (zero past its end). The window is the
// guest's alone, so there is never memory of the host's to keep (-EEXIST).
static int host_map(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    if (source && (flags & MM_SHARED)) return -LINUX_ENODEV; // no shared file mappings (memory.h)
    if (source && !source->contents) return -LINUX_ENODEV;   // no host files to map
    changed(view, start, size);
    unsigned char *to = at(view, start);
    uint64_t copied = 0;
    if (source && offset < source->length) {
        copied = source->length - offset < size ? source->length - offset : size;
        memcpy(to, (const unsigned char *)source->contents + offset, (size_t)copied);
        mark_used(space_of(view), start, copied);
    }
    make_zero(space_of(view), start + copied, size - copied);
    const WasmSpace *space = space_of(view);
    // Execute permission is not the host's to see (mm_host_access): every private mapping of a file's
    // bytes that cannot be written may be code.
    if (source && space->watch && !(access & GUEST_WRITE))
        space->watch->mapped(space->watch_context, start, size, source->contents, source->length, offset);
    return 0;
}

static int host_unmap(const MmSpace *view, uint64_t start, uint64_t size) {
    changed(view, start, size); // no page protection: nothing else to take away (memory.h)
    return 0;
}

static int host_protect(const MmSpace *view, uint64_t start, uint64_t size, unsigned access) {
    if (access & GUEST_WRITE) changed(view, start, size); // code that may be written is not known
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

static int host_move(const MmSpace *view, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    changed(view, old, old_size);
    if (to != old) changed(view, to, new_size);
    unsigned char *from = at(view, old), *into = at(view, to);
    uint64_t kept = old_size < new_size ? old_size : new_size;
    WasmSpace *space = space_of(view);
    if (to != old) {
        mark_used(space, to, kept);
        memmove(into, from, (size_t)kept);
    }
    if (new_size > kept) make_zero(space, to + kept, new_size - kept);
    if ((flags & MM_KEEP_OLD) && to != old) {
        mark_used(space, old, old_size);
        memset(from, 0, (size_t)old_size);
    }
    return 0;
}

// The pages of [start, start + size) that read as zero, for a fork, which need not copy them: the
// child's mapping is zero there already (MmHost.untouched). A page the guest never wrote is one; so
// is one it wrote zeroes to, which the child has as the parent does all the same. Reading a page
// the guest never touched does not make the browser count it.
static int host_untouched(const MmSpace *view, uint64_t start, uint64_t size, unsigned char *map) {
    const WasmSpace *space = space_of(view);
    uint64_t page = space->memory.page_size;
    for (uint64_t i = 0; i < size / page; ++i)
        map[i] = (unsigned char)all_zero(space->base + start + i * page, (size_t)page);
    return 0;
}

static const MmHost wasm_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise, .move = host_move,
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

int wasm_space_init(WasmSpace *space, size_t page_size) {
    *space = (WasmSpace){0};
    if (pool) { // an ended process's window, with what is known of its pages
        PooledWindow *window = pool;
        pool = window->next;
        space->base = window->base;
        space->zero = window->zero;
        free(window);
    } else { // fresh pages, all zero; each mapping writes its own bytes (host_map)
        space->zero = malloc(ZERO_PAGES / 8);
        space->base = space->zero ? wasm_memory_fresh((size_t)WASM_SPACE_BYTES) : NULL;
        if (!space->base) {
            free(space->zero);
            return -LINUX_ENOMEM;
        }
        memset(space->zero, 0xff, ZERO_PAGES / 8);
    }
    space->window = (GuestWindow){.base = (uintptr_t)space->base, .size = WASM_SPACE_BYTES};
    space->memory = (GuestMemory){.page_size = page_size, .window = &space->window};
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
    space->memory.stack = (GuestRegion){0};
    space->brk_start = space->brk = 0;
}

void wasm_space_destroy(WasmSpace *space) {
    if (!space->base) return;
    wasm_space_reset(space);
    free(space->memory.regions);
    // To the pool, for the next process: the module's memory never shrinks, so the window's pages
    // are used again rather than handed to the allocator, which would not know which are zero.
    PooledWindow *window = malloc(sizeof(*window));
    if (window) {
        *window = (PooledWindow){.next = pool, .base = space->base, .zero = space->zero};
        pool = window;
    }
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
