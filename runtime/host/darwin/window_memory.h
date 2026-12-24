#ifndef ELF_RUNTIME_DARWIN_WINDOW_MEMORY_H
#define ELF_RUNTIME_DARWIN_WINDOW_MEMORY_H

// Where a guest process's memory is on a macOS host: one address space (DarwinGuestSpace) per guest
// process, which owns that (refactor/22-single-process.md, sections 13–15, "接进 engine 和 worker").
// Four kinds, the first process's chosen once by the worker (worker/darwin_aarch64.c) before its
// memory; a guest process the host process makes for another's fork or a vfork child's execve
// (section 15) has one like its creator's (darwin_space_init_like):
//
// - the host's own memory (darwin_space_init): guest addresses are the host's, and the guest's
//   memory is outside core/mm (darwin_guest.c's own calls). No snapshot, no --debug window. Where a
//   fixed-address program runs without a window: its addresses are low, where macOS keeps its own;
// - the checkpoint arena (darwin_space_init_reserved): [MM_ARENA, MM_ARENA_END) (16 TiB to 80 TiB),
//   where guest addresses are the host's (an identity window, which translated code needs no
//   conversion for) and matches core/mm's cross-host layout so snapshots migrate across Linux and
//   macOS. Where a position-independent program of a process that can be snapshotted runs without
//   --debug window. A host process has at most one.
//   Which of these two a process is in follows the process (DarwinGuestSpace.snapshots) and its
//   program (darwin_space_fit), at its start and at each execve;
// - a linear guest window (darwin_space_init_linear) and a chunked one (darwin_space_init_chunked,
//   arch/window.h; core/mm/guest_window.h), as host/linux/window_memory.c's on Linux: the window's
//   reservation (mach_vm_map, no access and no memory), the guest's mappings put in it with
//   MAP_FIXED where the window puts the guest's addresses, and what the guest unmaps reserved again.
//   As many as the host's address space holds.
//
// In the last three core/mm/mm.h keeps the memory (darwin_space_managed): core's memory calls run on
// darwin_space_mm, piece by piece where the window lays the guest's memory out on the host
// (guest_window_each_piece; an identity window is one piece), and a snapshot is taken and restored
// through that MmSpace: it records guest addresses, so it restores in any configuration whose guest
// address space holds its mappings (the checkpoint arena's [MM_ARENA, MM_ARENA_END), a linear
// window's [64 KiB, size), a chunked window's whole 47 bits), and core refuses one that does not
// fit, saying where. The changes of a space are made one at a time: under the host process's lock.

#include "guest_advice.h"
#include "core/mm/guest_window.h"
#include "core/mm/mm.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef enum {
    DARWIN_SPACE_HOST,     // the host's own memory, outside core/mm
    DARWIN_SPACE_RESERVED, // the checkpoint reservation
    DARWIN_SPACE_LINEAR,   // a linear guest window
    DARWIN_SPACE_CHUNKED,  // a chunked guest window
    DARWIN_SPACE_SUBPAGES, // independent 4 KiB pages backed by host mappings (HV, the IR JIT)
} DarwinSpaceKind;

// Reserve the final 16 KiB of the hardware VA range for the shared EL1 vectors.
#define DARWIN_HV_EL0_END ((UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS) - UINT64_C(16384))

struct DarwinSubpageMappings;

typedef struct DarwinGuestSpace {
    GuestMemory memory; // the guest's memory, as core and the engine see it (memory.window: the window's)
    DarwinSpaceKind kind;
    GuestWindowTables window; // a guest window's (an identity window's view is all zero)
    // The guest's addresses are [low, high); the loader's placements go down from `top` (the end of
    // the reservation or of a linear window, a chunked window's arena's), the next one below `next`.
    // Optional kernel placement bounds [arena_low, arena_end) override [low, window.arena_end) for
    // MmSpace (e.g. Darwin 64-bit __PAGEZERO at 4 GiB and lazy chunks up to commpage).
    uint64_t low, high, top, next, arena_low, arena_end;
    uint64_t lib_hint_low, lib_hint_high;
    // What made it, for another like it: a linear window's size, a chunked one's chunks and arena.
    uint64_t size, arena;
    unsigned shift;
    struct DarwinSubpageMappings *subpage_mappings;
    DarwinAdvice advice; // the host files of its private file mappings (guest_advice.h)
    // The process can be snapshotted (snapshot_gate.h): without a window, its position-independent
    // programs go in the checkpoint reservation (darwin_space_fit). Its worker's to set.
    int snapshots;
    void *owner;         // whose space it is (the engine's object of its guest process), for its user
} DarwinGuestSpace;

