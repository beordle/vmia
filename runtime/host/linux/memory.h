#ifndef ELF_RUNTIME_LINUX_MEMORY_H
#define ELF_RUNTIME_LINUX_MEMORY_H

// Guest memory on a Linux host. Guest addresses are host addresses: every guest mapping is a
// host mapping at the same address, inside the guest window [low, high). Below shared_low the
// window is the guest's alone, every host mapping lies above it (host/linux/engine.h); it covers
// core/mm/mm.h's arena, where everything the guest does not place itself goes, and reaches below
// it for fixed-address programs and MAP_FIXED. From shared_low up to high, the end of Linux's user
// address space, the guest maps what it names an address for where the worker has no memory of
// its own (MmSpace.shared_low). The memory system calls are core/mm/mm.h's on this window; this
// file gives them the host's mmap, munmap, mprotect, madvise and mremap.
//
// Callers of the functions that change it hold `lock`, the process's KernelLocks.mm, for writing
// (the dispatcher takes it for the calls that change the address space, core/event/kernel_lock.h),
// so changes never overlap, and code that reads guest memory outside a system call, the engine
// translating guest code on another thread, holds it for reading and sees the host's mappings and
// GuestMemory agree. mincore and msync are called with it held for reading.

#include "../../core/guest.h"
#include "../../core/host_sync.h"
#include "core/mm/mm.h"
#include "core/mm/guest_window.h"

typedef struct {
    GuestMemory memory;
    uint64_t low, high, shared_low;
    // Optional architecture-portable arena [arena_low, arena_end) inside [low, high) (0: use MM_ARENA).
    uint64_t arena_low, arena_end;
    uint64_t lib_hint_low, lib_hint_high;
    // A 32-bit program's space (linux_memory_set_narrow): its TASK_SIZE, which ends the window and
    // the arena, and `wide` keeps what they were for a 64-bit program. 0: a 64-bit program's.
    // `stack_top` is its STACK_TOP, where its stack ends (at most `narrow`).
    uint64_t narrow, stack_top;
    struct { uint64_t high, arena_low, arena_end, lib_hint_low, lib_hint_high; } wide;
    uint64_t brk_start, brk;
    KernelRwLock *lock;
    // A space in a guest window (arch/window.h; core/mm/guest_window.h; linux_memory_init_window,
    // linux_memory_init_chunked): guest address g is at its host address there (window.view). Without
    // one guest addresses are host addresses.
    GuestWindowTables window;
} LinuxAddressSpace;

// The pages [host, host + size) of a mapping of an image file (MmSource.contents, which no host
// descriptor holds; core/fs/imagefs.h), from the file's byte `offset`: anonymous memory, at `host`
// in place of what was there, holding a copy of the file's bytes and zeros past its end, with the
// host protection `protection`. 0 or a negative Linux errno.
int linux_memory_copy_in(void *host, uint64_t size, int protection, const MmSource *source, uint64_t offset);

// After a mapping of host file `fd` from its byte `offset` at [host, host + size), with the host
// protection `protection`: where the guest's pages are larger than the host's (an AArch64 guest's 16
// KiB on a 4 KiB host), the host pages of the guest page that holds the file's end that lie wholly
// past it become anonymous zeros. Linux with the guest's pages shows zeros on the rest of that page;
// the host's mapping would fault there (SIGBUS), in the guest or in the loader that zeroes a bss.
// Pages wholly past the guest page stay the file's and fault as Linux's do. In a shared mapping
// those zeros are the process's own, as what Linux shows past a file's end never reaches the file.
// 0 or a negative errno.
int linux_memory_zero_tail(void *host, uint64_t size, int protection, int fd, uint64_t offset, uint64_t guest_page);

// An empty space with the guest's pages of `page_size` bytes (GuestAbi.page_size) and the window
// [low, high), the guest's alone below shared_low, all page aligned, with `lock` (the process's
// KernelLocks.mm) guarding it.
void linux_memory_init(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t high, uint64_t shared_low,
                       KernelRwLock *lock);

// An empty space (a new one, or after linux_memory_reset) for a 32-bit program, whose window ends
// at `task_size`, the TASK_SIZE Linux gives such a compat task (IA-32's LINUX_IA32_TASK_SIZE,
// AArch32's LINUX_ARM32_TASK_SIZE; refactor/57-ia32.md, 58-aarch32.md), and whose
// arena, where mmap places from the top down, ends a stack gap below it at Linux's mmap_base:
// RLIMIT_STACK and the guard gap, at least 128 MiB (LINUX_IA32_STACK_GAP). An IA-32 program
// counts on it: bionic's ziparchive checks that a name in a mapped archive lies below
// start + 0xffffff, which wraps for a mapping just under 4 GiB. `task_size` 0: back to the 64-bit
// program's window and arena it had. Its stack ends at `stack_top`, Linux's STACK_TOP (0: at
// `task_size`): an AArch32 program's at the vectors page (AARCH32_VECTORS_BASE, the kuser
// helpers' page) arm64 Linux maps at the top of its 4 GiB.
enum { LINUX_IA32_TASK_SIZE = 0xffffe000, LINUX_IA32_STACK_GAP = 128u << 20 };
#define LINUX_ARM32_TASK_SIZE UINT64_C(0x100000000) // arm64's TASK_SIZE_32 with 4 KiB pages
void linux_memory_set_narrow(LinuxAddressSpace *space, uint64_t task_size, uint64_t stack_top);

