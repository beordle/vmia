#ifndef ELF_RUNTIME_WINDOWS_MEMORY_H
#define ELF_RUNTIME_WINDOWS_MEMORY_H

#include "../core/guest.h"

typedef struct WindowsAllocation WindowsAllocation;

int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int windows_mprotect(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection);
int windows_madvise(const GuestMemory *memory, uint64_t start, uint64_t size, uint64_t advice);
int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size);
void windows_release_allocations(WindowsAllocation *allocations);

#endif
