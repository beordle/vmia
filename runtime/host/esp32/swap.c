// ESP32-S3 2-tier cold-page eviction & swap engine (LZ4 ZRAM in PSRAM + SPI Flash swap partition).

#include "host/esp32/swap.h"
#include "core/linux_errno.h"
#include "core/mm/guest_paged.h"
#include "core/snapshot/codec.h"
#include "core/snapshot/lazy.h"

#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_partition.h"
#endif

enum {
    ESP32_SWAP_EMPTY = 0,
    ESP32_SWAP_TOMB = 1,
    ESP32_SWAP_ZRAM = 2,
    ESP32_SWAP_FLASH = 3,

    ESP32_SWAP_CAP = 2048, // up to 8 MiB of swapped-out 4 KiB pages
    ESP32_SWAP_MASK = ESP32_SWAP_CAP - 1,
    ESP32_SWAP_ZRAM_PREFER_MAX = 2048, // prefer ZRAM when >= 2x compression
    ESP32_SWAP_ZRAM_FALLBACK_MAX = 3584,
    ESP32_SWAP_PIN_WINDOW = 16384, // +-16 KiB guard around RSP / RIP / active fault
};

struct Esp32SwapEntry {
    uint64_t page_addr;
    unsigned char *zdata;
    uint16_t zlen;
    uint8_t kind;
    uint8_t reserved;
    uint32_t flash_slot;
};

static size_t hash_page(uint64_t addr) {
    uint64_t x = addr >> ESP32_CHUNK_SHIFT;
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33;
    return (size_t)(x & ESP32_SWAP_MASK);
}

static int near_pin(uint64_t addr, uint64_t pin) {
    if (!pin) return 0;
    uint64_t diff = addr >= pin ? addr - pin : pin - addr;
    return diff <= ESP32_SWAP_PIN_WINDOW;
}

static int is_all_zero_4k(const void *p) {
    const uint64_t *w = p;
    for (size_t i = 0; i < ESP32_CHUNK_BYTES / sizeof(uint64_t); ++i)
        if (w[i] != 0) return 0;
    return 1;
}

static int flash_alloc_slot(Esp32Swap *swap, uint32_t *out_slot) {
    if (!swap->flash_part || !swap->flash_bitmap || swap->flash_used >= swap->flash_slots) return -1;
    uint32_t words = (swap->flash_slots + 31u) / 32u;
    for (uint32_t w = 0; w < words; ++w) {
        if (swap->flash_bitmap[w] != UINT32_MAX) {
            for (uint32_t b = 0; b < 32u; ++b) {
                uint32_t idx = w * 32u + b;
                if (idx >= swap->flash_slots) return -1;
                if (!(swap->flash_bitmap[w] & (1u << b))) {
                    swap->flash_bitmap[w] |= (1u << b);
                    ++swap->flash_used;
                    if (swap->flash_used > swap->peak_flash_used) swap->peak_flash_used = swap->flash_used;
                    *out_slot = idx;
                    return 0;
                }
            }
        }
    }
    return -1;
}

static void flash_free_slot(Esp32Swap *swap, uint32_t slot) {
    if (!swap->flash_bitmap || slot >= swap->flash_slots) return;
    uint32_t w = slot / 32u;
    uint32_t b = slot % 32u;
    if (swap->flash_bitmap[w] & (1u << b)) {
        swap->flash_bitmap[w] &= ~(1u << b);
        if (swap->flash_used) --swap->flash_used;
    }
}

static Esp32SwapEntry *swap_find(Esp32Swap *swap, uint64_t page_addr) {
    if (!swap->entries || !swap->count) return NULL;
    size_t i = hash_page(page_addr);
    for (size_t step = 0; step < swap->capacity; ++step) {
        Esp32SwapEntry *e = &swap->entries[(i + step) & ESP32_SWAP_MASK];
        if (e->kind == ESP32_SWAP_EMPTY) return NULL;
        if (e->kind != ESP32_SWAP_TOMB && e->page_addr == page_addr) return e;
    }
    return NULL;
}

static Esp32SwapEntry *swap_insert_slot(Esp32Swap *swap, uint64_t page_addr) {
    if (!swap->entries || swap->count * 4 >= swap->capacity * 3) return NULL;
    size_t i = hash_page(page_addr);
    Esp32SwapEntry *tomb = NULL;
    for (size_t step = 0; step < swap->capacity; ++step) {
        Esp32SwapEntry *e = &swap->entries[(i + step) & ESP32_SWAP_MASK];
        if (e->kind == ESP32_SWAP_EMPTY) return tomb ? tomb : e;
        if (e->kind == ESP32_SWAP_TOMB && !tomb) tomb = e;
        else if (e->kind != ESP32_SWAP_TOMB && e->page_addr == page_addr) return e;
    }
    return tomb;
}

