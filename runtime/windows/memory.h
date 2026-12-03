#ifndef ELF_RUNTIME_WINDOWS_MEMORY_H
#define ELF_RUNTIME_WINDOWS_MEMORY_H

#include "../core/guest.h"

typedef struct WindowsAllocation WindowsAllocation;

// New guest memory, from the guest's own part of the address space, away from where Windows and
// the C library put theirs: a fork child (windows/fork.h), whose own start allocates as its
// parent's did, finds the guest's addresses free. VirtualAlloc's arguments and result.
void *windows_guest_alloc(size_t size, unsigned long type, unsigned long protection);

int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int windows_mprotect(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection);
int windows_madvise(const GuestMemory *memory, uint64_t start, uint64_t size, uint64_t advice);
int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size);
void windows_release_allocations(WindowsAllocation *allocations);

// The allocations as {base, size} pairs, for a fork child (windows/fork.h): up to `capacity` of
// them in `out`; returns how many there are. And a list of them again, in the child, where the
// memory is already there. NULL for an empty list or no memory.
size_t windows_allocations_list(const WindowsAllocation *allocations, uint64_t (*out)[2], size_t capacity);
WindowsAllocation *windows_allocations_adopt(const uint64_t (*list)[2], size_t count);

#endif
