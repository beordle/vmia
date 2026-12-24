// A guest process's memory on a macOS host (window_memory.h): what core/mm/guest_window.h asks of
// the host, and the host's side of core/mm/mm.h for one address space, piece by piece as its window
// lays the guest's memory out on the host (guest_window_each_piece). host/linux/window_memory.c is
// the same on Linux; the differences are the host's calls: mach_vm_map for a reservation (no access,
// no memory, VM_INHERIT_COPY as a fork copies the rest), mach_vm_remap with VM_FLAGS_OVERWRITE where
// Linux's mremap puts a page of the tables in place at once, and no move of a mapping (core's
// mremap maps, copies and unmaps instead).

#include "window_memory.h"
#include "abi/guest_abi.h"
#include "host/posix/errno_map.h"
#include "core/instance/instance.h"
#include "core/instance/object.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <mach/mach.h>
#include "darwin_vm.h"
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

// ---- What core/mm/guest_window.h asks of the host ------------------------------------------------

static uintptr_t host_reserve(uint64_t size, uint64_t alignment) {
    mach_vm_address_t address = 0;
    if (mach_vm_map(mach_task_self(), &address, size, alignment - 1, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0, FALSE,
                    VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) != KERN_SUCCESS)
        return 0;
    return (uintptr_t)address;
}

// VM_FLAGS_FIXED without VM_FLAGS_OVERWRITE: only where nothing is.
static int host_reserve_at(uintptr_t at, uint64_t size) {
    mach_vm_address_t address = at;
    return mach_vm_map(mach_task_self(), &address, size, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0, FALSE,
                       VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) == KERN_SUCCESS ? 0 : -1;
}

static void *host_zeroed(uint64_t size) {
    void *memory = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return memory == MAP_FAILED ? NULL : memory;
}

// A fresh page, filled, put in place at once: mach_vm_remap with VM_FLAGS_OVERWRITE replaces the page
// that was there whole, as Linux's mremap does.
static void host_make_page(uintptr_t at, size_t size, int64_t fill) {
    int64_t *fresh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (fresh == MAP_FAILED) _exit(70); // no memory for a page of the window's tables
    for (size_t i = 0; i < size / 8; ++i) fresh[i] = fill;
    mach_vm_address_t target = at;
    vm_prot_t current, maximum;
    if (mach_vm_remap(mach_task_self(), &target, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                      (mach_vm_address_t)(uintptr_t)fresh, FALSE, &current, &maximum, VM_INHERIT_COPY) != KERN_SUCCESS)
        _exit(70);
    munmap(fresh, size);
}

static void host_yield(void) { sched_yield(); }

static void host_release(uintptr_t at, uint64_t size) { mach_vm_deallocate(mach_task_self(), at, size); }

// A Mac has address space to spare, but less than Linux's x86-64 (and an iPhone's is a few GiB):
// Chromium/V8/PartitionAlloc reserve many sparse multi-GiB cages and commit small subranges via
// mprotect; reserving 64 MiB groups avoids exhausting contiguous host VA holes while host_reserve_at
// still extends adjacent chunks seamlessly.
static GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed,
    .make_page = host_make_page, .yield = host_yield, .release = host_release,
    .group_bytes = UINT64_C(64) << 20,
};

// ---- The kinds of space ----------------------------------------------------------------------------

// A window's guest addresses start where Linux's mmap_min_addr does.
//
// The checkpoint reservation is a window whose view is all zero (guest_window_host gives the guest's
// own address, guest_window_each_piece one piece), at a fixed address so that a snapshot's addresses
// are the same on every Mac: 0x8000000000 (512 GiB), above where macOS puts a process's image, its
// libraries and its malloc zones' first memory, below its nano zone (96 TiB). 8 GiB, which is what it
// takes from the worker's own address space; a guest that needs more runs in a window. One per host
// process (`reserved_taken`, under its lock).
enum { WINDOW_LOW = 0x10000 };
static int reserved_taken;

#if defined(__aarch64__)
static uint64_t reserved_base(void) { return guest_abi_aarch64.arena_start; }
static uint64_t reserved_size(void) { return guest_abi_aarch64.arena_end - guest_abi_aarch64.arena_start; }
#else
static uint64_t reserved_base(void) { return guest_abi_x86_64.arena_start; }
static uint64_t reserved_size(void) { return guest_abi_x86_64.arena_end - guest_abi_x86_64.arena_start; }
#endif

static int window_host_init(void) {
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return -LINUX_EINVAL;
    window_host.page_size = (size_t)page;
    return 0;
}

static void set_up(DarwinGuestSpace *space, DarwinSpaceKind kind, uint64_t start, uint64_t end, uint64_t placements) {
    space->kind = kind;
    space->low = start;
    space->high = end;
    space->top = space->next = placements;
    // All managed spaces (RESERVED, LINEAR, CHUNKED, SUBPAGES) route VMA edits through core/mm,
    // so enable core/mm's O(log N) red-black gap tree index instead of O(N) linear VMA scans.
    space->memory.regions_index_disabled = 0;
    if (guest_window_active(&space->window.view)) space->memory.window = &space->window.view;
}

