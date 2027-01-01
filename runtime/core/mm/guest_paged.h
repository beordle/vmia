#ifndef ELF_RUNTIME_CORE_MM_GUEST_PAGED_H
#define ELF_RUNTIME_CORE_MM_GUEST_PAGED_H

// The tables of a paged guest window (arch/window.h), the same for every host that has one: a host
// that cannot reserve address space or catch page faults (WebAssembly). The host has chunks of memory
// (GuestPagedHost); these tables say which chunk each chunk of the guest's is and what each of its
// pages allows, as the host's MmHost (core/mm/mm.h) maps, protects and unmaps (guest_paged_map,
// _protect, _unmap), and copy chunks on write, as Linux's page tables do pages:
//
//   - Anonymous memory is the host's chunk of zeroes (GuestPagedHost.zero), shared by every window,
//     until the guest (or the kernel for it) first writes it: then the window gets a chunk of its
//     own. Reading memory never written costs no memory.
//   - A fork shares the parent's chunks with the child (guest_paged_fork); the first of the two to
//     write a chunk gets a copy, and the last one to hold it has it as its own again.
//   - A file's bytes that stay where they are (an image's) are read in place until written: the
//     window borrows them (guest_paged_borrow), a chunk at a time, as it holds the chunk of zeroes.
//   - Shared memory (MAP_SHARED: GUEST_PAGED_SHARED) is chunks every window that holds it writes in
//     place: it has them from the start, and a fork holds the same ones (guest_paged_share).
//   - mremap moves a chunk the mapping has to itself, rather than its bytes (guest_paged_move).
//
// A chunk that is not the window's alone has its pages marked GUEST_WINDOW_PAGE_COPY and no store
// entry, so that every write goes past translated code's table to the host, which makes it the
// window's own (guest_paged_own) and writes. Core's own writes do the same (core/guest.h,
// guest_memory_prefix with GUEST_WRITE, guest_memory_own). What is in a chunk of the window's own is
// the host's to write too: a file's bytes, which the host copies in (eagerly: a file mapping's pages
// are not copied on first touch).
//
// A page mapped without access (PROT_NONE) keeps its chunk, and its bytes, as Linux keeps them. A
// chunk none of whose pages is mapped goes back to the host.
//
// The tables work a chunk at a time, Linux a page at a time. A chunk's slot holds either shared
// memory or other memory, never both. Where a chunk has both (only MAP_FIXED or mremap to a place of
// the caller's puts them in one: the layout gives shared memory whole 64 KiB granules, core/mm/mm.h),
// and where shared memory goes to another place in its chunk while another window holds it, its
// pages are apart (guest_paged_apart.h): each says where its bytes are, and every access of the
// chunk goes by the pages, as Linux has it, slower.
//
// The tables lie in memory the host gives, zero, and are zero again once every mapping is gone, so
// that the host can give the same memory to the next window as it is (guest_paged_table_bytes).

#include "arch/window.h"
#include "core/host_sync.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// The host's chunks of 2^shift bytes, aligned to them, which windows hold: a count of holders each.
// A slot may also be bytes the host lent (guest_paged_borrow), which are no chunk of its: `shared` is
// true of them, `hold` and `give` leave them be, and `copy` copies them whole.
typedef struct {
    // A chunk of zeroes that nothing writes, which every window shares: never given or held.
    uintptr_t zero;
    // A chunk of one window's own holding what chunk `from` holds (`zero`: zeroes): 0 when there is
    // no memory. The window holds it.
    uintptr_t (*copy)(void *context, uintptr_t from);
    // One more window holds `chunk`; one fewer (the last: it is the host's again).
    void (*hold)(void *context, uintptr_t chunk);
    void (*give)(void *context, uintptr_t chunk);
    // Whether more than one window holds `chunk`.
    int (*shared)(void *context, uintptr_t chunk);
    // [at, at + size), whole pages of a chunk one window holds alone, is zero from now on.
    void (*clear)(void *context, uintptr_t at, size_t size);
    // [at, at + size), whole pages of a chunk one window holds alone, may hold other than zeroes from
    // now on: the guest may write them, or the window wrote them (`size` 0: it is about to). After it no other window comes to
    // hold the chunk through `dedup_ro`: whether it is the window's alone is asked again then.
    void (*dirty)(void *context, uintptr_t at, size_t size);
    void *context;
    // Optional: deduplicate a private read-only chunk against an identical read-only chunk held by
    // another window. Returns a held peer chunk (refcount already incremented; caller drops `chunk`
    // via `give`), or 0 to keep `chunk` (after optionally indexing `chunk` for future callers). The
    // peer's window does not hear of it: its pages' COPY bits may be missing while `shared` is true.
    uintptr_t (*dedup_ro)(void *context, uintptr_t chunk);
    // Optional: as `give`, of a chunk the window had until guest_paged_own just now, by the write of one
    // thread, while others may be reading it at its host address: the window holds it on until none can
    // be. Until then no other window has it alone, so none writes it in place.
    void (*leave)(void *context, uintptr_t chunk);
} GuestPagedHost;

