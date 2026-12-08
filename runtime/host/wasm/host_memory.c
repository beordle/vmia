// Host memory objects on the WebAssembly host (core/host_memory.h): blocks of the module's own
// memory. A wasm instance is one address space with no second view of anything, so the "views" of
// an object are its block itself, and the kernel, in every process of the instance, sees the same
// bytes. A guest's shared mapping of an object is a copy in its window that memory.c keeps coherent
// with the block ("Shared mappings" in memory.h); host_memory_fetch and host_memory_publish are that
// coherence for the kernel's reads and writes. An object's capacity is fixed when it is made, as a
// Windows section's is (tmpfs then asks for twice what it needs and moves a file that outgrows it),
// and the whole of it is taken at once, zeroed: a wasm memory has no reserved, uncommitted pages, and
// never gives a page back, so trimming is refused.

#include "core/host_memory.h"
#include "core/linux_errno.h"
#include "host/wasm/memory_object.h"

#include <stddef.h>
#include <stdlib.h>

enum { GRANULE = 4096 };

static WasmObject *object_of_view(void *view) {
    return (WasmObject *)((unsigned char *)view - offsetof(WasmObject, bytes));
}

void wasm_object_release(WasmObject *object) {
    if (!object->open && !object->views && !object->shares) free(object);
}

uint64_t host_memory_capacity(uint64_t requested) {
    if (requested > UINT64_MAX - (GRANULE - 1)) return UINT64_MAX & ~(uint64_t)(GRANULE - 1);
    uint64_t capacity = (requested + GRANULE - 1) & ~(uint64_t)(GRANULE - 1);
    return capacity ? capacity : GRANULE;
}

int host_memory_create(uint64_t capacity, int64_t *handle) {
    capacity = host_memory_capacity(capacity);
    if (capacity > SIZE_MAX - sizeof(WasmObject)) return -LINUX_ENOSPC;
    WasmObject *object = calloc(1, sizeof(WasmObject) + (size_t)capacity);
    if (!object) return -LINUX_ENOSPC;
    object->capacity = capacity;
    object->open = 1;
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
    WasmObject *object = object_of_view(view);
    object->views--;
    wasm_object_release(object);
}

void host_memory_close(int64_t handle) {
    if (!handle) return;
    WasmObject *object = wasm_object(handle);
    object->open = 0;
    wasm_object_release(object);
}