void darwin_space_init(DarwinGuestSpace *space, size_t page_size) {
    *space = (DarwinGuestSpace){.memory = {.page_size = page_size, .regions_index_disabled = 1}, .kind = DARWIN_SPACE_HOST};
}

int darwin_space_init_reserved(DarwinGuestSpace *space, size_t page_size) {
    darwin_space_init(space, page_size);
    int error = window_host_init();
    if (error) return error;
    // Only where the host has nothing.
    if (reserved_taken || host_reserve_at((uintptr_t)reserved_base(), reserved_size())) return -LINUX_ENOMEM;
    reserved_taken = 1;
    set_up(space, DARWIN_SPACE_RESERVED, reserved_base(), reserved_base() + reserved_size(),
           reserved_base() + reserved_size());
    return 0;
}

enum { SUBPAGE = 1 << GUEST_WINDOW_PAGE_SHIFT };

// Consecutive guest pages in the same host mapping share an extent, including a
// reservation that has no resident pages. Splitting an extent keeps the host view
// alive until its final extent is gone.
typedef struct {
    _Atomic size_t refs;
    void *base;
    size_t size;
    off_t offset;
    int fd;
    int flags;
} DarwinSubpageBacking;

typedef struct {
    uint64_t start, end;
    uintptr_t bytes;
    DarwinSubpageBacking *backing;
} DarwinSubpageExtent;

typedef struct DarwinSubpageMappings {
    DarwinSubpageExtent *extents;
    size_t count, capacity;
} DarwinSubpageMappings;

// First extent whose end is above guest, or count.
static size_t subpage_find(const DarwinSubpageMappings *mappings, uint64_t guest) {
    size_t low = 0, high = mappings->count;
    while (low < high) {
        size_t index = low + (high - low) / 2;
        if (mappings->extents[index].end <= guest) low = index + 1;
        else high = index;
    }
    return low;
}

static uintptr_t subpage_host(const void *context, uint64_t guest) {
    const DarwinSubpageMappings *mappings = context;
    size_t index = subpage_find(mappings, guest);
    if (index == mappings->count) return 0;
    const DarwinSubpageExtent *extent = &mappings->extents[index];
    return guest >= extent->start ? extent->bytes + (guest - extent->start) : 0;
}

static uint64_t subpage_piece(const void *context, uint64_t guest, uint64_t size) {
    const DarwinSubpageMappings *mappings = context;
    size_t index = subpage_find(mappings, guest);
    if (index == mappings->count) return size;
    const DarwinSubpageExtent *extent = &mappings->extents[index];
    uint64_t end = guest < extent->start ? extent->start : extent->end;
    return size < end - guest ? size : end - guest;
}

static void position_subpages(DarwinGuestSpace *space, uint64_t base) {
    space->arena = base;
    set_up(space, DARWIN_SPACE_SUBPAGES, WINDOW_LOW, DARWIN_HV_EL0_END, base + reserved_size());
}

int darwin_space_init_subpages(DarwinGuestSpace *space) {
    darwin_space_init(space, SUBPAGE);
    int error = window_host_init();
    if (error) return error;
    space->subpage_mappings = calloc(1, sizeof(*space->subpage_mappings));
    if (!space->subpage_mappings) return -LINUX_ENOMEM;
    space->window.view = (GuestWindow){.subpages = subpage_host, .subpage_piece = subpage_piece,
                                     .subpage_context = space->subpage_mappings, .size = DARWIN_HV_EL0_END};
    position_subpages(space, reserved_base());
    return 0;
}

int darwin_space_become_subpages(DarwinGuestSpace *space) {
    struct KernelObjects *objects = space->memory.objects;
    void *space_owner = space->owner;
    darwin_space_fit(space, 1); // the checkpoint reservation is let go of
    darwin_space_destroy(space);
    darwin_advice_release(&space->advice);
    int error = darwin_space_init_subpages(space);
    space->memory.objects = objects;
    space->owner = space_owner;
    return error;
}

void darwin_space_set_machine(DarwinGuestSpace *space, GuestMachine machine) {
    enum { COMPAT32_STACK_GAP = 128 << 20 }; // above the arena, as Linux's
    if (machine == GUEST_AARCH32) {
        space->memory.page_size = SUBPAGE;
        set_up(space, DARWIN_SPACE_SUBPAGES, WINDOW_LOW, GUEST_AARCH32_TASK_SIZE, GUEST_AARCH32_TASK_SIZE - COMPAT32_STACK_GAP);
        space->arena_low = space->low;
        space->lib_hint_low = space->lib_hint_high = 0;
    } else {
        space->memory.page_size = guest_abi_aarch64.page_size;
        position_subpages(space, space->arena);
        space->arena_low = 0;
    }
}

