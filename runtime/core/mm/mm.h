#ifndef ELF_RUNTIME_MM_H
#define ELF_RUNTIME_MM_H

#include "core/guest.h"
#include "core/instance/object.h"

enum {
    LINUX_MAP_ANONYMOUS       = 0x20u,
    LINUX_MAP_FIXED_NOREPLACE = 0x100000u,
    LINUX_MREMAP_MAYMOVE      = 1u,
    LINUX_MREMAP_FIXED        = 2u,
    LINUX_MREMAP_DONTUNMAP    = 4u,
};

// Locate the region covering `addr`. Returns 1 and writes *out_index if found.
int mm_find_region(const GuestMemory *memory, uint64_t addr, size_t *out_index);

// First tracked region with r->start + r->size > addr (O(log N) when indexed), or the
// first region in storage order when unindexed, or NULL if none.
const GuestRegion *mm_region_from(const GuestMemory *memory, uint64_t addr);

// Returns 1 and writes the lowest-address tracked region (including guest stack) whose end
// lies strictly above `addr`, or 0 if none exists. O(log N) when indexed.
int mm_region_at_or_after(const GuestMemory *memory, uint64_t addr, GuestRegion *out);

// Returns 1 iff [start, start + size) does not overlap any tracked region or guest stack.
int mm_range_free(const GuestMemory *memory, uint64_t start, uint64_t size);

// Convert GUEST_READ|GUEST_WRITE|GUEST_EXEC to Linux PROT_READ|PROT_WRITE|PROT_EXEC.
unsigned mm_linux_prot_from_perms(unsigned perms);

// Validate mremap(2) arguments against GuestMemory and compute page-aligned sizes
// and base permissions. Returns 0 on success or a negative Linux errno. For hosts that move
// memory themselves (macOS); hosts on MmSpace use mm_remap, which checks the same arguments.
int mm_validate_mremap(const GuestMemory *memory,
                       uint64_t old_addr, uint64_t old_size, uint64_t new_size,
                       uint64_t flags, uint64_t new_addr,
                       uint64_t *aligned_old, uint64_t *aligned_new,
                       unsigned *out_perms);

// Copy up to `bytes` from readable pages of [src_guest, src_guest+bytes) into `dst_host`.
// Unreadable (PROT_NONE) sub-ranges are left zeroed.
// The region at `start` (the stack too) has pages in a snapshot's file (GUEST_SNAPSHOT_PAGES): a
// restore's, before it maps them there. 0 or a negative Linux errno.
int mm_mark_snapshot_pages(GuestMemory *memory, uint64_t start);

void mm_copy_readable(const GuestMemory *memory, void *dst_host, uint64_t src_guest, uint64_t bytes);

// Region bookkeeping for hosts that map guest memory at guest addresses. The host changes its
// own mappings first and then records the result. Ranges are page aligned. Each call returns 0,
// or a negative Linux errno with the region list unchanged: -LINUX_EINVAL for an empty or
// wrapping range, -LINUX_ENOMEM when the list cannot grow. The guest stack
// (GuestMemory.stack) is not part of the list and is never changed.
//
// After each call the list is sorted by address and adjacent regions with the same permissions
// are one region, as Linux merges adjacent compatible mappings: a range lies in one region
// exactly when Linux would see one mapping there.
//
// mm_record_map: [start, start + size) now holds one mapping with `permissions`; whatever the
// list had there is replaced.
int mm_record_map(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions);
// The same for a shared mapping of object `object` (GuestRegion.object) from `offset` on, which
// this process holds (kernel_object_get): the list keeps the hold.
int mm_record_map_object(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                         KernelObjectId object, uint64_t offset);
// Prepare the region split, replace the host backing, then publish the new shared mapping.
int mm_replace_private(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                       int (*replace)(void *), void *context);
int mm_replace_shared_object(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions,
                             KernelObjectId object, int (*replace)(void *), void *context);
