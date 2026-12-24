#include "memory.h"
#include "window_memory.h"
#include "host/win32/errno_map.h"
#include "core/mm/mm.h"
#include "core/fs/tmpfs.h"
#include "../../abi/guest_abi.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif
#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif

// ---- Guest windows (window_memory.h) ------------------------------------------------------------------
//
// In a guest window every function below works in the guest's addresses as it does without one, and
// each Win32 call takes the host address the window puts the guest's at (host_of): next_run walks the
// guest's addresses in runs that lie on the host in one piece (guest_window_piece), the reservations
// and views of `allocations` are recorded at guest addresses, and a granule never spans two pieces
// (a chunk is 2 MiB at least). What differs is free address space, which in the window is a
// placeholder of the window's, and what the guest gives back, which becomes one again (give_back):
// a placeholder and a reservation look alike to VirtualQuery, so a run that the lists hold
// (listed) is the guest's, and any other is a placeholder.
//
// Each guest address space has a window of its own (window_memory.h), which its GuestMemory names:
// the functions below take it (`window`, NULL without one) from the memory they work on.

// The host address of guest address `guest` (the same without a window).
static uintptr_t host_of(const GuestWindow *window, uint64_t guest) {
    return window ? guest_window_host(window, guest) : (uintptr_t)guest;
}
static void *at_host(const GuestWindow *window, uint64_t guest) { return (void *)host_of(window, guest); }

// The reservations of windows_guest_alloc in a guest window (WindowsWindow.loader).
static WindowsAllocation **loader_of(const GuestWindow *window) { return &windows_window_of(window)->loader; }

// The window of the address space `space` is.
static const GuestWindow *space_window(const MmSpace *space) { return space->memory ? space->memory->window : NULL; }

// What the guest's memory holds of the host's: a reservation, or the granules of a shared mapping
// (`shared`, host/win32/memory.h): `mapped` bytes from `base` are a view of `section` from file offset
// `offset` (the rest, past the end of the file, are a placeholder, or free address space without
// placeholders). `file` is the file to flush for msync (NULL when there is none, or the view
// cannot write it), and `access` what the guest may make of the view (GUEST_*).
struct WindowsAllocation {
    uintptr_t base;
    size_t size;
    WindowsAllocation *next;
    int shared;
    // A copy-on-write view (shared too, for the granules it holds): a private mapping of a memory
    // object, a program image's (core/task/image.h). The pages the guest writes are the process's
    // own, so a fork child gets them by content (host/win32/fork.c) rather than by mapping the
    // section again, and a split keeps them (cut_view).
    int copy;
    unsigned access;
    HANDLE section, file;
    // The view: `mapped` bytes from `offset`, whole guest pages. `section_size` is the section's
    // own size, a file's to the byte, which the view may not pass (view_map).
    uint64_t offset, mapped, section_size;
    // Private reservations only. Never inherited or serialized.
    const void *pack;
    uint64_t *origins;
};

#if defined(__x86_64__)
// MAP_32BIT asks for memory below 2 GiB, which is outside the arena: such a mmap fails with
// ENOMEM, as it does on Linux when the low 2 GiB are full.
static const uint64_t map_32bit_limit = UINT64_C(0x80000000);
#else
static const uint64_t map_32bit_limit = 0; // the guest ABI has no MAP_32BIT
#endif

static uint64_t granularity(void) {
    static volatile uint64_t unit;
    if (!unit) {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        unit = system.dwAllocationGranularity;
    }
    return unit;
}

static uint64_t host_page(void) {
    static volatile uint64_t page;
    if (!page) {
        SYSTEM_INFO system;
        GetSystemInfo(&system);
        page = system.dwPageSize;
    }
    return page;
}

static uint64_t granule_down(uint64_t address) { return address & ~(MM_GRANULE - 1); }
static uint64_t granule_up(uint64_t address) { return (address + MM_GRANULE - 1) & ~(MM_GRANULE - 1); }
static uint64_t lesser(uint64_t a, uint64_t b) { return a < b ? a : b; }
static uint64_t greater(uint64_t a, uint64_t b) { return a > b ? a : b; }

// A loader's reservation, for mm_place_with: VirtualAlloc's arguments and result.
typedef struct {
    unsigned long type, protection;
    void *base;
    const GuestMemory *memory; // whose window it goes in (take_window)
} LoaderAllocation;

// Reserves whole units, so that guest mappings the layout puts in the rest of the last one can
// use it (reserve below).
static int take_reservation(void *context, uint64_t start, uint64_t size) {
    LoaderAllocation *allocation = context;
    uint64_t unit = granularity(), span = (size + unit - 1) & ~(unit - 1);
    void *base = VirtualAlloc((void *)(uintptr_t)start, (size_t)span, MEM_RESERVE, PAGE_NOACCESS);
    if (!base) return -LINUX_EEXIST; // the host's memory, or the program an execve replaces
    if ((allocation->type & MEM_COMMIT) && VirtualAlloc(base, (size_t)size, MEM_COMMIT, allocation->protection) != base) {
        VirtualFree(base, 0, MEM_RELEASE);
        return -LINUX_ENOMEM;
    }
    allocation->base = base;
    return 0;
}

// In a guest window, a reservation is in one piece of the window: its guest addresses are its host
// addresses less the piece's delta.
int windows_reservation_of(const GuestMemory *memory, uint64_t address, uint64_t reservation[2]) {
    MEMORY_BASIC_INFORMATION info;
    const GuestWindow *window = memory->window;
    if (window && !guest_window_has_slot(window, address)) return 0;
    uintptr_t host = host_of(window, address);
    if (!VirtualQuery((void *)host, &info, sizeof(info)) || info.State == MEM_FREE) return 0;
    uintptr_t base = (uintptr_t)info.AllocationBase, end = base;
    while (VirtualQuery((void *)end, &info, sizeof(info)) && (uintptr_t)info.AllocationBase == base &&
           info.State != MEM_FREE)
        end = (uintptr_t)info.BaseAddress + info.RegionSize;
    reservation[0] = address - (host - base);
    reservation[1] = end - base;
    return end > base;
}

// Each pass below walks [start, end) in runs, the pages VirtualQuery describes alike (one
// allocation, or one free block; one state and protection), because VirtualAlloc, VirtualFree
// and VirtualProtect each work inside one allocation. `run` describes the pages from `at` to
// `*to`, which is clipped to `end`. In a guest window its addresses are the guest's, and a run ends
// where its piece of the window does; a chunk the host has no slot for is one run, reserved.
static int next_run(const GuestWindow *window, uint64_t at, uint64_t end, MEMORY_BASIC_INFORMATION *run,
                    uint64_t *to) {
    if (window) {
        uint64_t limit = at + guest_window_piece(window, at, end - at);
        if (!guest_window_has_slot(window, at)) {
            *run = (MEMORY_BASIC_INFORMATION){.BaseAddress = (void *)(uintptr_t)at, .RegionSize = (SIZE_T)(limit - at),
                                              .State = MEM_RESERVE, .Type = MEM_PRIVATE};
            *to = limit;
            return 0;
        }
        uintptr_t host = host_of(window, at);
        if (!VirtualQuery((void *)host, run, sizeof(*run))) return -LINUX_ENOMEM;
        uint64_t base = at - (host - (uintptr_t)run->BaseAddress), run_end = base + run->RegionSize;
        run->BaseAddress = (void *)(uintptr_t)base;
        run->AllocationBase = (void *)(uintptr_t)(at - (host - (uintptr_t)run->AllocationBase));
        *to = run_end < limit ? run_end : limit;
        return 0;
    }
    if (!VirtualQuery((void *)(uintptr_t)at, run, sizeof(*run))) return -LINUX_ENOMEM;
    uint64_t run_end = (uintptr_t)run->BaseAddress + run->RegionSize;
    *to = run_end < end ? run_end : end;
    return 0;
}

// Whether guest address `at` is in a reservation or a shared mapping's granules of `allocations`, or
// of the loader's (in a guest window: what is not is a placeholder).
static int listed(const GuestWindow *window, const WindowsAllocation *allocations, uint64_t at);