void darwin_space_randomize(DarwinGuestSpace *space, const Instance *instance) {
    if (space->kind != DARWIN_SPACE_SUBPAGES || space->memory.region_count || space->memory.stack.size) return;
    uint32_t bits = instance && instance->mmap_rnd_bits ? atomic_load(instance->mmap_rnd_bits) : 0;
    if (!bits) bits = KERNEL_ASLR_BITS_DEFAULT;
    uint64_t random;
    arc4random_buf(&random, sizeof(random));
    position_subpages(space, reserved_base() + (random & ((UINT64_C(1) << bits) - 1)) * SUBPAGE);
}

static int subpage_range(const DarwinGuestSpace *space, uint64_t start, uint64_t size) {
    // The window's end, not the program's: ARM's vectors page lies above its TASK_SIZE.
    const uint64_t end = space->window.view.size;
    return start >= space->low && start <= end && size <= end - start &&
           !((start | size) & (SUBPAGE - 1));
}

static void subpage_hold(DarwinSubpageBacking *backing) {
    atomic_fetch_add_explicit(&backing->refs, 1, memory_order_relaxed);
}

static void subpage_put(DarwinSubpageBacking *backing) {
    if (atomic_fetch_sub_explicit(&backing->refs, 1, memory_order_acq_rel) != 1) return;
    munmap(backing->base, backing->size);
    if (backing->fd >= 0) close(backing->fd);
    free(backing);
}

static int subpage_reserve(DarwinSubpageMappings *mappings, size_t needed) {
    if (needed <= mappings->capacity) return 0;
    size_t capacity = mappings->capacity ? 2 * mappings->capacity : 32;
    if (capacity < needed) capacity = needed;
    if (capacity > SIZE_MAX / sizeof(*mappings->extents)) return -LINUX_ENOMEM;
    DarwinSubpageExtent *extents = realloc(mappings->extents, capacity * sizeof(*extents));
    if (!extents) return -LINUX_ENOMEM;
    mappings->extents = extents;
    mappings->capacity = capacity;
    return 0;
}

// Remove the overlapping extents, keeping the fragments outside the range and
// optionally taking ownership of one replacement extent. Allocation precedes mutation.
static int subpage_replace(DarwinSubpageMappings *mappings, uint64_t start, uint64_t end,
                           const DarwinSubpageExtent *replacement) {
    size_t first = subpage_find(mappings, start), last = subpage_find(mappings, end - 1);
    DarwinSubpageExtent *extents = mappings->extents;
    if (last < mappings->count && extents[last].start < end) ++last;
    DarwinSubpageExtent kept[3];
    size_t count = 0;
    if (first < last && extents[first].start < start) {
        kept[count] = extents[first];
        kept[count++].end = start;
    }
    if (replacement) kept[count++] = *replacement;
    if (first < last && extents[last - 1].end > end) {
        kept[count] = extents[last - 1];
        kept[count].bytes += end - kept[count].start;
        kept[count++].start = end;
    }
    size_t needed = mappings->count - (last - first) + count;
    int error = subpage_reserve(mappings, needed);
    if (error) return error;
    extents = mappings->extents;
    for (size_t i = 0; i < count; ++i)
        if (!replacement || kept[i].start != start) subpage_hold(kept[i].backing);
    for (size_t i = first; i < last; ++i) subpage_put(extents[i].backing);
    if (last < mappings->count)
        memmove(&extents[first + count], &extents[last], (mappings->count - last) * sizeof(*extents));
    if (count) memcpy(&extents[first], kept, count * sizeof(*extents));
    mappings->count = needed;
    return 0;
}

static int subpage_unmap(DarwinGuestSpace *space, uint64_t start, uint64_t size) {
    if (size > UINT64_MAX - start || (start | size) & (SUBPAGE - 1)) return -LINUX_EINVAL;
    return size ? subpage_replace(space->subpage_mappings, start, start + size, NULL) : 0;
}

static void subpage_destroy(DarwinSubpageMappings *mappings) {
    for (size_t i = 0; i < mappings->count; ++i) subpage_put(mappings->extents[i].backing);
    free(mappings->extents);
    free(mappings);
}