// The same for a private mapping the host made of `source`'s file from `source_offset` on (a
// source's MmHost.map), of program image `object` (none: KernelObjectId 0) from `offset` on: where the
// host keeps files (MmHost.file_keep), the region names the file too (GuestRegion.file), and a fork
// into another space maps what the process never wrote from it again (mm_fork_copy).
struct MmSpace;
struct MmSource;
int mm_record_map_file(const struct MmSpace *space, uint64_t start, uint64_t size, unsigned permissions,
                       KernelObjectId object, uint64_t offset, const struct MmSource *source, uint64_t source_offset);
// mm_record_unmap: nothing is mapped in [start, start + size) any more.
// Each call lets go of the objects (core/instance/object.h) that no region names any more.
int mm_record_unmap(GuestMemory *memory, uint64_t start, uint64_t size);
// mm_record_protect: the tracked bytes of [start, start + size) now have the access bits
// `access` (GUEST_READ | GUEST_WRITE | GUEST_EXEC); each region keeps its other flags.
int mm_record_protect(GuestMemory *memory, uint64_t start, uint64_t size, unsigned access);
// Add restrictions to an existing mapping while preserving its backing and protection.
int mm_record_restrict(GuestMemory *memory, uint64_t start, uint64_t size, unsigned restrictions);

// The highest address A in [low, high - size] such that [A, A + size) is free and A is a
// multiple of the page size, or 0 when there is none. low (nonzero), high and size are page
// aligned. Free is as the layout below sees it: a shared mapping takes the whole granules it
// touches.
uint64_t mm_find_free(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t size);

// ---- The guest address layout --------------------------------------------------------------------
//
// Guest addresses are host addresses on every host: a guest mapping is a host mapping at the same
// address. A snapshot of a process can then be restored, on this host or on another, only where
// every mapping can go back to its own address, so where guest memory goes is core's rule, the
// same for workers that exchange snapshots. A host with a reserved guest window can instead
// place anonymous mappings inside it (MmSpace.use_window_arena).
//
// - The arena [MM_ARENA, MM_ARENA_END), 16 TiB to 80 TiB, holds guest memory only, in every
//   worker. Windows leaves this part of the address space to programs that ask for it; the Linux
//   worker is a PIE, which Linux loads at two thirds of the 47-bit space (0x555555554000, plus up
//   to 1 TiB of randomization) with its brk heap right after it, and its libraries, thread stacks
//   and other mappings lie higher still (worker/linux_x86_64.c); macOS keeps its own memory low and its
//   nano malloc zone at 96 TiB.
// - What the guest leaves to the kernel goes in the arena, top-down from its end, in the order it
//   is asked for: the stack, then whatever the loader places without an address of its own (the
//   interpreter, the vDSO), then mmap without MAP_FIXED, and mremap's moves. A hint is taken
//   as Linux takes one, when its range is free anywhere in the worker's window (MmSpace), below
//   the arena too: ART maps its boot image at the address it was linked for, 0x70000000 on
//   Android's x86-64. In the parts of the window the host shares (MmSpace.shared_high,
//   shared_low) the host's own memory may be there, and refuses it; a refused hint goes where the
//   layout puts it. A hint is the guest's own choice, so where it lands still depends only on
//   what the guest did, but a host whose memory lies at the hint (Windows below the arena) puts
//   it elsewhere. MAP_32BIT memory goes below 2 GiB instead, where the worker's window has room
//   for it (Linux; none on Windows).
// - A position-independent program goes at MM_ARENA_PROGRAMS, when that is free; its heap (brk)
//   grows from its end. In a guest window's arena it goes two thirds of the way up the window, as
//   Linux puts one (ELF_ET_DYN_BASE), its heap growing up into the room that what is placed
//   top-down leaves (mm_program_hint).
// - What has an address of its own keeps it: a fixed-address program (ET_EXEC) and MAP_FIXED,
//   inside the worker's window (MmSpace), which may reach below the arena.
// - The loader's mappings start on a granule (MM_GRANULE, Windows' allocation granularity), where
//   Windows can reserve memory. A shared mapping takes the whole granules it touches: Windows maps
//   shared memory as section views, which start on a granule at a file offset that is a multiple
//   of one, and own every granule they touch. One the kernel places starts as far into its first
//   granule as its file offset is into one (0 for anonymous memory), so that the view can begin
//   at the granule with the file's granule; one that mremap moves keeps its place in its granule.
//   No other mapping is placed in the granules a shared one touches.
//
// A loader therefore maps the stack (MM_STACK_BYTES) first, then the program, its interpreter and
// the vDSO, all through mm_place or mm_place_with.
#define MM_ARENA UINT64_C(0x100000000000)
#define MM_ARENA_PROGRAMS UINT64_C(0x400000000000)
#define MM_ARENA_END UINT64_C(0x500000000000)
#define MM_GRANULE UINT64_C(0x10000)
#define MM_STACK_BYTES (UINT64_C(8) << 20) // the main thread's stack, as Linux's default RLIMIT_STACK

