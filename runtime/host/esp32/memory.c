#include "host/esp32/memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "host/nommu/map_file.h"
#include "host/nommu/memory_object.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// Open-addressed hash table tracking allocated 4 KiB PSRAM chunks and their refcounts.
// Capacity 4096 entries = 32 KiB (covers up to 16 MiB of 4 KiB chunks; 8 MiB PSRAM = 2048 max).
enum { CHUNK_TABLE_CAP = 4096, CHUNK_TABLE_MASK = CHUNK_TABLE_CAP - 1 };

typedef struct {
    uintptr_t addr; // 0 = empty, 1 = tombstone
    uint32_t holders;
} ChunkSlot;

static ChunkSlot *chunk_table;
static size_t active_chunks;
static unsigned char *zero_page;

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

static int insert_chunk(uintptr_t addr) {
    size_t i = hash_addr(addr);
    for (size_t step = 0; step < CHUNK_TABLE_CAP; ++step) {
        ChunkSlot *s = &chunk_table[(i + step) & CHUNK_TABLE_MASK];
        if (s->addr == 0 || s->addr == 1) {
            s->addr = addr;
            s->holders = 1;
            ++active_chunks;
            return 0;
        }
    }
    return -1;
}

static uintptr_t alloc_chunk(void) {
    if (ensure_globals() < 0) return 0;
    unsigned char *p = aligned_alloc(ESP32_CHUNK_BYTES, ESP32_CHUNK_BYTES);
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
    (void)context;
    (void)slot;
    (void)size;
}

static int shared_chunk(void *context, uintptr_t slot) {
    (void)context;
    if (slot == chunks.zero) return 1;
    ChunkSlot *s = find_slot(slot);
    return s ? s->holders > 1 : 1;
}

size_t esp32_memory_active_chunks(void) { return active_chunks; }

// ---- MmHost -------------------------------------------------------------------------------------

static Esp32Space *space_of(const MmSpace *view) { return view->context; }

static unsigned page_access(unsigned access) {
    unsigned p = 0;
    if (access & GUEST_READ) p |= GUEST_WINDOW_PAGE_READ;
    if (access & GUEST_WRITE) p |= GUEST_WINDOW_PAGE_WRITE;
    return p;
}

// 16 MiB sparse bands for 47-bit guest addresses >= ESP32_SPACE_BYTES (52 KiB of tables each).
enum { ESP32_HIGH_BAND_SHIFT = 24 };
#define ESP32_HIGH_BAND_BYTES (UINT64_C(1) << ESP32_HIGH_BAND_SHIFT)

struct Esp32HighBand {
    uint64_t base;
    GuestPaged paged;
    void *tables;
};

static GuestPaged *band_for(Esp32Space *space, uint64_t guest, int create, uint64_t *base) {
    if (guest < ESP32_SPACE_BYTES) {
        *base = 0;
        return &space->paged;
    }
    uint64_t band_base = guest & ~(ESP32_HIGH_BAND_BYTES - 1);
    for (size_t i = 0; i < space->high_band_count; ++i) {
        if (space->high_bands[i].base == band_base) {
            *base = band_base;
            return &space->high_bands[i].paged;
        }
    }
    if (!create) return NULL;
    if (space->high_band_count == space->high_band_capacity) {
        size_t cap = space->high_band_capacity ? space->high_band_capacity * 2 : 4;
        Esp32HighBand *grown = realloc(space->high_bands, cap * sizeof(*grown));
        if (!grown) return NULL;
        space->high_bands = grown;
        space->high_band_capacity = cap;
    }
    size_t tbytes = guest_paged_table_bytes(ESP32_CHUNK_SHIFT, ESP32_HIGH_BAND_BYTES);
    void *tables = calloc(1, tbytes);
    if (!tables) return NULL;
    Esp32HighBand *band = &space->high_bands[space->high_band_count++];
    band->base = band_base;
    band->tables = tables;
    guest_paged_init(&band->paged, &chunks, ESP32_CHUNK_SHIFT, ESP32_HIGH_BAND_BYTES, tables);
    *base = band_base;
    return &band->paged;
}

