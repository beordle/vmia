#ifndef ELF_RUNTIME_WINDOWS_ROOTFS_H
#define ELF_RUNTIME_WINDOWS_ROOTFS_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "../core/guest.h"
#include "../core/vfs.h"

typedef struct {
    const unsigned char *bytes;
    const char *link;
    size_t size;
    uint64_t file_offset;
    int directory;
} WindowsRootFile;

int windows_rootfs_init(HANDLE input);
#ifdef VMIA_EMBED_ALPINE
int windows_rootfs_init_embedded(void);
#endif
void windows_rootfs_set_whiteouts(KernelWhiteouts whiteouts);
int windows_rootfs_hidden(const char *path);
int windows_rootfs_lookup(const char *name, WindowsRootFile *file);
int windows_rootfs_may_link(uint32_t hash);
enum { WINDOWS_PATH_INDEX_WORDS = 1024 };
static inline uint32_t windows_path_hash(const char *name, size_t size) {
    uint32_t hash = UINT32_C(2166136261);
    for (size_t i = 0; i < size; ++i) hash = (hash ^ (unsigned char)name[i]) * UINT32_C(16777619);
    return hash;
}
int windows_rootfs_is_file(GuestFdResource resource);
const char *windows_rootfs_directory_path(GuestFdResource resource);
const char *windows_rootfs_resource_path(GuestFdResource resource);
int windows_rootfs_open(GuestFdTable *table, const char *name, int dir_required, uint64_t flags);
int windows_rootfs_open_resource(const char *name, uint64_t flags, GuestFdResource *resource);
int windows_rootfs_inherit_position(GuestFdResource resource, HANDLE *inherited);
// Consumes the inherited position handle, including on failure.
int windows_rootfs_restore_resource(const char *name, uint64_t flags, HANDLE position, GuestFdResource *resource);
unsigned windows_rootfs_get_flags(GuestFdResource resource);
int64_t windows_rootfs_readlink(GuestFdResource resource, char *target, size_t capacity);
int windows_rootfs_directory_has(GuestFdResource resource, const char *name, size_t length);
int64_t windows_rootfs_read(GuestFdResource resource, void *output, size_t size);
int64_t windows_rootfs_pread(GuestFdResource resource, void *output, size_t size, uint64_t offset);
int64_t windows_rootfs_seek(GuestFdResource resource, int64_t offset, unsigned whence);
int64_t windows_rootfs_getdents(GuestFdResource resource, void *output, size_t capacity);
WindowsRootFile windows_rootfs_file(GuestFdResource resource);

#endif