static int subpage_map(DarwinGuestSpace *space, uint64_t start, uint64_t size, int flags, int fd, off_t offset) {
    if (!subpage_range(space, start, size) || !size || offset < 0 || (offset & (SUBPAGE - 1)))
        return -LINUX_EINVAL;
    size_t mask = window_host.page_size - 1;
    size_t lead = (size_t)offset & mask;
    if (size > SIZE_MAX - lead - mask) return -LINUX_ENOMEM;
    size_t span = (size_t)(lead + size + mask) & ~mask;
    off_t aligned = offset - (off_t)lead;
    DarwinSubpageBacking *backing = malloc(sizeof(*backing));
    if (!backing) return -LINUX_ENOMEM;
    int kept = fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : -1;
    if (fd >= 0 && kept < 0) {
        free(backing);
        return -linux_errno_from_posix(errno);
    }
    // EL0 permissions are established by Stage-1. A private host view must be writable
    // for a later private write even if the file descriptor is read-only.
    int protection = PROT_READ | PROT_WRITE;
    if (fd >= 0 && (flags & MAP_SHARED)) {
        int status = fcntl(fd, F_GETFL);
        if (status < 0) {
            int error = errno;
            close(kept);
            free(backing);
            return -linux_errno_from_posix(error);
        }
        if ((status & O_ACCMODE) == O_RDONLY) protection = PROT_READ;
    }
    void *base = mmap(NULL, span, protection, flags, fd, aligned);
    if (base == MAP_FAILED) {
        int error = errno;
        if (kept >= 0) close(kept);
        free(backing);
        return -linux_errno_from_posix(error);
    }
    *backing = (DarwinSubpageBacking){.base = base, .size = span, .offset = aligned, .fd = kept, .flags = flags};
    atomic_init(&backing->refs, 1);
    DarwinSubpageExtent extent = {.start = start, .end = start + size, .bytes = (uintptr_t)base + lead,
                                  .backing = backing};
    int error = subpage_replace(space->subpage_mappings, start, start + size, &extent);
    if (error) subpage_put(backing);
    return error;
}

// Only the kind changes: what owns the space, and the files it keeps, stay.
void darwin_space_fit(DarwinGuestSpace *space, int fixed) {
    if (space->kind == DARWIN_SPACE_RESERVED && space->size) return; // owned in-process clone
    int reserve = space->snapshots && !fixed;
    if (space->kind == DARWIN_SPACE_RESERVED && !reserve) {
        host_release((uintptr_t)reserved_base(), reserved_size());
        reserved_taken = 0;
        space->kind = DARWIN_SPACE_HOST;
        space->low = space->high = space->top = space->next = 0;
    } else if (space->kind == DARWIN_SPACE_HOST && reserve) {
        // Not where the host has memory of its own, or another space of this host process has it.
        if (window_host_init() || reserved_taken || host_reserve_at((uintptr_t)reserved_base(), reserved_size())) return;
        reserved_taken = 1;
        set_up(space, DARWIN_SPACE_RESERVED, reserved_base(), reserved_base() + reserved_size(),
               reserved_base() + reserved_size());
    }
}

int darwin_space_init_linear(DarwinGuestSpace *space, size_t page_size, uint64_t size) {
    darwin_space_init(space, page_size);
    if (!size || (size & (GUEST_WINDOW_ALIGN - 1))) return -LINUX_EINVAL;
    int error = window_host_init();
    if (!error) error = guest_window_linear(&space->window, &window_host, size);
    if (error) return error;
    space->size = size;
    set_up(space, DARWIN_SPACE_LINEAR, WINDOW_LOW, size, size);
    return 0;
}

int darwin_space_init_chunked(DarwinGuestSpace *space, size_t page_size, unsigned shift, uint64_t arena) {
    darwin_space_init(space, page_size);
    int error = window_host_init();
    if (!error) error = guest_window_chunked_init(&space->window, &window_host, shift, arena);
    if (error) return error;
    space->shift = shift;
    space->arena = arena;
    set_up(space, DARWIN_SPACE_CHUNKED, WINDOW_LOW, (UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS) - window_host.page_size,
           space->window.arena_end);
    return 0;
}

int darwin_space_init_like(DarwinGuestSpace *space, const DarwinGuestSpace *model) {
    size_t page = model->memory.page_size;
    switch (model->kind) {
    case DARWIN_SPACE_LINEAR: return darwin_space_init_linear(space, page, model->size);
    case DARWIN_SPACE_CHUNKED: return darwin_space_init_chunked(space, page, model->shift, model->arena);
    case DARWIN_SPACE_SUBPAGES: {
        int error = darwin_space_init_subpages(space);
        if (!error) {
            position_subpages(space, model->arena);
            // A 32-bit program's bounds and page (darwin_space_set_machine).
            space->memory.page_size = page;
            space->high = model->high;
            space->top = space->next = model->top;
            space->arena_low = model->arena_low;
            space->lib_hint_low = model->lib_hint_low;
            space->lib_hint_high = model->lib_hint_high;
        }
        return error;
    }
    case DARWIN_SPACE_RESERVED: {
        // An in-process clone of the checkpoint reservation (e.g. hv_aarch64 fork): same guest
        // virtual range [reserved_base(), +reserved_size()) backed by its own host reservation,
        // so guest pointers stay identical across parent and child while Stage-1 MMU isolates them.
        darwin_space_init(space, page);
        int error = window_host_init();
        if (error) return error;
        uint64_t rbase = reserved_base(), rsize = reserved_size();
        uintptr_t backing = host_reserve(rsize, GUEST_WINDOW_ALIGN);
        if (!backing) return -LINUX_ENOMEM;
        space->window.view = (GuestWindow){
            .base = backing - (uintptr_t)rbase,
            .size = rbase + rsize,
        };
        space->window.host = &window_host;
        space->size = (uint64_t)backing; // non-zero marks an owned host backing for destroy
        space->snapshots = model->snapshots;
        set_up(space, DARWIN_SPACE_RESERVED, rbase, rbase + rsize, rbase + rsize);
        return 0;
    }
    default: darwin_space_init(space, page); return -LINUX_ENOTSUP;
    }
}

