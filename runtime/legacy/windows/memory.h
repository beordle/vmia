#ifndef ELF_RUNTIME_WINDOWS_MEMORY_H
#define ELF_RUNTIME_WINDOWS_MEMORY_H

#include "../core/guest.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef struct WindowsAllocation {
    uintptr_t base;
    size_t size;
    struct WindowsAllocation *next;
    void *view;
    HANDLE section;
    uint64_t view_offset;
    size_t view_size;
    DWORD view_access;
} WindowsAllocation;

void windows_memory_use_fork_layout(void);
void *windows_allocate_guest(size_t size, DWORD allocation_type, DWORD protection);
GuestBacking windows_file_backing(HANDLE file);

int64_t windows_mmap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int64_t windows_mmap_file(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6],
                          HANDLE file, unsigned open_flags);
int64_t windows_mremap(GuestMemory *memory, WindowsAllocation **allocations, const uint64_t args[6]);
int windows_mprotect(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t protection);
int windows_madvise(const GuestMemory *memory, uint64_t start, uint64_t size, uint64_t advice);
int windows_munmap(GuestMemory *memory, WindowsAllocation **allocations, uint64_t start, uint64_t size);
void windows_release_allocations(WindowsAllocation *allocations);

#endif