// The host's own memory, with the guest's pages of `page_size` bytes (GuestAbi.page_size).
void darwin_space_init(DarwinGuestSpace *space, size_t page_size);
// The checkpoint reservation. 0, or a negative Linux errno (-LINUX_ENOMEM where the host has memory
// of its own there, or another space of the host process has it).
int darwin_space_init_reserved(DarwinGuestSpace *space, size_t page_size);
int darwin_space_init_subpages(DarwinGuestSpace *space);
// The space, which holds nothing of the guest's, made one of independent pages in place, for an engine
// that reaches guest memory through GuestMemory alone (worker/darwin_cross_engine.h): its owner and its
// instance's objects stay. 0, or a negative Linux errno.
int darwin_space_become_subpages(DarwinGuestSpace *space);
// The bounds and the page size of a space of independent pages, empty, for a program of `machine`:
// GUEST_AARCH64, or GUEST_AARCH32, whose program is all in its 4 GiB (refactor/58-aarch32.md).
void darwin_space_set_machine(DarwinGuestSpace *space, GuestMachine machine);
void darwin_space_randomize(DarwinGuestSpace *space, const struct Instance *instance);
// A linear window of `size` bytes (a multiple of 4 GiB; one of exactly 4 GiB is translated so that
// it holds every access: AARCH64_WINDOW_LINEAR_4G), or a chunked one of chunks of 2^shift bytes with
// an arena of `arena` bytes, where what the kernel places goes. 0, or a negative Linux errno.
int darwin_space_init_linear(DarwinGuestSpace *space, size_t page_size, uint64_t size);
int darwin_space_init_chunked(DarwinGuestSpace *space, size_t page_size, unsigned shift, uint64_t arena);
// The space, empty (a process's start, or an execve once the old program is gone), made fit for a
// program at fixed addresses (`fixed`) or not: without a window, a position-independent program of
// a process that can be snapshotted (`snapshots`) goes in the reservation, where it can be, any
// other in the host's own memory (the reservation, if the space had it, is let go of). A window
// holds either as it is.
void darwin_space_fit(DarwinGuestSpace *space, int fixed);
// An empty window of the kind and size of `model`'s, for a guest process the host process makes
// (refactor/22-single-process.md, section 15). 0, or a negative Linux errno (-LINUX_ENOTSUP for
// the host's own memory or the checkpoint reservation, of which there is one).
int darwin_space_init_like(DarwinGuestSpace *space, const DarwinGuestSpace *model);
// The guest process of a window ended while its host process goes on: every mapping goes, and the
// window's reservations with them (guest_window_destroy), the region list, the kept files. For a
// window only.
void darwin_space_destroy(DarwinGuestSpace *space);
// A fork into `child` (mm_fork_copy copied `parent`'s mappings into it): what the space keeps beside
// its mappings is the child's as the parent's (the loader's next placement, the files of the private
// file mappings). 0, or a negative Linux errno.
int darwin_space_forked(DarwinGuestSpace *child, const DarwinGuestSpace *parent);

// Whether core/mm/mm.h keeps the guest's memory: not the host's own.
int darwin_space_managed(const DarwinGuestSpace *space);
// Whether guest addresses are the host's there (the checkpoint reservation), where a fixed-address
// program cannot go: its addresses are low, where macOS keeps its own memory (__PAGEZERO, the
// worker's image). A window holds one at its own guest addresses.
int darwin_space_identity(const DarwinGuestSpace *space);
// The window translated code converts through, or NULL (none, or the checkpoint reservation's
// identity, whose code is the ordinary kind).
const GuestWindow *darwin_space_window(const DarwinGuestSpace *space);

// A fault at host address `address`: when it is in a page of a chunked window's tables not made yet,
// the page is made, and the access that faulted can go again (1); else 0. Async-signal-safe.
int darwin_space_table_fault(DarwinGuestSpace *space, uintptr_t address);

// core/mm/mm.h on the guest's memory (managed only).
MmSpace darwin_space_mm(DarwinGuestSpace *space);
// KernelSnapshotSave.read_file_page: the page at host address `address` (guest_memory_data's), a
// page that lies on the host in one piece. A page with no backing (past the end of a mapped file)
// reads as zero.
int darwin_guest_read_page(void *context, const void *address, void *page, size_t size);

// The loader's mappings, at guest addresses: mmap(2) of `size` bytes at guest address `hint` with
// MAP_FIXED, else where the memory has room, from the top of its placements down (the reservation's
// end, a linear window's, a chunked one's arena). The guest address, or MAP_FAILED with errno. In
// the host's own memory, mmap(2) itself, at host addresses.
void *darwin_space_map(DarwinGuestSpace *space, void *hint, size_t size, int protection, int flags, int fd,
                       off_t offset);
// [address, address + size) unmapped (reserved again). 0, or -1 with errno.
int darwin_space_unmap(DarwinGuestSpace *space, void *address, size_t size);
// Loader protection in host terms. HV subpages have their permissions in the guest region table.
int darwin_space_protect(DarwinGuestSpace *space, uint64_t guest, size_t size, int protection);
// The host address of guest address `guest`.
void *darwin_space_at(const DarwinGuestSpace *space, uint64_t guest);
// The loader's placements start over at the top, once the space holds nothing (execve).
void darwin_space_reset(DarwinGuestSpace *space);

#endif
