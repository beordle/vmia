#ifndef ELF_RUNTIME_HOST_WASM_SNAPSHOT_LAZY_H
#define ELF_RUNTIME_HOST_WASM_SNAPSHOT_LAZY_H

// WebAssembly host primitives for core/snapshot/lazy.h (refactor/11-snapshot.md, refactor/34-wasm.md).
//
// There is no hardware page protection: arming marks the pages in the guest's page table, fill copies
// into linear memory, and demand interception happens in the workers' memory slow path and read_code
// while snapshot_lazy_active() is nonzero (zero overhead once all chunks are populated). In
// vmia-mt.wasm a process's threads fault on several workers at once, so its pager has a lock.

#include "core/host_sync.h"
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
    KernelMutex lock;
    KernelCond filled; // a chunk another thread fetched is there, or could not be had
    int last_fatal;
    char fatal_message[160];
} WasmSnapshotLazyHost;

void wasm_snapshot_lazy_host_init(WasmSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops);

#endif
