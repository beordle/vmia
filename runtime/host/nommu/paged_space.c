#include "host/nommu/paged_space.h"
#include "abi/guest_abi.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/image.h"
#include "host/nommu/map_file.h"
#include "host/nommu/memory_object.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum { NOMMU_PAGE = 4096 };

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

// The window that holds `guest`, and where it starts: the low window, or a band (made where there is
// none and `create`; else NULL). *band is the band, NULL for the low window.
static GuestPaged *window_for(NommuSpace *space, uint64_t guest, int create, uint64_t *base,
                              GuestPagedBand **band) {
    *band = NULL;
    if (guest < space->config->low_bytes) {
        *base = 0;
        return &space->paged;
    }
    GuestPagedBand *found = create ? guest_paged_bands_make(&space->bands, guest)
                                   : guest_paged_bands_find(&space->bands, guest);
    if (!found) return NULL;
    *base = guest_paged_band_base(&space->bands, found);
    *band = found;
    return &found->paged;
}

static GuestPaged *band_for(NommuSpace *space, uint64_t guest, int create, uint64_t *base) {
    GuestPagedBand *band;
    return window_for(space, guest, create, base, &band);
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

// A band nothing is mapped in any more goes (core/mm/guest_paged_bands.h).
static void settle(NommuSpace *space, GuestPagedBand *band) {
    if (band) guest_paged_bands_settle(&space->bands, band);
}

static int paged_map(NommuSpace *space, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPagedBand *band;
        GuestPaged *window = window_for(space, at, 1, &base, &band);
        if (!window) return -LINUX_ENOMEM;
        int error = guest_paged_map(window, at - base, piece, access);
        if (error) {
            settle(space, band);
            return error;
        }
        done += piece;
    }
    return 0;
}

static int paged_map_bytes(NommuSpace *space, uint64_t start, uint64_t size, unsigned access, uintptr_t bytes) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPagedBand *band;
        GuestPaged *window = window_for(space, at, 1, &base, &band);
        if (!window) return -LINUX_ENOMEM;
        int error = guest_paged_map_bytes(window, at - base, piece, access, bytes + (uintptr_t)done);
        if (error) {
            settle(space, band);
            return error;
        }
        done += piece;
    }
    return 0;
}

static void paged_unmap(NommuSpace *space, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPagedBand *band;
        GuestPaged *window = window_for(space, at, 0, &base, &band);
        if (window) guest_paged_unmap(window, at - base, piece);
        settle(space, band);
        done += piece;
    }
}

// An inaccessible reservation: private anonymous memory that allows nothing. Its pages are left
// unmapped in the tables (a band of the address space is made only once something in it is mapped
// accessible or holds bytes), so that a reservation of a terabyte (V8's sandbox) costs nothing. A
// page of a mapping (core's regions) that the tables do not have mapped is such a page: zeroes,
// inaccessible. What was mapped there before goes, as with any new mapping.
static int map_anonymous(NommuSpace *space, uint64_t start, uint64_t size, unsigned bits) {
    if (bits) return paged_map(space, start, size, bits);
    paged_unmap(space, start, size);
    return 0;
}

// The pages of [start, start + size) (part of mappings) left out of the tables (map_anonymous) are
// mapped there with `bits`, as the mapping's pages the tables have. 0 or -ENOMEM, with nothing
// changed in the piece that failed.
static int paged_bring_in(NommuSpace *space, uint64_t start, uint64_t size, unsigned bits) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        GuestPagedBand *band;
        GuestPaged *window = window_for(space, at, 1, &base, &band);
        if (!window) return -LINUX_ENOMEM;
        int error = guest_paged_map_unmapped(window, at - base, piece, bits);
        if (error) {
            settle(space, band);
            return error;
        }
        done += piece;
    }
    return 0;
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

// Whether a page of [start, start + size) of `window` is mapped.
static int any_mapped(const GuestPaged *window, uint64_t start, uint64_t size) {
    for (uint64_t page = start / NOMMU_PAGE; page < (start + size) / NOMMU_PAGE; ++page)
        if (window->pages[page]) return 1;
    return 0;
}

