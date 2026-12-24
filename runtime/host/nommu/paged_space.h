#ifndef ELF_RUNTIME_HOST_NOMMU_PAGED_SPACE_H
#define ELF_RUNTIME_HOST_NOMMU_PAGED_SPACE_H

// Shared paged guest address space for no-MMU hosts (WebAssembly and ESP32):
// manages the low GuestPaged window, 47-bit sparse high-address bands,
// MmHost operations (map, unmap, protect, advise, move, share, copy, file_keep),
// stack placement, loader reservations, and optional AOT code-watch notifications.
// Each host supplies only its chunk allocator (GuestPagedHost) and table allocator.

#include "core/guest.h"
#include "core/mm/guest_paged.h"
#include "core/mm/guest_paged_bands.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    void (*mapped)(void *context, uint64_t start, uint64_t size, const void *contents, uint64_t length,
                   uint64_t offset);
    void (*changed)(void *context, uint64_t start, uint64_t size);
} NommuCodeWatch;

typedef struct {
    const GuestPagedHost *chunks;
    unsigned chunk_shift;     // 16 (64 KiB) on WASM, 12 (4 KiB) on ESP32
    uint64_t low_addr;        // 0x10000 (mmap_min_addr)
    uint64_t low_bytes;       // 4 GiB on WASM, 32 MiB on ESP32
    unsigned high_band_shift; // 26 (64 MiB) on WASM, 24 (16 MiB) on ESP32
    void *(*alloc_tables)(size_t bytes);
    void (*free_tables)(void *tables, size_t bytes);
} NommuSpaceConfig;

typedef struct NommuSpace {
    GuestMemory memory;
    GuestPaged paged; // memory.window is its view
    void *tables;
    uint64_t low, high;
    uint64_t brk_start, brk;
    const NommuCodeWatch *watch; // NULL: nobody (used by WASM AOT)
    void *watch_context;
    GuestPagedBands bands; // above low_bytes (core/mm/guest_paged_bands.h)
    int full_64bit;
    GuestMachine compat32; // the 32-bit ABI of the program it holds, or GUEST_ANY (nommu_space_set_compat32)
    const NommuSpaceConfig *config;
} NommuSpace;

int nommu_space_init(NommuSpace *space, const NommuSpaceConfig *config, size_t page_size);
void nommu_space_enable_64bit(NommuSpace *space);
// An empty space for a program of the 32-bit ABI `compat32`, whose window ends at the ABI's TASK_SIZE
// with the stack on top and what the kernel places below it; GUEST_ANY: a 64-bit program's again.
void nommu_space_set_compat32(NommuSpace *space, GuestMachine compat32);
// Translation-only windows borrow 4 KiB frames from another page-table owner.
// They have no VMIA regions, backing files, or brk. Never discard a managed mm this way.
int nommu_space_cache_page(NommuSpace *space, uint64_t va, unsigned access, uintptr_t bytes);
void nommu_space_discard_window(NommuSpace *space);
void nommu_space_reset(NommuSpace *space);
void nommu_space_destroy(NommuSpace *space);
MmSpace nommu_space_view(NommuSpace *space);
int64_t nommu_space_map_stack(NommuSpace *space, uint64_t size);
int64_t nommu_space_reserve(NommuSpace *space, uint64_t size);
int nommu_space_find_high_band(const NommuSpace *space, uint64_t guest, uint64_t *base,
                               const uintptr_t **load, const uintptr_t **store);
size_t nommu_space_high_band_count(const NommuSpace *space);
int nommu_space_high_band_at(const NommuSpace *space, size_t index, uint64_t *base,
                             const uintptr_t **load, const uintptr_t **store);
GuestPaged *nommu_space_high_paged_at(NommuSpace *space, size_t index, uint64_t *base);

#endif
