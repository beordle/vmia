#ifndef ELF_RUNTIME_PROXY_FS_H
#define ELF_RUNTIME_PROXY_FS_H

// A host directory that the launcher holds for the sandboxed worker (rootfs.h), as a file system of
// the worker's mount table (KernelFsOps, core/fs/fs.h).
//
// Every operation is a request on the broker channel; the launcher's DirFs walks the path. A
// directory node is a host descriptor the worker holds for that directory, which the request
// carries; the mount's root is (uintptr_t)-1, which the launcher knows by itself. Files opened here
// are darwin_proxy_file (darwin_file.h) open files owned by the ProxyFs.

#include "rootfs.h"
#include "core/fd/files.h"
#include "../../core/fs/hostfs.h"
#include "../../core/fs/indexfs.h"
#include "core/fs/overlayfs.h"

struct Instance;

typedef struct {
    int channel; // the broker channel; -1 for a worker without a root directory: everything is ENOENT
    int mount;   // the launcher's mount (rootfs.h, ROOT_MOUNT ...)
    int has_root_device;
    uint64_t root_device; // backing device of the guest's read-only lower root
    char prefix[ROOTFS_PREFIX_MAX];
    KernelHostfs host;   // what the guest sees of it (core/fs/hostfs.h)
    KernelIndexFs index; // what the guest sees of an immutable mount (core/fs/indexfs.h)
} ProxyFs;

extern const KernelFsOps proxy_fs_ops;
// What core/fs/hostfs.h puts over it: the records of its files, which the launcher reads and writes.
extern const KernelHostfsLower proxy_fs_hostfs;

// Mounts the launcher's mounts that exist into `files`, each at its place, through hostfs, read-only
// where the launcher says so, through an index of it where the launcher says nothing changes it.
// Without a channel, mounts an empty root. A FIFO marker opens in `instance` (NULL: none, and the
// host's own FIFOs stay). When ROOT_UPPER_MOUNT is present and `overlay` is non-NULL, layers it over
// the read-only root. Returns 0 or a negative Linux errno.
int proxy_fs_mount(ProxyFs fs[ROOTFS_MOUNT_COUNT], int channel, KernelFiles *files, struct Instance *instance,
                   const KernelBlockHooks *block, KernelOverlayFs *overlay, DarwinBootCode *boot_code);

// What the sandbox leaves to the launcher on an open file `fd` of `fs`: its path inside the guest,
// a snapshot of a directory's entries (rootfs.h, ROOTFS_LIST), and metadata changes. Each returns
// 0 or a negative Linux errno.
int proxy_fs_file_path(const ProxyFs *fs, int fd, char *out, size_t cap);
int proxy_fs_file_list(const ProxyFs *fs, int fd, int *listing);
int proxy_fs_file_chmod(const ProxyFs *fs, int fd, uint32_t mode);
int proxy_fs_file_chown(const ProxyFs *fs, int fd, uint32_t uid, uint32_t gid, uint32_t mode);
int proxy_fs_file_utimens(const ProxyFs *fs, int fd, const KernelTimespec times[2]);
int64_t proxy_fs_file_getxattr(const ProxyFs *fs, int fd, const char *name, void *out, size_t capacity);
int proxy_fs_measure_platform_code(const ProxyFs *fs, const GuestFdResource *file,
                                   uint8_t digest[SHA256_DIGEST_BYTES]);
int proxy_fs_verify_platform_text(const ProxyFs *fs, const GuestFdResource *file, uint64_t offset, uint64_t length);

#endif
