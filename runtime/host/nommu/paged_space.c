#include "host/nommu/paged_space.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "host/nommu/map_file.h"
#include "host/nommu/memory_object.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum { NOMMU_PAGE = 4096 };

struct NommuHighBand {
    uint64_t base;
    GuestPaged paged;
    void *tables;
};

static NommuSpace *space_of(const MmSpace *view) { return view->context; }

static unsigned page_access(unsigned access) {
    return (access & GUEST_READ ? GUEST_WINDOW_PAGE_READ : 0) | (access & GUEST_WRITE ? GUEST_WINDOW_PAGE_WRITE : 0);
}

static void changed(const MmSpace *view, uint64_t start, uint64_t size) {
    NommuSpace *space = space_of(view);
    if (space->watch) space->watch->changed(space->watch_context, start, size);
}

static uint64_t high_band_bytes(const NommuSpace *space) {
    return UINT64_C(1) << space->config->high_band_shift;
}

static GuestPaged *band_for(NommuSpace *space, uint64_t guest, int create, uint64_t *base) {
    const NommuSpaceConfig *cfg = space->config;
    if (guest < cfg->low_bytes) {
        *base = 0;
        return &space->paged;
    }
    uint64_t band_size = high_band_bytes(space);
    uint64_t band_base = guest & ~(band_size - 1);
    for (size_t i = 0; i < space->high_band_count; ++i) {
        if (space->high_bands[i].base == band_base) {
            *base = band_base;
            return &space->high_bands[i].paged;
        }
    }
    if (!create) return NULL;
    if (space->high_band_count == space->high_band_capacity) {
        size_t cap = space->high_band_capacity ? space->high_band_capacity * 2 : 4;
        NommuHighBand *grown = realloc(space->high_bands, cap * sizeof(*grown));
        if (!grown) return NULL;
        space->high_bands = grown;
        space->high_band_capacity = cap;
    }
    size_t tbytes = guest_paged_table_bytes(cfg->chunk_shift, band_size);
    void *tables = calloc(1, tbytes);
    if (!tables) return NULL;
    NommuHighBand *band = &space->high_bands[space->high_band_count++];
    band->base = band_base;
    band->tables = tables;
    guest_paged_init(&band->paged, cfg->chunks, cfg->chunk_shift, band_size, tables);
    *base = band_base;
    return &band->paged;
}

static const GuestWindow *high_window_cb(const GuestWindow *window, uint64_t guest, uint64_t *base) {
    const GuestPaged *paged = (const GuestPaged *)window;
    NommuSpace *space = (NommuSpace *)((char *)paged - offsetof(NommuSpace, paged));
    GuestPaged *sub = band_for(space, guest, 0, base);
    return sub ? &sub->view : NULL;
}

static GuestPaged *high_paged_cb(GuestPaged *paged, uint64_t guest, uint64_t *base) {
    NommuSpace *space = (NommuSpace *)((char *)paged - offsetof(NommuSpace, paged));
    return band_for(space, guest, 0, base);
}

static uint64_t band_piece(const NommuSpace *space, uint64_t at, uint64_t remaining) {
    uint64_t low_bytes = space->config->low_bytes;
    uint64_t band_size = high_band_bytes(space);
    uint64_t limit = at < low_bytes ? low_bytes : (at & ~(band_size - 1)) + band_size;
    uint64_t avail = limit - at;
    return remaining < avail ? remaining : avail;
}

static int paged_map(NommuSpace *space, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 1, &base);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map(band, at - base, piece, access);
        if (error) return error;
        done += piece;
    }
    return 0;
}

static int paged_map_bytes(NommuSpace *space, uint64_t start, uint64_t size, unsigned access, uintptr_t bytes) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 1, &base);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map_bytes(band, at - base, piece, access, bytes + (uintptr_t)done);
        if (error) return error;
        done += piece;
    }
    return 0;
}

static void paged_unmap(NommuSpace *space, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) guest_paged_unmap(band, at - base, piece);
        done += piece;
    }
}

