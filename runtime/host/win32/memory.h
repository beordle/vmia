#ifndef ELF_RUNTIME_WINDOWS_MEMORY_H
#define ELF_RUNTIME_WINDOWS_MEMORY_H

// Guest memory on Windows. Guest addresses are host addresses, all in the guest's own part of the
// address space (the arena), which holds guest memory only: a fork child (host/win32/fork.h), whose
// own start allocates as its parent's did, finds the guest's addresses free there.
//
// The memory system calls are core/mm/mm.h's, with the arena as the window; this file gives them
// the host's primitives. Windows reserves address space in units of its allocation granularity
// (64 KiB), coarser than a guest page: a range the guest maps privately may lie in reservations
// that already exist, which it commits, and in free address space, which it reserves first. Those
// reservations are `allocations`; one is released when no guest mapping is left in it.
// Reservations of others in the arena (windows_guest_alloc's, a fork child's) are only committed
// and decommitted. Pages the guest maps without access stay reserved but uncommitted until it
// gives them access, and then read as zero, as fresh pages must.
//
// A shared mapping (MAP_SHARED) is a view of a section, which `allocations` lists too: of a host
// file's section, so that what one process writes through it is what read() returns in every
// process and what the file holds; of a paging-file section for anonymous memory and for an image
// file, which never changes. The section's handle is inheritable, and a fork child maps it again
// at the same address (windows_allocations_list). A view starts on a granule at a file offset that
// is a multiple of one and owns every granule it touches, which core/mm/mm.h's layout leaves to it:
// - The kernel places a shared file mapping as far into a granule as its offset is into one, so
//   any page-aligned offset works. MAP_FIXED at an address that is not (offset - address a
//   multiple of 64 KiB) is EINVAL, as is a shared MAP_FIXED whose granules hold other guest
//   memory, or a private MAP_FIXED into a granule that keeps pages of a shared mapping.
// - Pages past the end of the file have no view (the section ends with the file): touching them
//   is SIGSEGV where Linux sends SIGBUS, and a file that grows later does not grow the view.
// - A shared mapping of a tmpfs file's section (core/host_memory.h) is a view as far as its
//   capacity, whose pages the section only reserves until the file holds them. Such a page stays
//   reserved only where the guest's access is all the view allows (set_protection: a page another
//   view commits comes up with the view's protection); the guest's first access to one faults to
//   windows_memory_touch, which core answers (held, or SIGBUS past the end of the file).
// - munmap of part of a view takes the guest's pages out of it: they lose all access, and the
//   granules left without guest pages are given back, which splits the view (on placeholders,
//   VirtualAlloc2 and MapViewOfFile3, the address space stays reserved meanwhile; without them,
//   or with --debug no-placeholders, the pieces are mapped into free address space again).
// - mprotect gives what the section allows (PROT_WRITE needs a file opened for writing: EACCES);
//   mremap cannot grow or move a shared mapping (ENOMEM; it shrinks); MADV_DONTNEED keeps the
//   shared contents; msync with MS_SYNC flushes the view and the file (FlushViewOfFile,
//   FlushFileBuffers).
// - The host refuses to shorten a file while a section of it is open (ftruncate: EBUSY).
//
// A private mapping of a host file or of a memory object (a tmpfs file's, a program image's) is a
// copy-on-write view of its section where one fits: its offset as far into a granule as its
// address is, and no other guest memory in the granules it covers. Where none fits (MAP_FIXED at
// any page, as ART maps its boot image) it is a copy of what the file holds then, as a private
// mapping of a file without a host handle (a pack's) always is: later writes to the file do not
// show in it, where on Linux they show in the pages not yet written.
//
// Callers serialize the calls that change the memory and keep readers of GuestMemory out meanwhile.

#include "../../core/guest.h"
#include "core/mm/mm.h"
#include "core/util/debug_options.h"

typedef struct WindowsAllocation WindowsAllocation;

// The placeholder calls (Windows 10 1803 and later, and wine): VirtualAlloc2, MapViewOfFile3 and
// UnmapViewOfFile2, which map views into address space reserved beforehand and give it back
// reserved, so that nothing else takes it meanwhile. NULL where the host has none, or with
// --debug no-placeholders.
typedef void *(__stdcall *WindowsVirtualAlloc2)(void *process, void *address, size_t size, unsigned long type,
                                                unsigned long protection, void *parameters, unsigned long count);
typedef void *(__stdcall *WindowsMapViewOfFile3)(void *section, void *process, void *address, unsigned long long offset,
                                                 size_t size, unsigned long type, unsigned long protection,
                                                 void *parameters, unsigned long count);
typedef int(__stdcall *WindowsUnmapViewOfFile2)(void *process, void *address, unsigned long flags);
typedef struct {
    WindowsVirtualAlloc2 reserve;
    WindowsMapViewOfFile3 map;
    WindowsUnmapViewOfFile2 unmap;
} WindowsPlaceholders;
const WindowsPlaceholders *windows_placeholders(void);

// The debugging switches this file reads (core/util/debug_options.h).
extern const DebugOptionInfo windows_memory_debug_options[];

// The guest's address space as core/mm/mm.h's memory system calls see it: the window is all a
// Windows process may allocate, the guest's alone in the arena and shared with the worker below
// and above it (MmSpace.shared_high, shared_low). For what maps memory at addresses it chooses
// itself (a snapshot's restore).
MmSpace windows_memory_space(GuestMemory *memory, WindowsAllocation **allocations);
// Marks in `map`, one byte per page of the guest's, the pages of [start, start + size) that were never
// touched: not committed, so they read as zero (KernelSnapshotSave.untouched). 0 or a negative
// Linux errno.
int windows_memory_untouched(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned char *map);

