// The guest's memory on a macOS host when core/mm keeps it (window_memory.h): what
// core/mm/guest_window.h asks of the host, and the host's side of core/mm/mm.h, piece by piece as the
// window lays the guest's memory out on the host (guest_window_each_piece). host/linux/window_memory.c
// is the same on Linux; the differences are the host's calls: mach_vm_map for a reservation (no
// access, no memory, VM_INHERIT_COPY as a fork copies the rest), mach_vm_remap with
// VM_FLAGS_OVERWRITE where Linux's mremap puts a page of the tables in place at once, and no move of
// a mapping (core's mremap maps, copies and unmaps instead).

#include "window_memory.h"
#include "guest_advice.h"
#include "core/errno_map.h"

#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <sched.h>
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
// slots go 4 GiB of the guest's at a time.
static GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed,
    .make_page = host_make_page, .yield = host_yield, .release = host_release,
    .group_bytes = UINT64_C(4) << 30,
};

// ---- The configurations ----------------------------------------------------------------------------

// The guest's addresses are [low, high); the loader's placements go down from `top` (the end of the
// reservation or of a linear window, a chunked window's arena's), the next one below `next`. A
// window's start where Linux's mmap_min_addr does.
//
// The checkpoint reservation is a window whose view is all zero (guest_window_host gives the guest's
// own address, guest_window_each_piece one piece), at a fixed address so that a snapshot's addresses
// are the same on every Mac: 0x8000000000 (512 GiB), above where macOS puts a process's image, its
// libraries and its malloc zones' first memory, below its nano zone (96 TiB). 8 GiB, which is what it
// takes from the worker's own address space; a guest that needs more runs in a window.
enum { WINDOW_LOW = 0x10000 };
static const uint64_t reserved_base = UINT64_C(0x8000000000), reserved_size = UINT64_C(8) << 30;
static GuestWindowTables window;
static int managed;
static uint64_t low, high, top, next;

static int window_host_init(uint64_t start) {
    long page = sysconf(_SC_PAGESIZE);
    if (managed || page <= 0 || (start & (uint64_t)(page - 1))) return -LINUX_EINVAL;
    window_host.page_size = (size_t)page;
    return 0;
}

static void set_up(uint64_t start, uint64_t end, uint64_t placements) {
    managed = 1;
    low = start;
    high = end;
    top = next = placements;
}

int darwin_window_init_reserved(void) {
    int error = window_host_init(reserved_base);
    if (error) return error;
    // Only where the host has nothing.
    if (host_reserve_at((uintptr_t)reserved_base, reserved_size)) return -LINUX_ENOMEM;
    set_up(reserved_base, reserved_base + reserved_size, reserved_base + reserved_size);
    return 0;
}

int darwin_window_init_linear(uint64_t size) {
    if (!size || (size & (GUEST_WINDOW_ALIGN - 1))) return -LINUX_EINVAL;
    int error = window_host_init(WINDOW_LOW);
    if (!error) error = guest_window_linear(&window, &window_host, size);
    if (error) return error;
    set_up(WINDOW_LOW, size, size);
    return 0;
}

int darwin_window_init_chunked(unsigned shift, uint64_t arena) {
    int error = window_host_init(WINDOW_LOW);
    if (!error) error = guest_window_chunked_init(&window, &window_host, shift, arena);
    if (error) return error;
    set_up(WINDOW_LOW, (UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS) - window_host.page_size, window.arena_end);
    return 0;
}

int darwin_guest_memory_managed(void) { return managed; }

int darwin_guest_memory_identity(void) { return managed && !guest_window_active(&window.view); }

const GuestWindow *darwin_window(void) { return guest_window_active(&window.view) ? &window.view : NULL; }

int darwin_window_table_fault(uintptr_t address) { return guest_window_table_fault(&window, address); }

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
static int unmap_range(uint64_t start, uint64_t size) {
    darwin_advice_unmapped(start, size);
    return guest_window_each_piece(&window.view, start, size, unmap_piece, NULL);
}

// [start, start + size) mapped as mmap(2) maps, piece by piece, its chunks given slots first; a
// private file mapping's file kept for madvise (guest_advice.h).
static int map_range(uint64_t start, uint64_t size, int protection, int flags, int fd, off_t offset) {
    int error = guest_window_give_slots(&window, start, size);
    if (error) return error;
    MapPiece map = {protection, flags, fd, offset, start};
    error = guest_window_each_piece(&window.view, start, size, map_piece, &map);
    if (!error) error = darwin_advice_mapped(start, size, fd, !(flags & MAP_SHARED), (uint64_t)offset);
    if (error) unmap_range(start, size);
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

void *darwin_guest_map(void *hint, size_t size, int protection, int flags, int fd, off_t offset) {
    if (!managed) return mmap(hint, size, protection, flags, fd, offset);
    uint64_t mask = window_host.page_size - 1, start = (uintptr_t)hint;
    if (!size || size > high - low) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (!(flags & MAP_FIXED)) {
        uint64_t aligned = (size + mask) & ~mask;
        if (aligned > next - low) {
            errno = ENOMEM;
            return MAP_FAILED;
        }
        start = next - aligned;
    }
    if (start < low || start > high - size || (start & mask)) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    errno = 0;
    int error = map_range(start, size, protection, flags & ~MAP_FIXED, fd, offset);
    if (error) {
        if (!errno) errno = error == -LINUX_ENOMEM ? ENOMEM : EINVAL; // else the host's call's own
        return MAP_FAILED;
    }
    if (!(flags & MAP_FIXED)) next = start; // a fixed program's segments lie where they are
    return (void *)(uintptr_t)start;
}

int darwin_guest_unmap(void *address, size_t size) {
    if (!managed) return munmap(address, size);
    return unmap_range((uintptr_t)address, size) ? -1 : 0; // errno the host's
}

void *darwin_guest_memory_at(uint64_t guest) { return (void *)guest_window_host(&window.view, guest); }

void darwin_guest_memory_reset(const GuestMemory *memory) {
    if (managed && !memory->region_count && !memory->stack.size) next = top;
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

MmSpace darwin_guest_memory_space(GuestMemory *memory) {
    static const MmHost host = {.map = window_map, .unmap = window_unmap, .protect = window_protect,
                                .advise = window_advise, .sync = window_sync};
    return (MmSpace){.memory = memory, .low = low, .high = high, .use_window_arena = 1,
                     .arena_end = guest_window_chunked(&window.view) ? window.arena_end : 0, .host = &host};
}

int darwin_guest_read_page(void *context, const void *address, void *page, size_t size) {
    (void)context;
    mach_vm_size_t copied = 0;
    kern_return_t result = mach_vm_read_overwrite(mach_task_self(), (uintptr_t)address, size,
                                                  (uintptr_t)page, &copied);
    if (result == KERN_SUCCESS && copied == size) return 0;
    // ELF loaders reserve file spans that can extend beyond the last backed page. The core
    // keeps their address range and subsequent overlays while omitting pages with no backing.
    if (result == KERN_INVALID_ADDRESS) {
        memset(page, 0, size);
        return 0;
    }
    return -LINUX_EIO;
}
