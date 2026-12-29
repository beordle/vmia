// Host memory objects on the WebAssembly host (core/host_memory.h): blocks of the module's own
// memory. A wasm instance is one address space with no second view of anything, so the "views" of
// an object are its block itself, and the kernel, in every process of the instance, sees the same
// bytes. A guest's shared mapping of an object maps the block too (memory.h, "Shared mappings of
// memory objects"): its bytes are at a chunk's place, so that a chunk of them is a window's chunk,
// and host_memory_fetch and host_memory_publish have nothing to do. An object's capacity is fixed
// when it is made, as a Windows section's is (tmpfs then asks for twice what it needs and moves a
// file that outgrows it), and the whole of it is taken at once, zeroed: a wasm memory has no
// reserved, uncommitted pages, and never gives a page back, so trimming is refused. What an object
// holds is still a set of pages, as on the other hosts: those it was grown over, marked in a bit
// map, so that a sparse file reads, saves and seeks (SEEK_HOLE) by what was written to it, though
// its memory is its capacity.

#include "core/host_memory.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "host/nommu/memory_object.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

// An object is whole chunks. Report that as its capacity, so that growing a mapped memfd within
// them does not require replacing the object.
enum { GRANULE = WASM_OBJECT_ALIGN };

// Every object, in order of its bytes' address: which object a window's chunk is of.
// Guarded by objects_lock so concurrent M:N workers never corrupt the sorted list or refcounts.
static KernelMutex objects_lock;
static WasmObject **objects;
static size_t object_count, object_capacity;

// The index of the first object whose bytes are at `address` or above. Caller holds objects_lock.
static size_t find_locked(uintptr_t address) {
    size_t low = 0, high = object_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if ((uintptr_t)objects[middle]->bytes < address) low = middle + 1;
        else high = middle;
    }
    return low;
}

static WasmObject *wasm_object_at_locked(uintptr_t address) {
    size_t i = find_locked(address + 1); // the first above it; the one before may hold it
    if (!i) return NULL;
    WasmObject *object = objects[i - 1];
    return address - (uintptr_t)object->bytes < object->capacity ? object : NULL;
}

WasmObject *wasm_object_at(uintptr_t address) {
    kernel_mutex_lock(&objects_lock);
    WasmObject *object = wasm_object_at_locked(address);
    kernel_mutex_unlock(&objects_lock);
    return object;
}

// Room for one more object in the list: 0, or -1 without memory. Caller holds objects_lock.
static int room_locked(void) {
    if (object_count < object_capacity) return 0;
    size_t capacity = object_capacity ? 2 * object_capacity : 16;
    WasmObject **grown = realloc(objects, capacity * sizeof(*grown));
    if (!grown) return -1;
    objects = grown, object_capacity = capacity;
    return 0;
}

static void enlist_locked(WasmObject *object) {
    size_t i = find_locked((uintptr_t)object->bytes);
    memmove(&objects[i + 1], &objects[i], (object_count - i) * sizeof(*objects));
    objects[i] = object;
    ++object_count;
}

// Frees it when nothing holds it: no handle, view or window's chunk. Caller holds objects_lock.
static void release_locked(WasmObject *object) {
    if (object->open || object->views || object->held) return;
    size_t i = find_locked((uintptr_t)object->bytes);
    if (i < object_count && objects[i] == object) {
        memmove(&objects[i], &objects[i + 1], (object_count - i - 1) * sizeof(*objects));
        --object_count;
    }
    wasm_object_bytes_free(object->bytes, (size_t)object->capacity);
    free(object->pages);
    free(object);
}

void wasm_object_hold(WasmObject *object) {
    kernel_mutex_lock(&objects_lock);
    ++object->held;
    kernel_mutex_unlock(&objects_lock);
}

void wasm_object_give(WasmObject *object) {
    kernel_mutex_lock(&objects_lock);
    if (object->held > 0) --object->held;
    release_locked(object);
    kernel_mutex_unlock(&objects_lock);
}

void wasm_object_open(WasmObject *object) {
    kernel_mutex_lock(&objects_lock);
    ++object->open;
    kernel_mutex_unlock(&objects_lock);
}

int wasm_object_is_idle(const WasmObject *object) {
    if (!object) return 0;
    kernel_mutex_lock(&objects_lock);
    int idle = (object->open == 1 && object->views == 0 && object->held == 0);
    kernel_mutex_unlock(&objects_lock);
    return idle;
}

uint64_t host_memory_capacity(uint64_t requested) {
    if (requested > UINT64_MAX - (GRANULE - 1)) return UINT64_MAX & ~(uint64_t)(GRANULE - 1);
    uint64_t capacity = (requested + GRANULE - 1) & ~(uint64_t)(GRANULE - 1);
    return capacity ? capacity : GRANULE;
}

