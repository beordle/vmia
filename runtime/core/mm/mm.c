#include "core/mm/mm.h"
#include "core/mm/placement.h"
#include "core/instance/record_mm.h"
#include "core/mm/region_index.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/instance/object.h"

#include <stdlib.h>
#include <string.h>

// Linux's values, the same on x86-64 and aarch64 except MAP_32BIT, which only x86-64 has.
enum {
    PROT_MASK = 7,
    MAP_SHARED = 0x01, MAP_PRIVATE = 0x02, MAP_SHARED_VALIDATE = 0x03, MAP_TYPE = 0x0f,
    MAP_FIXED = 0x10, MAP_32BIT = 0x40, MAP_LOCKED = 0x2000,
    MADV_DONTNEED = 4, MADV_FREE = 8, MADV_REMOVE = 9, MADV_DONTFORK = 10, MADV_DOFORK = 11,
    MADV_WIPEONFORK = 18, MADV_KEEPONFORK = 19, MADV_DONTNEED_LOCKED = 24, MADV_COLLAPSE = 25,
};

int mm_find_region(const GuestMemory *memory, uint64_t addr, size_t *out_index) {
    if (region_indexed(memory)) {
        size_t probes = 0, i;
        const GuestRegion *r = region_bound(memory, addr, &i, &probes);
        int found = r && r->start.value <= addr;
        if (found && out_index) *out_index = i;
        mm_measure(MM_LOOKUP, memory->region_count, probes, !found);
        return found;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = *guest_region_at(memory, i);
        if (addr >= r.start.value && addr - r.start.value < r.size) {
            if (out_index) *out_index = i;
            mm_measure(MM_LOOKUP, memory->region_count, i + 1, 0);
            return 1;
        }
    }
    mm_measure(MM_LOOKUP, memory->region_count, memory->region_count, 1);
    return 0;
}

const GuestRegion *mm_region_from(const GuestMemory *memory, uint64_t addr) {
    if (!memory) return NULL;
    return region_indexed(memory) ? region_bound(memory, addr, NULL, NULL) : guest_region_next(memory, NULL);
}

int mm_region_at_or_after(const GuestMemory *memory, uint64_t addr, GuestRegion *out) {
    if (!memory) return 0;
    int found = 0;
    GuestRegion best = {0};
    if (region_indexed(memory)) {
        const GuestRegion *r = region_bound(memory, addr, NULL, NULL);
        while (r && !r->size) r = guest_region_next(memory, r);
        if (r) {
            best = *r;
            found = 1;
        }
    } else {
        for (size_t i = 0; i < memory->region_count; ++i) {
            const GuestRegion *r = guest_region_at(memory, i);
            if (!r->size || r->start.value + r->size <= addr) continue;
            if (found && r->start.value >= best.start.value) continue;
            best = *r;
            found = 1;
        }
    }
    if (memory->stack.size && memory->stack.start.value + memory->stack.size > addr &&
        (!found || memory->stack.start.value < best.start.value)) {
        best = memory->stack;
        best.permissions = GUEST_READ | GUEST_WRITE;
        best.offset = 0;
        found = 1;
    }
    if (!found) return 0;
    if (out) *out = best;
    return 1;
}

int mm_range_free(const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!size || size > UINT64_MAX - start) return 0;
    uint64_t end = start + size;
    if (memory->stack.size) {
        uint64_t sl = memory->stack.start.value;
        uint64_t sh = sl + memory->stack.size;
        if (sl < end && sh > start) return 0;
    }
    if (region_indexed(memory)) {
        const GuestRegion *r = region_bound(memory, start, NULL, NULL);
        return !r || r->start.value >= end;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        const GuestRegion *r = guest_region_at(memory, i);
        uint64_t rl = r->start.value;
        uint64_t rh = rl + r->size;
        if (rl < end && rh > start) return 0;
    }
    return 1;
}

unsigned mm_linux_prot_from_perms(unsigned perms) {
    return ((perms & GUEST_READ) ? 1u : 0u) |
           ((perms & GUEST_WRITE) ? 2u : 0u) |
           ((perms & GUEST_EXEC) ? 4u : 0u);
}

// The checks of mremap(2) that need no region list, in Linux's order. `allowed` are the flags the
// caller implements. On success the page-rounded sizes are in *old_size and *new_size.
static int remap_arguments(uint64_t page_size, uint64_t old, uint64_t old_length, uint64_t new_length,
                           uint64_t flags, uint64_t target, uint64_t allowed, uint64_t *old_size,
                           uint64_t *new_size) {
    uint64_t mask = page_size - 1;
    if (flags & ~allowed) return -LINUX_EINVAL;
    if ((flags & (LINUX_MREMAP_FIXED | LINUX_MREMAP_DONTUNMAP)) && !(flags & LINUX_MREMAP_MAYMOVE))
        return -LINUX_EINVAL;
    if ((flags & LINUX_MREMAP_DONTUNMAP) && old_length != new_length) return -LINUX_EINVAL;
    if (old & mask) return -LINUX_EINVAL;
    // A zero old length duplicates a shared mapping on Linux; no host here can, and Linux
    // refuses it for private ones.
    if (!old_length || !new_length) return -LINUX_EINVAL;
    if (old_length > UINT64_MAX - mask || new_length > UINT64_MAX - mask) return -LINUX_EINVAL;
    *old_size = (old_length + mask) & ~mask;
    *new_size = (new_length + mask) & ~mask;
    if (*old_size > UINT64_MAX - old) return -LINUX_EFAULT;
    if (flags & LINUX_MREMAP_FIXED) {
        if ((target & mask) || !target || *new_size > UINT64_MAX - target) return -LINUX_EINVAL;
        // Linux rejects overlapping source and MREMAP_FIXED destination ranges.
        if (target < old + *old_size && target + *new_size > old) return -LINUX_EINVAL;
    }
    return 0;
}

int mm_validate_mremap(const GuestMemory *memory,
                       uint64_t old_addr, uint64_t old_size, uint64_t new_size,
                       uint64_t flags, uint64_t new_addr,
                       uint64_t *aligned_old, uint64_t *aligned_new,
                       unsigned *out_perms) {
    uint64_t a_old, a_new;
    int error = remap_arguments(memory->page_size, old_addr, old_size, new_size, flags, new_addr,
                                LINUX_MREMAP_MAYMOVE | LINUX_MREMAP_FIXED, &a_old, &a_new);
    if (error) return error;

    GuestMemory without_stack = *memory;
    without_stack.stack.size = 0;
    if (guest_memory_prefix(&without_stack, (GuestAddress){old_addr}, (size_t)a_old, GUEST_ANONYMOUS) != a_old)
        return -LINUX_EFAULT;

    size_t idx = 0;
    if (!mm_find_region(memory, old_addr, &idx)) return -LINUX_EFAULT;
    if (aligned_old) *aligned_old = a_old;
    if (aligned_new) *aligned_new = a_new;
    if (out_perms) *out_perms = guest_region_at(memory, idx)->permissions;
    return 0;
}

void mm_copy_readable(const GuestMemory *memory, void *dst_host, uint64_t src_guest, uint64_t bytes) {
    unsigned char *dst = (unsigned char *)dst_host;
    uint64_t end = src_guest + bytes;
    for (const GuestRegion *p = guest_region_next(memory, NULL); p; p = guest_region_next(memory, p)) {
        GuestRegion r = *p;
        if (!(r.permissions & GUEST_READ)) continue;
        uint64_t rl = r.start.value, rh = rl + r.size;
        if (rl >= end || rh <= src_guest) continue;
        uint64_t from = rl > src_guest ? rl : src_guest;
        uint64_t to = rh < end ? rh : end;
        guest_memory_read(memory, from, dst + (from - src_guest), (size_t)(to - from));
    }
}

enum { RECORD_MAP, RECORD_UNMAP, RECORD_FLAGS, RECORD_FILE };

static int by_start(const void *left, const void *right) {
    uint64_t a = ((const GuestRegion *)left)->start.value, b = ((const GuestRegion *)right)->start.value;
    return a < b ? -1 : a > b;
}

GuestMapping mm_file_mapping(GuestFileDescription *file, uint64_t offset) {
    const GuestFdResource *resource = guest_file_resource(file);
    KernelStat st = {0};
    if (!resource || !resource->ops || !resource->ops->stat || resource->ops->stat(resource->metadata, &st))
        return (GuestMapping){0};
    // Device mappings may install an unrelated backing object. Never prolong
    // the lifetime of a driver endpoint just to describe that view.
    int regular = (st.mode & 0170000) == 0100000;
    return (GuestMapping){.file = regular ? file : NULL, .offset = offset, .dev = st.dev, .ino = st.ino,
                          .end = regular ? guest_file_end : NULL, .mapped_size = st.size > 0 ? (uint64_t)st.size : 0};
}

int64_t mm_map_backing(void *context, const uint64_t args[6], const MmSource *source) {
    const MmFileMap *call = context;
    if (!source) return call->map(call->context, args, NULL);
    MmSource view = *source;
    view.mapping = call->mapping;
    return call->map(call->context, args, &view);
}

static GuestMapping advanced(GuestMapping mapping, uint64_t bytes) {
    if (mapping.file || mapping.ino) mapping.offset += bytes;
    return mapping;
}

static int consecutive(GuestMapping a, uint64_t size, GuestMapping b) {
    return a.file == b.file && a.dev == b.dev && a.ino == b.ino &&
           advanced(a, size).offset == b.offset;
}

// Sorts `regions` by address and joins each region to the one before it when they touch and have
// the same permissions. Returns how many remain.
static size_t coalesce(GuestRegion *regions, size_t count, unsigned *indexed) {
    // Splits preserve address order. A map appends one replacement, usually the
    // only out-of-order item. Loader-provided lists can still require a full sort.
    for (size_t i = 1; i < count; ++i) {
        if (regions[i - 1].start.value <= regions[i].start.value) continue;
        if (i + 1 == count) {
            GuestRegion last = regions[i];
            size_t at = i;
            while (at && regions[at - 1].start.value > last.start.value) --at;
            memmove(regions + at + 1, regions + at, (i - at) * sizeof(*regions));
            regions[at] = last;
        } else {
            qsort(regions, count, sizeof(*regions), by_start);
        }
        break;
    }
    size_t used = 0;
    *indexed = 1;
    for (size_t i = 0; i < count; ++i) {
        GuestRegion *last = used ? &regions[used - 1] : NULL;
        if (!regions[i].size || regions[i].size > UINT64_MAX - regions[i].start.value ||
            (last && last->start.value + last->size > regions[i].start.value)) *indexed = 0;
        if (last && last->start.value + last->size == regions[i].start.value &&
            last->permissions == regions[i].permissions && kernel_object_same(last->object, regions[i].object) &&
            (!kernel_object_valid(last->object) || last->offset + last->size == regions[i].offset) &&
            consecutive(last->mapping, last->size, regions[i].mapping) &&
            last->file == regions[i].file && (!last->file || last->file_offset + last->size == regions[i].file_offset))
            last->size += regions[i].size;
        else
            regions[used++] = regions[i];
    }
    return used;
}

// The part [at, at + size) of region `r`, with `permissions`: a piece of a mapping of an object keeps
// its place in the object, and one of a file its place in the file.
static GuestRegion piece(GuestRegion r, uint64_t at, uint64_t size, unsigned permissions) {
    return (GuestRegion){.start = {at}, .size = size, .permissions = permissions, .object = r.object,
                         .offset = kernel_object_valid(r.object) ? r.offset + (at - r.start.value) : 0,
                         .mapping = advanced(r.mapping, at - r.start.value),
                         .file = r.file, .file_offset = r.file ? r.file_offset + (at - r.start.value) : 0};
}