// The child's [start, start + size), just mapped as the parent's region is (MmHost.copy), holds what
// the parent's does. Where the parent has nothing in its tables (an inaccessible reservation it never
// made accessible) the child has nothing either; where it has pages the child left out, the child
// maps them too, inaccessible as its mapping is, for their bytes.
static int paged_fork(NommuSpace *child, NommuSpace *parent, uint64_t start, uint64_t size) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(parent, at, size - done), cb = 0, pb = 0;
        GuestPaged *pband = band_for(parent, at, 0, &pb);
        if (!pband || !any_mapped(pband, at - pb, piece)) {
            done += piece;
            continue;
        }
        GuestPagedBand *band;
        GuestPaged *cband = window_for(child, at, 1, &cb, &band);
        if (!cband) return -LINUX_ENOMEM;
        int error = 0;
        for (uint64_t page = (at - pb) / NOMMU_PAGE; !error && page < (at - pb + piece) / NOMMU_PAGE;) {
            uint64_t run = page;
            while (run < (at - pb + piece) / NOMMU_PAGE && pband->pages[run] && !cband->pages[run]) ++run;
            if (run > page)
                error = guest_paged_map(cband, page * NOMMU_PAGE, (run - page) * NOMMU_PAGE, 0);
            page = run > page ? run : page + 1;
        }
        if (!error) error = guest_paged_fork(cband, pband, at - cb, piece);
        if (error) {
            settle(child, band);
            return error;
        }
        done += piece;
    }
    return 0;
}