int host_memory_capacity_committed(void) {
    return 1;
}

int host_memory_create(uint64_t capacity, int64_t *handle) {
    capacity = host_memory_capacity(capacity);
    if (capacity > SIZE_MAX) return -LINUX_ENOSPC;
    WasmObject *object = calloc(1, sizeof(*object));
    uint64_t words = (capacity / WASM_OBJECT_PAGE + 63) / 64;
    uint64_t *pages = object ? calloc((size_t)words, sizeof(*pages)) : NULL;
    unsigned char *bytes = pages ? wasm_object_bytes((size_t)capacity) : NULL;
    if (!bytes) {
        free(pages);
        free(object);
        return -LINUX_ENOSPC;
    }
    assert(!((uintptr_t)bytes & (WASM_OBJECT_ALIGN - 1)));
    *object = (WasmObject){.capacity = capacity, .bytes = bytes, .open = 1, .pages = pages};
    kernel_mutex_lock(&objects_lock);
    if (room_locked()) {
        kernel_mutex_unlock(&objects_lock);
        wasm_object_bytes_free(bytes, (size_t)capacity);
        free(pages);
        free(object);
        return -LINUX_ENOSPC;
    }
    enlist_locked(object);
    kernel_mutex_unlock(&objects_lock);
    *handle = (int64_t)(uintptr_t)object;
    return 0;
}

static int page_held(const WasmObject *object, uint64_t page) {
    return (int)(object->pages[page / 64] >> (page % 64) & 1);
}

int host_memory_grow(int64_t handle, void *view, uint64_t from, uint64_t to) {
    (void)view;
    WasmObject *object = wasm_object(handle);
    if (to <= from) return 0;
    if (to > object->capacity) return -LINUX_ENOSPC;
    for (uint64_t page = from / WASM_OBJECT_PAGE, last = (to - 1) / WASM_OBJECT_PAGE; page <= last; ++page)
        object->pages[page / 64] |= UINT64_C(1) << (page % 64);
    return 0;
}

// The bit map's run from `offset`: whole words of one kind are passed at once.
int host_memory_extent(int64_t handle, void *view, uint64_t offset, uint64_t end, uint64_t *next, int *held) {
    (void)view;
    const WasmObject *object = wasm_object(handle);
    *next = end, *held = 0;
    if (offset >= end || offset >= object->capacity) return 0;
    uint64_t page = offset / WASM_OBJECT_PAGE, count = object->capacity / WASM_OBJECT_PAGE;
    int kind = page_held(object, page);
    while (++page < count && page * WASM_OBJECT_PAGE < end) {
        uint64_t word = object->pages[page / 64];
        if (page % 64 == 0 && word == (kind ? UINT64_MAX : 0) && page + 64 <= count) {
            page += 63;
            continue;
        }
        if (page_held(object, page) != kind) break;
    }
    *held = kind;
    if (page * WASM_OBJECT_PAGE < end) *next = page * WASM_OBJECT_PAGE;
    return 0;
}

int host_memory_trim(int64_t handle, uint64_t size) {
    (void)handle, (void)size;
    return -LINUX_ENOTSUP;
}

void *host_memory_map(int64_t handle, uint64_t length) {
    WasmObject *object = wasm_object(handle);
    if (!length || length > object->capacity) return NULL;
    kernel_mutex_lock(&objects_lock);
    object->views++;
    kernel_mutex_unlock(&objects_lock);
    return object->bytes;
}

void host_memory_unmap(void *view, uint64_t length) {
    (void)length;
    if (!view) return;
    kernel_mutex_lock(&objects_lock);
    WasmObject *object = wasm_object_at_locked((uintptr_t)view);
    if (object) {
        if (object->views > 0) object->views--;
        release_locked(object);
    }
    kernel_mutex_unlock(&objects_lock);
}

void host_memory_close(int64_t handle) {
    if (!handle) return;
    WasmObject *object = wasm_object(handle);
    kernel_mutex_lock(&objects_lock);
    if (object->open > 0) --object->open;
    release_locked(object);
    kernel_mutex_unlock(&objects_lock);
}

// A guest's mapping is the object's bytes themselves (memory.h): nothing to bring over.
void host_memory_fetch(int64_t handle, uint64_t offset, uint64_t length) { (void)handle, (void)offset, (void)length; }
void host_memory_publish(int64_t handle, uint64_t offset, uint64_t length) { (void)handle, (void)offset, (void)length; }
uint64_t host_memory_next_data(int64_t handle, uint64_t offset, uint64_t length) {
    (void)handle;
    return offset < length ? offset : length;
}
uint64_t host_memory_size(int64_t handle) {
    (void)handle;
    return UINT64_MAX;
}