// [base, base + size), a reservation of the guest's or a view's granules that it has just given back,
// as the host takes it: free address space without a window; in one, a placeholder again,
// coalesced with the placeholders next to it in its piece where the host lets it (where both
// neighbors came from one reservation of the window's: best effort, a split window works as well).
static void coalesce_around(const GuestWindow *window, const WindowsAllocation *allocations, uint64_t base,
                            uint64_t size) {
    uint64_t low = base, high = base + size, to;
    MEMORY_BASIC_INFORMATION run;
    if (low >= MM_GRANULE && guest_window_piece(window, low - MM_GRANULE, MM_GRANULE + size) == MM_GRANULE + size &&
        !listed(window, allocations, low - 1) && !next_run(window, low - 1, low, &run, &to) &&
        run.State == MEM_RESERVE &&
        guest_window_piece(window, (uintptr_t)run.BaseAddress, base - (uintptr_t)run.BaseAddress) ==
            base - (uintptr_t)run.BaseAddress)
        low = (uintptr_t)run.BaseAddress;
    if (guest_window_piece(window, base, size + MM_GRANULE) == size + MM_GRANULE &&
        !listed(window, allocations, high) && !next_run(window, high, high + 1, &run, &to) &&
        run.State == MEM_RESERVE && (uintptr_t)run.BaseAddress == high)
        high += guest_window_piece(window, high, run.RegionSize);
    if (low < base || high > base + size)
        VirtualFree(at_host(window, low), (SIZE_T)(high - low), MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
}

static void give_back(const GuestWindow *window, const WindowsAllocation *allocations, uint64_t base, uint64_t size) {
    if (!window) {
        VirtualFree((void *)(uintptr_t)base, 0, MEM_RELEASE);
        return;
    }
    if (!VirtualFree(at_host(window, base), (SIZE_T)size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return;
    coalesce_around(window, allocations, base, size);
}

static int holds_mapping(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t start, uint64_t end);

// Whether the private memory `run` describes, at `at` in the part of the window the worker shares
// (MmSpace.shared_high, shared_low), is the guest's: a reservation the guest's memory lists, or one
// that holds a guest mapping (a loader's, whose last unit the layout fills). The worker's own heap,
// stacks and buffers are private memory too, and are not.
static int guest_reservation(const MmSpace *space, uint64_t at) {
    for (const WindowsAllocation *allocation = *(WindowsAllocation **)space->context; allocation;
         allocation = allocation->next)
        if (at >= allocation->base && at - allocation->base < allocation->size) return 1;
    uint64_t reservation[2];
    return windows_reservation_of(space->memory, at, reservation) &&
           holds_mapping(space->memory, reservation[0], reservation[0] + reservation[1], 0, 0);
}

static int in_shared_part(const MmSpace *space, uint64_t at) {
    return at < space->shared_high || (space->shared_low && at >= space->shared_low);
}

static int reserve_runs(const MmSpace *space, uint64_t start, uint64_t end);

// Reserves the free address space in [start, end), in whole allocation units, and lists the new
// reservations in `space`'s allocations. Reserved private memory there is taken as the guest's: in
// the arena all of it, elsewhere what guest_reservation says. -LINUX_EEXIST when part of the range
// belongs to something else; then what this call reserved is released again, and nothing else is
// touched.
static int reserve(const MmSpace *space, uint64_t start, uint64_t end) {
    WindowsAllocation **allocations = space->context, *before = *allocations;
    int error = reserve_runs(space, start, end);
    while (error && *allocations != before) {
        WindowsAllocation *added = *allocations;
        *allocations = added->next;
        give_back(space_window(space), *allocations, added->base, added->size);
        free(added);
    }
    return error;
}

static int carve(const GuestWindow *window, uint64_t low, uint64_t high);

// In a guest window (window_memory.h): each run in [start, end) that no list holds is a placeholder,
// whose granules there become a reservation of the guest's. One a list does not hold that is not a
// placeholder (a view, committed pages: another image's, which an execve builds beside) is
// -LINUX_EEXIST.
static int reserve_window_runs(const MmSpace *space, uint64_t start, uint64_t end) {
    WindowsAllocation **allocations = space->context;
    const GuestWindow *window = space_window(space);
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(window, at, end, &run, &to)) return -LINUX_ENOMEM;
        if (listed(window, *allocations, at)) continue;
        if (run.State != MEM_RESERVE || run.Type != MEM_PRIVATE) return -LINUX_EEXIST;
        // VirtualQuery describes the run from `at`'s page on, wherever it starts: the placeholder is
        // to hold the granule `at` is in from its start.
        uint64_t low = granule_down(at), high = granule_up(to);
        if (low < at && (next_run(window, low, high, &run, &to) || run.State != MEM_RESERVE ||
                         run.Type != MEM_PRIVATE || to < high))
            return -LINUX_EEXIST;
        if (high > (uintptr_t)run.BaseAddress + run.RegionSize) return -LINUX_EEXIST;
        WindowsAllocation *allocation = calloc(1, sizeof(*allocation));
        if (!allocation) return -LINUX_ENOMEM;
        if (carve(window, low, high) ||
            windows_placeholders()->reserve(NULL, at_host(window, low), (SIZE_T)(high - low),
                                            MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL,
                                            0) != at_host(window, low)) {
            free(allocation);
            return -LINUX_EEXIST;
        }
        *allocation = (WindowsAllocation){.base = (uintptr_t)low, .size = (size_t)(high - low), .next = *allocations};
        *allocations = allocation;
    }
    return 0;
}

static int reserve_runs(const MmSpace *space, uint64_t start, uint64_t end) {
    if (space_window(space)) return reserve_window_runs(space, start, end);
    WindowsAllocation **allocations = space->context;
    uint64_t unit = granularity();
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(NULL, at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State != MEM_FREE) {
            if (run.Type != MEM_PRIVATE || (in_shared_part(space, at) && !guest_reservation(space, at)))
                return -LINUX_EEXIST;
            continue;
        }
        // VirtualQuery describes the free block from `at`'s page on, wherever the block starts.
        uint64_t free_high = (uintptr_t)run.BaseAddress + run.RegionSize;
        uint64_t low = at & ~(unit - 1), high = (to + unit - 1) & ~(unit - 1);
        // The unit's start belongs to a reservation that ends inside it: nothing can start there.
        MEMORY_BASIC_INFORMATION head;
        if (low < at && (!VirtualQuery((void *)(uintptr_t)low, &head, sizeof(head)) || head.State != MEM_FREE ||
                         (uintptr_t)head.BaseAddress + head.RegionSize < at))
            return -LINUX_EEXIST;
        if (high > free_high) high = free_high;
        WindowsAllocation *allocation = calloc(1, sizeof(*allocation));
        if (!allocation) return -LINUX_ENOMEM;
        if (VirtualAlloc((void *)(uintptr_t)low, (size_t)(high - low), MEM_RESERVE, PAGE_NOACCESS) !=
            (void *)(uintptr_t)low) {
            free(allocation);
            return -LINUX_EEXIST;
        }
        *allocation = (WindowsAllocation){.base = (uintptr_t)low, .size = (size_t)(high - low), .next = *allocations};
        *allocations = allocation;
    }
    return 0;
}

// Gives the reserved range [start, end) new zero-filled pages with `protection`, or leaves it
// uncommitted when `protection` is 0.
static int renew(const GuestWindow *window, uint64_t start, uint64_t end, DWORD protection) {
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(window, at, end, &run, &to)) return -LINUX_ENOMEM;
        void *address = at_host(window, at);
        if (run.State == MEM_COMMIT && !VirtualFree(address, (size_t)(to - at), MEM_DECOMMIT)) return -LINUX_ENOMEM;
        if (protection && VirtualAlloc(address, (size_t)(to - at), MEM_COMMIT, protection) != address)
            return -LINUX_ENOMEM;
    }
    return 0;
}

// What a page with `protection` lets the guest do: read (1), write (2).
static unsigned grants(DWORD protection) {
    switch (protection & 0xff) {
    case PAGE_READONLY: case PAGE_EXECUTE_READ: return 1;
    case PAGE_READWRITE: case PAGE_WRITECOPY: case PAGE_EXECUTE_READWRITE: case PAGE_EXECUTE_WRITECOPY: return 3;
    default: return 0;
    }
}

// Sets `protection` on the reserved or mapped range [start, end), committing what is not
// committed yet; uncommitted pages only read as zero, as fresh pages do. With `lazy`, pages that
// stay without access are left uncommitted.
//
// A view's page that its section only reserves (a tmpfs file's, host/win32/host_memory.c) stays so
// where `protection` gives the guest all the view itself allows (its AllocationProtect, the
// protection it was mapped with), or is 0 (a saved run of such pages): committing it would make the
// file hold it, which is core's to decide when the guest touches it (windows_memory_touch,
// kernel_tmpfs_touch), and it gets its protection then. Where `protection` gives less, the page is
// committed now with it. A page that another view or process commits later is the section's, and
// this view reaches it with no protection of its own but the view's: VirtualProtect cannot set one on
// a page that is not committed (its documentation: "You can set the access protection value on
// committed pages only"), and MapViewOfFile's access "determines the page protection of the pages". So a page whose guest access is less
// than the view's must not stay reserved, or a write() to the file through another descriptor would
// let a PROT_READ mapping be written.
static int set_protection(const GuestWindow *window, uint64_t start, uint64_t end, DWORD protection, int lazy) {
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(window, at, end, &run, &to)) return -LINUX_ENOMEM;
        void *address = at_host(window, at);
        DWORD previous;
        if (run.State == MEM_FREE) return -LINUX_ENOMEM;
        if (run.State == MEM_RESERVE && run.Type == MEM_MAPPED &&
            (!protection || (grants(protection) & grants(run.AllocationProtect)) == grants(run.AllocationProtect)))
            continue;
        if (run.State == MEM_RESERVE) {
            if (lazy && protection == PAGE_NOACCESS) continue;
            if (VirtualAlloc(address, (size_t)(to - at), MEM_COMMIT, protection) != address) return -LINUX_ENOMEM;
        } else if (!VirtualProtect(address, (size_t)(to - at), protection, &previous)) {
            return -LINUX_ENOMEM;
        }
    }
    return 0;
}

int windows_commit(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned long protection) {
    return set_protection(memory->window, start, start + size, protection, 0);
}

// Private memory in [start, end) reads as zero afterwards and keeps its protection. A shared
// mapping's pages keep what the shared object holds, as Linux's do.
static int discard(const GuestWindow *window, uint64_t start, uint64_t end) {
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(window, at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State != MEM_COMMIT || run.Type == MEM_MAPPED) continue;
        if (run.Type != MEM_PRIVATE) return -LINUX_EINVAL;
        void *address = at_host(window, at);
        size_t size = (size_t)(to - at);
        // Clearing a small writable run in place is cheaper than giving its pages back.
        if ((run.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) && size < ((size_t)1 << 20)) {
            memset(address, 0, size);
            continue;
        }
        if (!VirtualFree(address, size, MEM_DECOMMIT)) return -LINUX_ENOMEM;
        if (run.Protect != PAGE_NOACCESS && VirtualAlloc(address, size, MEM_COMMIT, run.Protect) != address)
            return -LINUX_ENOMEM;
    }
    return 0;
}

