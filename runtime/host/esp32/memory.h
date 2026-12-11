#ifndef ELF_RUNTIME_HOST_ESP32_MEMORY_H
#define ELF_RUNTIME_HOST_ESP32_MEMORY_H

// Compact paged guest memory for ESP32-S3 (8 MiB Octal PSRAM):
// built on the shared no-MMU paged address space (host/nommu/paged_space.h),
// supplying a 4 KiB PSRAM chunk allocator with 32 MiB low guest window.

#include "host/nommu/paged_space.h"

enum {
    ESP32_SPACE_LOW = 0x10000,
    ESP32_CHUNK_SHIFT = 12, // 4 KiB chunks to eliminate small-process fragmentation in 8 MiB PSRAM
    ESP32_CHUNK_BYTES = 1 << ESP32_CHUNK_SHIFT,
};
#define ESP32_SPACE_BYTES (UINT64_C(32) << 20) // 32 MiB guest address space (72 KiB page tables)

typedef NommuSpace Esp32Space;

int esp32_space_init(Esp32Space *space);
int esp32_space_fork(Esp32Space *child, Esp32Space *parent);
static inline void esp32_space_enable_64bit(Esp32Space *space) { nommu_space_enable_64bit(space); }
static inline void esp32_space_destroy(Esp32Space *space) { nommu_space_destroy(space); }
static inline void esp32_space_reset(Esp32Space *space) { nommu_space_reset(space); }
static inline MmSpace esp32_space_view(Esp32Space *space) { return nommu_space_view(space); }
static inline int64_t esp32_space_reserve(Esp32Space *space, size_t size) { return nommu_space_reserve(space, size); }
static inline int64_t esp32_space_map_stack(Esp32Space *space, size_t size) { return nommu_space_map_stack(space, size); }

// Diagnostics: active 4 KiB guest RAM chunks currently allocated in PSRAM.
size_t esp32_memory_active_chunks(void);
size_t esp32_memory_peak_chunks(void);

// Returns 1 iff `addr` is a private 4 KiB PSRAM chunk owned solely by one window (holders == 1).
int esp32_memory_is_owned_chunk(uintptr_t addr);

// Registers a cold-page reclaim callback invoked when active_chunks reaches `soft_limit_chunks`
// or when PSRAM allocation fails. Pass NULL to unregister.
typedef size_t (*Esp32ReclaimFn)(void *ctx, size_t target_chunks);
void esp32_memory_set_reclaim(Esp32ReclaimFn fn, void *ctx, size_t soft_limit_chunks);

#endif