void darwin_space_destroy(DarwinGuestSpace *space) {
    if (space->kind == DARWIN_SPACE_SUBPAGES) {
        kernel_objects_forget(&space->memory);
        subpage_destroy(space->subpage_mappings);
        mm_regions_release(&space->memory);
        *space = (DarwinGuestSpace){0};
        return;
    }
    if (space->kind == DARWIN_SPACE_RESERVED && space->size) {
        kernel_objects_forget(&space->memory);
        mm_regions_release(&space->memory);
        space->memory.stack = (GuestRegion){0};
        space->memory.window = NULL;
        darwin_advice_release(&space->advice);
        host_release((uintptr_t)space->size, reserved_size());
        space->size = 0;
        space->window = (GuestWindowTables){0};
        space->kind = DARWIN_SPACE_HOST;
        space->memory.regions_index_disabled = 1;
        return;
    }
    if (space->kind != DARWIN_SPACE_LINEAR && space->kind != DARWIN_SPACE_CHUNKED) return;
    // What the guest mapped goes with the window's reservations: only the objects its regions name
    // are let go of here.
    kernel_objects_forget(&space->memory);
    mm_regions_release(&space->memory);
    space->memory.stack = (GuestRegion){0};
    space->memory.window = NULL;
    darwin_advice_release(&space->advice);
    guest_window_destroy(&space->window);
    space->kind = DARWIN_SPACE_HOST;
    space->memory.regions_index_disabled = 1;
}

int darwin_space_forked(DarwinGuestSpace *child, const DarwinGuestSpace *parent) {
    child->next = parent->next;
    child->arena_low = parent->arena_low;
    child->arena_end = parent->arena_end;
    return darwin_advice_forked(&child->advice, &parent->advice);
}

int darwin_space_managed(const DarwinGuestSpace *space) { return space->kind != DARWIN_SPACE_HOST; }

int darwin_space_identity(const DarwinGuestSpace *space) {
    return space->kind == DARWIN_SPACE_RESERVED && !space->size;
}

const GuestWindow *darwin_space_window(const DarwinGuestSpace *space) {
    return guest_window_active(&space->window.view) ? &space->window.view : NULL;
}

int darwin_space_table_fault(DarwinGuestSpace *space, uintptr_t address) {
    return guest_window_table_fault(&space->window, address);
}

// ---- Pieces --------------------------------------------------------------------------------------

static int host_protection(unsigned access) {
    return (access & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// Back to the reservation: no access, and no memory once the pages it had go.
static int reserve(void *address, size_t size) {
    return mmap(address, size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED
               ? -linux_errno_from_posix(errno) : 0;
}

typedef struct {
    int protection, flags, fd;
    off_t offset;
    uint64_t start;
} MapPiece;

static int map_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    const MapPiece *map = context;
    off_t offset = map->fd >= 0 ? map->offset + (off_t)(guest - map->start) : 0;
    return mmap(host, (size_t)size, map->protection, map->flags | MAP_FIXED, map->fd, offset) == MAP_FAILED
               ? -linux_errno_from_posix(errno) : 0;
}

static int unmap_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest, (void)context;
    return reserve(host, (size_t)size);
}

// [start, start + size) reserved again.
static int unmap_range(DarwinGuestSpace *space, uint64_t start, uint64_t size) {
    if (space->kind == DARWIN_SPACE_SUBPAGES) return subpage_unmap(space, start, size);
    darwin_advice_unmapped(&space->advice, start, size);
    return guest_window_each_piece(&space->window.view, start, size, unmap_piece, NULL);
}

// [start, start + size) mapped as mmap(2) maps, piece by piece, its chunks given slots first; a
// private file mapping's file kept for madvise (guest_advice.h).
static int map_range(DarwinGuestSpace *space, uint64_t start, uint64_t size, int protection, int flags, int fd,
                     off_t offset) {
    if (space->kind == DARWIN_SPACE_SUBPAGES) return subpage_map(space, start, size, flags, fd, offset);
    int error = guest_window_give_slots(&space->window, start, size);
    if (error) return error;
    MapPiece map = {protection, flags, fd, offset, start};
    error = guest_window_each_piece(&space->window.view, start, size, map_piece, &map);
    if (!error) error = darwin_advice_mapped(&space->advice, start, size, fd, !(flags & MAP_SHARED), (uint64_t)offset);
    if (error) unmap_range(space, start, size);
    return error;
}

static int protect_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    return mprotect(host, (size_t)size, *(const int *)context) ? -linux_errno_from_posix(errno) : 0;
}