static void entry_free_payload(Esp32Swap *swap, Esp32SwapEntry *e) {
    if (e->kind == ESP32_SWAP_ZRAM) {
        free(e->zdata);
        if (swap->zram_bytes >= e->zlen) swap->zram_bytes -= e->zlen;
        e->zdata = NULL;
        e->zlen = 0;
    } else if (e->kind == ESP32_SWAP_FLASH) {
        flash_free_slot(swap, e->flash_slot);
    }
    e->kind = ESP32_SWAP_TOMB;
    e->page_addr = 0;
    if (swap->count) --swap->count;
}

static int swap_fault_one(Esp32Swap *swap, uint64_t page_addr) {
    Esp32SwapEntry *e = swap_find(swap, page_addr);
    if (!e) return 0;

    uint8_t kind = e->kind;
    unsigned char *zdata = e->zdata;
    uint16_t zlen = e->zlen;
    uint32_t flash_slot = e->flash_slot;

    // Detach entry before allocating PSRAM so recursive reclaim cannot re-touch it.
    e->kind = ESP32_SWAP_TOMB;
    e->page_addr = 0;
    e->zdata = NULL;
    e->zlen = 0;
    if (swap->count) --swap->count;
    if (kind == ESP32_SWAP_ZRAM && swap->zram_bytes >= zlen) swap->zram_bytes -= zlen;

    uint64_t prev_pin = swap->pinned_fault;
    swap->pinned_fault = page_addr;

    int err = guest_memory_own(&swap->space->memory, page_addr, ESP32_CHUNK_BYTES);
    if (!err) {
        void *dst = guest_memory_data(&swap->space->memory, page_addr);
        if (!dst) {
            err = -LINUX_EFAULT;
        } else if (kind == ESP32_SWAP_ZRAM) {
            err = snapshot_lz4_decompress(zdata, zlen, dst, ESP32_CHUNK_BYTES);
        } else if (kind == ESP32_SWAP_FLASH) {
#ifdef ESP_PLATFORM
            const esp_partition_t *part = swap->flash_part;
            if (!part || esp_partition_read(part, (size_t)flash_slot * ESP32_CHUNK_BYTES, dst, ESP32_CHUNK_BYTES) != ESP_OK)
                err = -LINUX_EIO;
#else
            err = -LINUX_EIO;
#endif
        }
        if (!err) {
            guest_paged_set_lazy(&swap->space->paged, page_addr, ESP32_CHUNK_BYTES, 0);
            ++swap->faulted_in;
        }
    }

    if (kind == ESP32_SWAP_ZRAM) free(zdata);
    else if (kind == ESP32_SWAP_FLASH) flash_free_slot(swap, flash_slot);

    swap->pinned_fault = prev_pin;
    return err;
}

static int esp32_swap_ready_cb(void *ctx, uint64_t start, size_t size) {
    Esp32Swap *swap = ctx;
    if (!swap || !swap->count || !size) return 0;
    uint64_t mask = (uint64_t)(ESP32_CHUNK_BYTES - 1);
    uint64_t p = start & ~mask;
    uint64_t end = (start + size + mask) & ~mask;
    if (end < p) end = UINT64_MAX & ~mask;
    for (; p < end && swap->count; p += ESP32_CHUNK_BYTES) {
        int err = swap_fault_one(swap, p);
        if (err) return err;
    }
    return 0;
}

static void esp32_swap_drop_cb(void *ctx, uint64_t start, uint64_t size) {
    Esp32Swap *swap = ctx;
    if (!swap || !swap->count || !size) return;
    uint64_t mask = (uint64_t)(ESP32_CHUNK_BYTES - 1);
    uint64_t p = start & ~mask;
    uint64_t end = (start + size + mask) & ~mask;
    if (end < p) end = UINT64_MAX & ~mask;
    for (; p < end && swap->count; p += ESP32_CHUNK_BYTES) {
        Esp32SwapEntry *e = swap_find(swap, p);
        if (e) entry_free_payload(swap, e);
    }
}