static void paged_protect(NommuSpace *space, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) guest_paged_protect(band, at - base, piece, access);
        done += piece;
    }
}

static int paged_zero(NommuSpace *space, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPaged *band = band_for(space, at, 0, &base);
        if (band) {
            int error = guest_paged_zero(band, at - base, piece);
            if (error) return error;
        }
        done += piece;
    }
    return 0;
}

static int paged_fork(NommuSpace *child, NommuSpace *parent, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(parent, at, size - done), cb = 0, pb = 0;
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

static int paged_share(NommuSpace *child, NommuSpace *parent, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(parent, at, size - done), cb = 0, pb = 0;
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

static int fill_bytes(NommuSpace *space, uint64_t start, uint64_t size, const unsigned char *bytes, int lasting) {
    uint64_t chunk_bytes = UINT64_C(1) << space->config->chunk_shift;
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done;
        uint64_t piece = chunk_bytes - (at & (chunk_bytes - 1));
        if (piece > size - done) piece = size - done;
        if (lasting && piece == chunk_bytes) {
            uint64_t base = 0;
            GuestPaged *band = band_for(space, at, 0, &base);
            if (band) guest_paged_borrow(band, at - base, (uintptr_t)(bytes + done));
        } else {
            if (guest_paged_own(&space->paged, at, piece) != piece) return -LINUX_ENOMEM;
            unsigned char *into = guest_memory_data(&space->memory, at);
            memcpy(into, bytes + done, (size_t)piece);
            if (space->paged.host && space->paged.host->dirty)
                space->paged.host->dirty(space->paged.host->context, (uintptr_t)into, (size_t)piece);
        }
        done += piece;
    }
    return 0;
}

static int map_object(NommuSpace *space, uint64_t start, uint64_t size, unsigned access, const WasmObject *object,
                      uint64_t offset) {
    uint64_t held = offset < object->capacity ? object->capacity - offset : 0;
    uint64_t in = size < held ? size : held;
    int error = in ? paged_map_bytes(space, start, in, access, (uintptr_t)object->bytes + offset) : 0;
    if (!error && in < size) error = paged_map(space, start + in, size - in, access | GUEST_PAGED_SHARED);
    if (error) paged_unmap(space, start, size);
    return error;
}

static int host_map(const MmSpace *view, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    NommuSpace *space = space_of(view);
    if (source && source->host_file >= 0 && (flags & MM_SHARED)) {
        changed(view, start, size);
        return map_object(space, start, size, page_access(access), wasm_object(source->host_file), offset);
    }
    MmSource kept;
    if (source && !source->contents && !(flags & MM_SHARED)) {
        if (source->object.kind == KERNEL_OBJECT_TMPFS_NODE && source->host_file >= 0) {
            WasmObject *object = wasm_object(source->host_file);
            kept = (MmSource){.host_file = -1, .contents = object->bytes, .length = object->capacity, .lasting = 1};
            source = &kept;
        } else if (!nommu_file_source(source->host_file, &kept)) {
            source = &kept;
        }
    }
    if (source && !source->contents) return -LINUX_ENODEV;
    if (source && (flags & MM_SHARED)) {
        if (!source->shared_no_write) return -LINUX_ENODEV;
        if (access & GUEST_WRITE) return -LINUX_EACCES;
    }
    unsigned kind = !source && (flags & MM_SHARED) ? GUEST_PAGED_SHARED : 0;
    int error = paged_map(space, start, size, page_access(access) | kind);
    if (error) return error;
    changed(view, start, size);
    if (source && offset < source->length) {
        uint64_t length = source->length - offset < size ? source->length - offset : size;
        if (fill_bytes(space, start, length, (const unsigned char *)source->contents + offset, source->lasting)) {
            paged_unmap(space, start, size);
            return -LINUX_ENOMEM;
        }
    }
    if (source && space->watch && !(access & GUEST_WRITE))
        space->watch->mapped(space->watch_context, start, size, source->contents, source->length, offset);
    return 0;
}

static int host_unmap(const MmSpace *view, uint64_t start, uint64_t size) {
    changed(view, start, size);
    paged_unmap(space_of(view), start, size);
    return 0;
}

static int host_protect(const MmSpace *view, uint64_t start, uint64_t size, unsigned access) {
    if (access & GUEST_WRITE) changed(view, start, size);
    paged_protect(space_of(view), start, size, page_access(access));
    return 0;
}

static int zero_cb(const MmSpace *view, uint64_t start, uint64_t size) {
    return paged_zero(space_of(view), start, size);
}

static int fill_cb(const MmSpace *view, uint64_t start, uint64_t length, const unsigned char *bytes, int lasting) {
    return fill_bytes(space_of(view), start, length, bytes, lasting);
}

static int discard_cb(const MmSpace *view, uint64_t start, uint64_t size, unsigned kind, unsigned access, void *ctx) {
    (void)access, (void)ctx;
    changed(view, start, size);
    return nommu_advise_discard(view, start, size, kind, zero_cb, fill_cb);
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

static int host_move(const MmSpace *view, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    NommuSpace *space = space_of(view);
    uint64_t obase = 0;
    GuestPaged *oband = band_for(space, old, 0, &obase);
    if (!oband) return -LINUX_EFAULT;
    uint8_t first = oband->pages[(old - obase) / NOMMU_PAGE];
    unsigned access = first & (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
    unsigned kind = first & GUEST_PAGED_SHARED;
    uint64_t kept = old_size < new_size ? old_size : new_size;
    changed(view, old, old_size);
    changed(view, to, new_size);
    uintptr_t bytes = kind ? guest_window_paged_host(&space->paged.view, old) : 0;
    const WasmObject *object = bytes ? wasm_object_at(bytes) : NULL;
    if (object) {
        uint64_t offset = bytes - (uintptr_t)object->bytes;
        if (to == old) return map_object(space, old + old_size, new_size - old_size, access, object, offset + old_size);
        int error = map_object(space, to, new_size, access, object, offset);
        if (!error) paged_unmap(space, old, old_size);
        return error;
    }
    if (to == old) return paged_map(space, old + old_size, new_size - old_size, access | kind);
    uint64_t low_bytes = space->config->low_bytes;
    uint64_t band_size = high_band_bytes(space);
    uint64_t bmask = ~(band_size - 1);
    uint64_t tbase = 0;
    int same_band = (old < low_bytes && old + old_size <= low_bytes &&
                     to < low_bytes && to + new_size <= low_bytes) ||
                    (old >= low_bytes && to >= low_bytes &&
                     (old & bmask) == ((old + old_size - 1) & bmask) &&
                     (to & bmask) == ((to + new_size - 1) & bmask) &&
                     (old & bmask) == (to & bmask));
    if (same_band) {
        GuestPaged *band = band_for(space, to, 1, &tbase);
        if (!band) return -LINUX_ENOMEM;
        int error = guest_paged_map(band, to - tbase, kept, access | kind);
        if (!error && new_size > kept &&
            (error = guest_paged_map(band, to - tbase + kept, new_size - kept, access | kind)))
            guest_paged_unmap(band, to - tbase, kept);
        if (!error && (error = guest_paged_move(band, old - obase, to - tbase, kept)))
            guest_paged_unmap(band, to - tbase, new_size);
        if (error) return error;
        if (flags & MM_KEEP_OLD) return guest_paged_zero(band, old - obase, old_size);
        guest_paged_unmap(band, old - obase, old_size);
        return 0;
    }
    int error = paged_map(space, to, new_size, access | kind);
    if (error) return error;
    unsigned char *tmp = kept ? malloc((size_t)kept) : NULL;
    if (kept && !tmp) {
        paged_unmap(space, to, new_size);
        return -LINUX_ENOMEM;
    }
    if (kept) {
        guest_memory_read(&space->memory, old, tmp, (size_t)kept);
        guest_memory_write(&space->memory, to, tmp, (size_t)kept);
        free(tmp);
    }
    if (flags & MM_KEEP_OLD) return paged_zero(space, old, old_size);
    paged_unmap(space, old, old_size);
    return 0;
}

static int host_untouched(const MmSpace *view, uint64_t start, uint64_t size, unsigned char *map) {
    NommuSpace *space = view->context;
    const uint64_t low_bytes = space->config->low_bytes;
    const uint64_t band_size = UINT64_C(1) << space->config->high_band_shift;
    const unsigned chunk_shift = space->config->chunk_shift;
    uint64_t offset = 0;
    while (offset < size) {
        uint64_t guest = start + offset;
        uint64_t base = 0;
        GuestPaged *gp = band_for(space, guest, 0, &base);
        uint64_t span_end = (guest < low_bytes) ? low_bytes : ((guest & ~(band_size - 1)) + band_size);
        uint64_t step = span_end - guest;
        if (step > size - offset) step = size - offset;
        uint64_t pages = step >> GUEST_WINDOW_PAGE_SHIFT;
        uint64_t out_i = offset >> GUEST_WINDOW_PAGE_SHIFT;
        if (!gp) {
            memset(map + out_i, 1, (size_t)pages);
        } else {
            uint64_t rel = guest - base;
            uintptr_t zero = gp->host->zero;
            for (uint64_t i = 0; i < pages; ++i) {
                uint64_t a = rel + (i << GUEST_WINDOW_PAGE_SHIFT);
                uintptr_t slot = gp->slot[a >> chunk_shift];
                uint8_t fl = gp->pages[a >> GUEST_WINDOW_PAGE_SHIFT];
                map[out_i + i] = ((slot == 0 || slot == zero) && !(fl & (GUEST_WINDOW_PAGE_APART | GUEST_WINDOW_PAGE_LAZY))) ? 1 : 0;
            }
        }
        offset += step;
    }
    return 0;
}

static const MmHost nommu_mm_host = {
    .map = host_map,
    .unmap = host_unmap,
    .protect = host_protect,
    .advise = host_advise,
    .move = host_move,
    .share = host_share,
    .copy = host_copy,
    .untouched = host_untouched,
    .file_granule = NOMMU_PAGE,
    .reads_in_place = 1,
    .file_keep = nommu_file_keep,
    .file_drop = nommu_file_drop,
    .unwritten = nommu_file_unwritten,
};

static void clear_high_bands(NommuSpace *space) {
    for (size_t i = 0; i < space->high_band_count; ++i) {
        guest_paged_clear(&space->high_bands[i].paged);
        free(space->high_bands[i].tables);
    }
    free(space->high_bands);
    space->high_bands = NULL;
    space->high_band_count = 0;
    space->high_band_capacity = 0;
}

int nommu_space_init(NommuSpace *space, const NommuSpaceConfig *config, size_t page_size) {
    *space = (NommuSpace){0};
    size_t tbytes = guest_paged_table_bytes(config->chunk_shift, config->low_bytes);
    void *tables = config->alloc_tables ? config->alloc_tables(tbytes) : calloc(1, tbytes);
    if (!tables) return -LINUX_ENOMEM;
    space->config = config;
    space->tables = tables;
    guest_paged_init(&space->paged, config->chunks, config->chunk_shift, config->low_bytes, tables);
    space->paged.view.high_window = high_window_cb;
    space->paged.high_paged = high_paged_cb;
    space->memory = (GuestMemory){.page_size = page_size, .window = &space->paged.view, .paged = &space->paged};
    space->low = config->low_addr;
    space->high = config->low_bytes;
    return 0;
}

void nommu_space_enable_64bit(NommuSpace *space) {
    space->full_64bit = 1;
    space->high = UINT64_C(1) << 47;
}

int nommu_space_find_high_band(const NommuSpace *space, uint64_t guest, uint64_t *base,
                               const uintptr_t **load, const uintptr_t **store) {
    if (!space || !space->config || guest < space->config->low_bytes) return 0;
    uint64_t band_base = guest & ~(high_band_bytes(space) - 1);
    for (size_t i = 0; i < space->high_band_count; ++i) {
        if (space->high_bands[i].base == band_base) {
            if (base) *base = band_base;
            if (load) *load = space->high_bands[i].paged.view.load;
            if (store) *store = space->high_bands[i].paged.view.store;
            return 1;
        }
    }
    return 0;
}

int nommu_space_high_band_at(const NommuSpace *space, size_t index, uint64_t *base,
                             const uintptr_t **load, const uintptr_t **store) {
    if (!space || index >= space->high_band_count) return 0;
    if (base) *base = space->high_bands[index].base;
    if (load) *load = space->high_bands[index].paged.view.load;
    if (store) *store = space->high_bands[index].paged.view.store;
    return 1;
}

GuestPaged *nommu_space_high_paged_at(NommuSpace *space, size_t index, uint64_t *base) {
    if (!space || index >= space->high_band_count) return NULL;
    if (base) *base = space->high_bands[index].base;
    return &space->high_bands[index].paged;
}

MmSpace nommu_space_view(NommuSpace *space) {
    if (space->full_64bit) {
        return (MmSpace){
            .memory = &space->memory,
            .low = space->low,
            .high = space->high,
            .shared_high = MM_ARENA,
            .shared_low = MM_ARENA_END,
            .map_32bit_limit = UINT64_C(0x80000000),
            .use_window_arena = 0,
            .host = &nommu_mm_host,
            .context = space,
        };
    }
    return (MmSpace){
        .memory = &space->memory,
        .low = space->low,
        .high = space->high,
        .shared_low = space->high,
        .use_window_arena = 1,
        .host = &nommu_mm_host,
        .context = space,
    };
}

void nommu_space_reset(NommuSpace *space) {
    MmSpace view = nommu_space_view(space);
    mm_reset(&view);
    guest_paged_clear(&space->paged);
    clear_high_bands(space);
    space->brk_start = space->brk = 0;
}

static void free_window_tables(NommuSpace *space) {
    const NommuSpaceConfig *cfg = space->config;
    void *tables = space->tables;
    if (cfg && cfg->free_tables) {
        cfg->free_tables(tables, guest_paged_table_bytes(cfg->chunk_shift, cfg->low_bytes));
    } else {
        free(tables);
    }
    *space = (NommuSpace){0};
}

void nommu_space_discard_window(NommuSpace *space) {
    if (!space->paged.slot) return;
    guest_paged_clear(&space->paged);
    clear_high_bands(space);
    free_window_tables(space);
}

int nommu_space_cache_page(NommuSpace *space, uint64_t va, unsigned access, uintptr_t bytes) {
    if (!bytes || va >= space->high || ((va | bytes) & (NOMMU_PAGE - 1))) return -LINUX_EINVAL;
    return paged_map_bytes(space, va, NOMMU_PAGE, page_access(access), bytes);
}

void nommu_space_destroy(NommuSpace *space) {
    if (!space->paged.slot) return;
    nommu_space_reset(space);
    mm_regions_release(&space->memory);
    free_window_tables(space);
}

int64_t nommu_space_map_stack(NommuSpace *space, uint64_t size) {
    MmSpace view = nommu_space_view(space);
    const unsigned permissions = GUEST_READ | GUEST_WRITE;
    int64_t address = mm_place(&view, 0, size, permissions, 0);
    if (address < 0) return address;
    int error = mm_record_unmap(&space->memory, (uint64_t)address, size);
    if (error) return error;
    space->memory.stack = (GuestRegion){.start = {(uint64_t)address}, .size = size, .permissions = permissions};
    return address;
}

int64_t nommu_space_reserve(NommuSpace *space, uint64_t size) {
    MmSpace view = nommu_space_view(space);
    int64_t address = mm_place(&view, 0, size, GUEST_READ | GUEST_WRITE, 0);
    if (address >= 0 && guest_paged_own(&space->paged, (uint64_t)address, size) != size) {
        mm_unmap(&view, (uint64_t)address, size);
        return -LINUX_ENOMEM;
    }
    return address;
}