// Whether a guest mapping other than [start, end) lies in [low, high).
static int holds_mapping(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t start, uint64_t end) {
    for (size_t index = 0; index <= memory->region_count; ++index) {
        GuestRegion region = index < memory->region_count ? *guest_region_at(memory, index) : memory->stack;
        uint64_t from = region.start.value > low ? region.start.value : low;
        uint64_t to = region.start.value + region.size < high ? region.start.value + region.size : high;
        if (region.size && from < to && (from < start || to > end)) return 1;
    }
    return 0;
}

static DWORD host_protection(unsigned access) {
    if (access & GUEST_EXEC) {
        if (access & GUEST_WRITE) return PAGE_EXECUTE_READWRITE;
        return access & GUEST_READ ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
    }
    if (access & GUEST_WRITE) return PAGE_READWRITE;
    return access & GUEST_READ ? PAGE_READONLY : PAGE_NOACCESS;
}

// What a view's pages get for guest access `access`: on a copy-on-write view, writing copies.
static DWORD view_protection(const WindowsAllocation *view, unsigned access) {
    DWORD protection = host_protection(access);
    if (!view->copy) return protection;
    if (protection == PAGE_READWRITE) return PAGE_WRITECOPY;
    return protection == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_WRITECOPY : protection;
}

// Whether pages with `protection` in a copy-on-write view may hold what the guest wrote: all but
// those still to be copied (and those without access, which hold nothing the guest can see).
static int may_be_written(DWORD protection) {
    return protection != PAGE_WRITECOPY && protection != PAGE_EXECUTE_WRITECOPY && protection != PAGE_NOACCESS;
}

// ---- Shared mappings ----------------------------------------------------------------------------
//
// A shared mapping is a view of a section: of the file's for a host file, of the paging file for
// anonymous memory and for the bytes of a file that never changes (an image file). A view starts
// on a granule at a file offset that is a multiple of one, so it covers the whole granules the
// mapping touches; core/mm/mm.h's layout keeps those granules to the mapping. The view's pages that
// are not the guest's (before the mapping's first page; pages it no longer has) have no access.
// Pages past the end of the file (the section ends there) have no view at all.
//
// With placeholders (VirtualAlloc2, MapViewOfFile3, UnmapViewOfFile2: Windows 10 1803 and later,
// and wine), the granules are a placeholder that the view replaces, so the address space stays
// the mapping's while it is split or given back. Without them (older hosts, or
// --debug no-placeholders) the view goes into free address space, and its pieces are mapped
// there again when it is split.

typedef WindowsPlaceholders Placeholders;

const DebugOptionInfo windows_memory_debug_options[] = {
    {"no-placeholders", NULL, "map file pieces into free address space, as a Windows without placeholders does"},
    {NULL, NULL, NULL},
};

const WindowsPlaceholders *windows_placeholders(void) {
    static Placeholders found;
    static volatile LONG state; // 0: not looked for yet, 1: found, 2: none
    if (!state) {
        HMODULE module = GetModuleHandleW(L"kernelbase.dll");
        Placeholders api = {0};
        if (module && !debug_option("no-placeholders")) {
            api.reserve = (WindowsVirtualAlloc2)(void *)GetProcAddress(module, "VirtualAlloc2");
            api.map = (WindowsMapViewOfFile3)(void *)GetProcAddress(module, "MapViewOfFile3");
            api.unmap = (WindowsUnmapViewOfFile2)(void *)GetProcAddress(module, "UnmapViewOfFile2");
        }
        if (api.reserve && api.map && api.unmap) found = api;
        InterlockedExchange(&state, found.reserve ? 1 : 2);
    }
    return state == 1 ? &found : NULL;
}

// In a guest window: [base, base + size), placeholders of the window's that no list holds, one
// placeholder of its own (coalesced from several where it spans them).
static int span_claim_window(const GuestWindow *window, const WindowsAllocation *allocations, uint64_t base,
                             uint64_t size) {
    uint64_t end = base + size, first = base, last = end;
    size_t runs = 0;
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = base, to; at < end; at = to, ++runs) {
        if (next_run(window, at, end, &run, &to) || listed(window, allocations, at) || run.State != MEM_RESERVE ||
            run.Type != MEM_PRIVATE || !guest_window_has_slot(window, at))
            return -LINUX_EEXIST;
        if (at == base) first = (uintptr_t)run.BaseAddress;
        last = (uintptr_t)run.BaseAddress + run.RegionSize;
    }
    if (runs > 1 &&
        !VirtualFree(at_host(window, first), (SIZE_T)(last - first), MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
        return -LINUX_EEXIST;
    return carve(window, base, end);
}

// Makes [base, base + size), which must be free address space, the shared mapping's: a
// placeholder. -LINUX_EEXIST when it is not free.
static int span_claim(const GuestWindow *window, const WindowsAllocation *allocations, uint64_t base, uint64_t size) {
    if (window) return span_claim_window(window, allocations, base, size);
    void *address = (void *)(uintptr_t)base;
    const Placeholders *api = windows_placeholders();
    if (api)
        return api->reserve(NULL, address, (SIZE_T)size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0)
               ? 0 : -LINUX_EEXIST;
    MEMORY_BASIC_INFORMATION run;
    if (!VirtualQuery(address, &run, sizeof(run)) || run.State != MEM_FREE ||
        (uintptr_t)run.BaseAddress + run.RegionSize < base + size)
        return -LINUX_EEXIST;
    return 0;
}

// Makes [low, high), part of a placeholder, a placeholder of its own.
static int carve(const GuestWindow *window, uint64_t low, uint64_t high) {
    MEMORY_BASIC_INFORMATION run;
    uint64_t to;
    if (next_run(window, low, high, &run, &to)) return -LINUX_ENOMEM;
    // A placeholder of its own already (VirtualQuery may show part of a larger one alike).
    if ((uintptr_t)run.AllocationBase == low && (uintptr_t)run.BaseAddress == low &&
        (uintptr_t)run.BaseAddress + run.RegionSize == high)
        return 0;
    return VirtualFree(at_host(window, low), (SIZE_T)(high - low), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)
           ? 0 : -LINUX_ENOMEM;
}

// Gives the placeholders in [low, high) back (in a guest window they stay the window's).
static void release_placeholders(const GuestWindow *window, uint64_t low, uint64_t high) {
    if (window) return;
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = low, to; at < high; at = to) {
        if (next_run(NULL, at, high, &run, &to)) return;
        if (run.State == MEM_RESERVE) VirtualFree((void *)(uintptr_t)at, 0, MEM_RELEASE);
    }
}

// Maps `view`'s section at its base, its pages with `protection` (no more than the section allows).
static int view_map(const GuestWindow *window, const WindowsAllocation *view, DWORD protection) {
    if (!view->mapped) return 0;
    void *base = at_host(window, view->base), *at;
    // A view may not ask for more than the section has (STATUS_INVALID_VIEW_SIZE, which Win32
    // reports as ERROR_ACCESS_DENIED): a file's section ends with the file, inside its last page.
    // The view still covers that whole page, as the guest's mapping does.
    SIZE_T bytes = (SIZE_T)lesser(view->mapped, view->section_size - view->offset);
    const Placeholders *api = windows_placeholders();
    if (api) {
        int error = carve(window, view->base, view->base + view->mapped);
        if (error) return error;
        at = api->map(view->section, GetCurrentProcess(), base, view->offset, bytes, MEM_REPLACE_PLACEHOLDER,
                      protection, NULL, 0);
    } else {
        DWORD access = view->copy ? FILE_MAP_COPY
                                  : FILE_MAP_READ | (view->access & GUEST_WRITE ? FILE_MAP_WRITE : 0);
        if (view->access & GUEST_EXEC) access |= FILE_MAP_EXECUTE;
        at = MapViewOfFileEx(view->section, access, (DWORD)(view->offset >> 32), (DWORD)view->offset, bytes, base);
    }
    if (at == base) return 0;
    DWORD error = GetLastError();
    if (at) UnmapViewOfFile(at);
    return error == ERROR_INVALID_ADDRESS ? -LINUX_EEXIST : -LINUX_ENOMEM;
}

static void close_view_handles(const WindowsAllocation *view) {
    if (view->section) CloseHandle(view->section);
    if (view->file) CloseHandle(view->file);
}