// ---- The files of private file mappings (MmFile) ----------------------------------------------------

static void file_hold(MmFile *file) {
    if (file) __atomic_add_fetch(&file->refs, 1, __ATOMIC_RELAXED);
}

static void file_put(MmFile *file) {
    if (!file || __atomic_sub_fetch(&file->refs, 1, __ATOMIC_ACQ_REL)) return;
    file->drop(file->handle);
    free(file);
}

static void region_hold(const GuestRegion *r) {
    file_hold(r->file);
    if (r->mapping.file) guest_file_retain(r->mapping.file);
}

static void region_put(const GuestRegion *r) {
    file_put(r->file);
    if (r->mapping.file) guest_file_release(r->mapping.file);
}

void mm_regions_release(GuestMemory *memory) {
    for (const GuestRegion *r = guest_region_next(memory, NULL); r; r = guest_region_next(memory, r))
        region_put(r);
    guest_regions_dispose(memory);
}

// The file of a private mapping of `source` with `permissions`, held once for the caller: the one a
// region of the memory names already when it is the same file, else a new one; NULL where the host
// keeps none (MmHost.file_keep), for shared and anonymous mappings, and when the host cannot.
static MmFile *keep_file(const MmSpace *space, const MmSource *source, unsigned permissions) {
    const MmHost *host = space->host;
    if ((permissions & (GUEST_SHARED | GUEST_ANONYMOUS)) || !source || source->host_file < 0 || !host->file_keep ||
        !host->file_drop || !host->unwritten)
        return NULL;
    int64_t handle;
    uint64_t identity[2] = {0, 0};
    if (host->file_keep(source->host_file, &handle, identity)) return NULL;
    const GuestMemory *memory = space->memory;
    if (identity[0] || identity[1]) {
        MmFile *existing = mm_find_file(memory, identity, host->file_drop);
        if (existing) {
            host->file_drop(handle);
            file_hold(existing);
            return existing;
        }
    }
    MmFile *file = malloc(sizeof(*file));
    if (!file) {
        host->file_drop(handle);
        return NULL;
    }
    *file = (MmFile){.refs = 1, .handle = handle, .identity = {identity[0], identity[1]}, .drop = host->file_drop};
    return file;
}

// Replaces the affected run with [start, end) changed by `mode`: mapped with permissions `bits`,
// unmapped, or with the bits in `mask` of each region there replaced by those of `bits`
// (RECORD_FLAGS), or given a guest file identity (RECORD_FILE) without changing
// the backing. A disjoint list gains at most two entries. Overlapping loader
// regions can each straddle both boundaries. An object that no region names any more is let go of
// (core/instance/object.h), and a file that none names (MmFile).
static int record_change(GuestMemory *memory, uint64_t start, uint64_t size, int mode, unsigned bits, unsigned mask,
                         KernelObjectId object, uint64_t offset, MmFile *file, uint64_t file_offset,
                         GuestMapping mapping, int (*replace)(void *), void *context) {
    if (!size || size > UINT64_MAX - start) return -LINUX_EINVAL;
    uint64_t end = start + size;
    size_t count = memory->region_count;
    if (count > SIZE_MAX / sizeof(GuestRegion) - 3) return -LINUX_ENOMEM;
    size_t first = 0, after = count, capacity = count + 3;
    int tree = memory->region_root != NULL;
    if (tree && !(memory->regions_indexed & REGION_RECOALESCE)) {
        first = region_lower_bound(memory, start, NULL);
        after = region_lower_bound(memory, end, NULL);
        // Only touching neighbours can coalesce with a replacement.
        if (mode != RECORD_UNMAP && first) {
            const GuestRegion *prev = guest_region_at(memory, first - 1);
            if (prev->start.value + prev->size == start &&
                (mode != RECORD_MAP || prev->permissions == bits)) --first;
        }
        if (after < count) {
            const GuestRegion *next = guest_region_at(memory, after);
            if (next->start.value < end || (next->start.value == end && mode != RECORD_UNMAP &&
                                            (mode != RECORD_MAP || next->permissions == bits))) ++after;
        }
        capacity = after - first + 3;
    } else if (!region_ordered(memory)) {
        // Several loader regions may split at the very same address.
        capacity = count + 1;
        for (size_t i = 0; i < count; ++i) {
            const GuestRegion *r = guest_region_at(memory, i);
            uint64_t low = r->start.value, high = low + r->size;
            capacity += (low < start && start < high) + (low < end && end < high);
        }
        if (capacity > SIZE_MAX / sizeof(GuestRegion)) return -LINUX_ENOMEM;
    }
    GuestRegion local[8];
    GuestRegion *updated = tree && capacity <= 8 ? local : malloc(capacity * sizeof(*updated));
    if (!updated) return -LINUX_ENOMEM;
    GuestRegion *old = memory->regions;
    MmGapNode *cursor = tree ? gap_at(memory->region_root, first) : NULL;
    size_t used = 0;
    int shared = mode == RECORD_MAP && (bits & GUEST_SHARED);
    for (size_t i = first; i < after; ++i) {
        GuestRegion r = tree ? cursor->region : old[i];
        if (tree) cursor = cursor->next;
        uint64_t low = r.start.value, high = low + r.size;
        if (low >= end || high <= start) {
            updated[used++] = r;
            continue;
        }
        if (r.permissions & GUEST_SHARED) shared = 1;
        uint64_t from = low > start ? low : start, to = high < end ? high : end;
        if (low < from) updated[used++] = piece(r, low, from - low, r.permissions);
        if (mode == RECORD_FLAGS || mode == RECORD_FILE) {
            GuestRegion middle = piece(r, from, to - from, (r.permissions & ~mask) | (bits & mask));
            if (mode == RECORD_FILE) middle.mapping = advanced(mapping, from - start);
            updated[used++] = middle;
        }
        if (high > to) updated[used++] = piece(r, to, high - to, r.permissions);
    }
    if (mode == RECORD_MAP)
        updated[used++] = (GuestRegion){.start = {start}, .size = size, .permissions = bits, .object = object,
                                        .offset = kernel_object_valid(object) ? offset : 0, .file = file,
                                        .file_offset = file ? file_offset : 0, .mapping = mapping};

    // Stage only the changed run. No required allocation after replace,
    // and no modification of the live tree until the host has committed.
    size_t written = used;
    unsigned ordered;
    used = coalesce(updated, used, &ordered);
    MmGapNode *staged = NULL;
    if (memory->regions_index_disabled) ordered = 0;
    if (tree || (ordered && used >= REGION_INDEX_MIN)) staged = mm_stage_regions(updated, used);
    int error = tree && used && !staged ? -LINUX_ENOMEM : 0;
    int listing = !error && mode == RECORD_MAP && memory->objects && kernel_object_valid(object);
    int reserved = listing ? kernel_mapping_reserve(memory, object) : 0;
    if (reserved < 0) error = reserved;
    if (!error && replace) error = replace(context);
    if (error) {
        if (reserved > 0) kernel_mapping_finish(memory, object, bits, reserved, 0);
        mm_free_regions(staged);
        if (updated != local) free(updated);
        return error;
    }
    for (size_t i = 0; i < used; ++i) region_hold(&updated[i]);
    MmGapNode *removed = NULL;
    if (tree || staged) {
        MmInterval dirty = shared || (mask & GUEST_SHARED) ? mm_granule_interval(start, end) : (MmInterval){0};
        removed = mm_splice_regions(memory, first, tree ? after : 0, staged, used, dirty);
        written += used;
        if (updated != local) free(updated);
    } else {
        memory->regions = updated;
        memory->region_count = used;
        memory->regions_indexed = ordered;
    }
    mm_measure(MM_REGION_EDIT, count, written * sizeof(GuestRegion), 0);
    if (listing) kernel_mapping_finish(memory, object, bits, reserved, 1);
    // Removed nodes still own their old references. Object accounting
    // must see the complete new layout before dropping the final hold.
    cursor = removed;
    for (size_t i = first; i < after; ++i) {
        const GuestRegion *r = tree ? &cursor->region : old + i;
        region_put(r);
        if ((mode == RECORD_MAP || mode == RECORD_UNMAP) && memory->objects &&
            r->start.value < end && r->start.value + r->size > start)
            kernel_objects_unlisted(memory, r->object);
        if (tree) cursor = cursor->next;
    }
    mm_free_regions(removed);
    free(old);
    return 0;
}

static int record(GuestMemory *memory, uint64_t start, uint64_t size, int mode, unsigned bits, unsigned mask,
                  KernelObjectId object, uint64_t offset, MmFile *file, uint64_t file_offset, GuestMapping mapping) {
    return record_change(memory, start, size, mode, bits, mask, object, offset, file, file_offset, mapping, NULL, NULL);
}

int mm_replace_private(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                       int (*replace)(void *), void *context) {
    return record_change(memory, start, size, RECORD_MAP, permissions, 0,
                         (KernelObjectId){0}, 0, NULL, 0, (GuestMapping){0}, replace, context);
}

int mm_replace_shared_object(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                             KernelObjectId object, int (*replace)(void *), void *context) {
    return record_change(memory, start, size, RECORD_MAP, permissions | GUEST_SHARED, 0,
                         object, 0, NULL, 0, (GuestMapping){0}, replace, context);
}

static const KernelObjectId no_object;

int mm_record_map(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions) {
    return record(memory, start, size, RECORD_MAP, permissions, 0, no_object, 0, NULL, 0, (GuestMapping){0});
}

int mm_record_map_object(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                         KernelObjectId object, uint64_t offset) {
    return record(memory, start, size, RECORD_MAP, permissions, 0, object, offset, NULL, 0, (GuestMapping){0});
}

// GUEST_FILE_PAGES for a private mapping the host maps of `source`'s host_file itself, where its move
// goes on in the file (MmHost.move_grows_files); else 0.
static unsigned file_pages(const MmSpace *space, const MmSource *source, unsigned permissions) {
    const MmHost *host = space->host;
    return source && source->host_file >= 0 && !source->contents && !(permissions & (GUEST_SHARED | GUEST_ANONYMOUS)) &&
                   host->move && host->move_grows_files
               ? GUEST_FILE_PAGES
               : 0;
}

int mm_record_map_file(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                       KernelObjectId object, uint64_t offset, const MmSource *source, uint64_t source_offset) {
    permissions |= file_pages(space, source, permissions);
    MmFile *file = keep_file(space, source, permissions);
    int error = record(space->memory, start, size, RECORD_MAP, permissions, 0, object, offset, file, source_offset,
                       source ? source->mapping : (GuestMapping){0});
    file_put(file); // the region holds it now, or nothing does
    return error;
}

int mm_record_mapping(GuestMemory *memory, uint64_t start, uint64_t size, GuestMapping mapping) {
    if (mapping.offset > UINT64_MAX - size) return -LINUX_EOVERFLOW;
    return record(memory, start, size, RECORD_FILE, 0, 0, no_object, 0, NULL, 0, mapping);
}

int mm_record_unmap(GuestMemory *memory, uint64_t start, uint64_t size) {
    return record(memory, start, size, RECORD_UNMAP, 0, 0, no_object, 0, NULL, 0, (GuestMapping){0});
}

int mm_record_protect(GuestMemory *memory, uint64_t start, uint64_t size, unsigned access) {
    return record(memory, start, size, RECORD_FLAGS, access, GUEST_READ | GUEST_WRITE | GUEST_EXEC, no_object, 0,
                  NULL, 0, (GuestMapping){0});
}

int mm_record_restrict(GuestMemory *memory, uint64_t start, uint64_t size, unsigned restrictions) {
    return record(memory, start, size, RECORD_FLAGS, restrictions, restrictions, no_object, 0, NULL, 0, (GuestMapping){0});
}