// An empty space in a guest window of `size` bytes (arch/window.h), which this reserves, aligned to
// GUEST_WINDOW_ALIGN: the guest's alone, from `low` up, everything the guest leaves to the kernel
// placed inside it (MmSpace.use_window_arena), its memory reached through GuestMemory's fixed range,
// which covers it. Host mappings are made at window.base + the guest's addresses
// (host/linux/window_memory.c). 0, or a negative Linux errno.
int linux_memory_init_window(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t size,
                             KernelRwLock *lock);
// An empty space in a chunked guest window (arch/window.h) of chunks of 2^shift bytes: the guest's
// whole address space ([low, 2^GUEST_WINDOW_ADDRESS_BITS)), with what the kernel places in [low,
// arena), whose chunks the host holds in one piece from the start; every other chunk gets a host
// slot of its own as the guest first maps in it (host/linux/window_memory.c). 0, or a negative
// Linux errno.
int linux_memory_init_chunked(LinuxAddressSpace *space, size_t page_size, uint64_t low, uint64_t arena,
                              unsigned shift, KernelRwLock *lock);
// The host's side of core/mm/mm.h for a space in a window (window_memory.c).
extern const MmHost linux_window_host;

// For readers that do not hold the process lock. Writers (the functions below) must not be
// called while holding it.
void linux_memory_read_lock(LinuxAddressSpace *space);
void linux_memory_read_unlock(LinuxAddressSpace *space);
// The read side if it can be had at once: nonzero when taken.
int linux_memory_try_read_lock(LinuxAddressSpace *space);

// mmap(2) with the Linux x86-64 argument layout. `source` is the file behind args[4] for a file
// mapping (its host descriptor and the guest's open file), or NULL.
int64_t linux_memory_map(LinuxAddressSpace *space, const uint64_t args[6], const MmSource *source);
int linux_memory_unmap(LinuxAddressSpace *space, uint64_t start, uint64_t size);
int linux_memory_protect(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t protection);
int64_t linux_memory_remap(LinuxAddressSpace *space, const uint64_t args[6]);
int linux_memory_advise(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t advice);
// mincore(2) and msync(2); they only read, so they take the read lock and may run beside readers.
int linux_memory_mincore(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t vector);
int linux_memory_sync(LinuxAddressSpace *space, uint64_t start, uint64_t size, uint64_t flags);
uint64_t linux_memory_brk(LinuxAddressSpace *space, uint64_t request);

// Unmaps all guest memory, for execve.
void linux_memory_reset(LinuxAddressSpace *space);
// A space in a guest window whose guest process ended while its host process goes on: unmaps all
// guest memory, gives back the region list, and closes the window: kept for the next guest process
// (guest_window_close), or given back (guest_window_destroy) where something stayed mapped.
void linux_memory_destroy(LinuxAddressSpace *space);

// Whether the guest has a shared mapping (MAP_SHARED), the only memory other processes can see.
int linux_memory_shared(const LinuxAddressSpace *space);

// Maps the main thread's stack, `size` bytes read-write, where the layout puts what the loader
// maps first (core/mm/mm.h: at the top of the arena), and records it as GuestMemory.stack. Returns
// the lowest address or a negative Linux errno.
int64_t linux_memory_map_stack(LinuxAddressSpace *space, uint64_t size);

// Maps [start, start + size) read-write for the loader (core/mm/mm.h's mm_place): at exactly `start`
// when `fixed`, else where the layout puts it, at `start` if that is free (0: no preference).
// Returns the address or a negative Linux errno.
int64_t linux_memory_reserve(LinuxAddressSpace *space, uint64_t start, uint64_t size, int fixed);

// core/mm/mm.h's view of the space, for core/ code that maps or protects in it itself (a snapshot's
// restore). The caller holds the process lock, and no other thread runs.
MmSpace linux_memory_view(LinuxAddressSpace *space);

// `count` (at most 512) of this process's /proc/self/pagemap entries from host page `first`, read
// here or, for a caged worker, by the broker (flags only, no frame numbers). 0 or -errno.
int linux_memory_pagemap(uint64_t first, size_t count, uint64_t *entries);

// Snapshots (KernelSnapshotSave.untouched): marks the pages of the space's [start, start + size) that
// this process has never touched (neither present nor swapped out, /proc/self/pagemap). 0 or -errno.
int linux_memory_untouched(const LinuxAddressSpace *space, uint64_t start, uint64_t size, unsigned char *map);
// MmHost.unwritten: the same, and also the pages present that are the file's own (pagemap's bit 61),
// of a private file mapping: the pages that read what the file holds.
int linux_memory_unwritten(const LinuxAddressSpace *space, uint64_t start, uint64_t size, unsigned char *map);
// MmHost.held: the first run of this process's pages of [host, host + size) (host addresses, in one
// piece) that are present or swapped out, as its offset from `host` and its bytes (0: none), here or,
// for a caged worker, by the broker (linux_pagemap_held). 0 or -errno.
int linux_memory_held(uintptr_t host, uint64_t size, uint64_t *offset, uint64_t *bytes);

#endif