// For loaders that map without an MmSpace (Windows): finds where the layout puts a mapping of
// `size` bytes that the loader places (`hint`: MM_ARENA_PROGRAMS for the program, 0 for the
// rest), given what `memory` already holds, and calls `take` there. Where `take` returns
// -LINUX_EEXIST, the host has memory of its own there, and the next place down is tried. Returns
// the address, or `take`'s other error, or -LINUX_ENOMEM when the arena has no room.
typedef int (*MmTake)(void *context, uint64_t start, uint64_t size);
int64_t mm_place_with(const GuestMemory *memory, uint64_t hint, uint64_t size, MmTake take, void *context);

// ---- The memory system calls ---------------------------------------------------------------------
//
// An MmSpace is a guest address space whose mappings the host keeps at the guest's own addresses
// (through GuestMemory.fixed_backing where it has one), inside the window [low, high), which holds
// guest memory only and covers the arena. The mm_* functions below implement mmap, munmap,
// mprotect, mremap, madvise, mincore and brk with Linux's semantics: they check the arguments,
// choose addresses by the layout above, keep the region list (with the mm_record_* functions
// above) and tell the execution engine which guest memory changed (exec_hooks.h). The host only
// changes its own mappings, through MmHost.
//
// Callers serialize every change to one space, and keep code that reads GuestMemory without
// that serialization (another thread translating guest code) out while a change runs.

typedef struct MmSpace MmSpace;

// A file to map. A host maps the handle of a host file (a file descriptor on Linux, a HANDLE on
// Windows), and copies the bytes of a file it has no handle for (an image file): a private
// mapping, or a shared one of a file that never changes. The whole file, not the mapped part.
typedef struct MmSource {
    int64_t host_file;    // the host's handle, or -1
    const void *contents; // the file's bytes, or NULL
    uint64_t length;      // the number of bytes at `contents`
    // The bytes at `contents` stay there, unchanged, while the instance runs (an image's file): a host
    // may read them when the guest does rather than copy them now (WebAssembly's, guest_paged_borrow).
    int lasting;
    int immutable_file; // the file's contents cannot change for this instance
    // Whether the guest's open file may write the file, for a host whose handle does not say
    // (Windows): a shared mapping may only ever be writable when it may (else -LINUX_EACCES).
    int writable;
    unsigned mapping_flags; // additional GuestRegion flags set by a device
    unsigned forbidden_access; // device protection bits mprotect cannot add
    int shared_no_write; // a shared view may never gain write access (e.g. a sealed memfd)
    // `host_file` is a memory object (core/host_memory.h: a section on Windows), not a host file's
    // handle, though no tmpfs file holds it (`object`): a device's own memory (Binder's buffer).
    // A host maps it as itself, as a tmpfs file's.
    int memory_object;
    // What the file is (core/instance/object.h), for a shared mapping: a tmpfs file, whose bytes are a
    // memory object (KernelFileOps.memory_object), whose handle is `host_file` and whose size is
    // `length` (a section on Windows, which a host maps as itself rather than as a file's), or a
    // host file. A shared mapping's GuestRegion.object is the object of that key. Kind
    // KERNEL_OBJECT_NONE for a file no other process can share (a copy of its bytes).
    KernelObjectKey object;
    GuestMapping mapping;
} MmSource;

// A single mmap call. Preserve the original file and offset even when the
// backend supplies different arguments to the callback (e.g. a tmpfs slice).
typedef struct {
    void *context;
    int64_t (*map)(void *, const uint64_t[6], const MmSource *);
    GuestMapping mapping;
} MmFileMap;