// Gives `view`'s granules and handles back, and frees it; in a guest window its granules become
// one placeholder again, coalesced with those next to it that `allocations` does not hold.
static void view_release(const GuestWindow *window, const WindowsAllocation *allocations, WindowsAllocation *view) {
    if (window) {
        if (view->mapped)
            windows_placeholders()->unmap(GetCurrentProcess(), at_host(window, view->base), MEM_PRESERVE_PLACEHOLDER);
        if (view->mapped && view->mapped < view->size)
            VirtualFree(at_host(window, view->base), (SIZE_T)view->size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
        coalesce_around(window, allocations, view->base, view->size);
    } else {
        if (view->mapped) UnmapViewOfFile((void *)(uintptr_t)view->base);
        if (windows_placeholders()) release_placeholders(NULL, view->base, view->base + view->size);
    }
    close_view_handles(view);
    free(view);
}

static HANDLE inheritable_copy(HANDLE handle) {
    HANDLE process = GetCurrentProcess(), copy = NULL;
    if (handle && !DuplicateHandle(process, handle, process, &copy, 0, TRUE, DUPLICATE_SAME_ACCESS)) return NULL;
    return copy;
}

// What the guest's pages of `view` allow, in VirtualQuery's runs, to be given again.
typedef struct {
    uint64_t start, end;
    DWORD protection;
} SavedRun;

static SavedRun *save_protections(const GuestWindow *window, const WindowsAllocation *view, size_t *count) {
    size_t capacity = 8;
    SavedRun *runs = malloc(capacity * sizeof(*runs));
    *count = 0;
    MEMORY_BASIC_INFORMATION run;
    uint64_t end = view->base + view->mapped;
    for (uint64_t at = view->base, to; runs && at < end; at = to) {
        if (next_run(window, at, end, &run, &to)) break;
        if (*count == capacity) {
            SavedRun *larger = realloc(runs, (capacity *= 2) * sizeof(*runs));
            if (!larger) {
                free(runs);
                return NULL;
            }
            runs = larger;
        }
        // A page its section only reserves has no protection of its own: 0, which set_protection
        // leaves reserved.
        runs[(*count)++] = (SavedRun){at, to, run.State == MEM_COMMIT ? run.Protect : 0};
    }
    return runs;
}

// [start, end) of the guest's memory goes, and with it the pages of the shared mapping `*slot`
// that lie there; the region list still shows them. A view cannot lose part of itself: a granule
// that keeps a guest page keeps its view, whose pages in the range lose their access, and the
// granules that keep none are given back, which splits the view into a view for each run of
// granules that stay, each mapped where it was. *next is the slot after what stays of it.
static int cut_view(const GuestMemory *memory, WindowsAllocation **slot, uint64_t start, uint64_t end,
                    WindowsAllocation ***next) {
    const GuestWindow *window = memory->window;
    WindowsAllocation *view = *slot;
    uint64_t low = view->base, high = low + view->size, mapped_end = low + view->mapped;
    uint64_t (*runs)[2] = NULL;
    size_t count = 0, capacity = 0;
    for (uint64_t granule = low; granule < high; granule += MM_GRANULE) {
        if (!holds_mapping(memory, granule, granule + MM_GRANULE, start, end)) continue;
        if (count && runs[count - 1][1] == granule) {
            runs[count - 1][1] = granule + MM_GRANULE;
            continue;
        }
        if (count == capacity) {
            capacity = capacity ? 2 * capacity : 4;
            uint64_t (*larger)[2] = realloc(runs, capacity * sizeof(*runs));
            if (!larger) {
                free(runs);
                return -LINUX_ENOMEM;
            }
            runs = larger;
        }
        runs[count][0] = granule;
        runs[count++][1] = granule + MM_GRANULE;
    }
    uint64_t gone_from = greater(start, low), gone_to = lesser(end, mapped_end);
    if (count == 1 && runs[0][0] == low && runs[0][1] == high) {
        free(runs);
        *next = &view->next;
        return gone_from < gone_to ? set_protection(window, gone_from, gone_to, PAGE_NOACCESS, 0) : 0;
    }
    const Placeholders *api = windows_placeholders();
    size_t saved_count = 0;
    SavedRun *saved = count ? save_protections(window, view, &saved_count) : NULL;
    if (count && !saved) {
        free(runs);
        return -LINUX_ENOMEM;
    }
    // A copy-on-write view's pieces map the section again: what the guest wrote goes back in after.
    unsigned char **written = view->copy && saved_count ? calloc(saved_count, sizeof(*written)) : NULL;
    if (view->copy && saved_count && !written) {
        free(saved);
        free(runs);
        return -LINUX_ENOMEM;
    }
    for (size_t at = 0; written && at < saved_count; ++at) {
        if (!may_be_written(saved[at].protection)) continue;
        size_t length = (size_t)(saved[at].end - saved[at].start);
        if (!(written[at] = malloc(length))) {
            while (at) free(written[--at]);
            free(written);
            free(saved);
            free(runs);
            return -LINUX_ENOMEM;
        }
        memcpy(written[at], at_host(window, saved[at].start), length);
    }
    // The view goes; with placeholders its granules stay one placeholder meanwhile.
    if (view->mapped) {
        if (api) api->unmap(GetCurrentProcess(), at_host(window, low), MEM_PRESERVE_PLACEHOLDER);
        else UnmapViewOfFile((void *)(uintptr_t)low);
    }
    if (api && view->mapped && view->mapped < view->size)
        VirtualFree(at_host(window, low), (SIZE_T)view->size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
    int error = 0;
    WindowsAllocation *pieces = NULL, **tail = &pieces;
    uint64_t done = low;
    for (size_t index = 0; index <= count; ++index) {
        uint64_t run_low = index < count ? runs[index][0] : high, run_high = index < count ? runs[index][1] : high;
        // The granules that go: free address space again, or the window's placeholders still.
        if (api && done < run_low && !window && !carve(NULL, done, run_low))
            VirtualFree((void *)(uintptr_t)done, 0, MEM_RELEASE);
        if (index == count || error) {
            done = run_high;
            continue;
        }
        WindowsAllocation *piece = calloc(1, sizeof(*piece));
        if (!piece) {
            error = -LINUX_ENOMEM;
            continue;
        }
        *piece = (WindowsAllocation){
            .base = (uintptr_t)run_low, .size = (size_t)(run_high - run_low), .shared = 1, .copy = view->copy,
            .access = view->access,
            .section = inheritable_copy(view->section), .file = inheritable_copy(view->file),
            .offset = view->offset + (run_low - low), .section_size = view->section_size,
            .mapped = mapped_end > run_low ? lesser(mapped_end, run_high) - run_low : 0,
        };
        *tail = piece;
        tail = &piece->next;
        if (api && (error = carve(window, run_low, run_high))) continue;
        if ((error = view_map(window, piece, view_protection(view, view->access)))) continue;
        uint64_t piece_end = run_low + piece->mapped;
        for (size_t at = 0; written && at < saved_count; ++at) {
            uint64_t from = greater(saved[at].start, run_low), to = lesser(saved[at].end, piece_end);
            if (written[at] && from < to)
                memcpy(at_host(window, from), written[at] + (from - saved[at].start), (size_t)(to - from));
        }
        for (size_t at = 0; !error && at < saved_count; ++at) {
            uint64_t from = greater(saved[at].start, run_low), to = lesser(saved[at].end, piece_end);
            if (from < to) error = set_protection(window, from, to, saved[at].protection, 0);
        }
        uint64_t from = greater(gone_from, run_low), to = lesser(gone_to, piece_end);
        if (!error && from < to) error = set_protection(window, from, to, PAGE_NOACCESS, 0);
        done = run_high;
    }
    *next = tail == &pieces ? slot : tail;
    *tail = view->next;
    *slot = pieces;
    for (size_t at = 0; written && at < saved_count; ++at) free(written[at]);
    free(written);
    close_view_handles(view);
    free(view);
    free(saved);
    free(runs);
    return error;
}

// Takes the guest pages in [start, end) out of the shared mappings there (cut_view).
static int cut_views(const MmSpace *space, uint64_t start, uint64_t end) {
    for (WindowsAllocation **slot = space->context; *slot;) {
        WindowsAllocation *allocation = *slot;
        if (!allocation->shared || allocation->base >= end || allocation->base + allocation->size <= start) {
            slot = &allocation->next;
            continue;
        }
        int error = cut_view(space->memory, slot, start, end, &slot);
        if (error) return error;
    }
    return 0;
}

// Whether private memory can go in [start, end): not in a granule of a shared mapping that keeps
// guest pages outside the range.
static int private_fits(const MmSpace *space, uint64_t start, uint64_t end) {
    for (const WindowsAllocation *view = *(WindowsAllocation **)space->context; view; view = view->next) {
        if (!view->shared) continue;
        uint64_t low = granule_down(greater(start, view->base));
        uint64_t high = granule_up(lesser(end, view->base + view->size));
        if (low < high && holds_mapping(space->memory, low, high, start, end)) return 0;
    }
    return 1;
}

// The section a new shared mapping [base + lead, end) maps from `base`, `source`'s at `offset`
// (anonymous memory without a source): it fills in `view`'s section, its size, file, access and
// mapped bytes. A host file's section ends with the file; it has none when the file ends before
// `offset`.
static int open_section(WindowsAllocation *view, const MmSource *source, uint64_t offset, uint64_t end) {
    SECURITY_ATTRIBUTES inherit = {.nLength = sizeof(inherit), .bInheritHandle = TRUE};
    view->access = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    view->mapped = view->section_size = end - view->base;
    if (!source || source->contents) {
        // Anonymous memory, or a copy of a file that never changes, which is never written.
        if (source) view->access = GUEST_READ | GUEST_EXEC;
        view->section = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_EXECUTE_READWRITE,
                                           (DWORD)(view->mapped >> 32), (DWORD)view->mapped, NULL);
        return view->section ? 0 : -LINUX_ENOMEM;
    }
    if (source->object.kind == KERNEL_OBJECT_TMPFS_NODE || source->memory_object ||
        (view->copy && source->object.kind == KERNEL_OBJECT_NONE)) {
        // A memory object's section (a tmpfs file's, a program image's, a device's): a copy of the handle,
        // which fork children inherit; its pages are committed as far as the file reaches
        // (core/host_memory.h).
        HANDLE process = GetCurrentProcess();
        uint64_t page = host_page();
        view->offset = offset;
        view->section_size = source->length;
        view->mapped = source->length > offset ? lesser(view->mapped, (source->length - offset + page - 1) & ~(page - 1)) : 0;
        view->access = source->writable || view->copy ? GUEST_READ | GUEST_WRITE | GUEST_EXEC : GUEST_READ | GUEST_EXEC;
        if (!view->mapped) return 0;
        if (!DuplicateHandle(process, (HANDLE)(uintptr_t)source->host_file, process, &view->section, 0, TRUE,
                             DUPLICATE_SAME_ACCESS))
            return -LINUX_ENOMEM;
        return 0;
    }
    HANDLE file = (HANDLE)(uintptr_t)source->host_file;
    LARGE_INTEGER length;
    if (!GetFileSizeEx(file, &length)) return -LINUX_EACCES;
    uint64_t page = host_page(), size = (uint64_t)length.QuadPart;
    uint64_t available = size > offset ? ((size - offset) + page - 1) & ~(page - 1) : 0;
    view->offset = offset;
    view->section_size = size;
    view->mapped = lesser(view->mapped, available);
    view->access = source->writable || view->copy ? GUEST_READ | GUEST_WRITE | GUEST_EXEC : GUEST_READ | GUEST_EXEC;
    if (!view->mapped) return 0;
    // The file's handle may not execute (Windows asks for that; wine does not).
    DWORD protection = source->writable ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    view->section = CreateFileMappingW(file, &inherit, protection, 0, 0, NULL);
    if (!view->section) {
        view->access &= ~(unsigned)GUEST_EXEC;
        view->section = CreateFileMappingW(file, &inherit, source->writable ? PAGE_READWRITE : PAGE_READONLY, 0, 0, NULL);
    }
    if (!view->section) {
        int error = -linux_errno_from_win32(GetLastError());
        return error == -LINUX_EIO ? -LINUX_EACCES : error;
    }
    if (source->writable && !view->copy && !(view->file = inheritable_copy(file))) return -LINUX_ENOMEM;
    return 0;
}

static int host_unmap(const MmSpace *space, uint64_t start, uint64_t size);

static int listed(const GuestWindow *window, const WindowsAllocation *allocations, uint64_t at) {
    for (int list = 0; list < 2; ++list)
        for (const WindowsAllocation *allocation = list ? (window ? *loader_of(window) : NULL) : allocations;
             allocation; allocation = allocation->next)
            if (at >= allocation->base && at - allocation->base < allocation->size) return 1;
    return 0;
}

// `size` bytes of `bytes` into guest memory from `guest`, piece by piece in a guest window.
static void copy_in(const GuestWindow *window, uint64_t guest, const void *bytes, uint64_t size) {
    for (uint64_t done = 0, piece; done < size; done += piece) {
        piece = window ? guest_window_piece(window, guest + done, size - done) : size;
        memcpy(at_host(window, guest + done), (const unsigned char *)bytes + done, (size_t)piece);
    }
}

// Code the guest may run at [start, start + size), seen as written (both engines translate it, but
// FlushInstructionCache is what the host promises a write of code with).
static int flush_code(const GuestWindow *window, uint64_t start, uint64_t size) {
    for (uint64_t done = 0, piece; done < size; done += piece) {
        piece = window ? guest_window_piece(window, start + done, size - done) : size;
        if (!FlushInstructionCache(GetCurrentProcess(), at_host(window, start + done), (size_t)piece)) return -LINUX_EIO;
    }
    return 0;
}

// In a chunked guest window, slots for the chunks of [start, start + size) that have none.
static int give_slots(const GuestWindow *window, uint64_t start, uint64_t size) {
    return window ? guest_window_give_slots(&windows_window_of(window)->tables, start, size) : 0;
}

// A shared mapping (MM_SHARED) of [start, start + size), a host_map; with `copy`, a private one of
// a memory object's section, a copy-on-write view. In a guest window, its granules lie in one piece
// of the window (a view is one host mapping): -LINUX_ENOMEM where they do not.
static int map_view(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset, int copy) {
    const GuestWindow *window = space_window(space);
    uint64_t end = start + size, lead = start & (MM_GRANULE - 1);
    uint64_t base = start - lead, span_end = granule_up(end);
    int file = source && !source->contents;
    // A view of a file starts on a granule of the file.
    if (file && (offset & (MM_GRANULE - 1)) != lead) return -LINUX_EINVAL;
    if (source && (access & GUEST_WRITE) && !source->writable && !copy) return -LINUX_EACCES;
    // The granules the view covers must not hold other guest memory.
    if (holds_mapping(space->memory, base, span_end, start, end)) return flags & MM_REPLACE ? -LINUX_EINVAL : -LINUX_EEXIST;
    int slots = give_slots(window, base, span_end - base);
    if (slots) return slots;
    if (window && guest_window_piece(window, base, span_end - base) != span_end - base) return -LINUX_ENOMEM;
    WindowsAllocation *view = calloc(1, sizeof(*view));
    if (!view) return -LINUX_ENOMEM;
    *view = (WindowsAllocation){.base = (uintptr_t)base, .size = (size_t)(span_end - base), .shared = 1, .copy = copy};
    int error = open_section(view, source, file ? offset - lead : 0, end);
    if (!error && (access & ~view->access)) error = -LINUX_EACCES;
    if (!error && (flags & MM_REPLACE)) error = host_unmap(space, start, size);
    int claimed =
        !error && !(error = span_claim(window, *(WindowsAllocation **)space->context, base, span_end - base));
    // A copy is written in before the view gets the guest's access.
    if (!error)
        error = view_map(window, view,
                         view_protection(view, view->access | (source && source->contents ? GUEST_WRITE : 0)));
    uint64_t mapped_end = base + view->mapped;
    if (!error && source && source->contents && offset < source->length && start < mapped_end)
        copy_in(window, start, (const unsigned char *)source->contents + offset,
                lesser(source->length - offset, mapped_end - start));
    if (!error && lead) error = set_protection(window, base, lesser(start, mapped_end), PAGE_NOACCESS, 0);
    if (!error && start < mapped_end)
        error = set_protection(window, start, mapped_end, view_protection(view, access), 0);
    if (error) {
        if (claimed) {
            view_release(window, *(WindowsAllocation **)space->context, view);
        } else {
            close_view_handles(view);
            free(view);
        }
        return error == -LINUX_EEXIST && (flags & MM_REPLACE) ? -LINUX_ENOMEM : error;
    }
    WindowsAllocation **allocations = space->context;
    view->next = *allocations;
    *allocations = view;
    return 0;
}

// A guest's access faulted at host address `address`: where it is a page of a view that the
// view's section only reserves (a memory object's: a tmpfs file's, host/win32/host_memory.c), core
// decides (kernel_tmpfs_touch) whether the file holds it from now on. The commit is the section's,
// which every view of it in every process sees; this view's page then gets the access the guest's
// mapping has.
int windows_view_reserved(uintptr_t address) {
    MEMORY_BASIC_INFORMATION page;
    return VirtualQuery((void *)address, &page, sizeof(page)) && page.Type == MEM_MAPPED && page.State == MEM_RESERVE;
}

int windows_memory_touch(struct Instance *instance, const GuestMemory *memory, uintptr_t address, unsigned access) {
    const GuestWindow *window = memory->window;
    if ((window && !guest_window_holds(window, address)) || !windows_view_reserved(address)) return 0;
    uint64_t guest = window ? guest_window_guest(window, address) : address;
    int held = kernel_tmpfs_touch(instance, memory, guest, access);
    if (held <= 0) return held < 0 ? -1 : 0;
    size_t index = 0;
    if (!guest_memory_region_near(memory, guest, &index)) return -1;
    const GuestRegion *region = guest_region_at(memory, index);
    DWORD protection = host_protection(region->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC)), previous;
    void *host = (void *)(address & ~(uintptr_t)(host_page() - 1));
    if (VirtualProtect(host, (SIZE_T)host_page(), protection, &previous)) return 1;
    // This view does not see the commit (it maps an object the file has since left for a bigger
    // one): its own page, committed in its own section.
    return VirtualAlloc(host, (SIZE_T)host_page(), MEM_COMMIT, protection) == host ? 1 : -1;
}

