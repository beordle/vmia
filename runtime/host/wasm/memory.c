// Guest memory in a WebAssembly memory (memory.h).

#include "host/wasm/memory.h"
#include "core/host_memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "host/wasm/memory_object.h"

#include <stdlib.h>
#include <string.h>

static WasmSpace *space_of(const MmSpace *view) { return view->context; }

static unsigned char *at(const MmSpace *view, uint64_t guest) { return space_of(view)->base + guest; }

// What of [start, start + size) the code watch knew is no longer so (memory.h).
static void changed(const MmSpace *view, uint64_t start, uint64_t size) {
    const WasmSpace *space = space_of(view);
    if (space->watch) space->watch->changed(space->watch_context, start, size);
}

// ---- Shared mappings (memory.h) ---------------------------------------------------------------------

struct WasmShare {
    WasmObject *object;
    WasmSpace *space;
    uint64_t start, size, offset; // [start, start + size) of the window maps the object from `offset`
    int writable;
    WasmShare *next_in_space, *next_in_object;
};

// How many of the mapping's bytes, from `skip` on and at most `length`, the object holds.
static uint64_t held(const WasmShare *share, uint64_t skip, uint64_t length) {
    uint64_t capacity = share->object->capacity, at = share->offset + skip;
    if (skip >= share->size || at >= capacity) return 0;
    uint64_t most = share->size - skip < capacity - at ? share->size - skip : capacity - at;
    return length < most ? length : most;
}

// The window's bytes of [skip, skip + length) of the mapping into the object, or the object's into it.
static void copy_out(const WasmShare *share, uint64_t skip, uint64_t length) {
    uint64_t count = held(share, skip, length);
    if (count && share->writable)
        memcpy(share->object->bytes + share->offset + skip, share->space->base + share->start + skip, (size_t)count);
}

static void copy_in(const WasmShare *share, uint64_t skip, uint64_t length) {
    uint64_t count = held(share, skip, length);
    if (count) memcpy(share->space->base + share->start + skip, share->object->bytes + share->offset + skip, (size_t)count);
}

// The part of [offset, offset + length) of the object that `share` maps, as [skip, skip + count) of it.
static int overlap(const WasmShare *share, uint64_t offset, uint64_t length, uint64_t *skip, uint64_t *count) {
    uint64_t low = offset > share->offset ? offset : share->offset;
    uint64_t end = offset + length, share_end = share->offset + share->size;
    uint64_t high = end < share_end ? end : share_end;
    if (low >= high) return 0;
    *skip = low - share->offset;
    *count = high - low;
    return 1;
}

// What the owner's mappings hold of [offset, offset + length) reaches the object; the owner stays.
static void settle(WasmObject *object, uint64_t offset, uint64_t length) {
    if (!object->owner) return;
    uint64_t skip, count;
    for (WasmShare *share = object->shares; share; share = share->next_in_object)
        if (share->space == object->owner && overlap(share, offset, length, &skip, &count))
            copy_out(share, skip, count);
}

void host_memory_fetch(int64_t handle, uint64_t offset, uint64_t length) {
    settle(wasm_object(handle), offset, length);
}

void host_memory_publish(int64_t handle, uint64_t offset, uint64_t length) {
    uint64_t skip, count;
    for (WasmShare *share = wasm_object(handle)->shares; share; share = share->next_in_object)
        if (overlap(share, offset, length, &skip, &count)) copy_in(share, skip, count);
}

void wasm_space_enter(WasmSpace *space) {
    for (WasmShare *share = space->shares; share; share = share->next_in_space) {
        WasmObject *object = share->object;
        if (object->owner == space) continue;
        settle(object, 0, UINT64_MAX);
        for (WasmShare *mine = object->shares; mine; mine = mine->next_in_object)
            if (mine->space == space) copy_in(mine, 0, UINT64_MAX);
        object->owner = space;
    }
}

// A new mapping of `object` at [start, start + size) from `offset`, holding the object's newest bytes;
// with `own` its space becomes the owner (it is the space that runs).
static int attach(WasmSpace *space, uint64_t start, uint64_t size, WasmObject *object, uint64_t offset, int writable,
                  int own) {
    WasmShare *share = malloc(sizeof(*share));
    if (!share) return -LINUX_ENOMEM;
    settle(object, 0, UINT64_MAX);
    *share = (WasmShare){.object = object, .space = space, .start = start, .size = size, .offset = offset,
                         .writable = writable};
    // The space's list by address.
    WasmShare **link = &space->shares;
    while (*link && (*link)->start < start) link = &(*link)->next_in_space;
    share->next_in_space = *link;
    *link = share;
    share->next_in_object = object->shares;
    object->shares = share;
    copy_in(share, 0, UINT64_MAX);
    if (own) object->owner = space;
    return 0;
}