GuestMapping mm_file_mapping(GuestFileDescription *file, uint64_t offset);
int64_t mm_map_backing(void *context, const uint64_t args[6], const MmSource *source);
// Label existing loader pages without changing their implementation or access.
int mm_record_mapping(GuestMemory *memory, uint64_t start, uint64_t size, GuestMapping mapping);
void mm_regions_release(GuestMemory *memory);

enum {
    MM_REPLACE = 1, // map: guest mappings in the range are replaced, as MAP_FIXED does
    MM_SHARED = 2,  // map: a shared mapping (MAP_SHARED)
    MM_KEEP_OLD = 4, // move: the old range stays mapped, with new zero-filled memory (MREMAP_DONTUNMAP)
};

// The host's side. Ranges are page aligned (GuestMemory.page_size), nonempty and inside the
// window. `access` is GUEST_READ | GUEST_WRITE | GUEST_EXEC, what the host mapping must allow; a
// host may allow more where it cannot express exactly that. Each call returns 0 or a negative
// Linux errno. The region list still describes the memory as it was before the call.
typedef struct {
    // Makes [start, start + size) new memory: zero-filled when `source` is NULL, else what the
    // file holds from `offset` on (zero past its end). Without MM_REPLACE the region list shows
    // the range free, and the host returns -LINUX_EEXIST when it has memory of its own there that
    // it must not replace; the caller then tries elsewhere. With MM_REPLACE whatever is mapped
    // in the range is replaced.
    int (*map)(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
               const MmSource *source, uint64_t offset);
    // Nothing is mapped in [start, start + size) afterwards. The range may hold holes.
    int (*unmap)(const MmSpace *space, uint64_t start, uint64_t size);
    // The mapped range [start, start + size) allows `access` afterwards; contents stay.
    int (*protect)(const MmSpace *space, uint64_t start, uint64_t size, unsigned access);
    // madvise(2) on the mapped range [start, start + size), with Linux's semantics: `advice` is one
    // Linux knows. After MADV_DONTNEED, MADV_DONTNEED_LOCKED and MADV_FREE private anonymous memory
    // reads as zero, and a private file mapping's pages read what the file holds again; a shared
    // mapping's pages keep what the shared object holds. Advice that only advises (the access
    // pattern, MADV_DONTFORK and the other fork advice, whose bookkeeping core keeps) changes no
    // contents. A host whose own madvise does not discard as Linux's does implements this with
    // mm_advise_discarding below.
    int (*advise)(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice);
    // Optional (NULL: the caller maps, copies and unmaps instead, and a shared mapping, which a
    // copy would not share, cannot grow or move: -LINUX_ENOMEM). Moves the mapping
    // [old, old + old_size), which is one region, to [to, to + new_size), keeping its contents
    // and its kind (anonymous, file, shared). `to` == `old` grows it in place, where the region
    // list shows the tail free. Otherwise [to, to + new_size) does not overlap the old range,
    // and whatever is mapped there is replaced. With MM_KEEP_OLD the old range stays mapped,
    // zero-filled. What a growth adds reads zero, but where move_grows_files says otherwise.
    int (*move)(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                unsigned flags);
    // Optional (NULL: nothing to do). msync(2) on [start, start + size), part of one shared file
    // mapping: what was written there reaches the file, and with MS_SYNC in `flags` (Linux's
    // MS_* values) the file's storage, before it returns.
    int (*sync)(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags);
    // Optional (NULL: a fork into another space, mm_fork_copy, fails with -LINUX_ENOSYS for a shared
    // mapping). Maps [start, start + size) of `space`, where the region list shows nothing, to the
    // same memory as [from_start, from_start + size) of `from`, a shared mapping there, with
    // `access`: what one process writes the other sees. Linux: mremap with an old size of 0; macOS:
    // mach_vm_remap without copy; Windows: the same section's view in the placeholder.
    int (*share)(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, const MmSpace *from,
                 uint64_t from_start);
    // Optional (NULL: mm_fork_copy copies the bytes, with `untouched` and `unwritten` below). For
    // mm_fork_copy: [start, start + size) of `space`, a private mapping `map` has just made there
    // with the region's own access (a host without `copy` gets it mapped writable), holds from now on what [start, start + size) of `from` holds, whatever either allows, as a copy
    // (what either writes afterwards the other does not see), which the host may make as late as it
    // likes (copy on write). 0, or a negative Linux errno.
    int (*copy)(const MmSpace *space, uint64_t start, uint64_t size, const MmSpace *from);
    // Optional (NULL: every page counts as touched). For mm_fork_copy, which copies only what anonymous
    // memory holds: marks in map[i] (1) each page i of [start, start + size), which lies in one piece
    // on the host, that was never touched (neither present nor swapped out), and reads as zero. 0, or
    // a negative Linux errno (the caller then copies every page).
    int (*untouched)(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map);
    // Optional (NULL: the pages `untouched` does not mark, read page by page; without it, none). For
    // a snapshot of a mapping that allows no access (a reservation, of which a part was used and made
    // PROT_NONE again: Linux keeps those bytes): the first run of pages of [start, start + size), part
    // of that mapping, that hold bytes, in *first and *length (*length 0: none), without going
    // through the rest page by page. A host without an MMU: the pages its tables have
    // (host/nommu/paged_space.c, which leaves an untouched reservation out of them). 0, or a
    // negative Linux errno.
    int (*held)(const MmSpace *space, uint64_t start, uint64_t size, uint64_t *first, uint64_t *length);
    // Optional snapshot accelerator. After copying verified bytes of a pinned
    // pack, record their provenance on the private allocation. While frozen,
    // fill only proven unchanged pages of the SAME pack into a zeroed array
    // (one byte offset per guest page). Writes, replacements and discards invalidate
    // provenance. Failed queries leave zeros. Never reset tracking on save.
    void (*remember_pack)(const MmSpace *space, const void *pack, uint64_t start, uint64_t size, uint64_t offset);
    void (*forget_pack)(const MmSpace *space, uint64_t start, uint64_t size);
    void (*clean_pack)(const MmSpace *space, const void *pack, uint64_t start, uint64_t size, uint64_t *offsets);
    // What `map` of a private file mapping takes: the offset and the address a multiple of this many
    // bytes (a page on a host that maps files page by page; 64 KiB on Windows). 0: none at all.
    uint64_t file_granule;
    // Whether `move` grows a private mapping that `map` made of a source's host_file (no `contents`)
    // in the file, as Linux's mremap does: what it adds reads the file's bytes on from there (zero
    // past its end). Core marks such regions (GUEST_FILE_PAGES) and leaves what their growth adds
    // alone; elsewhere it reads the guest's file into it (mm_remap). 0: the host copies a file's
    // bytes (WebAssembly's), or has no move.
    int move_grows_files;
    // Whether `map` reads the bytes of a source whose bytes last (MmSource.lasting) where they are,
    // until the guest writes them, rather than copying them (WebAssembly's): a program loader then
    // maps an image's file from them (kernel_image_fill).
    int reads_in_place;
    // Optional, the three or none (NULL: a fork into another space, mm_fork_copy, copies a private
    // file mapping's pages as it copies anonymous memory's). The file of a private file mapping, for
    // a fork into another space to map again (MmFile):
    //   file_keep: a handle of the host's own on `host_file`'s file (MmSource.host_file), which
    //     `map` takes as a source's, and what the file is (identity[0], identity[1]: on Linux and
    //     macOS its dev and ino; 0 and 0 when the host cannot say). 0, or a negative Linux errno.
    //   file_drop: lets go of a handle file_keep gave.
    //   unwritten: marks in map[i] (1) each page i of [start, start + size), part of one private file
    //     mapping and in one piece on the host, that reads what the file holds at its offset now, as a
    //     new private mapping of the file there would: the process never wrote it (or dropped what it
    //     wrote, MADV_DONTNEED). Linux: /proc/self/pagemap, a page neither present nor swapped, or a
    //     present page of the file's own (bit 61) rather than the process's copy. macOS would answer
    //     from mach_vm_page_query (a page not yet copied on write), Windows from QueryWorkingSetEx
    //     (a resident page still shared with the section); neither does yet. 0, or a negative Linux
    //     errno (the caller then copies every page).
    int (*file_keep)(int64_t host_file, int64_t *handle, uint64_t identity[2]);
    void (*file_drop)(int64_t handle);
    int (*unwritten)(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map);
    // Optional (NULL: the window is as large as it will be). For a host whose window is only as large
    // as the process has needed so far (WebAssembly's, host/wasm/memory.h): makes it reach at least
    // `high`, every mapping keeping its address and contents, and writes the space as it is then in
    // `grown` (its `high`, and what the host derives from it). The window's bytes may move on the
    // host: a pointer into them (guest_memory_data) taken before is stale. Core asks when what it
    // places in a window whose arena reaches its top finds no room (mm_map, mremap, mm_place,
    // mm_place_in), and before a fork copies a larger window into it (mm_fork_copy). 0, or
    // -LINUX_ENOMEM.
    int (*grow)(const MmSpace *space, uint64_t high, MmSpace *grown);
} MmHost;

