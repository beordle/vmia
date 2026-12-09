#ifndef ELF_RUNTIME_HOST_ESP32_MEMORY_H
#define ELF_RUNTIME_HOST_ESP32_MEMORY_H

// Compact paged guest memory for ESP32-S3 (8 MiB Octal PSRAM):
// Uses 4 KiB chunks (ESP32_CHUNK_BYTES) and a 32 MiB guest virtual window
// (72 KiB of GuestPaged tables per process). Read-only ELFROOT3 image mappings
// are borrowed in place directly from Flash XIP (0 bytes of PSRAM).

#include "core/guest.h"
#include "core/mm/guest_paged.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>

enum {
    ESP32_SPACE_LOW = 0x10000,
    ESP32_CHUNK_SHIFT = 12, // 4 KiB chunks to eliminate small-process fragmentation in 8 MiB PSRAM
    ESP32_CHUNK_BYTES = 1 << ESP32_CHUNK_SHIFT,
};
#define ESP32_SPACE_BYTES (UINT64_C(32) << 20) // 32 MiB guest address space (72 KiB page tables)

typedef struct Esp32HighBand Esp32HighBand;

typedef struct Esp32Space {
    GuestMemory memory;
    GuestPaged paged;
    void *tables;
    uint64_t low, high;
    uint64_t brk_start, brk;
    Esp32HighBand *high_bands;
    size_t high_band_count, high_band_capacity;
    int full_64bit;
} Esp32Space;

int esp32_space_init(Esp32Space *space);
void esp32_space_enable_64bit(Esp32Space *space);
void esp32_space_destroy(Esp32Space *space);
void esp32_space_reset(Esp32Space *space);
MmSpace esp32_space_view(Esp32Space *space);
int64_t esp32_space_reserve(Esp32Space *space, size_t size);
int64_t esp32_space_map_stack(Esp32Space *space, size_t size);
int esp32_space_fork(Esp32Space *child, Esp32Space *parent);

// Diagnostics: active 4 KiB guest RAM chunks currently allocated in PSRAM.
size_t esp32_memory_active_chunks(void);

#endif