// New guest memory for the loader, where core/mm/mm.h's layout puts it given what `memory` holds
// (mm_place_with; `hint`: MM_ARENA_PROGRAMS for the program, 0 for the rest), skipping address
// space that is not free. VirtualAlloc's `type` and `protection`, and its result; the
// reservation spans whole units of the allocation granularity. The result is a guest address:
// in a guest window (window_memory.h) the memory is in the window's arena, and the caller reaches
// it through guest_memory_data.
void *windows_guest_alloc(const GuestMemory *memory, uint64_t hint, size_t size, unsigned long type,
                          unsigned long protection);
// Gives back what windows_guest_alloc reserved at guest address `guest`, `size` bytes of it.
void windows_guest_free(const GuestMemory *memory, void *guest, size_t size);
// A fork child's reservation of [base, base + size) at the parent's guest addresses, as
// windows_guest_alloc's are (in a guest window, of its placeholders). 0, or -LINUX_EEXIST.
int windows_reserve_at(const GuestMemory *memory, uint64_t base, uint64_t size);
// `size` bytes into guest memory at `guest`, which the guest's mappings hold (piece by piece in a
// guest window).
void windows_copy_to_guest(const GuestMemory *memory, uint64_t guest, const void *bytes, uint64_t size);

// mmap(2) of anonymous memory with Linux's x86-64 argument order; -LINUX_ENODEV for a file, which
// the caller maps with windows_mmap_file. Returns the address or a negative Linux errno.
int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
// mmap(2) of a file (args[3] without MAP_ANONYMOUS): a shared mapping of a host file maps its
// handle (source->host_file, a HANDLE, with source->writable); any other mapping copies the
// file's bytes (source->contents), and a shared one of those must be of a file that never changes.
int64_t windows_mmap_file(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6],
                          const MmSource *source);
int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int windows_mprotect(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size,
                     uint64_t protection);
int windows_madvise(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size,
                    uint64_t advice);
int windows_msync(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size,
                  uint64_t flags);
int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size);
int windows_mincore(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t vector);
// brk(2) (core/mm/mm.h's mm_brk): the heap is [start, *brk).
uint64_t windows_brk(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t *brk,
                     uint64_t request);
// Gives back what `allocations` of `memory` hold, and frees them.
void windows_release_allocations(const GuestMemory *memory, WindowsAllocation *allocations);
// Frees the records of `allocations` and closes their handles, leaving the address space alone: what
// a guest window that goes whole holds (windows_window_close).
void windows_allocations_free(WindowsAllocation *allocations);

// An allocation as a fork child receives it (host/win32/fork.h): a reservation, or a shared mapping's
// granules (`shared`) with the handles of its section and file, which are inheritable and which
// the parent lists for the child to inherit (0: none).
typedef struct {
    uint64_t base, size;
    uint64_t offset, mapped; // the view: `mapped` bytes of the section from `offset`, at `base`
    uint64_t section_size;   // the section's size, to the byte
    uint64_t section, file;
    uint32_t shared, access;
} WindowsAllocationRecord;

// The allocations for a fork child of the guest with `memory`, those its regions have some of but for
// MADV_DONTFORK ones: up to `capacity` of them in `out`; returns how many there are.
size_t windows_allocations_list(const WindowsAllocation *allocations, const GuestMemory *memory,
                                WindowsAllocationRecord *out, size_t capacity);
// In the child, once the private memory is back (windows_snapshot_restore_memory): the list of
// them again in *out, and each shared mapping's view mapped where it was, its pages with the host
// protection `protection` gives the permissions of `memory`'s regions. 0, or a negative Linux
// errno when an address is taken; *out holds what was adopted either way.
int windows_allocations_adopt(const WindowsAllocationRecord *list, size_t count, const GuestMemory *memory,
                              unsigned long (*protection)(unsigned permissions), WindowsAllocation **out);
// Takes the reservations that hold part of [start, start + size) off the list: they stay as long
// as the process does, as the loader's own do (windows_guest_alloc), and an execve does not
// release them. For the stack of a restored process (refactor/11-snapshot.md), which the new
// program takes over.
void windows_allocations_keep(const GuestMemory *memory, WindowsAllocation **allocations, uint64_t start,
                              uint64_t size);

// The host reservation (VirtualAlloc's allocation) that holds `address`, as {base, size}, in guest
// addresses. Returns 0 when the address is free.
int windows_reservation_of(const GuestMemory *memory, uint64_t address, uint64_t reservation[2]);

// A guest's access `access` (GUEST_READ, GUEST_WRITE or GUEST_EXEC) faulted at host address
// `address` of `memory`. Where it is a page of a shared mapping of a tmpfs file that the file's
// section only reserves (core/host_memory.h), core decides (kernel_tmpfs_touch): 1, the file
// holds the page now and it has the mapping's access, the access goes again; -1, the access is SIGBUS
// (past the end of the file, the mount full). 0 for any other fault. The caller holds the address
// space (the read side of the process's `mm`), and no tmpfs lock.
// Whether host address `address` is a page of a view that its section only reserves: what a fault
// asks first, before it takes any lock for windows_memory_touch.
int windows_view_reserved(uintptr_t address);
struct Instance;
int windows_memory_touch(struct Instance *instance, const GuestMemory *memory, uintptr_t address, unsigned access);

// Commits [start, start + size) with `protection` (PAGE_*) and sets that protection on pages
// already committed, across as many reservations as the range spans. 0 or a negative Linux errno.
int windows_commit(const GuestMemory *memory, uint64_t start, uint64_t size, unsigned long protection);

#endif
