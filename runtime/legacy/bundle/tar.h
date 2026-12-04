#ifndef VMIA_BUNDLE_TAR_H
#define VMIA_BUNDLE_TAR_H

#include <stddef.h>
#include <stdint.h>

enum VmTarType { VM_TAR_FILE, VM_TAR_DIR, VM_TAR_SYMLINK, VM_TAR_HARDLINK };

typedef struct {
    char *path, *link;
    const unsigned char *data;
    size_t size, parent, first_child, next;
    uint32_t mode, uid, gid;
    uint64_t mtime;
    enum VmTarType type;
} VmTarEntry;

typedef struct {
    VmTarEntry *entries;
    size_t count;
} VmTar;

int vmia_tar_open(const unsigned char *data, size_t size, const char *resolver, VmTar *tar);
int vmia_tar_link_path(char *path, size_t capacity, const char *target);
void vmia_tar_close(VmTar *tar);
const VmTarEntry *vmia_tar_find(const VmTar *tar, const char *path);
const VmTarEntry *vmia_tar_lookup(const VmTar *tar, const char *path, int nofollow);
const VmTarEntry *vmia_tar_resolve(const VmTar *tar, const char *path);

#endif