// Linux's msync flags (MS_ASYNC 1, MS_INVALIDATE 2, MS_SYNC 4) as the host's.
static int sync_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest;
    uint64_t flags = *(const uint64_t *)context;
    int native = (flags & 1 ? MS_ASYNC : 0) | (flags & 2 ? MS_INVALIDATE : 0) | (flags & 4 ? MS_SYNC : 0);
    return native && msync(host, (size_t)size, native) ? -linux_errno_from_posix(errno) : 0;
}

// ---- The loader's mappings -------------------------------------------------------------------------

void *darwin_space_map(DarwinGuestSpace *space, void *hint, size_t size, int protection, int flags, int fd,
                       off_t offset) {
    if (!darwin_space_managed(space)) return mmap(hint, size, protection, flags, fd, offset);
    uint64_t mask = space->memory.page_size - 1, start = (uintptr_t)hint;
    if (!size || size > space->high - space->low) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    int took_top = 0;
    if (!(flags & MAP_FIXED)) {
        uint64_t aligned = (size + mask) & ~mask;
        uint64_t base = space->kind == DARWIN_SPACE_SUBPAGES ? space->arena : space->low;
        if (start >= base && start <= space->next && aligned <= space->next - start && !(start & mask)) {
            // Honor caller's non-fixed placement hint (e.g. main PIE at space->arena) without lowering top cursor.
        } else {
            if (aligned > space->next - base) {
                errno = ENOMEM;
                return MAP_FAILED;
            }
            start = space->next - aligned;
            took_top = 1;
        }
    }
    if (start < space->low || start > space->high - size || (start & mask)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    errno = 0;
    int error = map_range(space, start, size, protection, flags & ~MAP_FIXED, fd, offset);
    if (error) {
        if (!errno) errno = error == -LINUX_ENOMEM ? ENOMEM : EINVAL; // else the host's call's own
        return MAP_FAILED;
    }
    if (took_top) space->next = start; // a fixed or bottom-hinted program leaves the top-down cursor intact
    return (void *)(uintptr_t)start;
}

int darwin_space_unmap(DarwinGuestSpace *space, void *address, size_t size) {
    if (!darwin_space_managed(space)) return munmap(address, size);
    return unmap_range(space, (uintptr_t)address, size) ? -1 : 0; // errno the host's
}

void *darwin_space_at(const DarwinGuestSpace *space, uint64_t guest) {
    return (void *)guest_window_host(&space->window.view, guest);
}

int darwin_space_protect(DarwinGuestSpace *space, uint64_t guest, size_t size, int protection) {
    if (space->kind == DARWIN_SPACE_SUBPAGES) return 0;
    return mprotect(darwin_space_at(space, guest), size, protection);
}

void darwin_space_reset(DarwinGuestSpace *space) {
    if (darwin_space_managed(space) && !space->memory.region_count && !space->memory.stack.size)
        space->next = space->top;
}

// ---- MmHost --------------------------------------------------------------------------------------

static DarwinGuestSpace *owner(const MmSpace *space) { return space->context; }

static int window_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                      const MmSource *source, uint64_t offset) {
    int fd = source ? (int)source->host_file : -1;
    if (source && source->contents) {
        // A packed file has bytes but no Darwin fd. The final partial page
        // keeps the zero tail of its anonymous mapping. Copy across slots
        // before exposing the requested protections to the guest.
        DarwinGuestSpace *self = owner(space);
        int native = MAP_ANON | (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE);
        int error = map_range(self, start, size, PROT_READ | PROT_WRITE, native, -1, 0);
        if (error) return error;
        if (offset < source->length) {
            uint64_t length = source->length - offset;
            if (length > size) length = size;
            for (uint64_t done = 0; done < length;) {
                size_t piece = guest_window_piece(&self->window.view, start + done, length - done);
                memcpy(darwin_space_at(self, start + done), (const char *)source->contents + offset + done, piece);
                done += piece;
            }
        }
        int protection = host_protection(access);
        if (protection != (PROT_READ | PROT_WRITE))
            error = guest_window_each_piece(&self->window.view, start, size, protect_piece, &protection);
        if (error) unmap_range(self, start, size);
        return error;
    }
    if (source && fd < 0) return -LINUX_ENOTSUP;
    if (owner(space)->kind == DARWIN_SPACE_SUBPAGES && source && source->immutable_file)
        flags &= ~MM_SHARED; // HV must wire a writable host view even for a read-only Stage-2 mapping.
    // Lazy chunk-slot allocation for PROT_NONE anonymous reservations in a chunked window:
    // unbacked chunks already fault on access (zero host VA / RAM), while any already-backed
    // sub-range is reset to PROT_NONE via unmap_range(). Promoting to readable/writable via
    // window_protect() or overwriting via MAP_FIXED allocates chunk slots on demand.
    if (!access && fd < 0 && !(flags & MM_SHARED) && owner(space)->kind == DARWIN_SPACE_CHUNKED)
        return unmap_range(owner(space), start, size);
    int native = (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (fd < 0 ? MAP_ANON : 0);
    return map_range(owner(space), start, size, host_protection(access), native, fd, (off_t)offset);
}

static int window_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    return unmap_range(owner(space), start, size);
}