static void esp32_swap_drop_all_cb(void *ctx) {
    Esp32Swap *swap = ctx;
    if (!swap || !swap->entries) return;
    for (size_t i = 0; i < swap->capacity; ++i) {
        if (swap->entries[i].kind == ESP32_SWAP_ZRAM || swap->entries[i].kind == ESP32_SWAP_FLASH)
            entry_free_payload(swap, &swap->entries[i]);
        swap->entries[i].kind = ESP32_SWAP_EMPTY;
    }
    swap->count = 0;
    swap->zram_bytes = 0;
}

static const GuestSwapOps esp32_swap_ops = {
    .ready = esp32_swap_ready_cb,
    .drop = esp32_swap_drop_cb,
    .drop_all = esp32_swap_drop_all_cb,
};

int esp32_swap_init(Esp32Swap *swap, Esp32Space *space) {
    memset(swap, 0, sizeof(*swap));
    swap->space = space;
    swap->capacity = ESP32_SWAP_CAP;
    swap->entries = calloc(swap->capacity, sizeof(*swap->entries));
    if (!swap->entries) return -LINUX_ENOMEM;

#ifdef ESP_PLATFORM
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "swap");
    if (part && part->size >= ESP32_CHUNK_BYTES) {
        swap->flash_part = part;
        swap->flash_slots = (uint32_t)(part->size / ESP32_CHUNK_BYTES);
        uint32_t words = (swap->flash_slots + 31u) / 32u;
        swap->flash_bitmap = calloc(words, sizeof(uint32_t));
        if (!swap->flash_bitmap) {
            swap->flash_part = NULL;
            swap->flash_slots = 0;
        }
    }
#endif

    space->memory.swap = &esp32_swap_ops;
    space->memory.swap_context = swap;
    return 0;
}

void esp32_swap_destroy(Esp32Swap *swap) {
    if (!swap) return;
    if (swap->space && swap->space->memory.swap_context == swap) {
        swap->space->memory.swap = NULL;
        swap->space->memory.swap_context = NULL;
    }
    esp32_swap_drop_all_cb(swap);
    free(swap->entries);
    free(swap->flash_bitmap);
    memset(swap, 0, sizeof(*swap));
}

void esp32_swap_set_pins(Esp32Swap *swap, uint64_t rip, uint64_t rsp) {
    if (!swap) return;
    swap->pinned_rip = rip;
    swap->pinned_rsp = rsp;
}

