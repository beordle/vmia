#ifndef ELF_RUNTIME_WINDOWS_MEMORY_H
#define ELF_RUNTIME_WINDOWS_MEMORY_H

// Guest memory on Windows. Guest addresses are host addresses, all in the guest's own part of the
// address space (the arena), which holds guest memory only: a fork child (windows/fork.h), whose
// own start allocates as its parent's did, finds the guest's addresses free there.
//
// The memory system calls are core/mm.h's, with the arena as the window; this file gives them
// VirtualAlloc, VirtualProtect and VirtualFree. Windows reserves address space in units of its
// allocation granularity (64 KiB), coarser than a guest page: a range the guest maps may lie in
// reservations that already exist, which it commits, and in free address space, which it reserves
// first. Those reservations are `allocations`; one is released when no guest mapping is left in it.
// Reservations of others in the arena (windows_guest_alloc's, a fork child's) are only committed
// and decommitted. Pages the guest maps without access stay reserved but uncommitted until it
// gives them access, and then read as zero, as fresh pages must.
//
// Callers serialize the calls that change the memory and keep readers of GuestMemory out meanwhile.

#include "../core/guest.h"
#include "../core/mm.h"

typedef struct WindowsAllocation WindowsAllocation;

// The guest's address space as core/mm.h's memory system calls see it, with the arena as its
// window, for what maps memory at addresses it chooses itself (a snapshot's restore).
MmSpace windows_memory_space(GuestMemory *memory, WindowsAllocation **allocations);
// Marks in `map`, one byte per 4 KiB page, the pages of [start, start + size) that were never
// touched: not committed, so they read as zero (KernelSnapshotSave.untouched). 0 or a negative
// Linux errno.
int windows_memory_untouched(uint64_t start, uint64_t size, unsigned char *map);

// New guest memory for the loader, where core/mm.h's layout puts it given what `memory` holds
// (mm_place_with; `hint`: MM_ARENA_PROGRAMS for the program, 0 for the rest), skipping address
// space that is not free. VirtualAlloc's `type` and `protection`, and its result; the
// reservation spans whole units of the allocation granularity.
void *windows_guest_alloc(const GuestMemory *memory, uint64_t hint, size_t size, unsigned long type,
                          unsigned long protection);

// mmap(2) of anonymous memory with Linux's x86-64 argument order; -LINUX_ENODEV for a file, which
// the caller maps itself, and -LINUX_ENOSYS for shared memory, which Windows cannot hand to a
// fork child. Returns the address or a negative Linux errno.
int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
// mmap(2) of a private file mapping (args[3] without MAP_ANONYMOUS) as a copy: the file's
// `length` bytes at `contents`, from offset args[5] on.
int64_t windows_mmap_copy(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6],
                          const void *contents, uint64_t length);
int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int windows_mprotect(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection);
int windows_madvise(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t advice);
int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size);
int windows_mincore(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t vector);
// brk(2) (core/mm.h's mm_brk): the heap is [start, *brk).
uint64_t windows_brk(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t *brk,
                     uint64_t request);
void windows_release_allocations(WindowsAllocation *allocations);

// The allocations as {base, size} pairs, for a fork child (windows/fork.h): up to `capacity` of
// them in `out`; returns how many there are. And a list of them again, in the child, where the
// memory is already there. NULL for an empty list or no memory.
size_t windows_allocations_list(const WindowsAllocation *allocations, uint64_t (*out)[2], size_t capacity);
WindowsAllocation *windows_allocations_adopt(const uint64_t (*list)[2], size_t count);
// Takes the reservations that hold part of [start, start + size) off the list: they stay as long
// as the process does, as the loader's own do (windows_guest_alloc), and an execve does not
// release them. For the stack of a restored process (refactor/11-snapshot.md), which the new
// program takes over.
void windows_allocations_keep(WindowsAllocation **allocations, uint64_t start, uint64_t size);

// The host reservation (VirtualAlloc's allocation) that holds `address`, as {base, size}.
// Returns 0 when the address is free.
int windows_reservation_of(uint64_t address, uint64_t reservation[2]);

// Commits [start, start + size) with `protection` (PAGE_*) and sets that protection on pages
// already committed, across as many reservations as the range spans. 0 or a negative Linux errno.
int windows_commit(uint64_t start, uint64_t size, unsigned long protection);

#endif
