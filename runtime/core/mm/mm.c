#include "core/mm/mm.h"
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
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        if (addr >= r.start.value && addr - r.start.value < r.size) {
            if (out_index) *out_index = i;
            return 1;
        }
    }
    return 0;
}

int mm_range_free(const GuestMemory *memory, uint64_t start, uint64_t size) {
    if (!size || size > UINT64_MAX - start) return 0;
    uint64_t end = start + size;
    if (memory->stack.size) {
        uint64_t sl = memory->stack.start.value;
        uint64_t sh = sl + memory->stack.size;
        if (sl < end && sh > start) return 0;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        uint64_t rl = memory->regions[i].start.value;
        uint64_t rh = rl + memory->regions[i].size;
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
    if (out_perms) *out_perms = memory->regions[idx].permissions;
    return 0;
}

void mm_copy_readable(const GuestMemory *memory, void *dst_host, uint64_t src_guest, uint64_t bytes) {
    unsigned char *dst = (unsigned char *)dst_host;
    uint64_t end = src_guest + bytes;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion r = memory->regions[i];
        if (!(r.permissions & GUEST_READ)) continue;
        uint64_t rl = r.start.value, rh = rl + r.size;
        if (rl >= end || rh <= src_guest) continue;
        uint64_t from = rl > src_guest ? rl : src_guest;
        uint64_t to = rh < end ? rh : end;
        guest_memory_read(memory, from, dst + (from - src_guest), (size_t)(to - from));
    }
}

enum { RECORD_MAP, RECORD_UNMAP, RECORD_FLAGS };

static int by_start(const void *left, const void *right) {
    uint64_t a = ((const GuestRegion *)left)->start.value, b = ((const GuestRegion *)right)->start.value;
    return a < b ? -1 : a > b;
}