static const GuestWindow *high_window_cb(const GuestWindow *window, uint64_t guest, uint64_t *base) {
    const GuestPaged *paged = (const GuestPaged *)window;
    Esp32Space *space = (Esp32Space *)((char *)paged - offsetof(Esp32Space, paged));
    GuestPaged *sub = band_for(space, guest, 0, base);
    return sub ? &sub->view : NULL;
}

static GuestPaged *high_paged_cb(GuestPaged *paged, uint64_t guest, uint64_t *base) {
    Esp32Space *space = (Esp32Space *)((char *)paged - offsetof(Esp32Space, paged));
    return band_for(space, guest, 0, base);
}

static uint64_t band_piece(uint64_t at, uint64_t remaining) {
    uint64_t limit = at < ESP32_SPACE_BYTES ? ESP32_SPACE_BYTES : (at & ~(ESP32_HIGH_BAND_BYTES - 1)) + ESP32_HIGH_BAND_BYTES;
    uint64_t avail = limit - at;
    return remaining < avail ? remaining : avail;
}

static int paged_map(Esp32Space *space, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 1, &base);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map(band, at - base, piece, access);
        if (error) return error;
        done += piece;
    }
    return 0;
}

static int paged_map_bytes(Esp32Space *space, uint64_t start, uint64_t size, unsigned access, uintptr_t bytes) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 1, &base);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map_bytes(band, at - base, piece, access, bytes + (uintptr_t)done);
        if (error) return error;
        done += piece;
    }
    return 0;
}

static void paged_unmap(Esp32Space *space, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) guest_paged_unmap(band, at - base, piece);
        done += piece;
    }
}

static void paged_protect(Esp32Space *space, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) guest_paged_protect(band, at - base, piece, access);
        done += piece;
    }
}

static int paged_zero(Esp32Space *space, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) {
            int error = guest_paged_zero(band, at - base, piece);
            if (error) return error;
        }
        done += piece;
    }
    return 0;
}

static int paged_fork(Esp32Space *child, Esp32Space *parent, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), cb = 0, pb = 0;
        GuestPaged *pband = band_for(parent, at, 0, &pb);
        GuestPaged *cband = band_for(child, at, 1, &cb);
        if (!cband) return -LINUX_ENOMEM;
        if (pband) {
            int error = guest_paged_fork(cband, pband, at - cb, piece);
            if (error) return error;
        }
        done += piece;
    }
    return 0;
}

static int paged_share(Esp32Space *child, Esp32Space *parent, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(at, size - done), cb = 0, pb = 0;
        GuestPaged *pband = band_for(parent, at, 0, &pb);
        GuestPaged *cband = band_for(child, at, 1, &cb);
        if (!pband) return -LINUX_EFAULT;
        if (!cband) return -LINUX_ENOMEM;
        int error = guest_paged_share(cband, pband, at - cb, piece, access);
        if (error) return error;
        done += piece;
    }
    return 0;
}

static int fill_bytes(Esp32Space *space, uint64_t start, uint64_t size, const unsigned char *bytes, int lasting) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done;
        uint64_t piece = ESP32_CHUNK_BYTES - (at & (ESP32_CHUNK_BYTES - 1));
        if (piece > size - done) piece = size - done;
        if (lasting && piece == ESP32_CHUNK_BYTES) {
            uint64_t base = 0;
            GuestPaged *band = band_for(space, at, 0, &base);
            if (band) guest_paged_borrow(band, at - base, (uintptr_t)(bytes + done));
        } else {
            if (guest_paged_own(&space->paged, at, piece) != piece) return -LINUX_ENOMEM;
            unsigned char *into = guest_memory_data(&space->memory, at);
            memcpy(into, bytes + done, (size_t)piece);
        }
        done += piece;
    }
    return 0;
}