// A file that private mappings of a memory map (GuestRegion.file): the host's own handle of it
// (MmHost.file_keep), held while a region of some memory of the host process names it, and let go of
// (MmHost.file_drop) with the last one. Regions of one memory that map the same file name one MmFile;
// a fork child's name its parent's.
typedef struct MmFile {
    int refs; // the regions that name it, of every memory (atomic)
    int64_t handle;
    uint64_t identity[2];
    void (*drop)(int64_t handle);
} MmFile;

// What the host mapping must allow for a region's `permissions`. The engine runs guest code only
// from its translations, so guest code is data to the host and is never host-executable
// (exec_hooks.h).
unsigned mm_host_access(unsigned permissions);

struct MmSpace {
    GuestMemory *memory;
    uint64_t low, high;       // the window
    // The parts of the window where the host has memory of its own too: from `low` to shared_high
    // (0: none) and from shared_low to `high` (0: none); between them the window is the guest's
    // alone. The Linux worker's memory lies above the arena; Windows' below it and above it. In
    // those parts the guest maps only where the host has nothing, and replaces or unmaps only its
    // own mappings: a MAP_FIXED over the host's memory fails with ENOMEM, as one past the end of
    // the address space does, and an munmap of a range leaves the host's memory in it alone.
    uint64_t shared_high, shared_low;
    uint64_t map_32bit_limit; // where MAP_32BIT mappings must end, or 0 when the ABI has no MAP_32BIT
    // The whole window is a host reservation for the guest, including automatic placements.
    int use_window_arena;
    // With use_window_arena: where what the kernel places goes, [arena_low, arena_end) (0: low / high). A
    // hint is taken anywhere in [low, high) where it is free, as Linux takes one.
    uint64_t arena_low;
    uint64_t arena_end;
    // Optional [lib_hint_low, lib_hint_high) sub-range inside the arena where private read-only or
    // executable ELF ET_DYN file mappings without a caller hint receive a deterministic preferred
    // base derived from (dev, ino), keeping cross-process code caches valid across out-of-order
    // dlopen() sequences and falling back to top-down placement on collision.
    uint64_t lib_hint_low;
    uint64_t lib_hint_high;
    const MmHost *host;
    void *context;            // the host's
};