// Sorts `regions` by address and joins each region to the one before it when they touch and have
// the same permissions. Returns how many remain.
static size_t coalesce(GuestRegion *regions, size_t count) {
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
    for (size_t i = 0; i < count; ++i) {
        GuestRegion *last = used ? &regions[used - 1] : NULL;
        if (last && last->start.value + last->size == regions[i].start.value &&
            last->permissions == regions[i].permissions && kernel_object_same(last->object, regions[i].object) &&
            (!kernel_object_valid(last->object) || last->offset + last->size == regions[i].offset) &&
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
    for (size_t i = 0; (identity[0] || identity[1]) && i < memory->region_count; ++i) {
        MmFile *file = memory->regions[i].file;
        if (file && file->drop == host->file_drop && file->identity[0] == identity[0] &&
            file->identity[1] == identity[1]) {
            host->file_drop(handle);
            file_hold(file);
            return file;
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

// Rebuilds the region list with [start, end) changed by `mode`: mapped with permissions `bits`,
// unmapped, or with the bits in `mask` of each region there replaced by those of `bits`
// (RECORD_FLAGS). A region that straddles a bound splits in two, so the new list has at most two
// more entries than the old one. An object that no region names any more is let go of
// (core/instance/object.h), and a file that none names (MmFile).
static int record_change(GuestMemory *memory, uint64_t start, uint64_t size, int mode, unsigned bits, unsigned mask,
                         KernelObjectId object, uint64_t offset, MmFile *file, uint64_t file_offset,
                         int (*replace)(void *), void *context) {
    if (!size || size > UINT64_MAX - start) return -LINUX_EINVAL;
    uint64_t end = start + size;
    size_t count = memory->region_count;
    if (count > SIZE_MAX / sizeof(GuestRegion) - 3) return -LINUX_ENOMEM;
    GuestRegion *updated = malloc((count + 3) * sizeof(*updated));
    if (!updated) return -LINUX_ENOMEM;
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        GuestRegion r = memory->regions[i];
        uint64_t low = r.start.value, high = low + r.size;
        if (low >= end || high <= start) {
            updated[used++] = r;
            continue;
        }
        uint64_t from = low > start ? low : start, to = high < end ? high : end;
        if (low < from) updated[used++] = piece(r, low, from - low, r.permissions);
        if (mode == RECORD_FLAGS)
            updated[used++] = piece(r, from, to - from, (r.permissions & ~mask) | (bits & mask));
        if (high > to) updated[used++] = piece(r, to, high - to, r.permissions);
    }
    int named = 0; // whether a region named the object before (kernel_objects_listed)
    for (size_t i = 0; mode == RECORD_MAP && kernel_object_valid(object) && i < count && !named; ++i)
        named = kernel_object_same(memory->regions[i].object, object);
    if (mode == RECORD_MAP)
        updated[used++] = (GuestRegion){.start = {start}, .size = size, .permissions = bits, .object = object,
                                        .offset = kernel_object_valid(object) ? offset : 0, .file = file,
                                        .file_offset = file ? file_offset : 0};
    if (replace) {
        int error = replace(context);
        if (error) {
            free(updated);
            return error;
        }
    }
    GuestRegion *old = memory->regions;
    memory->regions = updated;
    memory->region_count = coalesce(updated, used);
    if (mode != RECORD_FLAGS) memory->size_published_to = 0;
    // Each region of the new list holds its file, then those of the old let go.
    for (size_t i = 0; i < memory->region_count; ++i) file_hold(updated[i].file);
    for (size_t i = 0; i < count; ++i) file_put(old[i].file);
    if (mode == RECORD_MAP) kernel_object_mapping_added(memory, object, bits);
    if (mode == RECORD_MAP && !named) kernel_objects_listed(memory, object);
    // The objects of what was replaced or unmapped.
    for (size_t i = 0; mode != RECORD_FLAGS && memory->objects && i < count; ++i) {
        uint64_t low = old[i].start.value, high = low + old[i].size;
        if (low < end && high > start) kernel_objects_unlisted(memory, old[i].object);
    }
    free(old);
    return 0;
}

static int record(GuestMemory *memory, uint64_t start, uint64_t size, int mode, unsigned bits, unsigned mask,
                  KernelObjectId object, uint64_t offset, MmFile *file, uint64_t file_offset) {
    return record_change(memory, start, size, mode, bits, mask, object, offset, file, file_offset, NULL, NULL);
}

int mm_replace_shared_object(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                             KernelObjectId object, int (*replace)(void *), void *context) {
    return record_change(memory, start, size, RECORD_MAP, permissions | GUEST_SHARED, 0,
                         object, 0, NULL, 0, replace, context);
}

static const KernelObjectId no_object;

int mm_record_map(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions) {
    return record(memory, start, size, RECORD_MAP, permissions, 0, no_object, 0, NULL, 0);
}

int mm_record_map_object(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                         KernelObjectId object, uint64_t offset) {
    return record(memory, start, size, RECORD_MAP, permissions, 0, object, offset, NULL, 0);
}

int mm_record_map_file(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                       KernelObjectId object, uint64_t offset, const MmSource *source, uint64_t source_offset) {
    MmFile *file = keep_file(space, source, permissions);
    int error = record(space->memory, start, size, RECORD_MAP, permissions, 0, object, offset, file, source_offset);
    file_put(file); // the region holds it now, or nothing does
    return error;
}

int mm_record_unmap(GuestMemory *memory, uint64_t start, uint64_t size) {
    return record(memory, start, size, RECORD_UNMAP, 0, 0, no_object, 0, NULL, 0);
}

int mm_record_protect(GuestMemory *memory, uint64_t start, uint64_t size, unsigned access) {
    return record(memory, start, size, RECORD_FLAGS, access, GUEST_READ | GUEST_WRITE | GUEST_EXEC, no_object, 0,
                  NULL, 0);
}

int mm_record_restrict(GuestMemory *memory, uint64_t start, uint64_t size, unsigned restrictions) {
    return record(memory, start, size, RECORD_FLAGS, restrictions, restrictions, no_object, 0, NULL, 0);
}

// What `region` takes from the layout: a shared mapping takes the whole granules it touches (mm.h).
static uint64_t taken_start(GuestRegion region) {
    return region.permissions & GUEST_SHARED ? region.start.value & ~(MM_GRANULE - 1) : region.start.value;
}

static uint64_t taken_end(GuestRegion region) {
    uint64_t end = region.start.value + region.size;
    if (!(region.permissions & GUEST_SHARED) || end > UINT64_MAX - (MM_GRANULE - 1)) return end;
    return (end + MM_GRANULE - 1) & ~(MM_GRANULE - 1);
}

static int takes(GuestRegion region, uint64_t start, uint64_t end) {
    return region.size && taken_start(region) < end && taken_end(region) > start;
}

// The highest multiple A of `alignment` in [low, high - size] such that the layout sees
// [A, A + size) free, or 0 when there is none.
static uint64_t find_free(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t size,
                          uint64_t alignment) {
    if (!size || high < low || size > high - low) return 0;
    uint64_t candidate = (high - size) & ~(alignment - 1);
    while (candidate >= low) {
        // Each collision rules out every fit down to the start of that reservation.
        // Descend as we go, so one pass skips a whole sorted run. Repeat only if we
        // moved, since the stack is separate and loader regions can be unordered.
        uint64_t before = candidate;
        for (size_t i = memory->region_count + 1; i; --i) {
            const GuestRegion *r = i > memory->region_count ? &memory->stack : &memory->regions[i - 1];
            if (!takes(*r, candidate, candidate + size)) continue;
            uint64_t bound = taken_start(*r);
            if (bound < size) return 0;
            candidate = (bound - size) & ~(alignment - 1);
            if (candidate < low) return 0;
        }
        if (candidate == before) return candidate;
    }
    return 0;
}

uint64_t mm_find_free(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t size) {
    return find_free(memory, low, high, size, memory->page_size);
}

// The bytes a mapping of `size` keeps free from its start when it starts on `alignment`, or 0
// when that does not fit in 64 bits.
static uint64_t span_of(uint64_t size, uint64_t alignment) {
    return size > UINT64_MAX - (alignment - 1) ? 0 : (size + alignment - 1) & ~(alignment - 1);
}

// Finds the place in [low, high) the layout gives a new mapping of `size` bytes that starts `lead`
// bytes (less than `alignment`) past a multiple of `alignment` and keeps the rest of its first and
// last `alignment` free: `hint` (rounded down to a multiple, plus `lead`) when that is free, else as
// high as possible. Calls `take` there, and again lower down while it returns -LINUX_EEXIST.
// Returns the address or a negative Linux errno.
static int64_t seek(const GuestMemory *memory, uint64_t hint, uint64_t low, uint64_t high, uint64_t size,
                    uint64_t alignment, uint64_t lead, MmTake take, void *context) {
    uint64_t span = size > UINT64_MAX - lead ? 0 : span_of(size + lead, alignment);
    hint &= ~(alignment - 1);
    if (span && hint >= low && hint <= high && span <= high - hint &&
        find_free(memory, hint, hint + span, span, alignment) == hint) {
        int error = take(context, hint + lead, size);
        if (error != -LINUX_EEXIST) return error ? error : (int64_t)(hint + lead);
    }
    for (;;) {
        uint64_t address = find_free(memory, low, high, span, alignment);
        if (!address) return -LINUX_ENOMEM;
        int error = take(context, address + lead, size);
        if (error != -LINUX_EEXIST) return error ? error : (int64_t)(address + lead);
        high = address;
    }
}

int64_t mm_place_with(const GuestMemory *memory, uint64_t hint, uint64_t size, MmTake take, void *context) {
    return seek(memory, hint, MM_ARENA, MM_ARENA_END, size, MM_GRANULE, 0, take, context);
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

static int mapped(const MmSpace *space, uint64_t start, uint64_t size) {
    return in_window(space, start, size) &&
           guest_memory_prefix(space->memory, (GuestAddress){start}, (size_t)size, 0) == size;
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
static void arena_of(const MmSpace *space, uint64_t *low, uint64_t *high) {
    if (space->use_window_arena) {
        *low = space->arena_low ? space->arena_low : space->low;
        *high = space->arena_end ? space->arena_end : space->high;
        return;
    }
    *low = space->low > MM_ARENA ? space->low : MM_ARENA;
    *high = space->high < MM_ARENA_END ? space->high : MM_ARENA_END;
}

// What was placed in `*space`'s arena [*low, *high) found no room for `size` bytes: where that arena
// reaches the top of a window the host can make larger (MmHost.grow), the window grows by as much
// (and a granule, for the placement's alignment and lead), `*space` becomes `larger` and [*low,
// *high) its arena. 1 when it did; once for each placement (`*space` is `larger` then).
static int enlarge(const MmSpace **space, MmSpace *larger, uint64_t size, uint64_t *low, uint64_t *high) {
    const MmSpace *now = *space;
    uint64_t room = size + MM_GRANULE;
    if (now == larger || !now->host->grow || *high != now->high || room < size || room > UINT64_MAX - now->high)
        return 0;
    if (now->host->grow(now, now->high + room, larger)) return 0;
    *space = larger;
    arena_of(larger, low, high);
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
        for (size_t i = 0; i < memory->region_count; ++i) {
            uint64_t region = memory->regions[i].start.value, region_end = region + memory->regions[i].size;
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

// Maps without replacing anything, at `hint` when that range is free and inside [low, high), else
// as high as possible there, `lead` bytes past a multiple of `alignment`; a range the host reports
// taken is skipped. Records nothing. Returns the address or a negative Linux errno.
static int64_t place(const MmSpace *space, uint64_t hint, uint64_t low, uint64_t high, uint64_t size,
                     uint64_t alignment, uint64_t lead, unsigned access, unsigned flags, const MmSource *source,
                     uint64_t offset) {
    NewMapping mapping = {space, access, flags, source, offset};
    // A hint in the part of the window above the arena that the host shares (MmSpace.shared_low)
    // is taken where it is free, as Linux takes any hint in the address space; where the host has
    // memory of its own, the mapping goes where the layout puts it. Below the arena a hint is not
    // taken: Windows has no room there, and the layout is the same on every host (mm.h).
    uint64_t span = size > UINT64_MAX - lead ? 0 : span_of(size + lead, alignment), at = hint & ~(alignment - 1);
    int shared = space->shared_low && at >= space->shared_low && at >= high;
    int window = space->use_window_arena && at >= low;
    if (hint && span && (shared || window) && at <= space->high && span <= space->high - at &&
        find_free(space->memory, at, at + span, span, alignment) == at) {
        int error = take_new(&mapping, at + lead, size);
        if (error != -LINUX_EEXIST) return error ? error : (int64_t)(at + lead);
    }
    return seek(space->memory, hint, low, high, size, alignment, lead, take_new, &mapping);
}

// Records the new mapping [start, start + size) the host made. When the list cannot take it, the
// mapping goes again, so that the host and the list still agree. A private mapping of a file names
// `file` (which the caller holds) from `file_offset` on.
static int64_t record_file(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                           KernelObjectId object, uint64_t offset, MmFile *file, uint64_t file_offset) {
    int error = record(space->memory, start, size, RECORD_MAP, permissions, 0, object, offset, file, file_offset);
    if (!error) return (int64_t)start;
    space->host->unmap(space, start, size);
    mm_record_unmap(space->memory, start, size);
    return error;
}

static int64_t record_object(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                             KernelObjectId object, uint64_t offset) {
    return record_file(space, start, size, permissions, object, offset, NULL, 0);
}

static int64_t record_new(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions) {
    return record_object(space, start, size, permissions, no_object, 0);
}

// record_object for a mapping the host made of `source` (NULL: anonymous memory) from `offset` on: a
// private one names the file (keep_file).
static int64_t record_source(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                             KernelObjectId object, uint64_t offset, const MmSource *source) {
    MmFile *file = keep_file(space, source, permissions);
    int64_t result = record_file(space, start, size, permissions, object, offset, file, offset);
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
    uint64_t low, high;
    arena_of(space, &low, &high);
    if (hint == MM_ARENA_PROGRAMS) hint = mm_program_hint(space);
    MmSpace larger;
    int64_t address;
    do address = seek(space->memory, hint, low, high, size, MM_GRANULE, 0, take, context);
    while (address == -LINUX_ENOMEM && enlarge(&space, &larger, size, &low, &high));
    return address;
}

int64_t mm_place(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions, int fixed) {
    uint64_t low, high, alignment = MM_GRANULE;
    if (fixed) {
        if (start > UINT64_MAX - size) return -LINUX_ENOMEM;
        low = start > space->low ? start : space->low;
        high = start + size < space->high ? start + size : space->high;
        alignment = space->memory->page_size;
    } else {
        arena_of(space, &low, &high);
    }
    MmSpace larger;
    int64_t address;
    do address = place(space, start, low, high, size, alignment, 0, mm_host_access(permissions), 0, NULL, 0);
    while (!fixed && address == -LINUX_ENOMEM && enlarge(&space, &larger, size, &low, &high));
    return address < 0 ? address : record_new(space, (uint64_t)address, size, permissions);
}

// mm_map's mapping of `object` (none for a mapping of no object), its arguments checked: at
// `start` (MAP_FIXED, LINUX_MAP_FIXED_NOREPLACE in `flags`) or where the layout puts it.
static int64_t map_new(const MmSpace *space, uint64_t start, uint64_t size, uint64_t offset, unsigned permissions,
                       uint64_t flags, const MmSource *source, KernelObjectId object) {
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
        return error ? error : record_source(space, start, size, permissions, object, offset, source);
    }
    uint64_t low, high;
    if ((flags & MAP_32BIT) && space->map_32bit_limit) {
        low = space->low;
        high = space->high < space->map_32bit_limit ? space->high : space->map_32bit_limit;
    } else {
        arena_of(space, &low, &high);
    }
    uint64_t alignment = alignment_of(space, permissions), lead = lead_of(permissions, offset);
    MmSpace larger;
    int64_t address;
    do address = place(space, start, low, high, size, alignment, lead, access, host_flags, source, offset);
    while (address == -LINUX_ENOMEM && size <= UINT64_MAX - lead && enlarge(&space, &larger, size + lead, &low, &high));
    if (address == -LINUX_ENOMEM && !(flags & MAP_32BIT) &&
        space->use_window_arena && space->arena_end && space->arena_end < space->high) {
        address = place(space, start, space->arena_end, space->high, size, alignment, lead,
                        access, host_flags, source, offset);
    }
    if (address < 0) return address;
    // A new view of a shared object can write code the engine translated from another view.
    if (permissions & GUEST_SHARED) exec_invalidate(space->memory, (uint64_t)address, (size_t)size);
    return record_source(space, (uint64_t)address, size, permissions, object, offset, source);
}

int mm_mmap_noreplace_collision(const MmSpace *space, const uint64_t args[6]) {
    const uint64_t flags = MAP_PRIVATE | LINUX_MAP_ANONYMOUS | LINUX_MAP_FIXED_NOREPLACE;
    uint64_t start = args[0], length = args[1], mask = page_mask(space);
    if (args[3] != flags || (args[5] & mask) || (args[2] & ~(uint64_t)PROT_MASK) ||
        (start & mask) || !length || length > UINT64_MAX - mask) return 0;
    uint64_t size = (length + mask) & ~mask;
    return in_window(space, start, size) && !mm_range_free(space->memory, start, size);
}

int64_t mm_map(const MmSpace *space, const uint64_t args[6], const MmSource *source) {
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
    } else if (offset > UINT64_MAX - size) {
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
        } else if (stack_overlap(memory, start, size)) {
            return -LINUX_ENOMEM;
        }
    }
    // A shared mapping is of an object of the instance (core/instance/object.h), which this process holds
    // while a region names it: a futex in it is one futex in every process that maps it
    // (core/event/futex.h), and a snapshot finds the tmpfs file it maps.
    KernelObjectId object = no_object;
    KernelObjectKey key = anonymous ? (KernelObjectKey){.kind = KERNEL_OBJECT_ANONYMOUS} : source->object;
    if (type != MAP_PRIVATE && memory->objects && key.kind != KERNEL_OBJECT_NONE) {
        int error = kernel_object_get(memory->objects, &key, &object);
        if (error) return error;
    }
    int64_t result = map_new(space, start, size, offset, permissions, flags, source, object);
    if (result < 0) kernel_objects_unlisted(memory, object);
    return result;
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
    if (!error && stack) {
        space->memory->stack.size = 0;
        space->memory->size_published_to = 0;
    }
    return error;
}

int mm_unmap(const MmSpace *space, uint64_t start, uint64_t length) {
    uint64_t mask = page_mask(space);
    if ((start & mask) || !length || length > UINT64_MAX - mask) return -LINUX_EINVAL;
    uint64_t size = (length + mask) & ~mask;
    if (!in_window(space, start, size)) return -LINUX_EINVAL;
    return unmap_range(space, start, size);
}

static int touches(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned flag);

int mm_protect(const MmSpace *space, uint64_t start, uint64_t length, uint64_t protection) {
    GuestMemory *memory = space->memory;
    uint64_t mask = page_mask(space);
    if ((start & mask) || (protection & ~(uint64_t)PROT_MASK)) return -LINUX_EINVAL;
    if (!length) return 0;
    if (length > UINT64_MAX - mask) return -LINUX_ENOMEM;
    uint64_t size = (length + mask) & ~mask;
    if (!mapped(space, start, size)) return -LINUX_ENOMEM;
    int stack = stack_overlap(memory, start, size);
    unsigned permissions = guest_permissions(protection);
    unsigned requested = permissions & (protection & 1 ? ~0u : ~(unsigned)GUEST_READ);
    unsigned forbidden = requested << GUEST_MAY_NOT_SHIFT;
    if (permissions & GUEST_WRITE) forbidden |= GUEST_SHARED_NO_WRITE;
    if (permissions) forbidden |= GUEST_NO_ACCESS;
    if (permissions & GUEST_EXEC) forbidden |= GUEST_NO_EXEC;
    if (forbidden && touches(memory, start, size, forbidden)) return -LINUX_EACCES;
    if (stack < 0) {
        int error = split_stack(memory);
        if (error) return error;
        stack = 0;
    }
    exec_invalidate(space->memory, start, (size_t)size);
    int error = space->host->protect(space, start, size, mm_host_access(permissions));
    if (error) return error;
    const unsigned access = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    if (stack) memory->stack.permissions = (memory->stack.permissions & ~access) | permissions;
    error = mm_record_protect(memory, start, size, permissions);
    if (!error) guest_memory_lazy_rearm(memory, start, size);
    return error;
}

// Moves the mapping [old, old + old_size), one region with `permissions`, to `target` (MREMAP_FIXED:
// replacing what is there) or else to a free range, and records the move. Returns the new address
// or a negative Linux errno. A private mapping of `file` (NULL: none) from `file_offset` on stays one
// where the host moves it; a copy is anonymous memory.
static int64_t relocate(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t new_size,
                        unsigned permissions, KernelObjectId object, uint64_t offset, MmFile *file,
                        uint64_t file_offset, uint64_t flags, uint64_t target) {
    GuestMemory *memory = space->memory;
    const MmHost *host = space->host;
    int fixed = (flags & LINUX_MREMAP_FIXED) != 0, keep = (flags & LINUX_MREMAP_DONTUNMAP) != 0;
    unsigned access = mm_host_access(permissions);
    uint64_t destination = target, low, high, alignment = alignment_of(space, permissions);
    arena_of(space, &low, &high);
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
        uint64_t lead = lead_of(permissions, old);
        uint64_t span = new_size > UINT64_MAX - lead ? 0 : span_of(new_size + lead, alignment);
        if (!fixed && span && !(destination = find_free(memory, low, high, span, alignment)) &&
            enlarge(&space, &larger, span, &low, &high))
            destination = find_free(memory, low, high, span, alignment);
        if (!fixed && (!span || !destination)) return -LINUX_ENOMEM;
        if (!fixed) destination += lead;
        error = host->move(space, old, old_size, destination, new_size, keep ? MM_KEEP_OLD : 0);
    } else {
        // The destination is mapped writable for the copy, then given the mapping's access.
        const unsigned writable = GUEST_READ | GUEST_WRITE;
        if (fixed) {
            error = host->map(space, target, new_size, writable, MM_REPLACE, NULL, 0);
        } else {
            int64_t placed;
            do placed = place(space, 0, low, high, new_size, alignment, 0, writable, 0, NULL, 0);
            while (placed == -LINUX_ENOMEM && enlarge(&space, &larger, new_size, &low, &high));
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
    }
    if (error && fixed) release_unowned(space, target, new_size);
    if (error) return error;
    // The destination is recorded before the old range goes, so that the host sees it in use.
    int64_t result = record_file(space, destination, new_size, permissions, object, offset,
                                 host->move ? file : NULL, file_offset);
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
    GuestRegion region = memory->regions[index];
    if (old_size > region.start.value + region.size - old) return -LINUX_EFAULT;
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
            error = space->host->move ? space->host->move(space, old, old_size, old, new_size, 0)
                                      : space->host->map(space, tail, grow, mm_host_access(permissions), 0, NULL, 0);
            if (!error) {
                // A file mapping the host grew goes on in the file; one it grew with new memory does not.
                MmFile *file = space->host->move ? region.file : NULL;
                error = record(memory, tail, grow, RECORD_MAP, permissions, 0, region.object,
                               region.offset + (tail - region.start.value), file,
                               region.file_offset + (tail - region.start.value));
                if (!error) return (int64_t)old;
                space->host->unmap(space, tail, grow);
                return error;
            }
        }
        if (!(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
    }
    // The file stays held while the old range goes.
    file_hold(region.file);
    int64_t moved = relocate(space, old, old_size, new_size, permissions, region.object,
                             region.offset + (old - region.start.value), region.file,
                             region.file_offset + (old - region.start.value), flags, target);
    file_put(region.file);
    return moved;
}

// Whether a region with `flag` overlaps [start, start + size).
static int touches(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned flag) {
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        if ((region.permissions & flag) && region.start.value < start + size && start < region.start.value + region.size)
            return 1;
    }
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
        for (size_t i = 0; i < memory->region_count; ++i) {
            GuestRegion region = memory->regions[i];
            if (region.start.value < start + size && start < region.start.value + region.size &&
                (region.permissions & (GUEST_ANONYMOUS | GUEST_SHARED)) != GUEST_ANONYMOUS)
                return -LINUX_EINVAL;
        }
    }
    int error = space->host->advise(space, start, size, advice);
    if (!error) error = record(memory, start, size, RECORD_FLAGS, set, flag, no_object, 0, NULL, 0);
    if (!error && stack) memory->stack.permissions = (memory->stack.permissions & ~flag) | set;
    return error;
}

// Advice that changes what memory holds: the engine drops what it derived from it.
static int discards(uint64_t advice) {
    return advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_REMOVE ||
           advice == MADV_DONTNEED_LOCKED;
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
    if (!flag) return space->host->advise(space, start, size, advice);
    return fork_advice(space, start, size, advice, flag,
                       advice == MADV_DONTFORK || advice == MADV_WIPEONFORK ? flag : 0);
}

// ---- Locked memory (mlock, mlockall) ------------------------------------------------------------

// Every mapping's GUEST_LOCKED becomes `set` (GUEST_LOCKED or 0).
static void mark_all_locked(GuestMemory *memory, unsigned set) {
    for (size_t i = 0; i < memory->region_count; ++i)
        memory->regions[i].permissions = (memory->regions[i].permissions & ~(unsigned)GUEST_LOCKED) | set;
    memory->stack.permissions = (memory->stack.permissions & ~(unsigned)GUEST_LOCKED) | set;
}

int mm_lock(GuestMemory *memory, uint64_t start, uint64_t length, int lock) {
    uint64_t mask = memory->page_size - 1, first = start & ~mask, extra = start - first;
    if (length > UINT64_MAX - extra - mask) return -LINUX_EINVAL;
    uint64_t size = (length + extra + mask) & ~mask;
    if (size > UINT64_MAX - first) return -LINUX_EINVAL;
    if (!size) return 0;
    if (guest_memory_prefix(memory, (GuestAddress){first}, (size_t)size, 0) != size) return -LINUX_ENOMEM;
    unsigned set = lock ? GUEST_LOCKED : 0;
    int error = record(memory, first, size, RECORD_FLAGS, set, GUEST_LOCKED, no_object, 0, NULL, 0);
    if (!error && stack_overlap(memory, first, size) > 0)
        memory->stack.permissions = (memory->stack.permissions & ~(unsigned)GUEST_LOCKED) | set;
    return error;
}

void mm_lock_all(GuestMemory *memory, uint64_t flags) {
    memory->default_flags = (memory->default_flags & ~(unsigned)GUEST_LOCKED) |
                            (flags & MM_LOCK_FUTURE ? GUEST_LOCKED : 0);
    if (flags == MM_LOCK_FUTURE) return;
    mark_all_locked(memory, flags & MM_LOCK_CURRENT ? GUEST_LOCKED : 0);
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
        region = memory->regions[index];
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
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        uint64_t low = region.start.value, high = low + region.size;
        if ((region.permissions & (GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_SHARED || low >= end || high <= start)
            continue;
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
    } else {
        error = child->host->map(child, start, size, GUEST_READ | GUEST_WRITE, MM_REPLACE, NULL, 0);
        int kind = stack || (region.permissions & GUEST_ANONYMOUS) ? COPY_TOUCHED : COPY_ALL;
        if (!error && !(region.permissions & GUEST_WIPEONFORK) && child->host->copy)
            error = child->host->copy(child, start, size, parent);
        else if (!error && !(region.permissions & GUEST_WIPEONFORK) && (region.permissions & GUEST_READ))
            copy_bytes(child, parent, start, size, kind);
        else if (!error && !(region.permissions & GUEST_WIPEONFORK))
            error = copy_hidden(child, parent, region, kind);
        if (!error && access != (GUEST_READ | GUEST_WRITE)) error = child->host->protect(child, start, size, access);
        region.file = NULL; // the child's is anonymous memory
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
                  region.file, region.file_offset);
}

int mm_fork_copy(const MmSpace *child, const MmSpace *parent) {
    const GuestMemory *memory = parent->memory;
    child->memory->start_stack = memory->start_stack;
    child->memory->start_stack_size = memory->start_stack_size;
    // A window that grows (MmHost.grow) is as large as the parent's first.
    MmSpace larger;
    if (child->host->grow && child->high < parent->high) {
        if (child->host->grow(child, parent->high, &larger)) return -LINUX_ENOMEM;
        child = &larger;
    }
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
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
}
