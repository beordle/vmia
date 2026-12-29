// ESP32-S3 4 KiB PSRAM chunk allocator backing host/nommu/paged_space.h.

#include "host/esp32/memory.h"
#include "core/linux_errno.h"
#include "host/nommu/memory_object.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Open-addressed hash table tracking allocated 4 KiB PSRAM chunks and their refcounts.
// Capacity 4096 entries = 32 KiB (covers up to 16 MiB of 4 KiB chunks; 8 MiB PSRAM = 2048 max).
enum {
    CHUNK_TABLE_CAP = 4096,
    CHUNK_TABLE_MASK = CHUNK_TABLE_CAP - 1,
    ESP32_HIGH_BAND_SHIFT = 24, // 16 MiB sparse high bands
};

typedef struct {
    uintptr_t addr; // 0 = empty, 1 = tombstone
    uint32_t holders;
} ChunkSlot;

static ChunkSlot *chunk_table;
static size_t active_chunks;
static size_t peak_chunks;
static unsigned char *zero_page;
static Esp32ReclaimFn reclaim_fn;
static void *reclaim_ctx;
static size_t reclaim_soft_limit;
static int in_reclaim;

static size_t hash_addr(uintptr_t addr) {
    uint32_t x = (uint32_t)(addr >> ESP32_CHUNK_SHIFT);
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    return (size_t)(x & CHUNK_TABLE_MASK);
}

static int ensure_globals(void) {
    if (!chunk_table) {
        chunk_table = calloc(CHUNK_TABLE_CAP, sizeof(*chunk_table));
        if (!chunk_table) return -1;
    }
    if (!zero_page) {
        zero_page = aligned_alloc(ESP32_CHUNK_BYTES, ESP32_CHUNK_BYTES);
        if (!zero_page) return -1;
        memset(zero_page, 0, ESP32_CHUNK_BYTES);
    }
    return 0;
}

static ChunkSlot *find_slot(uintptr_t addr) {
    if (!chunk_table || !addr || (addr & (ESP32_CHUNK_BYTES - 1))) return NULL;
    size_t i = hash_addr(addr);
    for (size_t step = 0; step < CHUNK_TABLE_CAP; ++step) {
        ChunkSlot *s = &chunk_table[(i + step) & CHUNK_TABLE_MASK];
        if (s->addr == 0) return NULL;
        if (s->addr == addr) return s;
    }
    return NULL;
}

void *wasm_object_bytes(size_t size) {
    void *bytes = aligned_alloc(WASM_OBJECT_ALIGN, size);
    if (bytes) memset(bytes, 0, size);
    return bytes;
}

void wasm_object_bytes_free(void *bytes, size_t size) {
    (void)size;
    free(bytes);
}

static int insert_chunk(uintptr_t addr) {
    size_t i = hash_addr(addr);
    for (size_t step = 0; step < CHUNK_TABLE_CAP; ++step) {
        ChunkSlot *s = &chunk_table[(i + step) & CHUNK_TABLE_MASK];
        if (s->addr == 0 || s->addr == 1) {
            s->addr = addr;
            s->holders = 1;
            ++active_chunks;
            if (active_chunks > peak_chunks) peak_chunks = active_chunks;
            return 0;
        }
    }
    return -1;
}

static uintptr_t alloc_chunk(void) {
    if (ensure_globals() < 0) return 0;
    if (reclaim_fn && !in_reclaim && reclaim_soft_limit && active_chunks >= reclaim_soft_limit) {
        in_reclaim = 1;
        reclaim_fn(reclaim_ctx, 32);
        in_reclaim = 0;
    }
    unsigned char *p = aligned_alloc(ESP32_CHUNK_BYTES, ESP32_CHUNK_BYTES);
    if (!p && reclaim_fn && !in_reclaim) {
        in_reclaim = 1;
        reclaim_fn(reclaim_ctx, 64);
        in_reclaim = 0;
        p = aligned_alloc(ESP32_CHUNK_BYTES, ESP32_CHUNK_BYTES);
    }
    if (!p) return 0;
    if (insert_chunk((uintptr_t)p) < 0) {
        free(p);
        return 0;
    }
    return (uintptr_t)p;
}

static GuestPagedHost chunks;

static uintptr_t copy_chunk(void *context, uintptr_t from) {
    (void)context;
    uintptr_t dst = alloc_chunk();
    if (!dst) return 0;
    if (from == chunks.zero) memset((void *)dst, 0, ESP32_CHUNK_BYTES);
    else memcpy((void *)dst, (const void *)from, ESP32_CHUNK_BYTES);
    return dst;
}

static void hold_chunk(void *context, uintptr_t slot) {
    (void)context;
    if (slot == chunks.zero) return;
    ChunkSlot *s = find_slot(slot);
    if (s) {
        ++s->holders;
        return;
    }
    WasmObject *obj = wasm_object_at(slot);
    if (obj) wasm_object_hold(obj);
}

static void give_chunk(void *context, uintptr_t slot) {
    (void)context;
    if (slot == chunks.zero) return;
    ChunkSlot *s = find_slot(slot);
    if (s) {
        if (--s->holders == 0) {
            free((void *)s->addr);
            s->addr = 1; // tombstone
            --active_chunks;
        }
        return;
    }
    WasmObject *obj = wasm_object_at(slot);
    if (obj) wasm_object_give(obj);
}

static void dirty_chunk(void *context, uintptr_t slot, size_t size) {
    (void)context, (void)slot, (void)size;
}

static int shared_chunk(void *context, uintptr_t slot) {
    (void)context;
    if (slot == chunks.zero) return 1;
    ChunkSlot *s = find_slot(slot);
    return s ? s->holders > 1 : 1;
}

size_t esp32_memory_active_chunks(void) { return active_chunks; }
size_t esp32_memory_peak_chunks(void) { return peak_chunks; }

int esp32_memory_is_owned_chunk(uintptr_t addr) {
    if (!addr || addr == chunks.zero) return 0;
    ChunkSlot *s = find_slot(addr);
    return s && s->holders == 1;
}

void esp32_memory_set_reclaim(Esp32ReclaimFn fn, void *ctx, size_t soft_limit_chunks) {
    reclaim_fn = fn;
    reclaim_ctx = ctx;
    reclaim_soft_limit = soft_limit_chunks;
}

static const NommuSpaceConfig esp32_space_config = {
    .chunks = &chunks,
    .chunk_shift = ESP32_CHUNK_SHIFT,
    .low_addr = ESP32_SPACE_LOW,
    .low_bytes = ESP32_SPACE_BYTES,
    .high_band_shift = ESP32_HIGH_BAND_SHIFT,
};

int esp32_space_init(Esp32Space *space) {
    if (ensure_globals() < 0) return -LINUX_ENOMEM;
    chunks = (GuestPagedHost){
        .zero = (uintptr_t)zero_page,
        .copy = copy_chunk,
        .hold = hold_chunk,
        .give = give_chunk,
        .dirty = dirty_chunk,
        .shared = shared_chunk,
    };
    return nommu_space_init(space, &esp32_space_config, ESP32_CHUNK_BYTES);
}

int esp32_space_fork(Esp32Space *child, Esp32Space *parent) {
    int err = esp32_space_init(child);
    if (err) return err;
    child->brk_start = parent->brk_start;
    child->brk = parent->brk;
    return 0;
}
