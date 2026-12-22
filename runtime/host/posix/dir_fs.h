#ifndef ELF_RUNTIME_HOST_POSIX_DIR_FS_H
#define ELF_RUNTIME_HOST_POSIX_DIR_FS_H

// A directory of a POSIX host as a guest file system (KernelFsOps, core/fs/fs.h): the root file
// system of a guest, or a host directory mounted into it.
//
// The guest cannot leave the directory. Paths are walked one component at a time from directory
// descriptors, symbolic links are read and expanded here, an absolute link target starts again
// at the root, and ".." goes back down the walk instead of asking the host, so it stops at the
// root. A directory that is the host's own root needs none of this, and gives whole paths to the
// host. A directory node is a host directory descriptor; the root's belongs to the DirFs.
//
// Files opened here are host files (host_file.h) owned by the DirFs. The host process's umask
// must be 0: core/ applies the guest's.
//
// core/ follows the links of the paths it resolves, through the guest's mount table (core/fd/files.h);
// this walk is what keeps a path inside the directory whatever the host changes under it.

#include "core/fs/dcache.h"
#include "core/fs/hostfs.h"
#include "core/fd/files.h"
#include "core/event/waiter.h"

#include <stdatomic.h>
#include <sys/types.h>

typedef struct {
    int root;            // host descriptor of the directory
    int confined;        // 0 when the directory is the host's root
    dev_t root_dev;
    ino_t root_ino;
    char host_path[KERNEL_PATH_MAX]; // where the directory is on the host, for describe
    const KernelBlockHooks *block;
    // What the directory entry cache keeps of its names (KernelFsCachePolicy, core/fs/dcache.h):
    // KERNEL_FS_CACHE_REVALIDATE unless the worker says the instance owns the directory, and
    // nothing outside it changes it (KERNEL_FS_CACHE_TRUST).
    int cache;
    // The hostfs over it (core/fs/hostfs.h), which its directories' listings ask whether a marker
    // file may be in them; NULL: none.
    KernelHostfs *hostfs;
    // The mount's staging directory (".vu~staging" in the root) once a file was made there with its
    // record (KernelHostfsLower.create); -1 before.
    _Atomic int staging;
} DirFs;

extern const KernelFsOps dir_fs_ops;
// What core/fs/hostfs.h puts over it: the records of its files (the user.vmia.owner attribute).
extern const KernelHostfsLower dir_fs_hostfs;

// Opens host directory `host_path`. Returns 0 or a negative Linux errno.
int dir_fs_init(DirFs *fs, const char *host_path, const KernelBlockHooks *block);
void dir_fs_destroy(DirFs *fs);
KernelFsNode dir_fs_root(const DirFs *fs);

// Optional zero-trust broker hooks for a seccomp-caged worker (refactor/45-sandbox.md, Phase 2).
// When set, dir_fs routes all dir_fd-relative path operations through the broker and never calls
// direct path-based host syscalls.
typedef struct {
    int (*openat)(int dir_fd, const char *name, int flags, unsigned mode);
    int (*fstatat)(int dir_fd, const char *name, void *stat_buf, size_t stat_size, int flags);
    ssize_t (*readlinkat)(int dir_fd, const char *name, char *out, size_t cap);
    int (*mkdirat)(int dir_fd, const char *name, unsigned mode);
    int (*mknodat)(int dir_fd, const char *name, unsigned mode);
    int (*unlinkat)(int dir_fd, const char *name, int flags);
    int (*utimensat)(int dir_fd, const char *name, const void *times_buf, size_t times_size, int flags);
    int (*symlinkat)(const char *target, int dir_fd, const char *name);
    int (*renameat2)(int from_dir, const char *from_name, int to_dir, const char *to_name, unsigned flags);
    int (*linkat)(int from_dir, const char *from_name, int to_dir, const char *to_name, int flags);
    ssize_t (*fdpath)(int fd, char *out, size_t cap);
    int (*fchmod)(int fd, unsigned mode);
    void (*forget_dir)(int dir_fd);
    // Gives open regular file `file` the name `name` in `dir_fd`, as linkat of its /proc/self/fd
    // link with AT_SYMLINK_FOLLOW does (core/host_unnamed.h): 0, or -1 with errno.
    int (*link_file)(int file, int dir_fd, const char *name);
    // Optional multi-component whole-path operations (RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS |
    // RESOLVE_NO_MAGICLINKS) for fs_open_whole and fs_stat_whole when caged.
    int (*open_no_links)(int dir_fd, const char *path, int flags);
    // Returns 0 with stat_buf (and *owner_len = 0..24 owner xattr bytes when st_uid == getuid()),
    // 1 with symlink target in link_buf (*link_len bytes) when !nofollow and leaf is a link,
    // or -1 with errno.
    int (*stat_whole)(int dir_fd, const char *path, int nofollow, void *stat_buf, size_t stat_size,
                      unsigned char *owner_buf, size_t owner_cap, size_t *owner_len,
                      char *link_buf, size_t link_cap, size_t *link_len);
} DirFsBrokerOps;

void dir_fs_set_broker(const DirFsBrokerOps *ops);

#endif