// With the MM read lock held, recognize an anonymous fixed request whose
// valid address range is already occupied. Other requests still go to mm_map.
int mm_mmap_noreplace_collision(const MmSpace *space, const uint64_t args[6]);

// mmap(2) with Linux's x86-64 argument order. `source` is the file for a mapping without
// MAP_ANONYMOUS (NULL: -LINUX_EBADF); it is ignored for anonymous ones. Returns the address or a
// negative Linux errno.
int64_t mm_map(const MmSpace *space, const uint64_t args[6], const MmSource *source);
// As mm_map, with an explicit power-of-two virtual address alignment (0: default page/granule).
int64_t mm_map_aligned(const MmSpace *space, const uint64_t args[6], const MmSource *source, uint64_t alignment);
int mm_unmap(const MmSpace *space, uint64_t start, uint64_t length);
int mm_protect(const MmSpace *space, uint64_t start, uint64_t length, uint64_t protection);
// mremap(2) with Linux's argument order. Returns the address or a negative Linux errno.
int64_t mm_remap(const MmSpace *space, const uint64_t args[6]);
int mm_advise(const MmSpace *space, uint64_t start, uint64_t length, uint64_t advice);

// MmHost.advise for a host whose madvise(2) does not discard as Linux's does (macOS's MADV_DONTNEED
// and MADV_FREE only advise; Windows has none): Linux's rules here, the host's mappings changed
// through `discard` on [start, start + size) (what mm_advise passes MmHost.advise). Advice that
// only advises does nothing. MADV_DONTNEED, MADV_DONTNEED_LOCKED and MADV_FREE call `discard` on
// each private mapping's part of the range in address order, with `kind` MM_DISCARD_ANONYMOUS for
// private anonymous memory (the stack among it), which reads as zero afterwards, or MM_DISCARD_FILE
// for a private file mapping, whose pages read what the file holds again, and with `access`, what
// the host mapping allows there (mm_host_access); a shared mapping keeps its contents. MADV_FREE of
// anything but private anonymous memory is -LINUX_EINVAL, as Linux's; MADV_REMOVE is, as Linux's,
// -LINUX_EINVAL on private anonymous memory and -LINUX_EACCES on a private or never writable file
// mapping, and -LINUX_EOPNOTSUPP on a shared one, whose object's pages such a host cannot free. A
// refusal comes before anything is discarded. 0, or the first error.
enum { MM_DISCARD_ANONYMOUS = 1, MM_DISCARD_FILE = 2 };
typedef int (*MmDiscard)(const MmSpace *space, uint64_t start, uint64_t size, unsigned kind, unsigned access,
                         void *context);