static int paged_share(NommuSpace *child, NommuSpace *parent, uint64_t start, uint64_t size, unsigned access) {
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(parent, at, size - done), cb = 0, pb = 0;
        GuestPaged *pband = band_for(parent, at, 0, &pb);
        GuestPagedBand *band;
        GuestPaged *cband = window_for(child, at, 1, &cb, &band);
        if (!pband) {
            settle(child, band);
            return -LINUX_EFAULT;
        }
        if (!cband) return -LINUX_ENOMEM;
        int error = guest_paged_share(cband, pband, at - cb, piece, access);
        if (error) {
            settle(child, band);
            return error;
        }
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
    int error = !source && !kind && !access ? map_anonymous(space, start, size, 0)
                                            : paged_map(space, start, size, page_access(access) | kind);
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

// What a reservation left out of the tables (map_anonymous) has: they get it once it allows
// anything. Taking access away leaves it out.
static int host_protect(const MmSpace *view, uint64_t start, uint64_t size, unsigned access) {
    NommuSpace *space = space_of(view);
    if (access) {
        int error = paged_bring_in(space, start, size, 0);
        if (error) return error;
    }
    if (access & GUEST_WRITE) changed(view, start, size);
    paged_protect(space, start, size, page_access(access));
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

// Whether the bytes of [start, start + size) of `window`, within one chunk, are the chunk of zeroes:
// nothing to copy (memory never written; not a page apart, or one whose bytes are still to come in,
// GUEST_WINDOW_PAGE_LAZY, which a read brings in).
static int zero_piece(const GuestPaged *window, uint64_t start, uint64_t size) {
    if (window->slot[start >> window->view.shift] != window->host->zero) return 0;
    for (uint64_t page = start / NOMMU_PAGE; page < (start + size) / NOMMU_PAGE; ++page)
        if (window->pages[page] & (GUEST_WINDOW_PAGE_APART | GUEST_WINDOW_PAGE_LAZY)) return 0;
    return 1;
}

// The bytes of the pages of [old, old + size) that the tables have go to the same places of
// [to, to + size), which does not overlap it, a chunk at a time (never more than that on the host's
// heap: a move may be of terabytes), skipping what reads as zeroes. With `bring`, the destination is
// part of a reservation (map_anonymous) and its pages are mapped first, inaccessible, only where the
// old ones are in the tables, so that what was left out stays out. 0, or -ENOMEM with the
// destination's pages that `bring` mapped still mapped (the caller unmaps the destination).
static int move_bytes(NommuSpace *space, uint64_t old, uint64_t to, uint64_t size, int bring) {
    uint64_t chunk = UINT64_C(1) << space->config->chunk_shift;
    unsigned char *buffer = NULL;
    int error = 0;
    for (uint64_t done = 0; !error && done < size;) {
        uint64_t at = old + done, piece = band_piece(space, at, size - done), base = 0;
        const GuestPaged *window = band_for(space, at, 0, &base);
        if (!window) {
            done += piece;
            continue;
        }
        uint64_t first = (at - base) / NOMMU_PAGE, end = first + piece / NOMMU_PAGE;
        for (uint64_t page = first; !error && page < end;) {
            if (!window->pages[page]) {
                ++page;
                continue;
            }
            uint64_t run = page;
            while (run < end && window->pages[run]) ++run;
            uint64_t from = base + page * NOMMU_PAGE, length = (run - page) * NOMMU_PAGE;
            uint64_t into = to + (from - old);
            if (bring) error = paged_map(space, into, length, 0);
            for (uint64_t moved = 0; !error && moved < length;) {
                uint64_t part = chunk - ((from + moved) & (chunk - 1));
                if (part > length - moved) part = length - moved;
                if (!zero_piece(window, from + moved - base, part)) {
                    if (!buffer && !(buffer = malloc((size_t)chunk))) {
                        error = -LINUX_ENOMEM;
                        break;
                    }
                    guest_memory_read(&space->memory, from + moved, buffer, (size_t)part);
                    guest_memory_write(&space->memory, into + moved, buffer, (size_t)part);
                }
                moved += part;
            }
            page = run;
        }
        done += piece;
    }
    free(buffer);
    return error;
}

static int host_move(const MmSpace *view, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                     unsigned flags) {
    NommuSpace *space = space_of(view);
    uint64_t obase = 0;
    uint64_t kept = old_size < new_size ? old_size : new_size;
    GuestPaged *oband = band_for(space, old, 0, &obase);
    if (!oband || !(oband->pages[(old - obase) / NOMMU_PAGE] & (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE |
                                                              GUEST_PAGED_SHARED))) {
        // Private memory that allows nothing: a reservation, which the tables may have left out
        // (map_anonymous), all of it or but the pages that hold bytes. Those pages move; the rest
        // stays out of the tables, at the new place too, however large the reservation.
        changed(view, old, old_size);
        changed(view, to, new_size);
        if (to == old) return 0; // grown in place: the new part is left out too
        map_anonymous(space, to, new_size, 0);
        int error = move_bytes(space, old, to, kept, 1);
        if (error) {
            paged_unmap(space, to, new_size);
            return error;
        }
        if (flags & MM_KEEP_OLD) return paged_zero(space, old, old_size);
        paged_unmap(space, old, old_size);
        return 0;
    }
    uint8_t first = oband->pages[(old - obase) / NOMMU_PAGE];
    unsigned access = first & (GUEST_WINDOW_PAGE_READ | GUEST_WINDOW_PAGE_WRITE);
    unsigned kind = first & GUEST_PAGED_SHARED;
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
        paged_unmap(space, old, old_size);
        return 0;
    }
    int error = paged_map(space, to, new_size, access | kind);
    if (!error) error = move_bytes(space, old, to, kept, 0);
    if (error) {
        paged_unmap(space, to, new_size);
        return error;
    }
    if (flags & MM_KEEP_OLD) return paged_zero(space, old, old_size);
    paged_unmap(space, old, old_size);
    return 0;
}

static int host_untouched(const MmSpace *view, uint64_t start, uint64_t size, unsigned char *map) {
    NommuSpace *space = space_of(view);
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

// MmHost.held: the first run of pages of [start, start + size) in the tables (an inaccessible
// reservation's pages are not, map_anonymous, but for those used before it went PROT_NONE). A piece
// with no band is skipped whole: a terabyte reservation of which a page was used costs a lookup per
// band of it.
static int host_held(const MmSpace *view, uint64_t start, uint64_t size, uint64_t *first, uint64_t *length) {
    NommuSpace *space = space_of(view);
    uint64_t begun = 0, run = 0;
    for (uint64_t done = 0; done < size;) {
        uint64_t at = start + done, piece = band_piece(space, at, size - done), base = 0;
        const GuestPaged *window = band_for(space, at, 0, &base);
        for (uint64_t page = 0; window && page < piece; page += NOMMU_PAGE) {
            if (window->pages[(at - base + page) / NOMMU_PAGE]) {
                if (!run) begun = at + page;
                run += NOMMU_PAGE;
            } else if (run) {
                break;
            }
        }
        if (run && (!window || run < at + piece - begun)) break; // the run ended in this piece
        done += piece;
    }
    *first = run ? begun : start;
    *length = run;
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
    .held = host_held,
    .file_granule = NOMMU_PAGE,
    .reads_in_place = 1,
    .file_keep = nommu_file_keep,
    .file_drop = nommu_file_drop,
    .unwritten = nommu_file_unwritten,
};

static void clear_high_bands(NommuSpace *space) { guest_paged_bands_clear(&space->bands); }

int nommu_space_init(NommuSpace *space, const NommuSpaceConfig *config, size_t page_size) {
    *space = (NommuSpace){0};
    size_t tbytes = guest_paged_table_bytes(config->chunk_shift, config->low_bytes);
    void *tables = config->alloc_tables ? config->alloc_tables(tbytes) : calloc(1, tbytes);
    if (!tables) return -LINUX_ENOMEM;
    space->config = config;
    space->tables = tables;
    guest_paged_init(&space->paged, config->chunks, config->chunk_shift, config->low_bytes, tables);
    guest_paged_bands_init(&space->bands, config->chunks, config->chunk_shift, config->high_band_shift);
    space->paged.view.high_window = high_window_cb;
    space->paged.high_paged = high_paged_cb;
    space->memory = (GuestMemory){.page_size = page_size, .window = &space->paged.view, .paged = &space->paged};
    space->low = config->low_addr;
    space->high = config->low_bytes;
    return 0;
}

void nommu_space_enable_64bit(NommuSpace *space) {
    space->full_64bit = 1;
    if (!space->compat32) space->high = UINT64_C(1) << 47;
}

enum { COMPAT32_STACK_GAP = 128u << 20 }; // the stack's, above what the kernel places, as Linux's mmap_base

void nommu_space_set_compat32(NommuSpace *space, GuestMachine compat32) {
    space->compat32 = compat32;
    uint64_t wide = space->full_64bit ? UINT64_C(1) << 47 : space->config->low_bytes;
    space->high = compat32 == GUEST_AARCH32 && wide > GUEST_AARCH32_TASK_SIZE ? GUEST_AARCH32_TASK_SIZE : wide;
}

int nommu_space_find_high_band(const NommuSpace *space, uint64_t guest, uint64_t *base,
                               const uintptr_t **load, const uintptr_t **store) {
    if (!space || !space->config || guest < space->config->low_bytes) return 0;
    const GuestPagedBand *band = guest_paged_bands_find(&space->bands, guest);
    if (!band) return 0;
    if (base) *base = guest_paged_band_base(&space->bands, band);
    if (load) *load = band->paged.view.load;
    if (store) *store = band->paged.view.store;
    return 1;
}

size_t nommu_space_high_band_count(const NommuSpace *space) { return space ? guest_paged_bands_count(&space->bands) : 0; }

int nommu_space_high_band_at(const NommuSpace *space, size_t index, uint64_t *base,
                             const uintptr_t **load, const uintptr_t **store) {
    const GuestPagedBand *band = space ? guest_paged_bands_at(&space->bands, index) : NULL;
    if (!band) return 0;
    if (base) *base = guest_paged_band_base(&space->bands, band);
    if (load) *load = band->paged.view.load;
    if (store) *store = band->paged.view.store;
    return 1;
}

GuestPaged *nommu_space_high_paged_at(NommuSpace *space, size_t index, uint64_t *base) {
    GuestPagedBand *band = space ? guest_paged_bands_at(&space->bands, index) : NULL;
    if (!band) return NULL;
    if (base) *base = guest_paged_band_base(&space->bands, band);
    return &band->paged;
}

MmSpace nommu_space_view(NommuSpace *space) {
    if (space->full_64bit && !space->compat32) {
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
        .arena_end = space->compat32 ? space->high - COMPAT32_STACK_GAP : 0,
        .host = &nommu_mm_host,
        .context = space,
    };
}

void nommu_space_reset(NommuSpace *space) {
    MmSpace view = kernel_image_space(nommu_space_view(space), space->compat32);
    mm_reset(&view);
    guest_paged_clear(&space->paged);
    clear_high_bands(space);
    space->brk_start = space->brk = 0;
}

static void free_window_tables(NommuSpace *space) {
    const NommuSpaceConfig *cfg = space->config;
    void *tables = space->tables;
    guest_paged_destroy(&space->paged);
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
    const int top = space->compat32 && size <= COMPAT32_STACK_GAP;
    int64_t address = mm_place(&view, top ? view.high - size : 0, size, permissions, top);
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
