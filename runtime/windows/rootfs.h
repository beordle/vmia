#ifndef ELF_RUNTIME_WINDOWS_ROOTFS_H
#define ELF_RUNTIME_WINDOWS_ROOTFS_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "../core/guest.h"

typedef struct {
    const unsigned char *bytes;
    size_t size;
    uint64_t file_offset;
    int directory;
} WindowsRootFile;

int windows_rootfs_init(HANDLE input);
int windows_rootfs_lookup(const char *name, WindowsRootFile *file);
int windows_rootfs_is_file(GuestFdResource resource);
int windows_rootfs_open(GuestFdTable *table, const char *name, uint64_t flags);
int64_t windows_rootfs_read(GuestFdResource resource, void *output, size_t size);
int64_t windows_rootfs_pread(GuestFdResource resource, void *output, size_t size, uint64_t offset);
int64_t windows_rootfs_seek(GuestFdResource resource, int64_t offset, unsigned whence);
int64_t windows_rootfs_getdents(GuestFdResource resource, void *output, size_t capacity);
WindowsRootFile windows_rootfs_file(GuestFdResource resource);

#endif