static void unlink_share(WasmShare *share) {
    WasmObject *object = share->object;
    WasmShare **link = &object->shares;
    while (*link != share) link = &(*link)->next_in_object;
    *link = share->next_in_object;
    int left = 0;
    for (WasmShare *other = object->shares; other && !left; other = other->next_in_object)
        left = other->space == share->space;
    if (!left && object->owner == share->space) object->owner = NULL; // what it wrote is in the object
    free(share);
    wasm_object_release(object);
}

// Splits the mapping of `space` that `address` is inside of, so that a mapping starts there.
static int split_at(WasmSpace *space, uint64_t address) {
    for (WasmShare *share = space->shares; share; share = share->next_in_space) {
        if (address <= share->start || address >= share->start + share->size) continue;
        WasmShare *tail = malloc(sizeof(*tail));
        if (!tail) return -LINUX_ENOMEM;
        uint64_t head = address - share->start;
        *tail = *share;
        tail->start = address;
        tail->size = share->size - head;
        tail->offset = share->offset + head;
        share->size = head;
        share->next_in_space = tail;
        tail->next_in_object = share->object->shares;
        share->object->shares = tail;
        return 0;
    }
    return 0;
}

// Nothing of [start, start + size) is a shared mapping afterwards: what the owner wrote there is in
// the objects first.
static int detach(WasmSpace *space, uint64_t start, uint64_t size) {
    if (!space->shares) return 0;
    int error = split_at(space, start);
    if (!error) error = split_at(space, start + size);
    if (error) return error;
    WasmShare **link = &space->shares;
    while (*link) {
        WasmShare *share = *link;
        if (share->start >= start && share->start + share->size <= start + size) {
            if (share->object->owner == space) copy_out(share, 0, UINT64_MAX);
            *link = share->next_in_space;
            unlink_share(share);
        } else {
            link = &share->next_in_space;
        }
    }
    return 0;
}

// The mappings in [start, start + size) may be written afterwards or not.
static int set_writable(WasmSpace *space, uint64_t start, uint64_t size, int writable) {
    if (!space->shares) return 0;
    int error = split_at(space, start);
    if (!error) error = split_at(space, start + size);
    if (error) return error;
    for (WasmShare *share = space->shares; share; share = share->next_in_space) {
        if (share->start < start || share->start + share->size > start + size || share->writable == writable) continue;
        if (!writable && share->object->owner == space) copy_out(share, 0, UINT64_MAX);
        share->writable = writable;
    }
    return 0;
}

static WasmShare *share_at(const WasmSpace *space, uint64_t address) {
    for (WasmShare *share = space->shares; share; share = share->next_in_space)
        if (address >= share->start && address < share->start + share->size) return share;
    return NULL;
}

// New memory: zeroes, or the file's bytes from `offset` on (zero past its end). The window is the
// guest's alone, so there is never memory of the host's to keep (-EEXIST).
static int host_map(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    WasmSpace *space = space_of(view);
    // A memory object's handle is the only host file this host has (map_open_file copies the rest).
    int object = source && source->host_file >= 0;
    if (source && !object && !source->contents) return -LINUX_ENODEV;
    if (object && !(flags & MM_SHARED)) return -LINUX_ENODEV; // a private copy is the caller's to make
    int error = detach(space, start, size);
    if (error) return error;
    changed(view, start, size);
    if (object) return attach(space, start, size, wasm_object(source->host_file), offset, (access & GUEST_WRITE) != 0, 1);
    unsigned char *to = at(view, start);
    uint64_t copied = 0;
    if (source && offset < source->length) {
        copied = source->length - offset < size ? source->length - offset : size;
        memcpy(to, (const unsigned char *)source->contents + offset, (size_t)copied);
    }
    memset(to + copied, 0, (size_t)(size - copied));
    // Execute permission is not the host's to see (mm_host_access): every private mapping of a file's
    // bytes that cannot be written may be code.
    if (source && space->watch && !(access & GUEST_WRITE))
        space->watch->mapped(space->watch_context, start, size, source->contents, source->length, offset);
    return 0;
}

static int host_unmap(const MmSpace *view, uint64_t start, uint64_t size) {
    changed(view, start, size); // no page protection: nothing else to take away (memory.h)
    return detach(space_of(view), start, size);
}

