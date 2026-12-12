#ifndef VMIA_WIN32_MOUNT_IO_H
#define VMIA_WIN32_MOUNT_IO_H

#include "dir_fs.h"
#include "worker.h"

// Local wire format between copies of the same executable. No worker handle
// or host pathname is used as authority. Each slot is fixed before admission.
enum { WINDOWS_MOUNT_MAGIC = 0x31465356 };
enum {
    MOUNT_LOOKUP = 1, MOUNT_STATFS, MOUNT_READLINK, MOUNT_READ_RECORD, MOUNT_OPEN, MOUNT_CREATE,
    MOUNT_WRITE_RECORD, MOUNT_MKDIR, MOUNT_UNLINK, MOUNT_SYMLINK, MOUNT_RENAME, MOUNT_LINK,
    MOUNT_CHMOD, MOUNT_CHOWN, MOUNT_UTIMENS,
};

typedef struct {
    uint32_t magic, slot, operation, mode, want_file;
    uint64_t flags;
    KernelOwner owner;
    KernelTimespec times[2];
    char path[KERNEL_PATH_MAX], other[KERNEL_PATH_MAX];
} WindowsMountRequest;

typedef struct {
    int result;
    HANDLE handle;
    union {
        KernelStat status;
        KernelStatfs volume;
        KernelOwner owner;
        char target[KERNEL_PATH_MAX];
    };
} WindowsMountReply;

typedef struct {
    HANDLE root;
    int read_only;
} WindowsMountGrant;

int windows_mount_call(const WindowsMountRequest *request, WindowsMountReply *reply);
void windows_mount_serve(const WindowsMountGrant grants[WINDOWS_WORKER_MOUNTS], HANDLE member,
                         const WindowsMountRequest *request, WindowsMountReply *reply);

// Operations on already-open handles stay local. Only path operations use the broker.
typedef struct {
    KernelFsOps ops;
    KernelHostfsLower lower;
} WindowsMountProxy;
const KernelHostfsLower *windows_mount_proxy(WindowsMountProxy *proxy);

#endif