// Only private read-only guest pages qualify. Protection changes that
// permit writes must invalidate their origin first, even if read-only
// access is restored before the next snapshot.
enum { ORIGIN_PAGE = 4096 };

static void remember_pack(const MmSpace *space, const void *pack, uint64_t start, uint64_t size, uint64_t offset) {
    if (space_window(space) || space->memory->fixed_backing || space->memory->page_size != ORIGIN_PAGE ||
        host_page() != ORIGIN_PAGE || !space->context) return;
    for (WindowsAllocation *a = *(WindowsAllocation **)space->context; a; a = a->next) {
        uint64_t lo = greater(start, a->base), hi = lesser(start + size, a->base + a->size);
        if (lo >= hi || a->shared || a->size > (512u << 20) || (a->pack && a->pack != pack)) continue;
        if (!a->origins) {
            a->origins = calloc(a->size / ORIGIN_PAGE, sizeof(*a->origins));
            if (!a->origins) continue;
            a->pack = pack;
        }
        uint64_t *at = a->origins + (lo - a->base) / ORIGIN_PAGE;
        for (uint64_t page = lo; page < hi; page += ORIGIN_PAGE) *at++ = offset + (page - start);
    }
}

// A decommit can change contents without writing. Forget provenance
// before changing the backing, even if the operation then fails partway.
static void forget_pack(const MmSpace *space, uint64_t start, uint64_t size) {
    if (!space->context) return;
    for (WindowsAllocation *a = *(WindowsAllocation **)space->context; a; a = a->next) {
        if (!a->origins) continue;
        uint64_t lo = greater(start, a->base), hi = lesser(start + size, a->base + a->size);
        if (lo >= hi) continue;
        size_t first = (size_t)(lo - a->base) / ORIGIN_PAGE;
        size_t limit = ((size_t)(hi - a->base) + ORIGIN_PAGE - 1) / ORIGIN_PAGE;
        memset(a->origins + first, 0, (limit - first) * sizeof(*a->origins));
    }
}

static void clean_pack(const MmSpace *space, const void *pack, uint64_t start, uint64_t size, uint64_t *offsets) {
    if (!space->context || space->memory->page_size != ORIGIN_PAGE) return;
    for (const WindowsAllocation *a = *(WindowsAllocation **)space->context; a; a = a->next) {
        if (!a->origins || a->pack != pack) continue;
        uint64_t hi = lesser(start + size, a->base + a->size);
        for (uint64_t lo = greater(start, a->base), end; lo < hi; lo = end) {
            MEMORY_BASIC_INFORMATION run;
            if (next_run(NULL, lo, hi, &run, &end)) break;
            if (run.State != MEM_COMMIT || run.Type != MEM_PRIVATE || (uintptr_t)run.AllocationBase != a->base ||
                (run.Protect != PAGE_READONLY && run.Protect != PAGE_EXECUTE_READ && run.Protect != PAGE_EXECUTE))
                continue;
            memcpy(offsets + (lo - start) / ORIGIN_PAGE, a->origins + (lo - a->base) / ORIGIN_PAGE,
                   (size_t)((end - lo) / ORIGIN_PAGE) * sizeof(*offsets));
        }
    }
}