static int evict_one_chunk(Esp32Swap *swap, GuestPaged *paged, uint64_t base, uint64_t chunk_idx) {
    uintptr_t slot = paged->slot[chunk_idx];
    if (!esp32_memory_is_owned_chunk(slot)) return 0;
    uint8_t flags = paged->pages[chunk_idx];
    if (!(flags & GUEST_WINDOW_PAGE_MAPPED)) return 0;
    if (flags & (GUEST_WINDOW_PAGE_LAZY | GUEST_PAGED_SHARED)) return 0;

    uint64_t chunk_off = chunk_idx << ESP32_CHUNK_SHIFT;
    uint64_t guest_addr = base + chunk_off;
    if (near_pin(guest_addr, swap->pinned_fault) ||
        near_pin(guest_addr, swap->pinned_rsp) ||
        near_pin(guest_addr, swap->pinned_rip))
        return 0;

    const unsigned char *data = (const unsigned char *)slot;

    // Tier 0: All-zero page -> zero bytes stored, immediately free 4 KiB PSRAM chunk.
    if (is_all_zero_4k(data)) {
        if (guest_paged_zero(paged, chunk_off, ESP32_CHUNK_BYTES) == 0) {
            ++swap->evicted_zero;
            return 1;
        }
        return 0;
    }

    // Reserve hash slot first so we never write Flash/ZRAM if table is full.
    Esp32SwapEntry *e = swap_insert_slot(swap, guest_addr);
    if (!e || e->kind == ESP32_SWAP_ZRAM || e->kind == ESP32_SWAP_FLASH) return 0;

    // Tier 1: LZ4 ZRAM in PSRAM (when >= 2x compression).
    unsigned char zbuf[ESP32_CHUNK_BYTES];
    size_t clen = 0;
    int zerr = snapshot_lz4_compress(data, ESP32_CHUNK_BYTES, zbuf, sizeof(zbuf), &clen);
    if (zerr == 0 && clen > 0 && clen <= ESP32_SWAP_ZRAM_PREFER_MAX) {
        unsigned char *copy = malloc(clen);
        if (copy) {
            memcpy(copy, zbuf, clen);
            if (guest_paged_zero(paged, chunk_off, ESP32_CHUNK_BYTES) == 0) {
                guest_paged_set_lazy(&swap->space->paged, guest_addr, ESP32_CHUNK_BYTES, 1);
                e->page_addr = guest_addr;
                e->zdata = copy;
                e->zlen = (uint16_t)clen;
                e->kind = ESP32_SWAP_ZRAM;
                e->flash_slot = 0;
                ++swap->count;
                swap->zram_bytes += clen;
                if (swap->zram_bytes > swap->peak_zram_bytes) swap->peak_zram_bytes = swap->zram_bytes;
                ++swap->evicted_zram;
                return 1;
            }
            free(copy);
        }
    }

    // Tier 2: SPI Flash "swap" partition for incompressible pages.
#ifdef ESP_PLATFORM
    uint32_t fslot = 0;
    if (flash_alloc_slot(swap, &fslot) == 0) {
        const esp_partition_t *part = swap->flash_part;
        size_t off = (size_t)fslot * ESP32_CHUNK_BYTES;
        if (esp_partition_erase_range(part, off, ESP32_CHUNK_BYTES) == ESP_OK &&
            esp_partition_write(part, off, data, ESP32_CHUNK_BYTES) == ESP_OK) {
            if (guest_paged_zero(paged, chunk_off, ESP32_CHUNK_BYTES) == 0) {
                guest_paged_set_lazy(&swap->space->paged, guest_addr, ESP32_CHUNK_BYTES, 1);
                e->page_addr = guest_addr;
                e->zdata = NULL;
                e->zlen = 0;
                e->kind = ESP32_SWAP_FLASH;
                e->flash_slot = fslot;
                ++swap->count;
                ++swap->evicted_flash;
                return 1;
            }
        }
        flash_free_slot(swap, fslot);
    }
#endif

    // Tier 1b fallback: mildly compressible page to ZRAM if Flash is full/absent.
    if (zerr == 0 && clen > 0 && clen <= ESP32_SWAP_ZRAM_FALLBACK_MAX) {
        unsigned char *copy = malloc(clen);
        if (copy) {
            memcpy(copy, zbuf, clen);
            if (guest_paged_zero(paged, chunk_off, ESP32_CHUNK_BYTES) == 0) {
                guest_paged_set_lazy(&swap->space->paged, guest_addr, ESP32_CHUNK_BYTES, 1);
                e->page_addr = guest_addr;
                e->zdata = copy;
                e->zlen = (uint16_t)clen;
                e->kind = ESP32_SWAP_ZRAM;
                e->flash_slot = 0;
                ++swap->count;
                swap->zram_bytes += clen;
                if (swap->zram_bytes > swap->peak_zram_bytes) swap->peak_zram_bytes = swap->zram_bytes;
                ++swap->evicted_zram;
                return 1;
            }
            free(copy);
        }
    }

    return 0;
}

size_t esp32_swap_reclaim(Esp32Swap *swap, size_t target_chunks) {
    if (!swap || !swap->space || !target_chunks) return 0;
    size_t total_bands = 1 + nommu_space_high_band_count(swap->space);
    size_t freed = 0;
    for (size_t bpass = 0; bpass < total_bands && freed < target_chunks; ++bpass) {
        size_t band = (swap->scan_band + bpass) % total_bands;
        uint64_t base = 0;
        GuestPaged *paged = band == 0 ? &swap->space->paged
                                      : nommu_space_high_paged_at(swap->space, band - 1, &base);
        if (!paged || paged->apart) continue;
        uint64_t nchunks = paged->chunks;
        size_t start = (bpass == 0 && swap->scan_chunk < nchunks) ? swap->scan_chunk : 0;
        for (uint64_t i = start; i < nchunks && freed < target_chunks; ++i) {
            if (evict_one_chunk(swap, paged, base, i)) ++freed;
            swap->scan_band = band;
            swap->scan_chunk = (size_t)(i + 1);
        }
        if (swap->scan_chunk >= nchunks) {
            swap->scan_band = (band + 1) % total_bands;
            swap->scan_chunk = 0;
        }
    }
    return freed;
}

int esp32_swap_fault_all(Esp32Swap *swap) {
    if (!swap || !swap->entries || !swap->count) return 0;
    for (size_t i = 0; i < swap->capacity && swap->count; ++i) {
        if (swap->entries[i].kind == ESP32_SWAP_ZRAM || swap->entries[i].kind == ESP32_SWAP_FLASH) {
            uint64_t addr = swap->entries[i].page_addr;
            int err = swap_fault_one(swap, addr);
            if (err) return err;
        }
    }
    return 0;
}
