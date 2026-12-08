#ifndef ELF_RUNTIME_CORE_MM_GUEST_PAGED_H
#define ELF_RUNTIME_CORE_MM_GUEST_PAGED_H

// The tables of a paged guest window (arch/window.h), the same for every host that has one: a host
// that cannot reserve address space or catch page faults (WebAssembly). The host gives chunks of
// memory and takes them back (GuestPagedHost); these tables say where each chunk of the guest's is
// and what each of its pages allows, as the host's MmHost (core/mm/mm.h) maps, protects and unmaps
// (guest_paged_map, _protect, _unmap). What is in a chunk is the host's: it writes the zeroes or a
// file's bytes a mapping asks for, piece by piece (guest_window_each_piece).
//
// A chunk is the guest's while one of its pages is mapped, and goes back to the host when the last
// is unmapped: the host keeps it for the next (a WebAssembly memory never shrinks). A page mapped
// without access (PROT_NONE) keeps its chunk, and its bytes, as Linux keeps them.
//
// The tables lie in memory the host gives, zero, and are zero again once every mapping is gone, so
// that the host can give the same memory to the next window as it is (guest_paged_table_bytes).

#include "arch/window.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    // A chunk of 2^shift bytes, aligned to them, for the guest: its address, or 0 when there is no
    // memory. What is in it is whatever the host left there.
    uintptr_t (*take)(void *context);
    // Chunk `chunk` (one `take` gave) is the host's again.
    void (*give)(void *context, uintptr_t chunk);
    void *context;
} GuestPagedHost;

typedef struct {
    GuestWindow view; // what readers read: GuestMemory.window, the interpreter and translated code
    const GuestPagedHost *host;
    uintptr_t *slot, *load, *store;
    uint8_t *pages;
    uint64_t chunks; // the tables' entries
} GuestPaged;

// The bytes of the tables of a paged window of `size` bytes of guest address space (a multiple of
// 2^shift, which is at least a page): what guest_paged_init takes.
size_t guest_paged_table_bytes(unsigned shift, uint64_t size);

// A paged window of `size` bytes of chunks of 2^shift bytes, its tables in `tables`
// (guest_paged_table_bytes of them, zero, aligned to 8). Maps nothing.
void guest_paged_init(GuestPaged *window, const GuestPagedHost *host, unsigned shift, uint64_t size, void *tables);

// [start, start + size) (whole pages, within the window) is mapped from now on, allowing `access`
// (GUEST_WINDOW_PAGE_READ, _WRITE): each chunk of it that has none gets one from the host. 0, or
// -ENOMEM when the host has no chunk to give: then nothing changed.
int guest_paged_map(GuestPaged *window, uint64_t start, uint64_t size, unsigned access);
// The mapped pages of [start, start + size) allow `access` from now on.
void guest_paged_protect(GuestPaged *window, uint64_t start, uint64_t size, unsigned access);
// [start, start + size) is not mapped from now on: each chunk with no page mapped left goes back to
// the host.
void guest_paged_unmap(GuestPaged *window, uint64_t start, uint64_t size);
// Unmaps everything: the tables are zero afterwards (above).
void guest_paged_clear(GuestPaged *window);

#endif