// ---- The host's side of core/mm/mm.h -----------------------------------------------------------------

static int host_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    const GuestWindow *window = space_window(space);
    uint64_t end = start + size;
    forget_pack(space, start, size);
    int error = cut_views(space, start, end);
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; !error && at < end; at = to) {
        if (next_run(window, at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State == MEM_COMMIT && run.Type == MEM_PRIVATE &&
            !VirtualFree(at_host(window, at), (size_t)(to - at), MEM_DECOMMIT))
            error = -LINUX_ENOMEM;
    }
    // The region list still has [start, end): a reservation is unused when it holds nothing else.
    for (WindowsAllocation **slot = space->context; *slot;) {
        WindowsAllocation *allocation = *slot;
        uint64_t low = allocation->base, high = low + allocation->size;
        if (!allocation->shared && low < end && high > start && !holds_mapping(space->memory, low, high, start, end)) {
            *slot = allocation->next;
            give_back(window, *(WindowsAllocation **)space->context, allocation->base, allocation->size);
            free(allocation->origins);
            free(allocation);
        } else {
            slot = &allocation->next;
        }
    }
    return error;
}

static int host_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset);

// Whether a private mapping of `source` at [start, start + size), from `offset`, can be a view of
// its section (map_view): its offset is as far into a granule as `start` is, and the granules the
// view covers hold no other guest memory.
static int private_view_fits(const MmSpace *space, uint64_t start, uint64_t size, uint64_t offset) {
    uint64_t lead = start & (MM_GRANULE - 1);
    return (offset & (MM_GRANULE - 1)) == lead &&
           !holds_mapping(space->memory, start - lead, granule_up(start + size), start, start + size);
}

// A private mapping of a file the host maps only as a view (a host file's, a memory object's
// section) where no view fits (private_view_fits): Linux places a private file mapping at any page,
// such as ART's boot image at the address the image names. The mapping is a copy of the file's bytes
// then, as a private mapping of a file the host keeps no handle of is (MmSource.contents): what the
// file holds now, which later writes to the file do not change. 0 or a negative Linux errno.
static int map_private_copy(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                            const MmSource *source, uint64_t offset) {
    HANDLE handle = (HANDLE)(uintptr_t)source->host_file, section = handle;
    uint64_t length = source->length;
    // Which a handle is, as open_section tells them apart for a copy-on-write view.
    int file = source->object.kind != KERNEL_OBJECT_TMPFS_NODE && source->object.kind != KERNEL_OBJECT_NONE &&
               !source->memory_object;
    if (file) {
        LARGE_INTEGER bytes;
        if (!GetFileSizeEx(handle, &bytes)) return -LINUX_EACCES;
        length = (uint64_t)bytes.QuadPart;
        section = length > offset ? CreateFileMappingW(handle, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
        if (length > offset && !section) return -LINUX_EACCES;
    }
    uint64_t available = length > offset ? lesser(length - offset, size) : 0, from = granule_down(offset);
    unsigned char *view = NULL;
    if (available) {
        view = MapViewOfFile(section, FILE_MAP_READ, (DWORD)(from >> 32), (DWORD)from, (SIZE_T)(offset - from + available));
        if (!view) {
            if (file) CloseHandle(section);
            return -LINUX_ENOMEM;
        }
    }
    MmSource copy = *source;
    copy.host_file = -1;
    copy.contents = view ? view + (offset - from) : (const void *)"";
    copy.length = available;
    int error = host_map(space, start, size, access, flags, &copy, 0);
    if (view) UnmapViewOfFile(view);
    if (file && section) CloseHandle(section);
    return error;
}

static int host_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    if (flags & MM_SHARED) return map_view(space, start, size, access, flags, source, offset, 0);
    // A private mapping of a memory object (core/task/image.h) or a host file is a copy-on-write
    // view of its section where one fits, else a copy; any other file's is a copy.
    if (source && !source->contents) {
        if (private_view_fits(space, start, size, offset))
            return map_view(space, start, size, access, flags, source, offset, 1);
        return map_private_copy(space, start, size, access, flags, source, offset);
    }
    const GuestWindow *window = space_window(space);
    uint64_t end = start + size;
    if (!private_fits(space, start, end)) return flags & MM_REPLACE ? -LINUX_EINVAL : -LINUX_EEXIST;
    DWORD protection = host_protection(access);
    int error = give_slots(window, start, size);
    if (!error && (flags & MM_REPLACE)) error = cut_views(space, start, end);
    if (!error) error = reserve(space, start, end);
    // The range is not the guest's: reserve gave back what it took, and nothing else may go.
    if (error == -LINUX_EEXIST) return flags & MM_REPLACE ? -LINUX_ENOMEM : error;
    if (!error) forget_pack(space, start, size);
    if (!error) error = renew(window, start, end, source ? PAGE_READWRITE : access ? protection : 0);
    if (!error && source) {
        if (offset < source->length) {
            uint64_t available = source->length - offset;
            copy_in(window, start, (const unsigned char *)source->contents + offset,
                    available < size ? available : size);
        }
        if (protection != PAGE_READWRITE) error = set_protection(window, start, end, protection, 0);
    }
    if (error) {
        if (!(flags & MM_REPLACE)) host_unmap(space, start, size);
        return error == -LINUX_EEXIST && (flags & MM_REPLACE) ? -LINUX_ENOMEM : error;
    }
    return access & GUEST_EXEC ? flush_code(window, start, size) : 0;
}

// The shared mapping whose granules hold `address`, or NULL.
static const WindowsAllocation *view_at(const WindowsAllocation *allocations, uint64_t address) {
    for (; allocations; allocations = allocations->next)
        if (allocations->shared && address - allocations->base < allocations->size) return allocations;
    return NULL;
}

static int host_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    const GuestWindow *window = space_window(space);
    const WindowsAllocation *allocations = *(WindowsAllocation **)space->context;
    uint64_t end = start + size;
    // A shared mapping allows what its section does: Linux refuses PROT_WRITE where the file was
    // opened read-only.
    for (const WindowsAllocation *view = allocations; view; view = view->next)
        if (view->shared && view->base < end && view->base + view->size > start && (access & ~view->access))
            return -LINUX_EACCES;
    if (access & GUEST_WRITE) forget_pack(space, start, size);
    DWORD protection = host_protection(access);
    int error = 0;
    for (uint64_t at = start, to; !error && at < end; at = to) {
        const WindowsAllocation *view = view_at(allocations, at);
        if (view) {
            // Only the view has pages: past the end of the file there is nothing to protect.
            to = lesser(end, view->base + view->size);
            uint64_t mapped_end = lesser(to, view->base + view->mapped);
            if (at < mapped_end) error = set_protection(window, at, mapped_end, view_protection(view, access), 0);
            continue;
        }
        to = end;
        for (const WindowsAllocation *next = allocations; next; next = next->next)
            if (next->shared && next->base > at && next->base < to) to = next->base;
        error = set_protection(window, at, to, protection, 1);
    }
    if (!error && (access & GUEST_EXEC) && flush_code(window, start, size)) error = -LINUX_EIO;
    return error;
}

// A copy-on-write view's pages in [from, to) read the section again: the view is mapped anew where
// it was, and what the guest wrote outside the range, and every page's protection, are put back.
static int refresh_view(const GuestWindow *window, const WindowsAllocation *view, uint64_t from, uint64_t to) {
    size_t count = 0;
    SavedRun *saved = save_protections(window, view, &count);
    if (!saved) return -LINUX_ENOMEM;
    unsigned char **written = count ? calloc(count, sizeof(*written)) : NULL;
    int error = count && !written ? -LINUX_ENOMEM : 0;
    for (size_t at = 0; !error && at < count; ++at) {
        if (!may_be_written(saved[at].protection)) continue;
        size_t length = (size_t)(saved[at].end - saved[at].start);
        if (!(written[at] = malloc(length))) error = -LINUX_ENOMEM;
        else memcpy(written[at], at_host(window, saved[at].start), length);
    }
    const Placeholders *api = windows_placeholders();
    if (!error) {
        if (api) api->unmap(GetCurrentProcess(), at_host(window, view->base), MEM_PRESERVE_PLACEHOLDER);
        else UnmapViewOfFile(at_host(window, view->base));
        error = view_map(window, view, view_protection(view, view->access));
    }
    uint64_t end = view->base + view->mapped;
    for (size_t at = 0; !error && at < count; ++at) {
        if (!written[at]) continue;
        // Outside [from, to) the guest's bytes again: written pages are the process's own.
        for (uint64_t page = saved[at].start; page < saved[at].end && page < end; page += host_page()) {
            if (page >= from && page < to) continue;
            memcpy(at_host(window, page), written[at] + (page - saved[at].start), (size_t)host_page());
        }
    }
    for (size_t at = 0; !error && at < count; ++at)
        error = set_protection(window, saved[at].start, lesser(saved[at].end, end), saved[at].protection, 0);
    for (size_t at = 0; written && at < count; ++at) free(written[at]);
    free(written);
    free(saved);
    return error;
}

