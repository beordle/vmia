#ifndef ELF_RUNTIME_HOST_NOMMU_MAP_FILE_H
#define ELF_RUNTIME_HOST_NOMMU_MAP_FILE_H

// Shared file-mapping and MADV_DONTNEED reload policy for no-MMU paged hosts
// (WebAssembly and ESP32):
// - MAP_SHARED: supports memfd, tmpfs / shmat memory objects, and read-only
//   zero-copy borrows of immutable imagefs files (EACCES on PROT_WRITE).
// - MAP_PRIVATE: attaches a lightweight NommuBacking via MmHost.file_keep so
//   MADV_DONTNEED reloads private file pages from the backing source (zero-copy
//   re-borrow for imagefs, live bytes from WasmObject for tmpfs) instead of zeroing.

#include "core/fd/fd_table.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>

// Host chunk primitives supplied by each no-MMU memory backend (wasm / esp32).
typedef int (*NommuZeroFn)(const MmSpace *view, uint64_t start, uint64_t size);
typedef int (*NommuFillFn)(const MmSpace *view, uint64_t start, uint64_t length,
                           const unsigned char *bytes, int lasting);

// Maps open file `file` into `view` according to Linux mmap(2) `args[6]`.
int64_t nommu_map_open_file(const MmSpace *view, const GuestFdResource *file, const uint64_t args[6],
                            GuestMapping mapping);

// MmHost.file_keep / file_drop / unwritten hooks for no-MMU hosts.
int nommu_file_keep(int64_t host_file, int64_t *handle, uint64_t identity[2]);
void nommu_file_drop(int64_t handle);
int nommu_file_source(int64_t handle, MmSource *out);
int nommu_file_unwritten(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map);

// Discards [start, start + size) for MADV_DONTNEED / MADV_FREE:
// - MM_DISCARD_ANONYMOUS -> zero_fn
// - MM_DISCARD_FILE -> zero_fn followed by reload from GuestRegion.file (if kept)
int nommu_advise_discard(const MmSpace *view, uint64_t start, uint64_t size, unsigned kind,
                         NommuZeroFn zero_fn, NommuFillFn fill_fn);

// Returns 1 if [ptr, ptr + length) lies inside an immutable cached imagefs WasmObject (lasting=1).
int nommu_imagefs_is_lasting(const void *ptr, uint64_t length);

#endif
