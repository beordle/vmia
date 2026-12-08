// Guest memory in a WebAssembly memory (memory.h).

#include "host/wasm/memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"

#include <stdlib.h>
#include <string.h>

static WasmSpace *space_of(const MmSpace *view) { return view->context; }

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
    }
    memset(to + copied, 0, (size_t)(size - copied));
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
    memset(at(view, start), 0, (size_t)size);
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
    if (to != old) memmove(into, from, (size_t)kept);
    if (new_size > kept) memset(into + kept, 0, (size_t)(new_size - kept));
    if ((flags & MM_KEEP_OLD) && to != old) memset(from, 0, (size_t)old_size);
    return 0;
}

static const MmHost wasm_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise, .move = host_move,
    .file_granule = 4096,
};

int wasm_space_init(WasmSpace *space, size_t page_size) {
    *space = (WasmSpace){0};
    // Not zeroed: each mapping writes its own bytes (host_map).
    space->base = aligned_alloc(65536, (size_t)WASM_SPACE_BYTES);
    if (!space->base) return -LINUX_ENOMEM;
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
    free(space->base);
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
    return mm_place(&view, 0, size, GUEST_READ | GUEST_WRITE, 0);
}