static int map_object(Esp32Space *space, uint64_t start, uint64_t size, unsigned access,
                      const WasmObject *object, uint64_t offset) {
    uint64_t held = offset < object->capacity ? object->capacity - offset : 0;
    uint64_t in = size < held ? size : held;
    int error = in ? paged_map_bytes(space, start, in, access, (uintptr_t)object->bytes + offset) : 0;
    if (!error && in < size) error = paged_map(space, start + in, size - in, access | GUEST_PAGED_SHARED);
    if (error) paged_unmap(space, start, size);
    return error;
}

static int host_map(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    Esp32Space *space = space_of(view);
    if (source && source->host_file >= 0 && (flags & MM_SHARED)) {
        return map_object(space, start, size, page_access(access), wasm_object(source->host_file), offset);
    }
    if (source && !source->contents) return -LINUX_ENODEV;
    if (source && (flags & MM_SHARED)) {
        if (!(source->lasting && source->shared_no_write)) return -LINUX_ENODEV;
        if (access & GUEST_WRITE) return -LINUX_EACCES;
    }
    unsigned kind = !source && (flags & MM_SHARED) ? GUEST_PAGED_SHARED : 0;
    int error = paged_map(space, start, size, page_access(access) | kind);
    if (error) return error;
    if (source && offset < source->length) {
        uint64_t length = source->length - offset < size ? source->length - offset : size;
        if (fill_bytes(space, start, length, (const unsigned char *)source->contents + offset, source->lasting)) {
            paged_unmap(space, start, size);
            return -LINUX_ENOMEM;
        }
    }
    return 0;
}

static int host_unmap(const MmSpace *view, uint64_t start, uint64_t size) {
    paged_unmap(space_of(view), start, size);
    return 0;
}

static int host_protect(const MmSpace *view, uint64_t start, uint64_t size, unsigned access) {
    paged_protect(space_of(view), start, size, page_access(access));
    return 0;
}

static int esp32_zero_cb(const MmSpace *view, uint64_t start, uint64_t size) {
    return paged_zero(space_of(view), start, size);
}

static int esp32_fill_cb(const MmSpace *view, uint64_t start, uint64_t length, const unsigned char *bytes, int lasting) {
    return fill_bytes(space_of(view), start, length, bytes, lasting);
}

static int discard_cb(const MmSpace *view, uint64_t start, uint64_t size, unsigned kind, unsigned access, void *ctx) {
    (void)access;
    (void)ctx;
    return nommu_advise_discard(view, start, size, kind, esp32_zero_cb, esp32_fill_cb);
}

static int host_advise(const MmSpace *view, uint64_t start, uint64_t size, uint64_t advice) {
    return mm_advise_discarding(view, start, size, advice, discard_cb, NULL);
}

static int host_copy(const MmSpace *view, uint64_t start, uint64_t size, const MmSpace *from) {
    return paged_fork(space_of(view), space_of(from), start, size);
}

static int host_share(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                      uint64_t from_start) {
    if (from_start != start) return -LINUX_EINVAL;
    return paged_share(space_of(view), space_of(from), start, size, page_access(access));
}

static const MmHost esp32_mm_host = {
    .map = host_map,
    .unmap = host_unmap,
    .protect = host_protect,
    .advise = host_advise,
    .copy = host_copy,
    .share = host_share,
    .file_granule = 4096,
    .reads_in_place = 1,
    .file_keep = nommu_file_keep,
    .file_drop = nommu_file_drop,
    .unwritten = nommu_file_unwritten,
};

