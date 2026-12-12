#ifndef ELF_RUNTIME_WINDOWS_DIR_FS_H
#define ELF_RUNTIME_WINDOWS_DIR_FS_H

// A Windows directory as a guest file system (KernelFsOps, core/fs/fs.h): a host directory mounted
// into the guest (-v), or its root file system (--root). What host/posix/dir_fs.h is on a POSIX
// host.
//
// Paths are walked one component at a time with NtCreateFile relative to a directory handle, so
// neither MAX_PATH nor the host's current directory matters, and every component is opened
// without following reparse points (FILE_OPEN_REPARSE_POINT): the guest cannot leave the
// directory through a host link. A deep path is opened in one call where it can (KernelFsOps.open_whole:
// one NtCreateFile, its final path checked to have passed no reparse point). core/ resolves "." and
// ".." before a path gets here. Names are
// kept literal on project mounts where possible. Case collisions, names Windows forbids and
// VMIA storage use core/fs/namecodec.h to preserve Linux names on NTFS.
//
// Files opened here are Windows files (host/win32/host_file.h) owned by the DirFs. A directory node
// is a directory handle; the root's belongs to the DirFs.
//
// The guest sees it through core/fs/hostfs.h: FIFOs, sockets and Linux symlinks are markers.
// Only core follows link targets. No native Windows link is created.

#include "core/fd/files.h"
#include "core/fs/hostfs.h"
#include "core/event/waiter.h"

typedef struct {
    void *root; // HANDLE of the directory
    const KernelBlockHooks *block;
    // What the directory entry cache keeps of its names (KernelFsCachePolicy, core/fs/dcache.h).
    // KERNEL_FS_CACHE_NONE unless the worker chooses KERNEL_FS_CACHE_REVALIDATE (an entry is checked
    // by its file id and change time, fs_revalidate): the cache keeps up to 256 directory handles
    // open, and a directory below which a handle is open may refuse to be renamed on NTFS, which
    // has not been tried on Windows itself yet.
    int cache;
    int project; // prefer Windows spellings on explicitly mounted directories
    unsigned slot; // 1-based broker mount, zero for local directories
    int read_only; // do not request optional write access for a read-only grant
    // The hostfs over it (core/fs/hostfs.h), which its directories' listings ask whether a marker
    // file may be in them; NULL: none.
    KernelHostfs *hostfs;
} WindowsDirFs;

extern const KernelFsOps windows_dir_fs_ops;
// What core/fs/hostfs.h puts over it: the records of its files (the VMIA.OWNER attribute).
extern const KernelHostfsLower windows_dir_fs_hostfs;

// The access a directory handle needs to be a DirFs root (FILE_LIST_DIRECTORY | FILE_TRAVERSE |
// FILE_READ_ATTRIBUTES | SYNCHRONIZE): what a launcher opens a directory it hands to a worker with.
#define WINDOWS_DIR_FS_ROOT_ACCESS (0x0001u | 0x0020u | 0x0080u | 0x00100000u)

// Opens host directory `host_path` (UTF-16, any form CreateFileW takes). Returns 0 or a negative
// Linux errno.
int windows_dir_fs_init(WindowsDirFs *fs, const wchar_t *host_path, const KernelBlockHooks *block);
// A directory handle opened with WINDOWS_DIR_FS_ROOT_ACCESS as the root. Takes `root` in every
// case. Returns 0, or -ENOTDIR when it is not a directory.
int windows_dir_fs_adopt(WindowsDirFs *fs, void *root, const KernelBlockHooks *block);
void windows_dir_fs_destroy(WindowsDirFs *fs);
KernelFsNode windows_dir_fs_root(const WindowsDirFs *fs);

#endif