// mm_advise_discarding's host: private anonymous memory reads as zero again (discard); a private
// mapping of a memory object, a copy-on-write view, reads its section again (refresh_view); a
// private file mapping that is a copy of the file's bytes (host_map: an image file's, or a file
// read with pread) has nothing to read again here, and keeps its bytes.
static int discard_range(const MmSpace *space, uint64_t start, uint64_t size, unsigned kind, unsigned access,
                         void *context) {
    (void)access, (void)context;
    const GuestWindow *window = space_window(space);
    if (kind == MM_DISCARD_ANONYMOUS) {
        forget_pack(space, start, size);
        return discard(window, start, start + size);
    }
    uint64_t end = start + size;
    for (const WindowsAllocation *view = *(WindowsAllocation **)space->context; view; view = view->next) {
        if (!view->copy || view->base >= end || view->base + view->size <= start) continue;
        int error = refresh_view(window, view, greater(start, view->base), lesser(end, view->base + view->size));
        if (error) return error;
    }
    return 0;
}

// Linux's madvise rules are core's (mm_advise_discarding): Windows only gives the discards.
static int host_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    return mm_advise_discarding(space, start, size, advice, discard_range, NULL);
}

static int host_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    enum { MS_SYNC = 4 };
    // Writes through a view are the file's at once, as on Linux: only MS_SYNC has work to do.
    if (!(flags & MS_SYNC)) return 0;
    uint64_t end = start + size;
    for (const WindowsAllocation *view = *(WindowsAllocation **)space->context; view; view = view->next) {
        if (!view->shared || !view->file) continue;
        uint64_t from = greater(start, view->base), to = lesser(end, view->base + view->mapped);
        if (from >= to) continue;
        if (!FlushViewOfFile(at_host(space_window(space), from), (SIZE_T)(to - from)) || !FlushFileBuffers(view->file))
            return -LINUX_EIO;
    }
    return 0;
}

static HANDLE inheritable_copy(HANDLE handle);

// MmHost.share, for a fork into another address space of this process (core/mm/mm.h, mm_fork_copy):
// [start, start + size) of `space` a view of the section of `from`'s shared mapping at `from_start`,
// as a host fork's child maps it again (adopt_view). The view covers the granules `from`'s does, at
// the same distance from `start`, its pages without access but those of the regions it holds; a
// region of the same view that came before made it already, and has only its protection to set.
static int host_share(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                      uint64_t from_start) {
    const GuestWindow *window = space_window(space);
    const WindowsAllocation *source = view_at(*(WindowsAllocation **)from->context, from_start);
    if (!source || source->copy) return -LINUX_EINVAL;
    WindowsAllocation **allocations = space->context;
    const WindowsAllocation *made = view_at(*allocations, start);
    if (!made) {
        WindowsAllocation *view = malloc(sizeof(*view));
        if (!view) return -LINUX_ENOMEM;
        *view = *source;
        view->base = source->base + (uintptr_t)(start - from_start);
        view->section = inheritable_copy(source->section);
        view->file = inheritable_copy(source->file);
        if ((source->section && !view->section) || (source->file && !view->file)) {
            close_view_handles(view);
            free(view);
            return -LINUX_ENOMEM;
        }
        int error = give_slots(window, view->base, view->size);
        if (!error) error = span_claim(window, *allocations, view->base, view->size);
        if (error) {
            close_view_handles(view);
            free(view);
            return error;
        }
        error = view_map(window, view, host_protection(view->access));
        // Its pages the protection of `from`'s regions there (which this space's regions will be),
        // the rest none, once each: a page that only its section reserves stays so where its
        // region has all the view allows (set_protection).
        uint64_t end = view->base + view->mapped, at = view->base, shift = start - from_start;
        const GuestMemory *parent = from->memory;
        for (size_t index = 0; !error && parent && index < parent->region_count; ++index) {
            GuestRegion region = *guest_region_at(parent, index);
            if (region.permissions & GUEST_DONTFORK) continue;
            uint64_t low = region.start.value + shift;
            uint64_t from_at = greater(low, at), to = lesser(low + region.size, end);
            if (from_at >= to) continue;
            if (at < from_at) error = set_protection(window, at, from_at, PAGE_NOACCESS, 0);
            if (!error)
                error = set_protection(window, from_at, to,
                                       view_protection(view, region.permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC)), 0);
            at = to;
        }
        if (!error && at < end) error = set_protection(window, at, end, PAGE_NOACCESS, 0);
        if (error) {
            view_release(window, *allocations, view);
            return error;
        }
        view->next = *allocations;
        *allocations = view;
        made = view;
    }
    uint64_t mapped_end = lesser(start + size, made->base + made->mapped);
    return start < mapped_end ? set_protection(window, start, mapped_end, view_protection(made, access), 0) : 0;
}

// MmHost.untouched: what reads as zero, which the child's new memory does too. A page that is not
// committed was never touched. The host cannot say more of a committed one: QueryWorkingSetEx tells
// a page out of the working set, and a page the guest wrote that Windows trimmed to its standby list
// is out of it as one never touched is. So a committed page counts when it reads all zero, which
// reading it finds out (and for a page never touched, faults it in).
static int host_untouched(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    const GuestWindow *window = space_window(space);
    uint64_t page = space->memory->page_size, end = start + size;
    MEMORY_BASIC_INFORMATION run;
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(window, at, end, &run, &to)) return -LINUX_ENOMEM;
        unsigned char *bytes = at_host(window, at);
        int readable = run.State == MEM_COMMIT && !(run.Protect & (PAGE_GUARD | PAGE_NOACCESS));
        for (uint64_t offset = 0; offset < to - at; offset += page) {
            int zero = run.State != MEM_COMMIT;
            if (readable) {
                const uint64_t *words = (const uint64_t *)(bytes + offset);
                size_t word = 0, count = (size_t)(page / sizeof(*words));
                while (word < count && !words[word]) ++word;
                zero = word == count;
            }
            map[(at - start + offset) / page] = (unsigned char)zero;
        }
    }
    return 0;
}

// A private mapping of a section (a memory object's, an image file's) is a copy-on-write view, which
// starts on a granule of the section: what the loader maps an image file's pages with
// (core/task/image.h, MmHost.file_granule).
static const MmHost windows_host = {
    .map = host_map, .unmap = host_unmap, .protect = host_protect, .advise = host_advise, .sync = host_sync,
    .remember_pack = remember_pack, .forget_pack = forget_pack, .clean_pack = clean_pack,
    .share = host_share, .untouched = host_untouched, .file_granule = MM_GRANULE,
};

// The worker's window (MmSpace.low, .high): all the address space a Windows process may allocate,
// from 64 KiB (Windows' lowest, as Linux's usual vm.mmap_min_addr) to the top of its 47 bits, as
// the Linux worker's window is the guest's whole address space. What has an address of its own
// goes there as on Linux (core/mm/mm.h): a fixed-address program at 0x400000, MAP_FIXED, a
// snapshot's mappings restored from any host, a hint above the arena; what the kernel places
// stays in the arena. Only the arena is the guest's alone: Windows puts the worker's executable,
// heaps and stacks below it and its system DLLs above it (MmSpace.shared_high, shared_low), where
// the guest maps only where the worker has nothing and unmaps only its own.
enum { WINDOW_LOW = 0x10000 };
static const uint64_t window_high = UINT64_C(0x7fffffff0000);

static const GuestAbi *windows_guest_abi(void) {
#if defined(__aarch64__) || defined(_M_ARM64)
    return &guest_abi_aarch64;
#else
    return &guest_abi_x86_64;
#endif
}

static MmSpace space_of(GuestMemory *memory, WindowsAllocation **allocations) {
    const GuestWindow *window = memory->window;
    if (window) {
        // A guest window is the guest's alone, and what the kernel places goes in it as core's layout
        // has it in a window (MmSpace.use_window_arena): a linear one's own size, a chunked one's arena.
        const WindowsWindow *own = windows_window_of(window);
        const GuestWindowTables *tables = &own->tables;
        uint64_t page = memory->page_size ? memory->page_size : 4096;
        uint64_t high = guest_window_chunked(window) ? (UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS) - page
                        : own->high ? own->high : window->size;
        return (MmSpace){.memory = memory, .low = WINDOW_LOW, .high = high, .use_window_arena = 1,
                         .arena_end = guest_window_chunked(window) ? tables->arena_end : 0,
                         .map_32bit_limit = map_32bit_limit, .host = &windows_host, .context = allocations};
    }
    const GuestAbi *abi = windows_guest_abi();
    uint64_t arena_low = abi->arena_start ? abi->arena_start : MM_ARENA;
    uint64_t arena_high = abi->arena_end ? abi->arena_end : MM_ARENA_END;
    int custom_arena = arena_low != MM_ARENA || arena_high != MM_ARENA_END;
    return (MmSpace){.memory = memory, .low = WINDOW_LOW, .high = window_high, .shared_high = arena_low,
                     .shared_low = arena_high, .use_window_arena = custom_arena,
                     .arena_low = custom_arena ? arena_low : 0, .arena_end = custom_arena ? arena_high : 0,
                     .map_32bit_limit = map_32bit_limit, .host = &windows_host, .context = allocations};
}

MmSpace windows_memory_space(GuestMemory *memory, WindowsAllocation **allocations) {
    return space_of(memory, allocations);
}

int windows_memory_untouched(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned char *map) {
    uint64_t page = memory->page_size, end = start + size;
    MEMORY_BASIC_INFORMATION run;
    memset(map, 1, (size_t)(size / page));
    for (uint64_t at = start, to; at < end; at = to) {
        if (next_run(memory->window, at, end, &run, &to)) return -LINUX_ENOMEM;
        if (run.State == MEM_COMMIT) mm_pages_touched(map, page, at - start, to - start);
    }
    return 0;
}

int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]) {
    enum { MAP_ANONYMOUS = 0x20 };
    if (!(args[3] & MAP_ANONYMOUS)) return -LINUX_ENODEV;
    MmSpace space = space_of(memory, allocations);
    return mm_map(&space, args, NULL);
}