typedef struct GuestPagedApart GuestPagedApart; // guest_paged_apart.c

typedef struct GuestPaged {
    GuestWindow view; // first: what readers read: GuestMemory.window, the interpreter and translated code
    // Taken by guest_paged_own, which changes the tables of a chunk it makes the window's own while
    // the address space is held only for reading: by a system call that writes guest memory, or a
    // worker's way past its direct path (refactor/34-wasm.md, section 4.0.1), on more than one thread
    // at once. Without it two threads' first writes to one chunk of zeroes would each get a copy, and
    // one of the two writes would go to the copy that is let go of. Everything else that changes the
    // tables holds the address space for writing.
    KernelMutex own_lock;
    const GuestPagedHost *host;
    uintptr_t *slot, *load, *store;
    uint8_t *pages;
    uint64_t chunks;         // the tables' entries
    // No chunk from this one on has ever had a slot: where whoever goes through the tables (theirs to
    // find what is mapped, a translator's to find the longest run) may stop.
    uint64_t used;
    // How often host addresses read from the tables have stopped being where the guest's memory is:
    // guest_paged_own moved a chunk of the window, or of one behind high_paged, to a copy of its own.
    // Whoever keeps such addresses (an interpreter's or a translator's TLB) keeps this number with them.
    // Changes of the mappings are not counted: who makes them says so its own way.
    _Atomic uint64_t moves;
    GuestPagedApart *apart;  // its pages apart (guest_paged_apart.h): NULL where it has none
    // Optional fallback for 47-bit high addresses >= view.size (e.g. WasmSpace 64 MiB bands).
    struct GuestPaged *(*high_paged)(struct GuestPaged *window, uint64_t guest, uint64_t *base);
} GuestPaged;

// The bytes of the tables of a paged window of `size` bytes of guest address space (a multiple of
// 2^shift, which is at least a page and at most 32 of them): what guest_paged_init takes.
size_t guest_paged_table_bytes(unsigned shift, uint64_t size);

// A paged window of `size` bytes of chunks of 2^shift bytes, its tables in `tables`
// (guest_paged_table_bytes of them, zero, aligned to 8). Maps nothing. guest_paged_destroy lets go
// of what it holds itself (not the tables), mapped or not; guest_paged_init again makes it anew.
void guest_paged_init(GuestPaged *window, const GuestPagedHost *host, unsigned shift, uint64_t size, void *tables);
void guest_paged_destroy(GuestPaged *window);

// In guest_paged_map's `access`: shared memory (above).
enum { GUEST_PAGED_SHARED = 16 };