// ---- The memory system calls ---------------------------------------------------------------------

static uint64_t page_mask(const MmSpace *space) { return space->memory->page_size - 1; }

// The permissions a protection gives. Neither x86-64 nor aarch64 has write-only pages, and their
// execute-only pages are readable too.
static unsigned guest_permissions(uint64_t protection) {
    return (protection & PROT_MASK ? GUEST_READ : 0) | (protection & 2 ? GUEST_WRITE : 0) |
           (protection & 4 ? GUEST_EXEC : 0);
}

unsigned mm_host_access(unsigned permissions) {
    return permissions & (GUEST_READ | GUEST_WRITE);
}

static int in_window(const MmSpace *space, uint64_t start, uint64_t size) {
    return start >= space->low && start <= space->high && size <= space->high - start;
}

// How [start, start + size) meets the main thread's stack, which GuestMemory keeps outside the
// region list: 0 not at all, 1 it covers the whole stack, -1 it covers part of it.
static int stack_overlap(const GuestMemory *memory, uint64_t start, uint64_t size) {
    GuestRegion stack = memory->stack;
    uint64_t end = start + size, stack_end = stack.start.value + stack.size;
    if (!stack.size || stack.start.value >= end || stack_end <= start) return 0;
    return start <= stack.start.value && end >= stack_end ? 1 : -1;
}

// The loader starts with one stack area. Operations on just part of it
// split that area into ordinary regions, keeping start_stack for procfs.
static int split_stack(GuestMemory *memory) {
    GuestRegion stack = memory->stack;
    int error = mm_record_map(memory, stack.start.value, stack.size, stack.permissions | GUEST_ANONYMOUS);
    if (!error) memory->stack = (GuestRegion){0};
    return error;
}

static int mapping_at(const GuestMemory *memory, uint64_t at, unsigned *permissions, uint64_t *end);

// Whether every page of [start, start + size) is in a mapping, as Linux's find_vma asks for
// msync, mincore, mlock and madvise: a question of the regions alone. Whether the pages can be
// read (a file mapping's pages past the file's end cannot, guest_memory_prefix) is a question of
// access, not of the mapping.
static int mapped(const MmSpace *space, uint64_t start, uint64_t size) {
    if (!in_window(space, start, size)) return 0;
    for (uint64_t at = start, end = start + size, to; at < end; at = to) {
        unsigned permissions;
        if (!mapping_at(space->memory, at, &permissions, &to)) return 0;
    }
    return 1;
}

// A new host mapping, for `seek` to make where the layout puts it.
typedef struct {
    const MmSpace *space;
    unsigned access, flags;
    const MmSource *source;
    uint64_t offset;
} NewMapping;

static int take_new(void *context, uint64_t start, uint64_t size) {
    const NewMapping *mapping = context;
    return mapping->space->host->map(mapping->space, start, size, mapping->access, mapping->flags, mapping->source,
                                     mapping->offset);
}

// Where the layout places what the guest leaves to the kernel: the arena, as far as the window
// reaches (mm.h).
static MmInterval arena_of(const MmSpace *space) {
    if (space->use_window_arena)
        return (MmInterval){space->arena_low ? space->arena_low : space->low,
                            space->arena_end ? space->arena_end : space->high};
    return (MmInterval){space->low > MM_ARENA ? space->low : MM_ARENA,
                        space->high < MM_ARENA_END ? space->high : MM_ARENA_END};
}

// Retry at most once, only when the arena reached the end of a growable
// window. Leave room for both the displacement and alignment padding.
static int enlarge(const MmSpace **space, MmSpace *larger, MmPlacement *request) {
    const MmSpace *now = *space;
    if (now == larger || !now->host->grow || request->arena.high != now->high ||
        request->size > UINT64_MAX - request->lead) return 0;
    uint64_t size = request->size + request->lead;
    if (size > UINT64_MAX - MM_GRANULE || size + MM_GRANULE > UINT64_MAX - now->high) return 0;
    if (now->host->grow(now, now->high + size + MM_GRANULE, larger)) return 0;
    *space = larger;
    request->arena = arena_of(larger);
    return 1;
}

// The boundary the layout starts a mapping with `permissions` on (mm.h).
static uint64_t alignment_of(const MmSpace *space, unsigned permissions) {
    return permissions & GUEST_SHARED ? MM_GRANULE : space->memory->page_size;
}

// How far into its first granule the layout starts a shared mapping of a file at `offset` (or one
// that moves from `offset`): as far as the offset is into one (mm.h). 0 for other mappings.
static uint64_t lead_of(unsigned permissions, uint64_t offset) {
    return permissions & GUEST_SHARED ? offset & (MM_GRANULE - 1) : 0;
}

// ---- The parts of the window the host shares (MmSpace.shared_high, shared_low) --------------------

// Whether [start, start + size) reaches into a part of the window where the host has memory too.
static int reaches_shared(const MmSpace *space, uint64_t start, uint64_t size) {
    return start < space->shared_high || (space->shared_low && start + size > space->shared_low);
}

// Calls `each` on every piece of [start, start + size) that is (`owned`) or is not the guest's, in
// address order, within [from, to), until it returns nonzero, which it returns. The main thread's
// stack counts as the guest's.
typedef int (*MmPiece)(const MmSpace *space, uint64_t start, uint64_t size, void *context);
static int each_piece_within(const MmSpace *space, uint64_t start, uint64_t size, uint64_t from, uint64_t to,
                             int owned, MmPiece each, void *context) {
    const GuestMemory *memory = space->memory;
    uint64_t end = start + size < to ? start + size : to, at = start > from ? start : from;
    while (at < end) {
        // The guest's mapping that ends past `at` and starts first: a region, or the stack.
        uint64_t next = end, next_end = end;
        int ordered = region_indexed(memory);
        const GuestRegion *first = ordered ? region_bound(memory, at, NULL, NULL) : guest_region_next(memory, NULL);
        for (const GuestRegion *p = first; p; p = ordered ? NULL : guest_region_next(memory, p)) {
            uint64_t region = p->start.value, region_end = region + p->size;
            if (region_end > at && region < next) next = region, next_end = region_end;
        }
        uint64_t stack = memory->stack.start.value, stack_end = stack + memory->stack.size;
        if (memory->stack.size && stack_end > at && stack < next) next = stack, next_end = stack_end;
        if (next < at) next = at;
        if (next_end > end) next_end = end;
        int error = 0;
        if (!owned && next > at) error = each(space, at, next - at, context);
        else if (owned && next < end && next_end > next) error = each(space, next, next_end - next, context);
        if (error) return error;
        at = next < end ? next_end : end;
    }
    return 0;
}

// The same over both shared parts: below shared_high, then from shared_low on.
static int each_shared_piece(const MmSpace *space, uint64_t start, uint64_t size, int owned, MmPiece each,
                             void *context) {
    int error = space->shared_high
        ? each_piece_within(space, start, size, space->low, space->shared_high, owned, each, context) : 0;
    if (!error && space->shared_low)
        error = each_piece_within(space, start, size, space->shared_low, UINT64_MAX, owned, each, context);
    return error;
}

static int host_unmap_piece(const MmSpace *space, uint64_t start, uint64_t size, void *context) {
    const uint64_t *before = context; // NULL: every piece
    if (before && start >= *before) return 1;
    return space->host->unmap(space, start, size);
}

// A placeholder where the guest has nothing: the host's map without replacing, inaccessible, so
// that what follows replaces it. Where the host has memory of its own, -LINUX_ENOMEM, with where
// that piece starts in *context.
static int claim_piece(const MmSpace *space, uint64_t start, uint64_t size, void *context) {
    int error = space->host->map(space, start, size, 0, 0, NULL, 0);
    if (error) *(uint64_t *)context = start;
    return error == -LINUX_EEXIST ? -LINUX_ENOMEM : error;
}

// Unmaps one range on the host, then from the region list: the host sees the list as it is
// before this range goes (MmHost.unmap), the guest's other mappings in it included.
static int unmap_piece(const MmSpace *space, uint64_t start, uint64_t size, void *context) {
    (void)context;
    int error = space->host->unmap(space, start, size);
    return error ? error : mm_record_unmap(space->memory, start, size);
}

// Unmaps what of [start, start + size) is the guest's, on the host and from the region list: all
// of it between the shared parts, and in them the guest's own mappings only, never the host's
// memory between them, each mapping on its own so that the host sees the others gone.
static int unmap_guest(const MmSpace *space, uint64_t start, uint64_t size) {
    if (!reaches_shared(space, start, size)) return unmap_piece(space, start, size, NULL);
    uint64_t end = start + size, alone = start > space->shared_high ? start : space->shared_high;
    uint64_t alone_end = space->shared_low && space->shared_low < end ? space->shared_low : end;
    int error = alone < alone_end ? unmap_piece(space, alone, alone_end - alone, NULL) : 0;
    return error ? error : each_shared_piece(space, start, size, 1, unmap_piece, NULL);
}

// Before a mapping that replaces whatever is in [start, start + size) (MAP_FIXED, MREMAP_FIXED):
// in the shared parts, claims each piece the guest has nothing in, so the host's own memory is never
// replaced. 0, or the error with the pieces claimed before the one that failed given back.
static int claim_unowned(const MmSpace *space, uint64_t start, uint64_t size) {
    if (!reaches_shared(space, start, size)) return 0;
    uint64_t failed = 0;
    int error = each_shared_piece(space, start, size, 0, claim_piece, &failed);
    if (error) each_shared_piece(space, start, size, 0, host_unmap_piece, &failed);
    return error;
}

// After the mapping claim_unowned prepared failed: gives back the placeholders, all of them.
static void release_unowned(const MmSpace *space, uint64_t start, uint64_t size) {
    if (reaches_shared(space, start, size)) each_shared_piece(space, start, size, 0, host_unmap_piece, NULL);
}

// The address space sets the policy. A hint is taken where its range is free anywhere in the
// window, as Linux takes one (mm.h): below the arena and above it too, where in the parts the host
// shares the host's own memory refuses it (MmHost.map). A guest window's hints start at the
// arena. MAP_32BIT (allow_upper 0) stays within its own bounds even when the window is larger.
static int64_t place(const MmSpace *space, MmPlacement request, int allow_upper, unsigned access,
                     unsigned flags, const MmSource *source, uint64_t offset) {
    NewMapping mapping = {space, access, flags, source, offset};
    if (allow_upper && space->use_window_arena)
        request.hints = (MmInterval){request.arena.low, space->high};
    else if (allow_upper)
        request.hints = (MmInterval){space->low, space->high};
    return mm_allocate(space->memory, request, take_new, &mapping);
}

// Records the new mapping [start, start + size) the host made. When the list cannot take it, the
// mapping goes again, so that the host and the list still agree. A private mapping of a file names
// `file` (which the caller holds) from `file_offset` on.
static int64_t record_file(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                           KernelObjectId object, uint64_t offset, MmFile *file, uint64_t file_offset, GuestMapping mapping) {
    int error = record(space->memory, start, size, RECORD_MAP, permissions, 0, object, offset, file, file_offset, mapping);
    if (!error) return (int64_t)start;
    space->host->unmap(space, start, size);
    mm_record_unmap(space->memory, start, size);
    return error;
}

static int64_t record_object(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                             KernelObjectId object, uint64_t offset) {
    return record_file(space, start, size, permissions, object, offset, NULL, 0, (GuestMapping){0});
}

static int64_t record_new(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions) {
    return record_object(space, start, size, permissions, no_object, 0);
}

