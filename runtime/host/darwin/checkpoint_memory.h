#ifndef ELF_RUNTIME_DARWIN_CHECKPOINT_MEMORY_H
#define ELF_RUNTIME_DARWIN_CHECKPOINT_MEMORY_H

#include "core/mm/mm.h"
#include <sys/types.h>

// Snapshot-capable PIEs keep their guest addresses in a reservation separate from host mappings.
int darwin_checkpoint_memory_init(void);
int darwin_checkpoint_memory_active(void);
int darwin_checkpoint_memory_contains(uint64_t start, size_t size);
MmSpace darwin_checkpoint_memory_space(GuestMemory *memory);
int darwin_checkpoint_read_page(void *context, const void *address, void *page, size_t size);
void *darwin_guest_window_init(size_t size);
void darwin_guest_window_reset(void);
void *darwin_guest_map(void *hint, size_t size, int protection, int flags, int fd, off_t offset);
int darwin_guest_unmap(void *address, size_t size);
void darwin_checkpoint_memory_reset(const GuestMemory *memory);

#endif