static int window_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    if (owner(space)->kind == DARWIN_SPACE_SUBPAGES) return 0;
    DarwinGuestSpace *self = owner(space);
    if (access && self->kind == DARWIN_SPACE_CHUNKED) {
        int error = guest_window_give_slots(&self->window, start, size);
        if (error) return error;
    }
    int protection = host_protection(access);
    return guest_window_each_piece(&self->window.view, start, size, protect_piece, &protection);
}

static int window_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    if (owner(space)->kind == DARWIN_SPACE_SUBPAGES) {
        size_t mask = window_host.page_size - 1;
        uintptr_t previous = 0;
        for (uint64_t at = start; at < start + size; at += SUBPAGE) {
            uintptr_t host = guest_window_host(&owner(space)->window.view, at) & ~mask;
            if (!host || host == previous) continue;
            int error = sync_piece((void *)host, at, window_host.page_size, &flags);
            if (error) return error;
            previous = host;
        }
        return 0;
    }
    return guest_window_each_piece(&owner(space)->window.view, start, size, sync_piece, &flags);
}

static int window_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    DarwinGuestSpace *self = owner(space);
    if (self->kind != DARWIN_SPACE_SUBPAGES)
        return darwin_advice_advise(&self->advice, &self->window.view, space, start, size, advice);
    switch (advice) {
    case 0: case 1: case 2: case 3: // access-pattern hints
    case 10: case 11:               // DONTFORK and DOFORK, recorded by core
    case 16: case 17:               // DONTDUMP and DODUMP
    case 18: case 19:               // WIPEONFORK and KEEPONFORK, recorded by core
        return 0;
    case 4: case 24: // DONTNEED and DONTNEED_LOCKED
        for (uint64_t at = start, end = start + size; at < end;) {
            DarwinSubpageMappings *mappings = self->subpage_mappings;
            size_t index = subpage_find(mappings, at);
            if (index == mappings->count) break;
            DarwinSubpageExtent extent = mappings->extents[index];
            if (at < extent.start) at = extent.start;
            uint64_t stop = extent.end < end ? extent.end : end;
            if (at >= stop) break;
            DarwinSubpageBacking *backing = extent.backing;
            if (!(backing->flags & MAP_SHARED)) {
                int flags = MAP_PRIVATE;
                off_t offset = 0;
                if (backing->fd < 0) flags |= MAP_ANON;
                else offset = backing->offset + (off_t)(extent.bytes - (uintptr_t)backing->base + at - extent.start);
                int error = subpage_map(self, at, stop - at, flags, backing->fd, offset);
                if (error) return error;
            }
            at = stop;
        }
        return 0;
    default:
        return -LINUX_EINVAL;
    }
}

// MmHost.share: the same pages as `from`'s shared mapping, a second mapping of them. mach_vm_remap
// without a copy (copy FALSE) maps the VM object of the source's entry again where
// VM_FLAGS_OVERWRITE puts it, over the window's reservation, as Linux's mremap of an old size of 0
// does; VM_INHERIT_SHARE as MAP_SHARED's own entries have it. mm_fork_copy hands over one piece that
// lies in one piece on the host in both windows.
static int window_share(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                        uint64_t from_start) {
    DarwinGuestSpace *self = owner(space);
    if (self->kind == DARWIN_SPACE_SUBPAGES) {
        DarwinGuestSpace *parent = owner(from);
        if (parent->kind != DARWIN_SPACE_SUBPAGES || !subpage_range(self, start, size) ||
            !subpage_range(parent, from_start, size)) return -LINUX_EINVAL;
        DarwinSubpageMappings *origin = parent->subpage_mappings;
        size_t index = subpage_find(origin, from_start);
        if (!size) return 0;
        if (index == origin->count || from_start < origin->extents[index].start ||
            from_start + size > origin->extents[index].end) return -LINUX_EINVAL;
        DarwinSubpageExtent extent = origin->extents[index];
        extent.bytes += from_start - extent.start;
        extent.start = start;
        extent.end = start + size;
        subpage_hold(extent.backing);
        int error = subpage_replace(self->subpage_mappings, start, start + size, &extent);
        if (error) subpage_put(extent.backing);
        return error;
    }
    int error = guest_window_give_slots(&self->window, start, size);
    if (error) return error;
    mach_vm_address_t target = guest_window_host(&self->window.view, start);
    mach_vm_address_t source = guest_window_host(&owner(from)->window.view, from_start);
    vm_prot_t current, maximum;
    if (mach_vm_remap(mach_task_self(), &target, size, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), source,
                      FALSE, &current, &maximum, VM_INHERIT_SHARE) != KERN_SUCCESS)
        return -LINUX_ENOMEM;
    darwin_advice_unmapped(&self->advice, start, size); // a shared mapping keeps no file
    return mprotect((void *)(uintptr_t)target, (size_t)size, host_protection(access)) ? -linux_errno_from_posix(errno)
                                                                                       : 0;
}