// record_object for a mapping the host made of `source` (NULL: anonymous memory) from `offset` on: a
// private one names the file (keep_file).
static int64_t record_source(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                             KernelObjectId object, uint64_t offset, const MmSource *source) {
    permissions |= file_pages(space, source, permissions);
    MmFile *file = keep_file(space, source, permissions);
    int64_t result = record_file(space, start, size, permissions, object, offset, file, offset,
                                 source ? source->mapping : (GuestMapping){0});
    file_put(file); // the region holds it now, or nothing does
    return result;
}

uint64_t mm_program_hint(const MmSpace *space) {
    if (!space->use_window_arena) return MM_ARENA_PROGRAMS;
    uint64_t low = space->arena_low ? space->arena_low : space->low;
    uint64_t high = space->arena_end ? space->arena_end : space->high;
    return (low + (high - low) / 3 * 2) & ~(MM_GRANULE - 1);
}

int64_t mm_place_in(const MmSpace *space, uint64_t hint, uint64_t size, MmTake take, void *context) {
    if (hint == MM_ARENA_PROGRAMS) hint = mm_program_hint(space);
    MmPlacement request = {.arena = arena_of(space), .hint = hint, .size = size, .alignment = MM_GRANULE};
    MmSpace larger;
    int64_t address;
    do address = mm_allocate(space->memory, request, take, context);
    while (address == -LINUX_ENOMEM && enlarge(&space, &larger, &request));
    return address;
}

int64_t mm_place(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions, int fixed) {
    MmPlacement request = {.arena = arena_of(space), .hint = start, .size = size, .alignment = MM_GRANULE};
    if (fixed) {
        if (!in_window(space, start, size)) return -LINUX_ENOMEM;
        request.arena = (MmInterval){start, start + size};
        request.alignment = space->memory->page_size;
    }
    MmSpace larger;
    int64_t address;
    do address = place(space, request, !fixed, mm_host_access(permissions), 0, NULL, 0);
    while (!fixed && address == -LINUX_ENOMEM && enlarge(&space, &larger, &request));
    return address < 0 ? address : record_new(space, (uint64_t)address, size, permissions);
}

// mm_map's mapping of `object` (none for a mapping of no object), its arguments checked: at
// `start` (MAP_FIXED, LINUX_MAP_FIXED_NOREPLACE in `flags`) or where the layout puts it.
static uint64_t mix_lib_hash(uint64_t x) {
    x += UINT64_C(0x9e3779b97f4a7c15);
    x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}

static int is_elf_et_dyn(const MmSource *source) {
    unsigned char hdr[18];
    if (source->contents) {
        if (source->length < sizeof(hdr)) return 0;
        memcpy(hdr, source->contents, sizeof(hdr));
    } else if (source->mapping.file) {
        if (guest_file_atomic_position(source->mapping.file) & KERNEL_POSITION_PREAD) return 0;
        const GuestFdResource *res = guest_file_resource(source->mapping.file);
        if (!res || !res->ops || !res->ops->pread) return 0;
        if (res->ops->pread(res->metadata, hdr, sizeof(hdr), 0) != (int64_t)sizeof(hdr)) return 0;
    } else {
        return 0;
    }
    if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') return 0;
    if (hdr[5] == 1) return hdr[16] == 3 && hdr[17] == 0;
    if (hdr[5] == 2) return hdr[16] == 0 && hdr[17] == 3;
    return 0;
}

static uint64_t shared_lib_hint(const MmSpace *space, MmInterval arena, uint64_t size, uint64_t offset,
                                unsigned permissions, uint64_t flags, const MmSource *source) {
    if (!space->lib_hint_high || space->lib_hint_low >= space->lib_hint_high) return 0;
    if ((flags & MAP_TYPE) != MAP_PRIVATE || (flags & MAP_32BIT)) return 0;
    if (permissions & (GUEST_ANONYMOUS | GUEST_SHARED | GUEST_WRITE)) return 0;
    if (!source || (!source->mapping.dev && !source->mapping.ino)) return 0;
    if (!(permissions & GUEST_EXEC) &&
        !(offset == 0 && source->mapping.offset == 0 && is_elf_et_dyn(source)))
        return 0;

    uint64_t low = space->lib_hint_low > arena.low ? space->lib_hint_low : arena.low;
    uint64_t high = space->lib_hint_high < arena.high ? space->lib_hint_high : arena.high;
    const uint64_t slot_align = UINT64_C(2) << 20;
    if (low > UINT64_MAX - (slot_align - 1)) return 0;
    low = (low + slot_align - 1) & ~(slot_align - 1);
    if (high <= low || size >= high - low) return 0;

    uint64_t slots = (high - low - size) / slot_align + 1;
    uint64_t h = mix_lib_hash(source->mapping.dev) ^
                 mix_lib_hash(source->mapping.ino ^ UINT64_C(0x517cc1b727220a95));
    if (source->mapping.offset) h ^= mix_lib_hash(source->mapping.offset ^ UINT64_C(0x9e3779b97f4a7c15));
    h = mix_lib_hash(h);
    return low + (h % slots) * slot_align;
}

static int64_t map_new(const MmSpace *space, uint64_t start, uint64_t size, uint64_t offset, unsigned permissions,
                       uint64_t flags, const MmSource *source, KernelObjectId object, uint64_t req_align) {
    unsigned access = mm_host_access(permissions);
    unsigned host_flags = permissions & GUEST_SHARED ? MM_SHARED : 0;
    if (flags & (MAP_FIXED | LINUX_MAP_FIXED_NOREPLACE)) {
        // MAP_FIXED_NOREPLACE wins over MAP_FIXED, as on Linux.
        int replace = !(flags & LINUX_MAP_FIXED_NOREPLACE);
        if (replace) {
            int claimed = claim_unowned(space, start, size);
            if (claimed) return claimed;
            host_flags |= MM_REPLACE;
            exec_invalidate(space->memory, start, (size_t)size);
            guest_memory_lazy_drop(space->memory, start, size);
        }
        int error = space->host->map(space, start, size, access, host_flags, source, offset);
        if (error && replace) release_unowned(space, start, size);
        if (error) return error;
        int64_t recorded = record_source(space, start, size, permissions, object, offset, source);
        if (recorded >= 0 && (permissions & GUEST_SHARED)) exec_shared_view(space->memory, start, (size_t)size);
        return recorded;
    }
    MmInterval arena = arena_of(space);
    int limited = (flags & MAP_32BIT) && space->map_32bit_limit;
    uint64_t hint = start;
    if (!hint && !limited) hint = shared_lib_hint(space, arena, size, offset, permissions, flags, source);
    uint64_t align = alignment_of(space, permissions);
    if (req_align > align && !(req_align & (req_align - 1))) align = req_align;
    MmPlacement request = {.arena = arena, .hint = hint, .size = size,
                           .alignment = align, .lead = lead_of(permissions, offset)};
    if (limited) {
        request.arena.low = space->low;
        request.arena.high = space->high < space->map_32bit_limit ? space->high : space->map_32bit_limit;
    }
    MmSpace larger;
    int64_t address;
    do address = place(space, request, !limited, access, host_flags, source, offset);
    while (!limited && address == -LINUX_ENOMEM && enlarge(&space, &larger, &request));
    if (address == -LINUX_ENOMEM && !limited && space->use_window_arena &&
        space->arena_end && space->arena_end < space->high) {
        request.arena = (MmInterval){space->arena_end, space->high};
        request.hint = 0;
        address = place(space, request, 0, access, host_flags, source, offset);
    }
    if (address < 0) return address;
    int64_t recorded = record_source(space, (uint64_t)address, size, permissions, object, offset, source);
    // A new view of a shared object can write code the engine translated from another view: told
    // once the region is recorded, so that the engine sees which object it shows.
    if (recorded >= 0 && (permissions & GUEST_SHARED))
        exec_shared_view(space->memory, (uint64_t)address, (size_t)size);
    return recorded;
}

int mm_mmap_noreplace_collision(const MmSpace *space, const uint64_t args[6]) {
    const uint64_t flags = MAP_PRIVATE | LINUX_MAP_ANONYMOUS | LINUX_MAP_FIXED_NOREPLACE;
    uint64_t start = args[0], length = args[1], mask = page_mask(space);
    if (args[3] != flags || (args[5] & mask) || (args[2] & ~(uint64_t)PROT_MASK) ||
        (start & mask) || !length || length > UINT64_MAX - mask) return 0;
    uint64_t size = (length + mask) & ~mask;
    return in_window(space, start, size) && !mm_range_free(space->memory, start, size);
}

static int touches(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned flag);

int64_t mm_map_aligned(const MmSpace *space, const uint64_t args[6], const MmSource *source, uint64_t alignment) {
    uint64_t start = args[0], length = args[1], protection = args[2], flags = args[3], offset = args[5];
    GuestMemory *memory = space->memory;
    uint64_t mask = page_mask(space);
    if (offset & mask) return -LINUX_EINVAL;
    uint64_t type = flags & MAP_TYPE;
    if (type != MAP_SHARED && type != MAP_PRIVATE && type != MAP_SHARED_VALIDATE) return -LINUX_EINVAL;
    if (!length || (protection & ~(uint64_t)PROT_MASK)) return -LINUX_EINVAL;
    if (length > UINT64_MAX - mask) return -LINUX_ENOMEM;
    uint64_t size = (length + mask) & ~mask;
    int anonymous = (flags & LINUX_MAP_ANONYMOUS) != 0;
    if (anonymous) {
        source = NULL;
        offset = 0;
    } else if (!source) {
        return -LINUX_EBADF;
    } else if (offset > UINT64_MAX - size || source->mapping.offset > UINT64_MAX - size) {
        return -LINUX_EOVERFLOW;
    }
    unsigned permissions = guest_permissions(protection) | (anonymous ? GUEST_ANONYMOUS : 0) |
                           (type == MAP_PRIVATE ? 0 : GUEST_SHARED) | (flags & MAP_LOCKED ? GUEST_LOCKED : 0) |
                           memory->default_flags;
    if (source) {
        unsigned requested = guest_permissions(protection) & (protection & 1 ? ~0u : ~(unsigned)GUEST_READ);
        if (requested & source->forbidden_access) return -LINUX_EACCES;
        permissions |= (source->forbidden_access << GUEST_MAY_NOT_SHIFT) | source->mapping_flags;
    }
    // A copied image view has no writable backing. Preserve this limit across
    // mprotect and snapshot restore even on hosts that use anonymous pages.
    if ((permissions & GUEST_SHARED) && source && source->contents && source->host_file == -1 &&
        source->object.kind == KERNEL_OBJECT_NONE && !source->writable) {
        if (permissions & GUEST_WRITE) return -LINUX_EACCES;
        permissions |= GUEST_SHARED_NO_WRITE | GUEST_IMAGE_COPY;
    } else if ((permissions & GUEST_SHARED) && source && source->shared_no_write) {
        if (permissions & GUEST_WRITE) return -LINUX_EPERM;
        permissions |= GUEST_SHARED_NO_WRITE;
    }
    if (flags & (MAP_FIXED | LINUX_MAP_FIXED_NOREPLACE)) {
        if (start & mask) return -LINUX_EINVAL;
        if (!in_window(space, start, size)) return -LINUX_ENOMEM;
        if (flags & LINUX_MAP_FIXED_NOREPLACE) {
            if (!mm_range_free(memory, start, size)) return -LINUX_EEXIST;
        } else if (touches(memory, start, size, GUEST_PERMANENT)) {
            return -LINUX_ENOMEM;
        } else if (stack_overlap(memory, start, size)) {
            int error = split_stack(memory);
            if (error) return error;
        }
    }
    // A shared mapping is of an object of the instance (core/instance/object.h), which this process holds
    // while a region names it: a futex in it is one futex in every process that maps it
    // (core/event/futex.h), and a snapshot finds the tmpfs file it maps.
    KernelObjectId object = no_object;
    KernelObjectKey key = anonymous ? (KernelObjectKey){.kind = KERNEL_OBJECT_ANONYMOUS} : source->object;
    if ((type != MAP_PRIVATE || key.kind == KERNEL_OBJECT_TMPFS_NODE) && memory->objects && key.kind != KERNEL_OBJECT_NONE) {
        int error = kernel_object_get(memory->objects, &key, &object);
        if (error) return error;
    }
    int64_t result = map_new(space, start, size, offset, permissions, flags, source, object, alignment);
    if (result < 0) kernel_objects_unlisted(memory, object);
    return result;
}

