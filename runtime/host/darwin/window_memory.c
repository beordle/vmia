// A guest address space in a guest window on a macOS host (window_memory.h): what
// core/mm/guest_window.h asks of the host, and the host's side of core/mm/mm.h, piece by piece as the
// window lays the guest's memory out on the host (guest_window_each_piece). host/linux/window_memory.c
// is the same on Linux; the differences are the host's calls: mach_vm_map for a reservation (no
// access, no memory, VM_INHERIT_COPY as a fork copies the rest), mach_vm_remap with
// VM_FLAGS_OVERWRITE where Linux's mremap puts a page of the tables in place at once, and no move of
// a mapping (core's mremap maps, copies and unmaps instead, as on the checkpoint reservation).

#include "window_memory.h"
#include "guest_advice.h"
#include "core/errno_map.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sched.h>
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
// slots go 4 GiB of the guest's at a time.
static GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed,
    .make_page = host_make_page, .yield = host_yield, .release = host_release,
    .group_bytes = UINT64_C(4) << 30,
};

// ---- The window ------------------------------------------------------------------------------------

// The guest's addresses start where Linux's mmap_min_addr does; the loader's placements go down from
// `top` (the linear window's end, the chunked arena's), the next one below `next`.
enum { WINDOW_LOW = 0x10000 };
static GuestWindowTables window;
static uint64_t high, top, next;

static int window_host_init(void) {
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || (WINDOW_LOW & (page - 1))) return -LINUX_EINVAL;
    window_host.page_size = (size_t)page;
    return 0;
}

int darwin_window_init_linear(uint64_t size) {
    if (!size || (size & (GUEST_WINDOW_ALIGN - 1))) return -LINUX_EINVAL;
    int error = window_host_init();
    if (!error) error = guest_window_linear(&window, &window_host, size);
    if (error) return error;
    high = top = next = size;
    return 0;
}

int darwin_window_init_chunked(unsigned shift, uint64_t arena) {
    int error = window_host_init();
    if (!error) error = guest_window_chunked_init(&window, &window_host, shift, arena);
    if (error) return error;
    high = (UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS) - window_host.page_size;
    top = next = window.arena_end;
    return 0;
}

const GuestWindow *darwin_window(void) { return guest_window_active(&window.view) ? &window.view : NULL; }

int darwin_window_table_fault(uintptr_t address) { return guest_window_table_fault(&window, address); }

// ---- Pieces --------------------------------------------------------------------------------------

static int host_protection(unsigned access) {
    return (access & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// Back to the window's reservation: no access, and no memory once the pages it had go.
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

// [start, start + size) mapped as mmap(2) maps, piece by piece, its chunks given slots first; a
// private file mapping's file kept for madvise (guest_advice.h).
static int map_range(uint64_t start, uint64_t size, int protection, int flags, int fd, off_t offset) {
    int error = guest_window_give_slots(&window, start, size);
    if (error) return error;
    MapPiece map = {protection, flags, fd, offset, start};
    error = guest_window_each_piece(&window.view, start, size, map_piece, &map);
    if (!error) error = darwin_advice_mapped(start, size, fd, !(flags & MAP_SHARED), (uint64_t)offset);
    if (error) darwin_advice_unmapped(start, size);
    return error;
}

static int unmap_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest, (void)context;
    return reserve(host, (size_t)size);
}

// [start, start + size) reserved again.
static int unmap_range(uint64_t start, uint64_t size) {
    darwin_advice_unmapped(start, size);
    return guest_window_each_piece(&window.view, start, size, unmap_piece, NULL);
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

// ---- The loader's mappings (checkpoint_memory.h, darwin_guest_map) ---------------------------------

void *darwin_window_map(uint64_t hint, size_t size, int protection, int flags, int fd, off_t offset) {
    uint64_t mask = window_host.page_size - 1, start = hint;
    if (!size || size > high) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (!(flags & MAP_FIXED)) {
        uint64_t aligned = (size + mask) & ~mask;
        if (aligned > next - WINDOW_LOW) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
        start = next - aligned;
    }
    if (start < WINDOW_LOW || start > high - size || (start & mask)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    errno = 0;
    if (map_range(start, size, protection, flags & ~MAP_FIXED, fd, offset)) {
        if (!errno) errno = ENOMEM; // no slot for a chunk; else the host's call's own
        return MAP_FAILED;
    }
    if (!(flags & MAP_FIXED)) next = start; // a fixed program's segments lie where they are
    return (void *)(uintptr_t)start;
}

int darwin_window_unmap(uint64_t guest, size_t size) {
    return unmap_range(guest, size) ? -1 : 0; // errno the host's
}

void darwin_window_reset(const GuestMemory *memory) {
    if (!memory->region_count && !memory->stack.size) next = top;
}

// ---- MmHost --------------------------------------------------------------------------------------

static int window_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                      const MmSource *source, uint64_t offset) {
    (void)space;
    int fd = source ? (int)source->host_file : -1;
    if (source && fd < 0) return -LINUX_ENOTSUP;
    int native = (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (fd < 0 ? MAP_ANON : 0);
    return map_range(start, size, host_protection(access), native, fd, (off_t)offset);
}

static int window_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    return unmap_range(start, size);
}

static int window_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)space;
    int protection = host_protection(access);
    return guest_window_each_piece(&window.view, start, size, protect_piece, &protection);
}

static int window_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    (void)space;
    return guest_window_each_piece(&window.view, start, size, sync_piece, &flags);
}

static int window_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    return darwin_advice_advise(&window.view, space, start, size, advice);
}

MmSpace darwin_window_space(GuestMemory *memory) {
    static const MmHost host = {.map = window_map, .unmap = window_unmap, .protect = window_protect,
                                .advise = window_advise, .sync = window_sync};
    return (MmSpace){.memory = memory, .low = WINDOW_LOW, .high = high, .use_window_arena = 1,
                     .arena_end = guest_window_chunked(&window.view) ? window.arena_end : 0, .host = &host};
}