// [start, start + size) (whole pages, within the window) is mapped from now on, reading as zeroes,
// allowing `access` (GUEST_WINDOW_PAGE_READ, _WRITE; GUEST_PAGED_SHARED). 0, or -ENOMEM when a chunk
// it shares with something mapped before (at either end) could not be copied, or there was no memory
// for shared memory or for pages apart: then it is not mapped.
int guest_paged_map(GuestPaged *window, uint64_t start, uint64_t size, unsigned access);
// The pages of [start, start + size) (whole pages, within the window) that are not mapped are mapped
// from now on, as guest_paged_map maps them; the mapped ones stay as they are. What a host that
// leaves an inaccessible reservation out of its tables (host/nommu/paged_space.c) does once the
// reservation is made accessible, or another process's copy of it holds bytes there. 0, or -ENOMEM
// with nothing changed.
int guest_paged_map_unmapped(GuestPaged *window, uint64_t start, uint64_t size, unsigned access);
// Whether nothing is mapped in the window: every chunk has gone back to the host, and it has no
// pages apart, so that its tables can serve another window as they are.
int guest_paged_empty(const GuestPaged *window);
// The mapped pages of [start, start + size) allow `access` (READ, WRITE) from now on.
void guest_paged_protect(GuestPaged *window, uint64_t start, uint64_t size, unsigned access);
// Marks or clears GUEST_WINDOW_PAGE_LAZY (software PROT_NONE) on mapped pages of [start, start + size),
// updating each chunk's direct load/store fast-path entries so filled chunks stay at full speed while
// lazy chunks trap into the host fault handler. Dispatches across high_paged for >= 4 GiB addresses.
void guest_paged_set_lazy(GuestPaged *window, uint64_t start, uint64_t size, int lazy);
// Whether every page of [start, start + size) is mapped and none of them is marked as lazy: whoever
// sees it sees the bytes that were put there before the mark was cleared. Takes no lock.
int guest_paged_loaded(const GuestPaged *window, uint64_t start, uint64_t size);
// [start, start + size) is not mapped from now on: each chunk with no page mapped left goes back.
void guest_paged_unmap(GuestPaged *window, uint64_t start, uint64_t size);
// The mapped pages of [start, start + size) read as zeroes from now on (MADV_DONTNEED). 0 or
// -ENOMEM, as guest_paged_map.
int guest_paged_zero(GuestPaged *window, uint64_t start, uint64_t size);
// Makes each chunk of [start, start + size) that has a mapped page the window's alone, copying it
// where it is not: what must come before anything writes there. How much of [start, start + size)
// is the window's own from `start` on: all of it, or less where there was no memory for a copy.
uint64_t guest_paged_own(GuestPaged *window, uint64_t start, uint64_t size);
// [start, start + size) of `child`, mapped there, holds what it holds in `parent` from now on, as a
// copy: each chunk is shared until one of them writes it, where that does not change what the child
// has mapped besides. 0, or -ENOMEM when a chunk could not be copied.
int guest_paged_fork(GuestPaged *child, GuestPaged *parent, uint64_t start, uint64_t size);
// [start, start + size) of `child` is the shared memory [start, start + size) of `parent` from now on
// (a fork's), allowing `access`: what either writes the other reads. 0, -EFAULT where `parent` has no
// shared memory there, or -ENOMEM (no memory for pages apart).
int guest_paged_share(GuestPaged *child, GuestPaged *parent, uint64_t start, uint64_t size, unsigned access);
// [to, to + size) (mapped, as guest_paged_map makes it, and not overlapping) holds from now on what
// [from, from + size) held, whatever either allows: a chunk either has nothing else mapped in, at the
// same place in its chunk, goes over itself, with what its pages allow (the old place has the chunk of
// zeroes then); the rest of shared memory goes over apart, and the rest of other memory is copied.
// What becomes of [from, from + size) is the caller's (unmapped, or guest_paged_zero): it is no
// shared memory any more. 0 or -ENOMEM (no memory for a copy or for pages apart), with some of it moved.
int guest_paged_move(GuestPaged *window, uint64_t from, uint64_t to, uint64_t size);
// [start, start + size) (whole pages) is shared memory from now on whose bytes are the host's from
// `bytes` on (page aligned): a host memory object's (core/host_memory.h), which a MAP_SHARED mapping
// of a file maps, so that every window that maps it, and the kernel through the object, read and
// write the same bytes. A chunk the range covers whole whose bytes are at a chunk's place (`bytes`
// there a multiple of the chunk's size) has them as its slot; the other pages are apart
// (guest_paged_apart.h). Each chunk of them that the window holds, as its slot or a page's, is held
// (GuestPagedHost.hold and give, as the host's chunks are). 0 or -ENOMEM, with nothing mapped there.
int guest_paged_map_bytes(GuestPaged *window, uint64_t start, uint64_t size, unsigned access, uintptr_t bytes);
// The chunk at `start` (mapped whole, never written since) reads the host's bytes at `bytes` (a
// chunk's, which stay there unchanged while the window holds them) from now on, in place until it is
// written: then the window has a copy of its own.
void guest_paged_borrow(GuestPaged *window, uint64_t start, uintptr_t bytes);
// Unmaps everything: the tables are zero afterwards (above).
void guest_paged_clear(GuestPaged *window);

#endif