int esp32_space_init(Esp32Space *space) {
    memset(space, 0, sizeof(*space));
    if (ensure_globals() < 0) return -LINUX_ENOMEM;
    chunks = (GuestPagedHost){
        .zero = (uintptr_t)zero_page,
        .copy = copy_chunk,
        .hold = hold_chunk,
        .give = give_chunk,
        .dirty = dirty_chunk,
        .shared = shared_chunk,
    };
    size_t tbytes = guest_paged_table_bytes(ESP32_CHUNK_SHIFT, ESP32_SPACE_BYTES);
    space->tables = calloc(1, tbytes);
    if (!space->tables) return -LINUX_ENOMEM;
    space->low = ESP32_SPACE_LOW;
    space->high = ESP32_SPACE_BYTES;
    guest_paged_init(&space->paged, &chunks, ESP32_CHUNK_SHIFT, ESP32_SPACE_BYTES, space->tables);
    space->paged.view.high_window = high_window_cb;
    space->paged.high_paged = high_paged_cb;
    space->memory = (GuestMemory){
        .page_size = ESP32_CHUNK_BYTES,
        .window = &space->paged.view,
        .paged = &space->paged,
    };
    return 0;
}

void esp32_space_enable_64bit(Esp32Space *space) {
    space->full_64bit = 1;
    space->high = UINT64_C(1) << 47;
}

static void clear_high_bands(Esp32Space *space) {
    for (size_t i = 0; i < space->high_band_count; ++i) {
        guest_paged_clear(&space->high_bands[i].paged);
        free(space->high_bands[i].tables);
    }
    free(space->high_bands);
    space->high_bands = NULL;
    space->high_band_count = 0;
    space->high_band_capacity = 0;
}

void esp32_space_reset(Esp32Space *space) {
    MmSpace view = esp32_space_view(space);
    mm_reset(&view);
    guest_paged_clear(&space->paged);
    clear_high_bands(space);
    space->brk_start = space->brk = 0;
}

void esp32_space_destroy(Esp32Space *space) {
    if (!space->paged.slot) return;
    esp32_space_reset(space);
    free(space->memory.regions);
    free(space->tables);
    *space = (Esp32Space){0};
}

int64_t esp32_space_reserve(Esp32Space *space, size_t size) {
    MmSpace view = esp32_space_view(space);
    int64_t addr = mm_place(&view, 0, size, GUEST_READ | GUEST_WRITE, 0);
    if (addr >= 0 && guest_paged_own(&space->paged, (uint64_t)addr, size) != size) {
        mm_unmap(&view, (uint64_t)addr, size);
        return -LINUX_ENOMEM;
    }
    return addr;
}

int64_t esp32_space_map_stack(Esp32Space *space, size_t size) {
    MmSpace view = esp32_space_view(space);
    const unsigned permissions = GUEST_READ | GUEST_WRITE;
    int64_t addr = mm_place(&view, 0, size, permissions, 0);
    if (addr < 0) return addr;
    int error = mm_record_unmap(&space->memory, (uint64_t)addr, size);
    if (error) return error;
    space->memory.stack = (GuestRegion){.start = {(uint64_t)addr}, .size = size, .permissions = permissions};
    return addr;
}

MmSpace esp32_space_view(Esp32Space *space) {
    if (space->full_64bit) {
        return (MmSpace){
            .memory = &space->memory,
            .low = space->low,
            .high = space->high,
            .shared_high = MM_ARENA,
            .shared_low = MM_ARENA_END,
            .map_32bit_limit = UINT64_C(0x80000000),
            .use_window_arena = 0,
            .host = &esp32_mm_host,
            .context = space,
        };
    }
    return (MmSpace){
        .memory = &space->memory,
        .low = space->low,
        .high = space->high,
        .shared_low = space->high,
        .use_window_arena = 1,
        .host = &esp32_mm_host,
        .context = space,
    };
}

int esp32_space_fork(Esp32Space *child, Esp32Space *parent) {
    int err = esp32_space_init(child);
    if (err) return err;
    child->brk_start = parent->brk_start;
    child->brk = parent->brk;
    return 0;
}