int64_t mm_map(const MmSpace *space, const uint64_t args[6], const MmSource *source) {
    return mm_map_aligned(space, args, source, 0);
}

// Unmaps the checked range [start, start + size).
static int unmap_range(const MmSpace *space, uint64_t start, uint64_t size) {
    int stack = stack_overlap(space->memory, start, size);
    if (stack < 0) {
        int error = split_stack(space->memory);
        if (error) return error;
        stack = 0;
    }
    exec_invalidate(space->memory, start, (size_t)size);
    guest_memory_lazy_drop(space->memory, start, size);
    int error = unmap_guest(space, start, size);
    if (!error && stack) space->memory->stack.size = 0;
    return error;
}

int mm_unmap(const MmSpace *space, uint64_t start, uint64_t length) {
    uint64_t mask = page_mask(space);
    if ((start & mask) || !length || length > UINT64_MAX - mask) return -LINUX_EINVAL;
    uint64_t size = (length + mask) & ~mask;
    if (!in_window(space, start, size)) return -LINUX_EINVAL;
    if (touches(space->memory, start, size, GUEST_PERMANENT)) return -LINUX_EINVAL;
    return unmap_range(space, start, size);
}

int mm_protect(const MmSpace *space, uint64_t start, uint64_t length, uint64_t protection) {
    GuestMemory *memory = space->memory;
    uint64_t mask = page_mask(space);
    if ((start & mask) || (protection & ~(uint64_t)PROT_MASK)) return -LINUX_EINVAL;
    if (!length) return 0;
    if (length > UINT64_MAX - mask) return -LINUX_ENOMEM;
    uint64_t size = (length + mask) & ~mask;
    if (!mapped(space, start, size)) return -LINUX_ENOMEM;
    if (touches(memory, start, size, GUEST_PERMANENT)) return -LINUX_EINVAL;
    int stack = stack_overlap(memory, start, size);
    unsigned permissions = guest_permissions(protection);
    unsigned requested = permissions & (protection & 1 ? ~0u : ~(unsigned)GUEST_READ);
    unsigned forbidden = requested << GUEST_MAY_NOT_SHIFT;
    if (permissions & GUEST_WRITE) forbidden |= GUEST_SHARED_NO_WRITE;
    if (permissions) forbidden |= GUEST_NO_ACCESS;
    if (permissions & GUEST_EXEC) forbidden |= GUEST_NO_EXEC;
    if (forbidden && touches(memory, start, size, forbidden)) return -LINUX_EACCES;
    const unsigned access = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    // Fast no-op path: if every overlapping region already has the exact requested
    // permissions (and any overlapping stack guard matches), skip exec_invalidate,
    // host mprotect, and VMA record splitting.
    {
        uint64_t end = start + size < start ? UINT64_MAX : start + size;
        int unchanged = !stack || (memory->stack.permissions & access) == permissions;
        for (const GuestRegion *p = unchanged ? guest_region_overlapping(memory, start, end, NULL) : NULL;
             p && unchanged; p = guest_region_overlapping(memory, start, end, p)) {
            if ((p->permissions & access) != permissions) unchanged = 0;
        }
        if (unchanged) return 0;
    }
    if (stack < 0) {
        int error = split_stack(memory);
        if (error) return error;
        stack = 0;
    }
    exec_invalidate(space->memory, start, (size_t)size);
    int error = space->host->protect(space, start, size, mm_host_access(permissions));
    if (error) return error;
    if (stack) memory->stack.permissions = (memory->stack.permissions & ~access) | permissions;
    error = mm_record_protect(memory, start, size, permissions);
    if (!error) guest_memory_lazy_rearm(memory, start, size);
    return error;
}

// What mremap's growth of a private mapping of a file reads in its new part [start, start + size):
// the file on from `mapping`'s offset, as Linux's mapping goes on in the file, up to its end. Where
// the host's move grew the mapping in the file (GUEST_FILE_PAGES: Linux's mremap of a host file's
// mapping) that part holds the file's pages already, and nothing is done: not a byte read, and not one
// written, which would make those pages the process's and cut the host's mapping in two. Elsewhere it
// holds zeroes (MmHost.move: a host that grew a copy of the bytes, WebAssembly's or an image file's
// on Linux, or new memory where there is no move), and the file's pages that are not all zero are
// written there, the part made writable meanwhile. Nothing for a shared or anonymous mapping, one of
// no regular file (a device's), and a file whose pread moves its position (Windows,
// KERNEL_POSITION_PREAD), as the mapping's other readers here do not read one. Past the file's end it
// stays zero; a file that cannot be read leaves it so too, where Linux would fault (SIGBUS). 0, or a
// negative Linux errno (no memory for the buffer or a copy, the host's protect refused).
static int fill_grown(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions, GuestMapping mapping) {
    enum { CHUNK = 64 << 10 };
    const MmHost *host = space->host;
    if (!size || (permissions & (GUEST_SHARED | GUEST_ANONYMOUS | GUEST_FILE_PAGES)) || !mapping.file) return 0;
    const GuestFdResource *resource = guest_file_resource(mapping.file);
    if (!resource || !resource->ops || !resource->ops->pread ||
        (guest_file_atomic_position(mapping.file) & KERNEL_POSITION_PREAD))
        return 0;
    unsigned char *file = malloc(CHUNK);
    if (!file) return -LINUX_ENOMEM;
    GuestMemory *memory = space->memory;
    const unsigned access = mm_host_access(permissions), writable = GUEST_READ | GUEST_WRITE;
    const size_t page = memory->page_size;
    int opened = 0, error = 0;
    for (uint64_t done = 0; !error && done < size && mapping.offset + done <= (uint64_t)INT64_MAX;) {
        size_t want = size - done < CHUNK ? (size_t)(size - done) : CHUNK;
        int64_t count = resource->ops->pread(resource->metadata, file, want, (int64_t)(mapping.offset + done));
        if (count <= 0) break; // the file's end
        for (size_t at = 0; !error && at < (size_t)count;) {
            size_t piece = (size_t)count - at < page ? (size_t)count - at : page, zero = 0;
            while (zero < piece && !file[at + zero]) ++zero;
            if (zero < piece) {
                if (!opened && (access & writable) != writable && !(error = host->protect(space, start, size, writable)))
                    opened = 1;
                if (!error) error = guest_memory_own(memory, start + done + at, piece);
                if (!error) guest_memory_write(memory, start + done + at, file + at, piece);
            }
            at += piece;
        }
        done += (uint64_t)count;
    }
    if (opened) {
        int restored = host->protect(space, start, size, access);
        if (!error) error = restored;
    }
    free(file);
    return error;
}

int mm_mark_snapshot_pages(GuestMemory *memory, uint64_t start) {
    size_t index;
    if (memory->stack.size && start - memory->stack.start.value < memory->stack.size) {
        memory->stack.permissions |= GUEST_SNAPSHOT_PAGES;
        return 0;
    }
    if (!mm_find_region(memory, start, &index)) return -LINUX_EFAULT;
    const GuestRegion region = *guest_region_at(memory, index);
    if (region.permissions & GUEST_SNAPSHOT_PAGES) return 0;
    return record(memory, region.start.value, region.size, RECORD_FLAGS, GUEST_SNAPSHOT_PAGES, GUEST_SNAPSHOT_PAGES,
                  no_object, 0, NULL, 0, (GuestMapping){0});
}

// [start, start + size), in a region with `permissions` of GUEST_SNAPSHOT_PAGES, becomes one mapping of
// new zeroed memory, with what the guest asked of it. The region's mark stays, so that the region does:
// Linux has one mapping there, and mremap takes one.
static int replace_snapshot_pages(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions) {
    int error = space->host->map(space, start, size, mm_host_access(permissions), MM_REPLACE, NULL, 0);
    if (!error && (permissions & GUEST_DONTFORK)) error = space->host->advise(space, start, size, MADV_DONTFORK);
    if (!error && (permissions & GUEST_WIPEONFORK)) error = space->host->advise(space, start, size, MADV_WIPEONFORK);
    return error;
}

// The same, with the bytes that are there: a copy made elsewhere and moved into place. For memory the
// guest does not write meanwhile: what mremap takes away, or what it only now prepares.
static int own_snapshot_pages(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions) {
    const MmHost *host = space->host;
    const unsigned access = mm_host_access(permissions), writable = GUEST_READ | GUEST_WRITE;
    if (!host->move) return -LINUX_ENOMEM;
    MmPlacement request = {.arena = arena_of(space), .size = size, .alignment = alignment_of(space, permissions)};
    int64_t copy = place(space, request, 0, writable, 0, NULL, 0);
    if (copy < 0) return (int)copy;
    int error = access & GUEST_READ ? 0 : host->protect(space, start, size, access | GUEST_READ);
    for (uint64_t done = 0; !error && done < size;) {
        uint64_t piece = guest_memory_piece(space->memory, (uint64_t)copy + done, (size_t)(size - done));
        uint64_t from = guest_memory_piece(space->memory, start + done, (size_t)piece);
        memcpy(guest_memory_data(space->memory, (uint64_t)copy + done), guest_memory_data(space->memory, start + done), (size_t)from);
        done += from;
    }
    if (!error && access != writable) error = host->protect(space, (uint64_t)copy, size, access);
    if (!error) error = host->move(space, (uint64_t)copy, size, start, size, 0);
    if (error) {
        host->unmap(space, (uint64_t)copy, size);
        if (!(access & GUEST_READ)) (void)host->protect(space, start, size, access);
        return error;
    }
    if (permissions & GUEST_DONTFORK) error = host->advise(space, start, size, MADV_DONTFORK);
    return error;
}

