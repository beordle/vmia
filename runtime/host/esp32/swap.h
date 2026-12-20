#ifndef ELF_RUNTIME_HOST_ESP32_SWAP_H
#define ELF_RUNTIME_HOST_ESP32_SWAP_H

// ESP32-S3 2-tier cold-page eviction & swap engine (LZ4 ZRAM in PSRAM + SPI Flash swap partition).
// Breaks the 2-4 MiB PSRAM working-set ceiling on 8 MiB / 4 MiB ESP32-S3 boards by transparently
// evicting cold 4 KiB private guest pages and faulting them back on demand via GuestSwapOps.

#include "host/esp32/memory.h"

#include <stddef.h>
#include <stdint.h>

typedef struct Esp32SwapEntry Esp32SwapEntry;

typedef struct Esp32Swap {
    Esp32Space *space;
    Esp32SwapEntry *entries;
    size_t capacity;
    size_t count;

    // CLOCK scan cursor across band 0 (low window) and its high bands (nommu_space_high_paged_at).
    size_t scan_band;
    size_t scan_chunk;

    // Active thread/fault protection pins (never evict pages within +-16 KiB of these).
    uint64_t pinned_fault;
    uint64_t pinned_rsp;
    uint64_t pinned_rip;

    // SPI Flash "swap" partition backing for incompressible cold pages.
    const void *flash_part; // const esp_partition_t *
    uint32_t flash_slots;
    uint32_t *flash_bitmap;
    uint32_t flash_used;

    // Diagnostics.
    uint64_t evicted_zero;
    uint64_t evicted_zram;
    uint64_t evicted_flash;
    uint64_t faulted_in;
    size_t zram_bytes;
    size_t peak_zram_bytes;
    uint32_t peak_flash_used;
} Esp32Swap;

int esp32_swap_init(Esp32Swap *swap, Esp32Space *space);
void esp32_swap_destroy(Esp32Swap *swap);
void esp32_swap_set_pins(Esp32Swap *swap, uint64_t rip, uint64_t rsp);
size_t esp32_swap_reclaim(Esp32Swap *swap, size_t target_chunks);
int esp32_swap_fault_all(Esp32Swap *swap);

#endif
