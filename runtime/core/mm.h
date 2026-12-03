#ifndef ELF_RUNTIME_MM_H
#define ELF_RUNTIME_MM_H

#include "guest.h"

enum {
    LINUX_MREMAP_MAYMOVE   = 1u,
    LINUX_MREMAP_FIXED     = 2u,
    LINUX_MREMAP_DONTUNMAP = 4u,
};

// Locate the region covering `addr`. Returns 1 and writes *out_index if found.
int mm_find_region(const GuestMemory *memory, uint64_t addr, size_t *out_index);

// Returns 1 iff [start, start + size) does not overlap any tracked region or guest stack.
int mm_range_free(const GuestMemory *memory, uint64_t start, uint64_t size);

// Convert GUEST_READ|GUEST_WRITE|GUEST_EXEC to Linux PROT_READ|PROT_WRITE|PROT_EXEC.
unsigned mm_linux_prot_from_perms(unsigned perms);

// Validate mremap(2) arguments against GuestMemory and compute page-aligned sizes
// and base permissions. Returns 0 on success or a negative Linux errno.
int mm_validate_mremap(const GuestMemory *memory,
                       uint64_t old_addr, uint64_t old_size, uint64_t new_size,
                       uint64_t flags, uint64_t new_addr,
                       uint64_t *aligned_old, uint64_t *aligned_new,
                       unsigned *out_perms);

// Copy up to `bytes` from readable pages of [src_guest, src_guest+bytes) into `dst_host`.
// Unreadable (PROT_NONE) sub-ranges are left zeroed.
void mm_copy_readable(const GuestMemory *memory, void *dst_host, uint64_t src_guest, uint64_t bytes);

// Region bookkeeping for hosts that map guest memory at guest addresses. The host changes its
// own mappings first and then records the result. Ranges are page aligned. Each call returns 0,
// or a negative Linux errno with the region list unchanged: -LINUX_EINVAL for an empty or
// wrapping range, -LINUX_ENOMEM when the list cannot grow. The guest stack
// (GuestMemory.stack) is not part of the list and is never changed.
//
// mm_record_map: [start, start + size) now holds one mapping with `permissions`; whatever the
// list had there is replaced.
int mm_record_map(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions);
// mm_record_unmap: nothing is mapped in [start, start + size) any more.
int mm_record_unmap(GuestMemory *memory, uint64_t start, uint64_t size);
// mm_record_protect: the tracked bytes of [start, start + size) now have the access bits
// `access` (GUEST_READ | GUEST_WRITE | GUEST_EXEC); each region keeps its other flags.
int mm_record_protect(GuestMemory *memory, uint64_t start, uint64_t size, unsigned access);

// The highest address A in [low, high - size] such that [A, A + size) is free (mm_range_free)
// and A is a multiple of the page size, or 0 when there is none. low (nonzero), high and size
// are page aligned.
uint64_t mm_find_free(const GuestMemory *memory, uint64_t low, uint64_t high, uint64_t size);

#endif