int64_t windows_mmap_file(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6],
                          const MmSource *source) {
    MmSpace space = space_of(memory, allocations);
    return mm_map(&space, args, source);
}

int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]) {
    MmSpace space = space_of(memory, allocations);
    return mm_remap(&space, args);
}

int windows_mprotect(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size,
                     uint64_t protection) {
    MmSpace space = space_of(memory, allocations);
    return mm_protect(&space, start, size, protection);
}

int windows_madvise(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size,
                    uint64_t advice) {
    MmSpace space = space_of(memory, allocations);
    return mm_advise(&space, start, size, advice);
}

int windows_msync(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size,
                  uint64_t flags) {
    MmSpace space = space_of(memory, allocations);
    return mm_sync(&space, start, size, flags);
}

int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size) {
    MmSpace space = space_of(memory, allocations);
    return mm_unmap(&space, start, size);
}

int windows_mincore(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t vector) {
    MmSpace space = space_of(memory, NULL);
    return mm_mincore(&space, start, size, vector);
}

uint64_t windows_brk(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t *brk,
                     uint64_t request) {
    MmSpace space = space_of(memory, allocations);
    return mm_brk(&space, start, brk, request);
}

void windows_release_allocations(const GuestMemory *memory, WindowsAllocation *allocations) {
    while (allocations) {
        WindowsAllocation *next = allocations->next;
        if (allocations->shared) {
            view_release(memory->window, next, allocations);
        } else {
            give_back(memory->window, next, allocations->base, allocations->size);
            free(allocations->origins);
            free(allocations);
        }
        allocations = next;
    }
}

void windows_allocations_free(WindowsAllocation *allocations) {
    while (allocations) {
        WindowsAllocation *next = allocations->next;
        if (allocations->shared) close_view_handles(allocations);
        free(allocations->origins);
        free(allocations);
        allocations = next;
    }
}

// Whether a fork child has some of [base, base + size): a region of `memory` there that the guest
// does not keep from its children (MADV_DONTFORK).
static int forked(const GuestMemory *memory, uint64_t base, uint64_t size) {
    for (size_t index = 0; index <= memory->region_count; ++index) {
        GuestRegion region = index ? *guest_region_at(memory, index - 1) : memory->stack;
        if (region.size && !(region.permissions & GUEST_DONTFORK) && region.start.value < base + size &&
            base < region.start.value + region.size)
            return 1;
    }
    return 0;
}

size_t windows_allocations_list(const WindowsAllocation *allocations, const GuestMemory *memory,
                                WindowsAllocationRecord *out, size_t capacity) {
    size_t count = 0;
    for (; allocations; allocations = allocations->next) {
        // A copy-on-write view's pages are private memory, which the child gets by content.
        if (allocations->copy || !forked(memory, allocations->base, allocations->size)) continue;
        if (count++ < capacity)
            out[count - 1] = (WindowsAllocationRecord){
                .base = allocations->base, .size = allocations->size, .offset = allocations->offset,
                .mapped = allocations->mapped, .section_size = allocations->section_size,
                .section = (uintptr_t)allocations->section,
                .file = (uintptr_t)allocations->file, .shared = (uint32_t)allocations->shared,
                .access = allocations->access,
            };
    }
    return count;
}

// Only reservations: the stack is private memory. In a guest window they go on the loader's list,
// which keeps them the guest's.
void windows_allocations_keep(const GuestMemory *memory, WindowsAllocation **allocations, uint64_t start,
                              uint64_t size) {
    for (WindowsAllocation **slot = allocations; *slot;) {
        WindowsAllocation *allocation = *slot;
        if (!allocation->shared && allocation->base < start + size && allocation->base + allocation->size > start) {
            *slot = allocation->next;
            if (memory->window) {
                allocation->next = *loader_of(memory->window);
                *loader_of(memory->window) = allocation;
            } else {
                free(allocation->origins);
                free(allocation);
            }
        } else {
            slot = &allocation->next;
        }
    }
}

// In a fork child: `view`'s view again where it was, its pages with what the guest's regions give
// them (`protection`) and the rest without access.
static int adopt_view(const WindowsAllocation *view, const GuestMemory *memory,
                      unsigned long (*protection)(unsigned permissions)) {
    const GuestWindow *window = memory->window;
    int error = give_slots(window, view->base, view->size);
    if (!error) error = span_claim(window, NULL, view->base, view->size);
    if (!error) error = view_map(window, view, host_protection(view->access));
    // Each page its region's protection and the rest none, once each: a page that only its section
    // reserves stays so where its region has all the view allows (set_protection).
    uint64_t end = view->base + view->mapped, at = view->base;
    for (size_t index = 0; !error && index < memory->region_count; ++index) {
        GuestRegion region = *guest_region_at(memory, index);
        uint64_t from = greater(region.start.value, at), to = lesser(region.start.value + region.size, end);
        if (from >= to) continue;
        if (at < from) error = set_protection(window, at, from, PAGE_NOACCESS, 0);
        if (!error) error = set_protection(window, from, to, protection(region.permissions), 0);
        at = to;
    }
    if (!error && at < end) error = set_protection(window, at, end, PAGE_NOACCESS, 0);
    return error;
}

int windows_allocations_adopt(const WindowsAllocationRecord *list, size_t count, const GuestMemory *memory,
                              unsigned long (*protection)(unsigned permissions), WindowsAllocation **out) {
    WindowsAllocation *allocations = NULL;
    int error = 0;
    while (!error && count--) {
        WindowsAllocationRecord record = list[count];
        WindowsAllocation *allocation = malloc(sizeof(*allocation));
        if (!allocation) {
            error = -LINUX_ENOMEM;
            break;
        }
        *allocation = (WindowsAllocation){
            .base = (uintptr_t)record.base, .size = (size_t)record.size, .next = allocations,
            .shared = (int)record.shared, .access = record.access, .section = (HANDLE)(uintptr_t)record.section,
            .file = (HANDLE)(uintptr_t)record.file, .offset = record.offset, .mapped = record.mapped,
            .section_size = record.section_size,
        };
        allocations = allocation;
        if (allocation->shared) error = adopt_view(allocation, memory, protection);
        // In a guest window, windows_reserve_at put the reservation on the loader's list: it is the
        // image's from here on.
        WindowsAllocation *none = NULL;
        for (WindowsAllocation **slot = memory->window ? loader_of(memory->window) : &none;
             !allocation->shared && *slot;) {
            WindowsAllocation *loader = *slot;
            if (loader->base == allocation->base) {
                *slot = loader->next;
                free(loader);
            } else {
                slot = &loader->next;
            }
        }
    }
    *out = allocations;
    return error;
}

// ---- The loader's memory in a guest window ------------------------------------------------------------

// mm_place_in's take: the range reserved on the loader's list of the window, and committed where
// `type` says.
static int take_window(void *context, uint64_t start, uint64_t size) {
    LoaderAllocation *allocation = context;
    const GuestWindow *window = allocation->memory->window;
    WindowsAllocation **loader = loader_of(window);
    MmSpace space = {.memory = (GuestMemory *)allocation->memory, .host = &windows_host, .context = loader};
    // Memory of its own, as VirtualAlloc's is: not in a reservation the loader has already (one of
    // the image an execve builds beside, whose regions the new one's layout does not see).
    for (const WindowsAllocation *held = *loader; held; held = held->next)
        if (held->base < granule_up(start + size) && held->base + held->size > granule_down(start))
            return -LINUX_EEXIST;
    int error = give_slots(window, start, size);
    if (!error) error = reserve(&space, start, start + size);
    if (!error && (allocation->type & MEM_COMMIT)) {
        error = set_protection(window, start, start + size, allocation->protection, 0);
        if (error) windows_guest_free(allocation->memory, (void *)(uintptr_t)start, (size_t)size);
    }
    if (!error) allocation->base = (void *)(uintptr_t)start;
    return error;
}

void *windows_guest_alloc(const GuestMemory *memory, uint64_t hint, size_t size, unsigned long type,
                          unsigned long protection) {
    LoaderAllocation allocation = {type, protection, NULL, memory};
    MmSpace space = space_of((GuestMemory *)memory, NULL);
    return mm_place_in(&space, hint, size, memory->window ? take_window : take_reservation, &allocation) < 0
               ? NULL : allocation.base;
}

void windows_guest_free(const GuestMemory *memory, void *guest, size_t size) {
    const GuestWindow *window = memory->window;
    if (!window) {
        VirtualFree(guest, 0, MEM_RELEASE);
        return;
    }
    uint64_t start = (uintptr_t)guest, end = start + size;
    for (WindowsAllocation **slot = loader_of(window); *slot;) {
        WindowsAllocation *allocation = *slot;
        if (allocation->base < end && allocation->base + allocation->size > start) {
            *slot = allocation->next;
            give_back(window, NULL, allocation->base, allocation->size);
            free(allocation);
        } else {
            slot = &allocation->next;
        }
    }
}

int windows_reserve_at(const GuestMemory *memory, uint64_t base, uint64_t size) {
    const GuestWindow *window = memory->window;
    if (!window)
        return VirtualAlloc((void *)(uintptr_t)base, (size_t)size, MEM_RESERVE, PAGE_NOACCESS) == (void *)(uintptr_t)base
                   ? 0 : -LINUX_EEXIST;
    MmSpace space = {.memory = (GuestMemory *)memory, .host = &windows_host, .context = loader_of(window)};
    int error = give_slots(window, base, size);
    return error ? error : reserve(&space, base, base + size);
}

void windows_copy_to_guest(const GuestMemory *memory, uint64_t guest, const void *bytes, uint64_t size) {
    copy_in(memory->window, guest, bytes, size);
}