int mm_advise_discarding(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice, MmDiscard discard,
                         void *context);
// RLIMIT_MEMLOCK as the locking calls take it: the soft limit in bytes, MM_LOCK_UNLIMITED for a
// caller with CAP_IPC_LOCK (whom no limit binds, as Linux's capable() checks).
#define MM_LOCK_UNLIMITED UINT64_MAX
// Whether `more` bytes may be locked on top of what is (Linux's mlock_future_ok): a mapping made
// locked (MAP_LOCKED, mlockall(MCL_FUTURE)) or a locked one that grows (mremap) asks it, and
// fails with EAGAIN where it may not.
int mm_lock_future_ok(const GuestMemory *memory, uint64_t more, uint64_t limit);
// What mlockall(2) does with `flags` (MM_LOCK_CURRENT, MM_LOCK_FUTURE, MM_LOCK_ONFAULT, which the
// caller checked as mlockall does) and munlockall(2) with 0, as Linux's apply_mlockall_flags:
// MM_LOCK_FUTURE marks every later mapping (GuestMemory.default_flags), and anything but it alone
// marks (with MM_LOCK_CURRENT) or unmarks every mapping there is now.
enum { MM_LOCK_CURRENT = 1, MM_LOCK_FUTURE = 2, MM_LOCK_ONFAULT = 4 };
// mlock(2), mlock2(2) (`flags` MM_LOCK_CURRENT, with MM_LOCK_ONFAULT for MLOCK_ONFAULT) and
// munlock(2) (`flags` 0): the whole pages [start, start + length) touches are marked GUEST_LOCKED,
// or unmarked; ENOMEM where any of them is not mapped. Locking is held to `limit` as Linux's
// do_mlock holds it: EPERM where it is 0 (can_do_mlock), ENOMEM where what would then be locked
// is more. Linux faults the pages in, which here they already are as far as anything can see
// (mm_mincore), but a PROT_NONE page it cannot: such a range is marked and the call fails with
// ENOMEM, unless MM_LOCK_ONFAULT. The stack is one region: it is marked when the range covers all
// of it, and left as it is when the range covers part of it. The marks are core's bookkeeping
// alone; no host call is made (a host's own lock limits do not apply).
int mm_lock(GuestMemory *memory, uint64_t start, uint64_t length, uint64_t flags, uint64_t limit);
// mlockall(2) and munlockall(2) (`flags` 0), held to `limit` as Linux's: EPERM where it is 0 (but
// for munlockall), ENOMEM with MM_LOCK_CURRENT where everything mapped is more than it.
int mm_lock_all(GuestMemory *memory, uint64_t flags, uint64_t limit);
// A fork child's memory, which the host's fork copied whole: Linux's child has no locked memory
// and no MCL_FUTURE. mm_fork_copy's child is made so already.
void mm_forked(GuestMemory *memory);
// msync(2): the arguments as Linux checks them, then MmHost.sync on each shared file mapping in
// the range.
int mm_sync(const MmSpace *space, uint64_t start, uint64_t length, uint64_t flags);
// mincore(2): every mapped page counts as resident.
int mm_mincore(const MmSpace *space, uint64_t start, uint64_t length, uint64_t vector);
// Sparse mincore (BSD/Darwin): accepts an unaligned start, reports holes as `anon_flag` alone,
// and marks mapped pages with `incore_flag` (plus `anon_flag` for anonymous regions/stack).
int mm_mincore_sparse(const GuestMemory *memory, uint64_t address, uint64_t length, uint64_t vector,
                      uint8_t incore_flag, uint8_t anon_flag);

