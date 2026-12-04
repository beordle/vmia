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

uint64_t mm_mapped_bytes(const GuestMemory *memory);

/* Reserve metadata before changing host mappings. Range updates can add at
 * most two entries, in addition to any explicit insertions. The caller holds
 * the address-space lock where the backend supports multiple threads. */
int mm_reserve_regions(GuestMemory *memory, size_t extra);
void mm_clear_regions(GuestMemory *memory);
void mm_add_region(GuestMemory *memory, GuestRegion region);
void mm_remove_range(GuestMemory *memory, uint64_t start, uint64_t size);
void mm_protect_range(GuestMemory *memory, uint64_t start, uint64_t size, unsigned permissions);
void mm_replace_region(GuestMemory *memory, GuestRegion region);

// Like guest_memory_prefix, but also checks mapping attributes.
size_t mm_mapping_prefix(const GuestMemory *memory, GuestAddress start, size_t size,
                         unsigned permissions, unsigned flags);

// Convert GUEST_READ|GUEST_WRITE|GUEST_EXEC to Linux PROT_READ|PROT_WRITE|PROT_EXEC.
unsigned mm_linux_prot_from_perms(unsigned perms);
unsigned mm_perms_from_linux_prot(uint64_t protection);

// Validate the guest arguments and round length up in place on success.
// Address placement, supported mapping flags and host protection remain
// backend choices. A zero-length mprotect on an aligned address is a no-op.
int mm_prepare_map(const GuestMemory *memory, uint64_t protection, uint64_t offset, uint64_t *length);
int mm_prepare_protect(const GuestMemory *memory, uint64_t address, uint64_t protection, uint64_t *length);
int mm_prepare_unmap(const GuestMemory *memory, uint64_t address, uint64_t *length);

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

#endif