// Moves the mapping [old, old + old_size), one region with `permissions`, to `target` (MREMAP_FIXED:
// replacing what is there) or else to a free range, and records the move. Returns the new address
// or a negative Linux errno. A private mapping of `file` (NULL: none) from `file_offset` on stays one
// where the host moves it; a copy is anonymous memory.
static int64_t relocate(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t new_size,
                        unsigned permissions, KernelObjectId object, uint64_t offset, MmFile *file,
                        uint64_t file_offset, GuestMapping mapping, uint64_t flags, uint64_t target) {
    GuestMemory *memory = space->memory;
    const MmHost *host = space->host;
    int fixed = (flags & LINUX_MREMAP_FIXED) != 0, keep = (flags & LINUX_MREMAP_DONTUNMAP) != 0;
    unsigned access = mm_host_access(permissions);
    uint64_t destination = target;
    MmPlacement request = {.arena = arena_of(space), .size = new_size, .alignment = alignment_of(space, permissions)};
    MmSpace larger;
    int error;
    if (fixed) {
        // The old range is the guest's, and the target may overlap it.
        error = claim_unowned(space, target, new_size);
        if (error) return error;
        exec_invalidate(space->memory, target, (size_t)new_size);
        guest_memory_lazy_drop(space->memory, target, new_size);
    }
    if ((error = guest_memory_ready(memory, old, (size_t)old_size))) {
        if (fixed) release_unowned(space, target, new_size);
        return error;
    }
    if (host->move) {
        // A shared mapping keeps its place in its granule, as one of a file starts in mm_map.
        if (!fixed) {
            request.lead = lead_of(permissions, old);
            int64_t placed;
            do placed = mm_allocate(memory, request, NULL, NULL);
            while (placed == -LINUX_ENOMEM && enlarge(&space, &larger, &request));
            if (placed < 0) return (int)placed;
            destination = (uint64_t)placed;
        }
        error = host->move(space, old, old_size, destination, new_size, keep ? MM_KEEP_OLD : 0);
    } else {
        // The destination is mapped writable for the copy, then given the mapping's access.
        const unsigned writable = GUEST_READ | GUEST_WRITE;
        if (fixed) {
            error = host->map(space, target, new_size, writable, MM_REPLACE, NULL, 0);
        } else {
            int64_t placed;
            do placed = place(space, request, 0, writable, 0, NULL, 0);
            while (placed == -LINUX_ENOMEM && enlarge(&space, &larger, &request));
            error = placed < 0 ? (int)placed : 0;
            destination = (uint64_t)placed;
        }
        uint64_t kept = old_size < new_size ? old_size : new_size;
        if (!error && (error = guest_memory_own(memory, destination, (size_t)kept))) host->unmap(space, destination, new_size);
        if (!error) {
            for (uint64_t done = 0; done < kept;) { // into the destination piece by piece
                uint64_t piece = guest_memory_piece(memory, destination + done, (size_t)(kept - done));
                mm_copy_readable(memory, guest_memory_data(memory, destination + done), old + done, piece);
                done += piece;
            }
            if (access != writable && (error = host->protect(space, destination, new_size, access)))
                host->unmap(space, destination, new_size);
        }
        if (error && fixed) mm_record_unmap(memory, destination, new_size);
        permissions &= ~(unsigned)GUEST_FILE_PAGES; // the copy is the process's own memory
    }
    if (error && fixed) release_unowned(space, target, new_size);
    if (error) return error;
    // The grown part, from the file where the host did not grow it so (fill_grown), before anything is
    // recorded. Failing that (no memory for a copy, a protection the host refused), the mapping is
    // where and what it was, as Linux leaves it when its mremap fails: a copy's old range is still
    // there and the destination goes; a moved mapping moves back (the target of MREMAP_FIXED stays
    // unmapped, as on Linux). Should that move fail too, the mapping stays at its destination as the
    // host moved it, its grown part zero, and the mremap succeeds.
    if (new_size > old_size &&
        (error = fill_grown(space, destination + old_size, new_size - old_size, permissions,
                            advanced(mapping, old_size)))) {
        int back = host->move ? host->move(space, destination, new_size, old, old_size, 0)
                              : host->unmap(space, destination, new_size);
        if (!back) {
            if (fixed) {
                mm_record_unmap(memory, destination, new_size);
                release_unowned(space, target, new_size);
            }
            return error;
        }
        error = 0;
    }
    // The destination is recorded before the old range goes, so that the host sees it in use.
    int64_t result = record_file(space, destination, new_size, permissions, object, offset,
                                 host->move ? file : NULL, file_offset, mapping);
    if (result < 0) return result;
    if (!host->move)
        error = keep ? host->map(space, old, old_size, access, MM_REPLACE, NULL, 0) : host->unmap(space, old, old_size);
    if (!error && !keep) error = mm_record_unmap(memory, old, old_size);
    return error ? error : result;
}

