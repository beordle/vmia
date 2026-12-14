// Host memory objects on the WebAssembly host (core/host_memory.h): blocks of the module's own
// memory. A wasm instance is one address space with no second view of anything, so the "views" of
// an object are its block itself, and the kernel, in every process of the instance, sees the same
// bytes. A guest's shared mapping of an object maps the block too (memory.h, "Shared mappings of
// memory objects"): its bytes are at a chunk's place, so that a chunk of them is a window's chunk,
// and host_memory_fetch and host_memory_publish have nothing to do. An object's capacity is fixed
// when it is made, as a Windows section's is (tmpfs then asks for twice what it needs and moves a
// file that outgrows it), and the whole of it is taken at once, zeroed: a wasm memory has no
// reserved, uncommitted pages, and never gives a page back, so trimming is refused.

#include "core/host_memory.h"
#include "core/linux_errno.h"
#include "host/nommu/memory_object.h"

#include <stdlib.h>
#include <string.h>

// aligned_alloc already commits a whole host chunk. Report that same capacity so
// growing a mapped memfd within its allocation does not require replacing the object.
enum { GRANULE = WASM_OBJECT_ALIGN };

// Every object, in order of its bytes' address: which object a window's chunk is of.
static WasmObject **objects;
static size_t object_count, object_capacity;

// The index of the first object whose bytes are at `address` or above.
static size_t find(uintptr_t address) {
    size_t low = 0, high = object_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if ((uintptr_t)objects[middle]->bytes < address) low = middle + 1;
        else high = middle;
    }
    return low;
}

WasmObject *wasm_object_at(uintptr_t address) {
    size_t i = find(address + 1); // the first above it; the one before may hold it
    if (!i) return NULL;
    WasmObject *object = objects[i - 1];
    return address - (uintptr_t)object->bytes < object->capacity ? object : NULL;
}

// Room for one more object in the list: 0, or -1 without memory.
static int room(void) {
    if (object_count < object_capacity) return 0;
    size_t capacity = object_capacity ? 2 * object_capacity : 16;
    WasmObject **grown = realloc(objects, capacity * sizeof(*grown));
    if (!grown) return -1;
    objects = grown, object_capacity = capacity;
    return 0;
}

static void enlist(WasmObject *object) {
    size_t i = find((uintptr_t)object->bytes);
    memmove(&objects[i + 1], &objects[i], (object_count - i) * sizeof(*objects));
    objects[i] = object;
    ++object_count;
}

// Frees it when nothing holds it: no handle, view or window's chunk.
static void release(WasmObject *object) {
    if (object->open || object->views || object->held) return;
    size_t i = find((uintptr_t)object->bytes);
    memmove(&objects[i], &objects[i + 1], (object_count - i - 1) * sizeof(*objects));
    --object_count;
    free(object->bytes);
    free(object);
}

void wasm_object_hold(WasmObject *object) { ++object->held; }

void wasm_object_give(WasmObject *object) {
    --object->held;
    release(object);
}

void wasm_object_open(WasmObject *object) { ++object->open; }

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
    if (capacity > SIZE_MAX || room()) return -LINUX_ENOSPC;
    WasmObject *object = calloc(1, sizeof(*object));
    unsigned char *bytes = object ? aligned_alloc(WASM_OBJECT_ALIGN, (size_t)capacity) : NULL;
    if (!bytes) {
        free(object);
        return -LINUX_ENOSPC;
    }
    memset(bytes, 0, (size_t)capacity);
    *object = (WasmObject){.capacity = capacity, .bytes = bytes, .open = 1};
    enlist(object);
    *handle = (int64_t)(uintptr_t)object;
    return 0;
}

int host_memory_grow(int64_t handle, void *view, uint64_t from, uint64_t to) {
    (void)view;
    return to <= wasm_object(handle)->capacity || to <= from ? 0 : -LINUX_ENOSPC;
}

int host_memory_trim(int64_t handle, uint64_t size) {
    (void)handle, (void)size;
    return -LINUX_ENOTSUP;
}

void *host_memory_map(int64_t handle, uint64_t length) {
    WasmObject *object = wasm_object(handle);
    if (!length || length > object->capacity) return NULL;
    object->views++;
    return object->bytes;
}

void host_memory_unmap(void *view, uint64_t length) {
    (void)length;
    if (!view) return;
    WasmObject *object = wasm_object_at((uintptr_t)view);
    object->views--;
    release(object);
}

void host_memory_close(int64_t handle) {
    if (!handle) return;
    WasmObject *object = wasm_object(handle);
    if (object->open > 0) --object->open;
    release(object);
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
