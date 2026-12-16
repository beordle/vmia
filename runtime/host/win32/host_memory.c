// Host memory objects on Windows (core/host_memory.h): sections of the paging file made with
// SEC_RESERVE. A section's size is fixed when it is made, so an object has a capacity; its pages
// are only reserved until a view commits them (VirtualAlloc), after which every view of the
// section, in any process, finds them committed. Committed pages stay until the section goes:
// Windows cannot decommit the pages of a mapped view.

#include "../../core/host_memory.h"
#include "host/win32/errno_map.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { GRANULE = 64 * 1024 };

uint64_t host_memory_capacity(uint64_t requested) {
    if (requested > UINT64_MAX - (GRANULE - 1)) return UINT64_MAX & ~(uint64_t)(GRANULE - 1);
    uint64_t capacity = (requested + GRANULE - 1) & ~(uint64_t)(GRANULE - 1);
    return capacity ? capacity : GRANULE;
}

int host_memory_capacity_committed(void) {
    return 0;
}

int host_memory_create(uint64_t capacity, int64_t *handle) {
    capacity = host_memory_capacity(capacity);
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE,
                                        (DWORD)(capacity >> 32), (DWORD)capacity, NULL);
    if (!section) return GetLastError() == ERROR_NOT_ENOUGH_MEMORY ? -LINUX_ENOSPC : -LINUX_ENOMEM;
    *handle = (int64_t)(uintptr_t)section;
    return 0;
}

int host_memory_grow(int64_t handle, void *view, uint64_t from, uint64_t to) {
    (void)handle;
    if (to <= from) return 0;
    // Committing pages that are committed already changes nothing.
    return VirtualAlloc((unsigned char *)view + from, (SIZE_T)(to - from), MEM_COMMIT, PAGE_READWRITE) ? 0
                                                                                                       : -LINUX_ENOSPC;
}

// A section's pages are committed or only reserved, and every view sees the same (the commit is
// the section's): VirtualQuery on this process's view says which, a run at a time.
int host_memory_extent(int64_t handle, void *view, uint64_t offset, uint64_t end, uint64_t *next, int *held) {
    (void)handle;
    *next = end, *held = 0;
    if (offset >= end) return 0;
    MEMORY_BASIC_INFORMATION info;
    const unsigned char *at = (const unsigned char *)view + offset;
    if (!VirtualQuery(at, &info, sizeof(info))) return -LINUX_EIO;
    uint64_t stop = (uint64_t)((const unsigned char *)info.BaseAddress + info.RegionSize - (const unsigned char *)view);
    *held = info.State == MEM_COMMIT;
    if (stop > offset && stop < end) *next = stop;
    return 0;
}

int host_memory_trim(int64_t handle, uint64_t size) {
    (void)handle, (void)size;
    return -LINUX_ENOTSUP;
}

void *host_memory_map(int64_t handle, uint64_t length) {
    if (!length || length > SIZE_MAX) return NULL;
    return MapViewOfFile((HANDLE)(uintptr_t)handle, FILE_MAP_WRITE, 0, 0, (SIZE_T)length);
}

void host_memory_unmap(void *view, uint64_t length) {
    (void)length;
    if (view) UnmapViewOfFile(view);
}

void host_memory_close(int64_t handle) {
    if (handle) CloseHandle((HANDLE)(uintptr_t)handle);
}

// A guest's shared mapping maps the object itself (core/host_memory.h): nothing to bring or show.
void host_memory_fetch(int64_t handle, uint64_t offset, uint64_t length) { (void)handle, (void)offset, (void)length; }
void host_memory_publish(int64_t handle, uint64_t offset, uint64_t length) { (void)handle, (void)offset, (void)length; }
uint64_t host_memory_next_data(int64_t handle, uint64_t offset, uint64_t length) {
    (void)handle;
    return offset < length ? offset : length;
}
uint64_t host_memory_size(int64_t handle) {
    (void)handle;
    return UINT64_MAX;
}