// brk(2): the heap is [start, *brk), anonymous read-write memory that grows and shrinks at its
// end; `start` is where the program's last segment ends, page aligned, and 0 when the process
// has no heap. Returns the new break, or the old one when `request` is below `start` or the heap
// cannot grow there, as Linux does.
uint64_t mm_brk(const MmSpace *space, uint64_t start, uint64_t *brk, uint64_t request);

// For loaders: maps `size` bytes (page aligned) with `permissions` (GUEST_READ | GUEST_WRITE |
// GUEST_EXEC, and GUEST_ANONYMOUS for anonymous memory) without replacing anything, and records
// the region. With `fixed`, exactly at `start`, which must be free and in the window; otherwise
// where the layout puts what a loader places (mm_place_with, with `start` for the hint). Returns
// the address or a negative Linux errno.
int64_t mm_place(const MmSpace *space, uint64_t start, uint64_t size, unsigned permissions, int fixed);
// Where the layout puts a position-independent program in `space`, the `start` its loader asks
// mm_place for (the layout above).
uint64_t mm_program_hint(const MmSpace *space);
// mm_place_with in `space`'s arena, as the layout places what the kernel places there (a guest
// window's own, MmSpace.use_window_arena): for a loader that maps without the space's host
// (Windows' in a guest window). MM_ARENA_PROGRAMS for `hint` is the space's mm_program_hint.
int64_t mm_place_in(const MmSpace *space, uint64_t hint, uint64_t size, MmTake take, void *context);

// A fork into another address space, where no host fork copies memory (refactor/22-single-process.md,
// section 15): `child`, empty, gets a copy of `parent`'s mappings, its stack and its region list.
// Each private mapping is new anonymous memory with the bytes of the parent's readable pages (zero
// for madvise(MADV_WIPEONFORK) memory, and for pages the parent cannot read), then the parent's
// permissions, but one that names its file (GuestRegion.file): a new private mapping of the file at
// the same offset, with the bytes of the pages the parent wrote (MmHost.unwritten), so that the others
// read what the file holds, as on Linux, where they are the file's page cache; each shared one is the
// same memory (MmHost.share); madvise(MADV_DONTFORK) memory is left out. The objects the regions name are held as the parent holds them (core/instance/object.h:
// the holder is the host process). The caller keeps both spaces from changing meanwhile. 0, or a
// negative Linux errno with what was copied still in `child` (the caller discards it).
int mm_fork_copy(const MmSpace *child, const MmSpace *parent);

// For a host's `untouched` and `unwritten`, whose map has an entry per page of the guest's, while the
// host answers for pages of its own, smaller (4 KiB under a 16 KiB guest page) or larger: with every
// entry 1 first, clears those of the pages (of `page` bytes) that [from, to), bytes counted from the
// range's start that the host says are touched, lies in or overlaps. A page keeps its 1 only when none
// of its bytes are touched.
void mm_pages_touched(unsigned char *map, uint64_t page, uint64_t from, uint64_t to);

// Tears down all guest mappings in `space` (regions and stack) and detaches any attached lazy
// snapshot table so execve/process teardown cannot leave stale lazy stack or region chunks.
void mm_reset(const MmSpace *space);

#endif