static int host_protect(const MmSpace *view, uint64_t start, uint64_t size, unsigned access) {
    if (access & GUEST_WRITE) changed(view, start, size); // code that may be written is not known
    return set_writable(space_of(view), start, size, (access & GUEST_WRITE) != 0);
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
    WasmSpace *space = space_of(view);
    // A shared mapping moves as what it maps: the object's bytes, at the new place and size.
    const WasmShare *shared = share_at(space, old);
    WasmObject *object = shared ? shared->object : NULL;
    uint64_t offset = shared ? shared->offset + (old - shared->start) : 0;
    int writable = shared && shared->writable;
    if (object) object->open++; // kept while no mapping holds it
    int error = detach(space, old, old_size);
    if (!error && to != old) error = detach(space, to, new_size);
    if (error) {
        if (object) object->open--;
        return error;
    }
    changed(view, old, old_size);
    if (to != old) changed(view, to, new_size);
    unsigned char *from = at(view, old), *into = at(view, to);
    uint64_t kept = old_size < new_size ? old_size : new_size;
    if (to != old) memmove(into, from, (size_t)kept);
    if (new_size > kept) memset(into + kept, 0, (size_t)(new_size - kept));
    if ((flags & MM_KEEP_OLD) && to != old) memset(from, 0, (size_t)old_size);
    if (!object) return 0;
    error = attach(space, to, new_size, object, offset, writable, 1);
    object->open--;
    wasm_object_release(object);
    return error;
}

// A fork's shared mapping: the same objects' bytes. Shared anonymous memory that has no object yet gets
// one now, which the parent's mapping then is.
static int host_share(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                      uint64_t from_start) {
    WasmSpace *space = space_of(view), *parent = space_of(from);
    if (!share_at(parent, from_start)) {
        int64_t handle;
        int error = host_memory_create(size, &handle);
        if (error) return -LINUX_ENOMEM;
        WasmObject *object = wasm_object(handle);
        memcpy(object->bytes, parent->base + from_start, (size_t)size);
        error = attach(parent, from_start, size, object, 0, 1, 1);
        host_memory_close(handle); // the mappings hold it
        if (error) return error;
    }
    changed(view, start, size);
    for (const WasmShare *share = parent->shares; share; share = share->next_in_space) {
        if (share->start + share->size <= from_start || share->start >= from_start + size) continue;
        uint64_t low = share->start > from_start ? share->start : from_start;
        uint64_t high = share->start + share->size < from_start + size ? share->start + share->size : from_start + size;
        int error = attach(space, start + (low - from_start), high - low, share->object,
                           share->offset + (low - share->start), (access & GUEST_WRITE) != 0, 0);
        if (error) return error;
    }
    return 0;
}

// A window of `size` bytes (a multiple of WASM_SPACE_ALIGN), not zeroed: each mapping writes its own
// bytes (host_map). NULL without memory.
static unsigned char *window_new(uint64_t size) {
    return aligned_alloc(WASM_SPACE_ALIGN, (size_t)size); // at most WASM_SPACE_MOST: a size_t
}

// The window reaches `high` or more ("Growing"): twice as large, or as large as `high` asks where twice
// is not enough or there is no memory for it.
static int grow(WasmSpace *space, uint64_t high) {
    if (high <= space->high) return 0;
    const uint64_t mask = WASM_SPACE_ALIGN - 1;
    if (high > WASM_SPACE_MOST) return -LINUX_ENOMEM;
    uint64_t least = (high + mask) & ~mask, size = space->high * 2;
    if (size > WASM_SPACE_MOST) size = WASM_SPACE_MOST;
    unsigned char *base = size > least ? window_new(size) : NULL;
    if (!base) base = window_new(size = least);
    if (!base) return -LINUX_ENOMEM;
    // What is mapped keeps its bytes; the rest of the window holds nothing yet.
    const GuestMemory *memory = &space->memory;
    for (size_t i = 0; i < memory->region_count; ++i)
        memcpy(base + memory->regions[i].start.value, space->base + memory->regions[i].start.value,
               (size_t)memory->regions[i].size);
    if (memory->stack.size)
        memcpy(base + memory->stack.start.value, space->base + memory->stack.start.value, (size_t)memory->stack.size);
    free(space->base);
    space->base = base;
    space->window = (GuestWindow){.base = (uintptr_t)base, .size = size};
    space->high = size;
    return 0;
}

static int host_grow(const MmSpace *view, uint64_t high, MmSpace *grown) {
    WasmSpace *space = space_of(view);
    int error = grow(space, high);
    if (error) return error;
    *grown = wasm_space_view(space);
    return 0;
}

static const MmHost wasm_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise, .move = host_move,
    .share = host_share, .grow = host_grow,
    .file_granule = 4096,
};

int wasm_space_init(WasmSpace *space, size_t page_size) {
    *space = (WasmSpace){0};
    space->base = window_new(WASM_SPACE_BYTES);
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
