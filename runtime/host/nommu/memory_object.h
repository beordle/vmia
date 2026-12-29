#ifndef ELF_RUNTIME_HOST_WASM_MEMORY_OBJECT_H
#define ELF_RUNTIME_HOST_WASM_MEMORY_OBJECT_H

// A host memory object of the WebAssembly host (core/host_memory.h; host_memory.c), as the guest
// windows' shared mappings of it see it (memory.h, "Shared mappings of memory objects"). Its handle
// is its address.

#include "core/instance/instance_limits.h"

#include <stddef.h>
#include <stdint.h>

#ifndef HOST_OBJECT_ALIGN
#define HOST_OBJECT_ALIGN 65536
#endif

enum { WASM_OBJECT_ALIGN = HOST_OBJECT_ALIGN }; // its bytes are at a chunk's place

typedef struct WasmObject {
    uint64_t capacity;
    unsigned char *bytes; // `capacity` of them, zeroed when it is made, at a multiple of WASM_OBJECT_ALIGN:
                          // so that a window's chunk can be a chunk of them (guest_paged_map_bytes)
    int open;             // the handle is not closed yet
    uint64_t views;       // host_memory_map's not unmapped yet
    uint64_t held;        // the windows' holds of its chunks (wasm_object_hold)
    uint64_t *pages;      // a bit for each WASM_OBJECT_PAGE of it that it holds (host_memory_grow)
} WasmObject;

enum { WASM_OBJECT_PAGE = 4096 }; // what an object holds is counted in these (host_memory_extent)

static inline WasmObject *wasm_object(int64_t handle) { return (WasmObject *)(uintptr_t)handle; }

// The object whose bytes `address` is in, or NULL: bytes that are no object's (a chunk of the pool's,
// an image's file).
WasmObject *wasm_object_at(uintptr_t address);
// A window holds a chunk of `object`'s bytes, or lets go of it (GuestPagedHost.hold and give): the
// object goes once nothing holds it.
void wasm_object_hold(WasmObject *object);
void wasm_object_give(WasmObject *object);
void wasm_object_open(WasmObject *object);
int wasm_object_is_idle(const WasmObject *object);

// An object's bytes, which each host gives from the memory its windows' chunks come from: `size`
// zeroes (a multiple of WASM_OBJECT_ALIGN, and at one), or NULL. And back.
void *wasm_object_bytes(size_t size);
void wasm_object_bytes_free(void *bytes, size_t size);

#endif
