#ifndef ELF_RUNTIME_HOST_WASM_MEMORY_OBJECT_H
#define ELF_RUNTIME_HOST_WASM_MEMORY_OBJECT_H

// A host memory object of the WebAssembly host (core/host_memory.h; host_memory.c), as the guest
// windows' shared mappings see it (memory.h, "Shared mappings"). Its handle is its address.

#include <stdalign.h>
#include <stdint.h>

struct WasmShare;
struct WasmSpace;

typedef struct WasmObject {
    uint64_t capacity;
    int open;       // the handle is not closed yet
    uint64_t views; // host_memory_map's not unmapped yet
    // Every guest mapping of it, of every space, and the space whose mappings may hold bytes newer
    // than `bytes` (NULL: none; every mapping of every other space may be older).
    struct WasmShare *shares;
    const struct WasmSpace *owner;
    alignas(16) unsigned char bytes[];
} WasmObject;

static inline WasmObject *wasm_object(int64_t handle) { return (WasmObject *)(uintptr_t)handle; }

// Frees it when nothing holds it: no handle, view or mapping.
void wasm_object_release(WasmObject *object);

#endif
