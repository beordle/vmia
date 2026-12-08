#ifndef ELF_RUNTIME_HOST_WASM_SNAPSHOT_LAZY_H
#define ELF_RUNTIME_HOST_WASM_SNAPSHOT_LAZY_H

// WebAssembly host primitives for core/snapshot/lazy.h (refactor/11-snapshot.md, refactor/34-wasm.md).
//
// Wasm runs M:1 single-threaded cooperative scheduling over a flat linear guest window with no
// hardware page protection. Locking and arming are no-ops, fill copies directly into linear
// memory, and demand interception happens in wasm_x86_64's IrMemory slow path + read_code while
// snapshot_lazy_active() is nonzero (zero overhead once all chunks are populated).

#include "core/snapshot/lazy.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    // Host/JS-provided range reader (e.g. Web Worker sync XHR, Fetch Worker via SAB, or Node fs.readSync).
    int (*read_range)(void *ctx, uint64_t offset, size_t length, void *out);
    void *ctx;
    uint64_t size;
} WasmSnapshotImportSource;

void wasm_snapshot_source_import_init(SnapshotSource *source, WasmSnapshotImportSource *backing,
                                      uint64_t size,
                                      int (*read_range)(void *ctx, uint64_t offset, size_t length, void *out),
                                      void *ctx);

typedef struct WasmSnapshotLazyHost {
    const GuestMemory *memory;
    int last_fatal;
    char fatal_message[160];
} WasmSnapshotLazyHost;

void wasm_snapshot_lazy_host_init(WasmSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops);

#endif