int64_t mm_remap(const MmSpace *space, const uint64_t args[6]) {
    uint64_t old = args[0], flags = args[3], target = args[4];
    GuestMemory *memory = space->memory;
    uint64_t old_size, new_size;
    int error = remap_arguments(memory->page_size, old, args[1], args[2], flags, target,
                                LINUX_MREMAP_MAYMOVE | LINUX_MREMAP_FIXED | LINUX_MREMAP_DONTUNMAP,
                                &old_size, &new_size);
    if (error) return error;
    size_t index;
    if (!in_window(space, old, old_size) || stack_overlap(memory, old, old_size) ||
        !mm_find_region(memory, old, &index))
        return -LINUX_EFAULT;
    int moves = (flags & (LINUX_MREMAP_FIXED | LINUX_MREMAP_DONTUNMAP)) != 0;
    // Shrinking in place only unmaps the end, whatever mappings it spans, as on Linux.
    if (!moves && new_size <= old_size) {
        if (new_size < old_size) error = unmap_range(space, old + new_size, old_size - new_size);
        return error ? error : (int64_t)old;
    }
    // Everything else needs one mapping.
    GuestRegion region = *guest_region_at(memory, index);
    if (old_size > region.start.value + region.size - old) return -LINUX_EFAULT;
    GuestMapping mapping = advanced(region.mapping, old - region.start.value);
    if (mapping.offset > UINT64_MAX - new_size) return -LINUX_EOVERFLOW;
    unsigned permissions = region.permissions;
    // Only a host that moves mappings can grow or move a shared one: a copy would share nothing.
    if ((permissions & GUEST_SHARED) && !space->host->move) return -LINUX_ENOMEM;
    if (moves && (flags & LINUX_MREMAP_FIXED) &&
        (!in_window(space, target, new_size) || stack_overlap(memory, target, new_size)))
        return -LINUX_EINVAL;
    exec_invalidate(space->memory, old, (size_t)old_size);
    if (!moves) {
        uint64_t tail = old + old_size, grow = new_size - old_size;
        if (in_window(space, tail, grow) && mm_range_free(memory, tail, grow)) {
            // The rest of a snapshot's page stays where it is, and new memory follows it.
            const int grows = space->host->move && !(permissions & GUEST_SNAPSHOT_PAGES);
            error = grows ? space->host->move(space, old, old_size, old, new_size, 0)
                          : space->host->map(space, tail, grow, mm_host_access(permissions), 0, NULL, 0);
            // The grown part holds the file's bytes where the host did not grow it from the file. Failing
            // that, it goes again: the mapping is as it was, as Linux leaves it when its mremap fails.
            int filled = error ? 0 : fill_grown(space, tail, grow, permissions, advanced(mapping, old_size));
            if (filled) {
                space->host->unmap(space, tail, grow);
                return filled;
            }
            if (!error) {
                // A file mapping the host grew goes on in the file; one it grew with new memory does not.
                MmFile *file = grows ? region.file : NULL;
                error = record(memory, tail, grow, RECORD_MAP, permissions, 0, region.object,
                               region.offset + (tail - region.start.value), file,
                               region.file_offset + (tail - region.start.value), advanced(mapping, old_size));
                if (!error) return (int64_t)old;
                space->host->unmap(space, tail, grow);
                return error;
            }
        }
        if (!(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
    }
    if (permissions & GUEST_SNAPSHOT_PAGES) {
        if ((error = own_snapshot_pages(space, old, old_size, permissions))) return error;
        permissions &= ~(unsigned)GUEST_SNAPSHOT_PAGES; // where it goes, all of it is anonymous
    }
    // The file stays held while the old range goes.
    region_hold(&region);
    int64_t moved = relocate(space, old, old_size, new_size, permissions, region.object,
                             region.offset + (old - region.start.value), region.file,
                             region.file_offset + (old - region.start.value), mapping, flags, target);
    region_put(&region);
    return moved;
}

// Whether a region with `flag` overlaps [start, start + size).
// The regions of the range alone (guest_region_overlapping), not every region: mprotect, munmap and
// madvise ask this on each call, and a process of ART has thousands of mappings.
static int touches(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned flag) {
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    for (const GuestRegion *p = guest_region_overlapping(memory, start, end, NULL); p;
         p = guest_region_overlapping(memory, start, end, p))
        if (p->permissions & flag) return 1;
    return 0;
}

// What a fork does with [start, start + size): `flag` (GUEST_DONTFORK, GUEST_WIPEONFORK) becomes
// `set` in its regions, which a host that forks by copying honors (host/win32/fork.c); the host
// is told too, for one that forks itself (Linux). As Linux, MADV_WIPEONFORK takes only private
// anonymous memory. The stack is one region here: advice on part of it is refused.
static int fork_advice(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice, unsigned flag,
                       unsigned set) {
    GuestMemory *memory = space->memory;
    int stack = stack_overlap(memory, start, size);
    if (stack < 0) return -LINUX_EINVAL;
    if (advice == MADV_WIPEONFORK) {
        for (const GuestRegion *p = guest_region_next(memory, NULL); p; p = guest_region_next(memory, p)) {
            GuestRegion region = *p;
            if (region.start.value < start + size && start < region.start.value + region.size &&
                (region.permissions & (GUEST_ANONYMOUS | GUEST_SHARED)) != GUEST_ANONYMOUS)
                return -LINUX_EINVAL;
        }
    }
    int error = space->host->advise(space, start, size, advice);
    if (!error) error = record(memory, start, size, RECORD_FLAGS, set, flag, no_object, 0, NULL, 0, (GuestMapping){0});
    if (!error && stack) memory->stack.permissions = (memory->stack.permissions & ~flag) | set;
    return error;
}

// Advice that changes what memory holds: the engine drops what it derived from it.
static int discards(uint64_t advice) {
    return advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_REMOVE ||
           advice == MADV_DONTNEED_LOCKED;
}

// Before `advice` that a snapshot's page (GUEST_SNAPSHOT_PAGES) would not take as anonymous memory does:
// such pages in [start, start + size) become it, empty for advice that discards, else with their bytes.
static int prepare_snapshot_pages(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    const GuestMemory *memory = space->memory;
    const uint64_t end = start + size;
    const GuestRegion *stack = memory->stack.size && memory->stack.start.value < end &&
                               start < memory->stack.start.value + memory->stack.size ? &memory->stack : NULL;
    int error = 0;
    for (const GuestRegion *r = guest_region_overlapping(memory, start, end, NULL); !error && (r || stack);) {
        const GuestRegion region = r ? *r : *stack;
        if (region.permissions & GUEST_SNAPSHOT_PAGES) {
            uint64_t low = region.start.value > start ? region.start.value : start;
            uint64_t high = region.start.value + region.size < end ? region.start.value + region.size : end;
            error = (discards(advice) ? replace_snapshot_pages : own_snapshot_pages)(space, low, high - low, region.permissions);
        }
        if (!r) break;
        r = guest_region_overlapping(memory, start, end, r);
    }
    return error;
}

int mm_advise(const MmSpace *space, uint64_t start, uint64_t length, uint64_t advice) {
    uint64_t mask = page_mask(space);
    if ((start & mask) || length > UINT64_MAX - mask) return -LINUX_EINVAL;
    uint64_t size = (length + mask) & ~mask;
    if (size > UINT64_MAX - start) return -LINUX_EINVAL;
    // 0 to 4 and 8 to 25 are the advice an unprivileged process may give.
    if (advice > MADV_COLLAPSE || (advice > MADV_DONTNEED && advice < MADV_FREE)) return -LINUX_EINVAL;
    if (!size) return 0;
    if (!mapped(space, start, size)) return -LINUX_ENOMEM;
    // Linux keeps locked memory resident: it refuses to drop it, except for MADV_DONTNEED_LOCKED.
    if ((advice == MADV_DONTNEED || advice == MADV_FREE) && touches(space->memory, start, size, GUEST_LOCKED))
        return -LINUX_EINVAL;
    if (discards(advice)) {
        exec_invalidate(space->memory, start, (size_t)size);
        guest_memory_lazy_drop(space->memory, start, size);
    }
    unsigned flag = advice == MADV_DONTFORK || advice == MADV_DOFORK ? GUEST_DONTFORK :
                    advice == MADV_WIPEONFORK || advice == MADV_KEEPONFORK ? GUEST_WIPEONFORK : 0;
    if (discards(advice) || advice == MADV_WIPEONFORK) {
        int error = prepare_snapshot_pages(space, start, size, advice);
        if (error) return error;
    }
    if (!flag) return space->host->advise(space, start, size, advice);
    return fork_advice(space, start, size, advice, flag,
                       advice == MADV_DONTFORK || advice == MADV_WIPEONFORK ? flag : 0);
}

// ---- Locked memory (mlock, mlockall) ------------------------------------------------------------

// Every mapping's GUEST_LOCKED becomes `set` (GUEST_LOCKED or 0).
static void mark_all_locked(GuestMemory *memory, unsigned set) {
    MmGapNode *node = gap_at(memory->region_root, 0);
    for (size_t i = 0; i < memory->region_count; ++i) {
        unsigned *perms = node ? &node->region.permissions : &memory->regions[i].permissions;
        if (node) node = node->next;
        if ((*perms & GUEST_LOCKED) != set && memory->regions_indexed)
            memory->regions_indexed |= REGION_RECOALESCE;
        *perms = (*perms & ~(unsigned)GUEST_LOCKED) | set;
    }
    mm_refresh_sums(memory->region_root); // the marks changed in place, under the tree's sums
    memory->stack.permissions = (memory->stack.permissions & ~(unsigned)GUEST_LOCKED) | set;
}

// The bytes of `region` in [start, end) when (its permissions & mask) == value, else 0.
static uint64_t region_bytes_where(const GuestRegion *region, uint64_t start, uint64_t end, unsigned mask,
                                   unsigned value) {
    uint64_t low = region->start.value > start ? region->start.value : start;
    uint64_t high = region->start.value + region->size < end ? region->start.value + region->size : end;
    return low < high && (region->permissions & mask) == value ? high - low : 0;
}

// The bytes of [start, start + size) mapped with (permissions & mask) == value, the main thread's
// stack included. An ordered list is entered at the first region that ends above `start` and left
// at the first that begins at `end` or above, so that a range costs what it touches; a loader's
// unordered list is walked whole.
static uint64_t range_bytes_where(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned mask,
                                  unsigned value) {
    uint64_t end = size > UINT64_MAX - start ? UINT64_MAX : start + size;
    uint64_t bytes = memory->stack.size ? region_bytes_where(&memory->stack, start, end, mask, value) : 0;
    int ordered = region_ordered(memory);
    const GuestRegion *r = ordered ? region_bound(memory, start, NULL, NULL) : guest_region_next(memory, NULL);
    for (; r && !(ordered && r->start.value >= end); r = guest_region_next(memory, r))
        bytes += region_bytes_where(r, start, end, mask, value);
    return bytes;
}

int mm_lock_future_ok(const GuestMemory *memory, uint64_t more, uint64_t limit) {
    if (limit == MM_LOCK_UNLIMITED) return 1;
    uint64_t locked = guest_locked_vm(memory);
    return more <= limit && locked <= limit - more;
}

int mm_lock(GuestMemory *memory, uint64_t start, uint64_t length, uint64_t flags, uint64_t limit) {
    uint64_t mask = memory->page_size - 1, first = start & ~mask, extra = start - first;
    if (length > UINT64_MAX - extra - mask) return -LINUX_EINVAL;
    uint64_t size = (length + extra + mask) & ~mask;
    if (size > UINT64_MAX - first) return -LINUX_EINVAL;
    if (flags && !limit) return -LINUX_EPERM;
    if (!size) return 0;
    if (guest_memory_prefix(memory, (GuestAddress){first}, (size_t)size, 0) != size) return -LINUX_ENOMEM;
    // What is locked in the range already is not counted twice (count_mm_mlocked_page_nr).
    if (flags && !mm_lock_future_ok(memory, size - range_bytes_where(memory, first, size, GUEST_LOCKED, GUEST_LOCKED),
                                    limit))
        return -LINUX_ENOMEM;
    unsigned set = flags ? GUEST_LOCKED : 0;
    int error = record(memory, first, size, RECORD_FLAGS, set, GUEST_LOCKED, no_object, 0, NULL, 0, (GuestMapping){0});
    if (!error && stack_overlap(memory, first, size) > 0)
        memory->stack.permissions = (memory->stack.permissions & ~(unsigned)GUEST_LOCKED) | set;
    // Populating the range (__mm_populate) fails on a page no access reaches.
    const unsigned access = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    if (!error && (flags & MM_LOCK_CURRENT) && !(flags & MM_LOCK_ONFAULT) && range_bytes_where(memory, first, size, access, 0))
        error = -LINUX_ENOMEM;
    return error;
}

int mm_lock_all(GuestMemory *memory, uint64_t flags, uint64_t limit) {
    if (flags && !limit) return -LINUX_EPERM;
    if ((flags & MM_LOCK_CURRENT) && limit != MM_LOCK_UNLIMITED && guest_total_vm(memory) > limit)
        return -LINUX_ENOMEM;
    memory->default_flags = (memory->default_flags & ~(unsigned)GUEST_LOCKED) |
                            (flags & MM_LOCK_FUTURE ? GUEST_LOCKED : 0);
    if (flags == MM_LOCK_FUTURE) return 0;
    mark_all_locked(memory, flags & MM_LOCK_CURRENT ? GUEST_LOCKED : 0);
    return 0;
}

void mm_forked(GuestMemory *memory) {
    memory->default_flags = 0;
    mark_all_locked(memory, 0);
}

// The mapping at `at` (a region, or the stack, private anonymous memory): its permissions and
// where it ends. 0 where nothing is mapped.
static int mapping_at(const GuestMemory *memory, uint64_t at, unsigned *permissions, uint64_t *end) {
    size_t index;
    GuestRegion region;
    if (mm_find_region(memory, at, &index)) {
        region = *guest_region_at(memory, index);
    } else if (memory->stack.size && at - memory->stack.start.value < memory->stack.size) {
        region = memory->stack;
        region.permissions |= GUEST_ANONYMOUS;
    } else {
        return 0;
    }
    *permissions = region.permissions;
    *end = region.start.value + region.size;
    return 1;
}

int mm_advise_discarding(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice, MmDiscard discard,
                         void *context) {
    if (advice != MADV_DONTNEED && advice != MADV_DONTNEED_LOCKED && advice != MADV_FREE && advice != MADV_REMOVE)
        return 0; // advice only
    const GuestMemory *memory = space->memory;
    uint64_t end = start + size;
    // What Linux refuses, it refuses before it discards anything here.
    for (uint64_t at = start, to; at < end; at = to) {
        unsigned permissions;
        if (!mapping_at(memory, at, &permissions, &to)) return -LINUX_ENOMEM;
        int shared = (permissions & GUEST_SHARED) != 0;
        // MADV_FREE takes private anonymous memory only. MADV_REMOVE frees the pages of a file a
        // mapping may write: none of private anonymous memory (EINVAL) or of a private or read-only
        // file mapping (EACCES), and a shared object's this host cannot (punching a hole).
        if (advice == MADV_FREE && (shared || !(permissions & GUEST_ANONYMOUS))) return -LINUX_EINVAL;
        if (advice == MADV_REMOVE) {
            if (!shared) return permissions & GUEST_ANONYMOUS ? -LINUX_EINVAL : -LINUX_EACCES;
            return permissions & GUEST_SHARED_NO_WRITE ? -LINUX_EACCES : -LINUX_EOPNOTSUPP;
        }
    }
    for (uint64_t at = start, to; at < end; at = to) {
        unsigned permissions = 0;
        if (!mapping_at(memory, at, &permissions, &to)) return -LINUX_ENOMEM; // as the first pass found
        if (to > end) to = end;
        if (permissions & GUEST_SHARED) continue; // the shared object's pages stay what it holds
        int error = discard(space, at, to - at, permissions & GUEST_ANONYMOUS ? MM_DISCARD_ANONYMOUS : MM_DISCARD_FILE,
                            mm_host_access(permissions), context);
        if (error) return error;
    }
    return 0;
}

int mm_sync(const MmSpace *space, uint64_t start, uint64_t length, uint64_t flags) {
    enum { MS_ASYNC = 1, MS_INVALIDATE = 2, MS_SYNC = 4 };
    const GuestMemory *memory = space->memory;
    uint64_t mask = page_mask(space);
    if ((flags & ~(uint64_t)(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) || (start & mask) ||
        ((flags & MS_ASYNC) && (flags & MS_SYNC)))
        return -LINUX_EINVAL;
    if (length > UINT64_MAX - mask) return -LINUX_ENOMEM;
    uint64_t size = (length + mask) & ~mask;
    if (!size) return 0;
    if (!mapped(space, start, size)) return -LINUX_ENOMEM;
    // Locked memory cannot be invalidated (Linux: EBUSY).
    if ((flags & MS_INVALIDATE) && touches(memory, start, size, GUEST_LOCKED)) return -LINUX_EBUSY;
    if (!space->host->sync) return 0;
    // Only shared file mappings have anything to write back.
    uint64_t end = start + size;
    for (const GuestRegion *p = guest_region_overlapping(memory, start, end, NULL); p;
         p = guest_region_overlapping(memory, start, end, p)) {
        GuestRegion region = *p;
        uint64_t low = region.start.value, high = low + region.size;
        if ((region.permissions & (GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_SHARED) continue;
        uint64_t from = low > start ? low : start, to = high < end ? high : end;
        int error = space->host->sync(space, from, to - from, flags);
        if (error) return error;
    }
    return 0;
}

int mm_mincore(const MmSpace *space, uint64_t start, uint64_t length, uint64_t vector) {
    const GuestMemory *memory = space->memory;
    uint64_t mask = page_mask(space);
    if (start & mask) return -LINUX_EINVAL;
    if (length > UINT64_MAX - mask) return -LINUX_ENOMEM;
    uint64_t size = (length + mask) & ~mask, pages = size / memory->page_size;
    if (!pages) return 0;
    if (!mapped(space, start, size)) return -LINUX_ENOMEM;
    if (guest_memory_prefix(memory, (GuestAddress){vector}, (size_t)pages, GUEST_WRITE) != pages)
        return -LINUX_EFAULT;
    guest_memory_fill(memory, vector, 1, (size_t)pages);
    return 0;
}

int mm_mincore_sparse(const GuestMemory *memory, uint64_t address, uint64_t length, uint64_t vector,
                      uint8_t incore_flag, uint8_t anon_flag) {
    if (!length) return 0;
    if (!guest_user_range((GuestAddress){address}, length)) return -LINUX_EINVAL;
    uint64_t page = memory->page_size, mask = page - 1;
    uint64_t start = address & ~mask, end = (address + length + mask) & ~mask;
    uint64_t count = (end - start) / page;
    if (count > SIZE_MAX || guest_memory_prefix(memory, (GuestAddress){vector}, (size_t)count, GUEST_WRITE) != count)
        return -LINUX_EFAULT;

    guest_memory_fill(memory, vector, anon_flag, (size_t)count);
    const GuestRegion *first_region = region_indexed(memory) ? region_bound(memory, start, NULL, NULL)
                                                             : guest_region_next(memory, NULL);
    for (const GuestRegion *region = first_region; region; region = guest_region_next(memory, region)) {
        uint64_t lo = region->start.value, hi = lo + region->size;
        if (lo >= end) {
            if (region_indexed(memory)) break;
            continue;
        }
        if (!region->size || hi <= start) continue;
        uint64_t first = lo > start ? (lo - start) / page : 0;
        uint64_t limit = hi < end ? (hi - start + mask) / page : count;
        int flags = incore_flag | ((region->permissions & GUEST_ANONYMOUS) ? anon_flag : 0);
        guest_memory_fill(memory, vector + first, flags, (size_t)(limit - first));
    }
    if (memory->stack.size) {
        uint64_t lo = memory->stack.start.value, hi = lo + memory->stack.size;
        if (hi > start && lo < end) {
            uint64_t first = lo > start ? (lo - start) / page : 0;
            uint64_t limit = hi < end ? (hi - start + mask) / page : count;
            guest_memory_fill(memory, vector + first, incore_flag | anon_flag, (size_t)(limit - first));
        }
    }
    return 0;
}

uint64_t mm_brk(const MmSpace *space, uint64_t start, uint64_t *brk, uint64_t request) {
    uint64_t mask = page_mask(space);
    if (!start || request < start || request > UINT64_MAX - mask) return *brk;
    uint64_t current_end = (*brk + mask) & ~mask, wanted_end = (request + mask) & ~mask;
    if (wanted_end > current_end) {
        uint64_t size = wanted_end - current_end;
        if (!in_window(space, current_end, size) || !mm_range_free(space->memory, current_end, size))
            return *brk;
        const unsigned permissions = GUEST_READ | GUEST_WRITE | GUEST_ANONYMOUS | space->memory->default_flags;
        if (space->host->map(space, current_end, size, mm_host_access(permissions), 0, NULL, 0) ||
            record_new(space, current_end, size, permissions) < 0)
            return *brk;
    } else if (wanted_end < current_end && unmap_range(space, wanted_end, current_end - wanted_end)) {
        return *brk;
    }
    *brk = request;
    return request;
}

// ---- A fork into another address space (mm_fork_copy) ---------------------------------------------

void mm_pages_touched(unsigned char *map, uint64_t page, uint64_t from, uint64_t to) {
    for (uint64_t i = from / page; from < to && i <= (to - 1) / page; ++i) map[i] = 0;
}

// How much of [start, start + size) lies on the host in one piece in `memory` (all of it without a
// window).
static uint64_t host_piece(const GuestMemory *memory, uint64_t start, uint64_t size) {
    return guest_memory_piece(memory, start, (size_t)size);
}

// The length from `start` on, at most `size`, that lies in one piece on the host in both memories.
static uint64_t common_piece(const GuestMemory *a, const GuestMemory *b, uint64_t start, uint64_t size) {
    uint64_t first = host_piece(a, start, size), second = host_piece(b, start, size);
    return first < second ? first : second;
}

// What a fork copies of a private mapping: every page; those of anonymous memory the parent touched
// (the others are zero in the child as they are); those of a file mapping the parent wrote (the others
// the child maps from the file, as the parent does).
enum { COPY_ALL, COPY_TOUCHED, COPY_WRITTEN };

// [start, start + size), in one piece on the host in both memories, but the pages `kind` leaves out.
static void copy_piece(const MmSpace *parent, const GuestMemory *child, uint64_t start, uint64_t size, int kind) {
    enum { BATCH = 512 };
    const unsigned char *from = guest_memory_data(parent->memory, start);
    uint64_t page = parent->memory->page_size;
    int (*which)(const MmSpace *, uint64_t, uint64_t, unsigned char *) =
        kind == COPY_TOUCHED ? parent->host->untouched : kind == COPY_WRITTEN ? parent->host->unwritten : NULL;
    if (!which || (kind == COPY_TOUCHED && size < 2 * page)) {
        guest_memory_write(child, start, from, (size_t)size);
        return;
    }
    unsigned char map[BATCH];
    for (uint64_t done = 0; done < size;) {
        uint64_t pages = (size - done) / page < BATCH ? (size - done) / page : BATCH;
        if (which(parent, start + done, pages * page, map)) memset(map, 0, sizeof(map));
        for (uint64_t i = 0; i < pages;) {
            if (map[i]) {
                ++i;
                continue;
            }
            uint64_t run = i;
            while (run < pages && !map[run]) ++run;
            guest_memory_write(child, start + done + i * page, from + done + i * page, (size_t)((run - i) * page));
            i = run;
        }
        done += pages * page;
    }
}

// The parent's readable bytes of [start, start + size) into the same addresses of the child, which
// maps them writable, but the pages `kind` leaves out.
static void copy_bytes(const MmSpace *child, const MmSpace *parent, uint64_t start, uint64_t size, int kind) {
    while (size) {
        uint64_t piece = common_piece(child->memory, parent->memory, start, size);
        if (!piece) break;
        copy_piece(parent, child->memory, start, piece, kind);
        start += piece;
        size -= piece;
    }
}

// A private region the guest may not read (PROT_NONE): Linux's fork copies its pages all the same,
// and the child sees them once it makes them readable. The pages `kind` keeps (those touched, or
// written of a file mapping's, or all of one the child has as anonymous memory) are made readable
// in the parent for the copy, a run at a time, and put back, as a debugger's forced read does
// (core/task/remote.c); the others need no copy. Without a host that tells which pages those are,
// none of anonymous memory is copied: a PROT_NONE reservation may be gigabytes of pages never
// touched. The parent's other threads run on meanwhile, and one that
// touches such a page during the copy is not stopped by it.
static int copy_hidden(const MmSpace *child, const MmSpace *parent, GuestRegion region, int kind) {
    enum { BATCH = 512 };
    int (*which)(const MmSpace *, uint64_t, uint64_t, unsigned char *) =
        kind == COPY_TOUCHED ? parent->host->untouched : kind == COPY_WRITTEN ? parent->host->unwritten : NULL;
    if (!which && kind != COPY_ALL) return 0;
    uint64_t page = parent->memory->page_size, start = region.start.value, size = region.size;
    unsigned access = mm_host_access(region.permissions), readable = mm_host_access(region.permissions | GUEST_READ);
    while (size) {
        uint64_t piece = common_piece(child->memory, parent->memory, start, size);
        if (!piece) break;
        for (uint64_t done = 0; done < piece;) {
            unsigned char map[BATCH];
            uint64_t pages = (piece - done) / page < BATCH ? (piece - done) / page : BATCH;
            if (!pages) break;
            if (!which || which(parent, start + done, pages * page, map)) memset(map, 0, sizeof(map));
            for (uint64_t i = 0; i < pages;) {
                if (map[i]) {
                    ++i;
                    continue;
                }
                uint64_t run = i;
                while (run < pages && !map[run]) ++run;
                uint64_t at = start + done + i * page, length = (run - i) * page;
                int error = parent->host->protect(parent, at, length, readable);
                if (error) return error;
                copy_piece(parent, child->memory, at, length, COPY_ALL);
                error = parent->host->protect(parent, at, length, access);
                if (error) return error;
                i = run;
            }
            done += pages * page;
        }
        start += piece;
        size -= piece;
    }
    return 0;
}

static int share_region(const MmSpace *child, const MmSpace *parent, uint64_t start, uint64_t size, unsigned access) {
    if (!child->host->share) return -LINUX_ENOSYS;
    while (size) {
        uint64_t piece = common_piece(child->memory, parent->memory, start, size);
        // A sparse child may have no band here until share creates it. Only the
        // parent needs an existing source span in that case.
        const GuestWindow *window = child->memory->window;
        if (!piece && window && window->high_window && start >= window->size)
            piece = host_piece(parent->memory, start, size);
        if (!piece) return -LINUX_EFAULT;
        int error = child->host->share(child, start, piece, access, parent, start);
        if (error) return error;
        start += piece;
        size -= piece;
    }
    return 0;
}

// One region of the parent's, or its stack (`stack`), into the child.
static int fork_region(const MmSpace *child, const MmSpace *parent, GuestRegion region, int stack) {
    region.permissions &= ~(unsigned)GUEST_LOCKED; // a fork child has no locked memory (mm_forked)
    uint64_t start = region.start.value, size = region.size;
    unsigned access = mm_host_access(region.permissions);
    int error;
    if (region.permissions & GUEST_SHARED) {
        error = share_region(child, parent, start, size, access);
    } else if (region.file && child->host->file_keep && parent->host->unwritten) {
        // A private file mapping: the file's pages again, and the parent's copy of each page it wrote.
        // A page the parent cannot read the child has as the file holds it.
        MmSource file = {.host_file = region.file->handle};
        error = child->host->map(child, start, size, GUEST_READ | GUEST_WRITE, MM_REPLACE, &file, region.file_offset);
        if (!error && (region.permissions & GUEST_READ)) copy_bytes(child, parent, start, size, COPY_WRITTEN);
        else if (!error) error = copy_hidden(child, parent, region, COPY_WRITTEN);
        if (!error && access != (GUEST_READ | GUEST_WRITE)) error = child->host->protect(child, start, size, access);
        // The child's mapping is of the file itself, whatever the parent's was (a copy of its bytes).
        region.permissions = (region.permissions & ~(unsigned)GUEST_FILE_PAGES) | file_pages(child, &file, region.permissions);
    } else {
        // A host that copies (MmHost.copy) copies whatever either allows: the region is mapped as it
        // is, so that a reservation that allows nothing (a terabyte of V8's) stays one in the child.
        // Else it is mapped writable for the copy, then given its access.
        const unsigned first = child->host->copy ? access : GUEST_READ | GUEST_WRITE;
        error = child->host->map(child, start, size, first, MM_REPLACE, NULL, 0);
        // A page in a snapshot's file has bytes whether or not the parent touched it.
        int kind = !(region.permissions & GUEST_SNAPSHOT_PAGES) && (stack || (region.permissions & GUEST_ANONYMOUS)) ? COPY_TOUCHED : COPY_ALL;
        if (!error && !(region.permissions & GUEST_WIPEONFORK) && child->host->copy)
            error = child->host->copy(child, start, size, parent);
        else if (!error && !(region.permissions & GUEST_WIPEONFORK) && (region.permissions & GUEST_READ))
            copy_bytes(child, parent, start, size, kind);
        else if (!error && !(region.permissions & GUEST_WIPEONFORK))
            error = copy_hidden(child, parent, region, kind);
        if (!error && access != first) error = child->host->protect(child, start, size, access);
        region.file = NULL; // the child's is anonymous memory
        region.permissions &= ~(unsigned)GUEST_HOST_PAGES;
    }
    if (error) return error;
    if (stack) {
        child->memory->stack = region;
        return 0;
    }
    // The objects are held by the host process (KernelProcessTable.self), which holds them already
    // for the parent: the hold is there, or the object is gone (a private image's).
    KernelObjects *objects = child->memory->objects;
    if (objects && kernel_object_valid(region.object)) kernel_object_hold(objects, region.object, objects->processes->self, 0);
    return record(child->memory, start, size, RECORD_MAP, region.permissions, 0, region.object, region.offset,
                  region.file, region.file_offset, region.mapping);
}

int mm_fork_copy(const MmSpace *child, const MmSpace *parent) {
    const GuestMemory *memory = parent->memory;
    child->memory->start_stack = memory->start_stack;
    child->memory->start_stack_size = memory->start_stack_size;
    child->memory->program = memory->program;
    // A window that grows (MmHost.grow) is as large as the parent's first.
    MmSpace larger;
    if (child->host->grow && child->high < parent->high) {
        if (child->host->grow(child, parent->high, &larger)) return -LINUX_ENOMEM;
        child = &larger;
    }
    for (const GuestRegion *p = guest_region_next(memory, NULL); p; p = guest_region_next(memory, p)) {
        GuestRegion region = *p;
        if (region.permissions & GUEST_DONTFORK) continue;
        int error = fork_region(child, parent, region, 0);
        if (error) return error;
    }
    if (memory->stack.size) return fork_region(child, parent, memory->stack, 1);
    return 0;
}

void mm_reset(const MmSpace *space) {
    if (!space || !space->memory) return;
    guest_memory_lazy_drop_all(space->memory);
    mm_unmap(space, space->low, space->high - space->low);
    space->memory->stack = (GuestRegion){0};
    space->memory->start_stack = (GuestAddress){0};
    space->memory->start_stack_size = 0;
    space->memory->program = (GuestProgramLayout){0};
}