// MmHost.untouched: mincore(2), which XNU answers from the same page query as mach_vm_page_query
// (vm_map_page_range_info): a page is untouched when it is neither resident (MINCORE_INCORE: in the
// entry's object or one it shadows) nor paged out (MINCORE_PAGED_OUT, which XNU sets for a page in
// the compressor as well as one in the swap file). Such a page of private anonymous memory reads as
// zero. The host's pages may be larger than the guest's (16 KiB and 4 KiB): a guest page is
// untouched when its host page is.
static int window_untouched(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    enum { MOST = 1024 };
    uint64_t page = space->memory->page_size, host_page = window_host.page_size;
    if (!page || !host_page) return -LINUX_EINVAL;
    char vector[MOST];
    uint64_t total_pages = size / page;
    uint64_t done = 0;
    while (done < total_pages) {
        uint64_t guest = start + done * page;
        uint64_t piece_bytes = guest_window_piece(&owner(space)->window.view, guest, (total_pages - done) * page);
        uint64_t piece_pages = piece_bytes / page;
        if (!piece_pages) {
            // Unbacked chunk in DARWIN_SPACE_CHUNKED: guaranteed untouched.
            uint64_t step = total_pages - done;
            uint64_t chunk_sz = owner(space)->shift ? (UINT64_C(1) << owner(space)->shift) : page;
            uint64_t to_boundary = (chunk_sz - (guest & (chunk_sz - 1))) / page;
            if (to_boundary && to_boundary < step) step = to_boundary;
            memset(map + done, 1, (size_t)step);
            done += step;
            continue;
        }
        uint64_t batch = piece_pages < MOST ? piece_pages : MOST;
        uintptr_t host = guest_window_host(&owner(space)->window.view, guest);
        uintptr_t first = host & ~(uintptr_t)(host_page - 1);
        uintptr_t end = (host + (uintptr_t)(batch * page) + (uintptr_t)host_page - 1) & ~(uintptr_t)(host_page - 1);
        while ((end - first) / host_page > MOST && batch > 1) {
            batch /= 2;
            end = (host + (uintptr_t)(batch * page) + (uintptr_t)host_page - 1) & ~(uintptr_t)(host_page - 1);
        }
        if (mincore((void *)first, end - first, vector)) return -linux_errno_from_posix(errno);
        for (uint64_t i = 0; i < batch; ++i) {
            char state = vector[(host + i * page - first) / host_page];
            map[done + i] = !(state & (MINCORE_INCORE | MINCORE_PAGED_OUT));
        }
        done += batch;
    }
    return 0;
}

static const MmHost window_mm_host = {.map = window_map, .unmap = window_unmap, .protect = window_protect,
                                      .advise = window_advise, .sync = window_sync, .share = window_share,
                                      .untouched = window_untouched};

MmSpace darwin_space_mm(DarwinGuestSpace *space) {
    uint64_t aend = space->arena_end ? space->arena_end
                                     : (space->kind == DARWIN_SPACE_CHUNKED ? space->window.arena_end : 0);
    return (MmSpace){.memory = &space->memory, .low = space->low, .high = space->high, .use_window_arena = 1,
                     .arena_low = space->arena_low, .arena_end = space->kind == DARWIN_SPACE_SUBPAGES ? space->top : aend,
                     .lib_hint_low = space->lib_hint_low, .lib_hint_high = space->lib_hint_high,
                     .host = &window_mm_host, .context = space};
}

int darwin_guest_read_page(void *context, const void *address, void *page, size_t size) {
    (void)context;
    mach_vm_size_t copied = 0;
    kern_return_t result = mach_vm_read_overwrite(mach_task_self(), (uintptr_t)address, size,
                                                  (uintptr_t)page, &copied);
    if (result == KERN_SUCCESS && copied == size) return 0;
    // Loaders and database/cache mmaps can have pages beyond truncated EOF or host-guarded
    // sub-pages; treat unbacked/inaccessible pages as zero so whole-system snapshots succeed.
    if (result == KERN_INVALID_ADDRESS || result == KERN_PROTECTION_FAILURE || result == KERN_MEMORY_ERROR) {
        memset(page, 0, size);
        return 0;
    }
    return -LINUX_EIO;
}
