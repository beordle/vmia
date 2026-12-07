#ifndef ELF_RUNTIME_CORE_IMAGEFS_H
#define ELF_RUNTIME_CORE_IMAGEFS_H

// imagefs: a read-only root file system image ("ELFROOT" pack) as a KernelFsOps (core/fs/fs.h).
//
// The host maps the image file and gives imagefs its bytes; imagefs reads them in place, never
// copies or changes them and does no I/O of its own. The bytes must stay mapped, unchanged,
// while the file system is mounted or any file of it is open. The file system is an index of the
// image (core/fs/indexfs.h, kernel_indexfs_ops): its names, stats and link targets are kept in
// memory once a directory is looked into, and a regular file opened is read from the image's
// bytes. Everything imagefs keeps about an open file is that file's position, so any number of
// threads may use the file system and its open files at once.
//
// ---- Image format -----------------------------------------------------------------------------
//
// All integers are little-endian. An image is a header, a record table, a string pool and data:
//
//   offset 0   char     magic[8]   "ELFROOT3" ("ELFROOT2", "ELFROOT1": see below)
//          8   uint64   count      number of records
//         16   uint64   pool_end   end of the string pool, where data may start
//         24   record   records[count]
//
//   record (ELFROOT3, 40 bytes):        record (ELFROOT1, 24 bytes):
//          0   uint64   path                  0   uint64   path
//          8   uint64   offset                8   uint64   offset
//         16   uint64   length               16   uint64   length
//         24   uint32   mode
//         28   uint32   reserved, 0
//         32   uint32   uid
//         36   uint32   gid
//
// An ELFROOT2 record is the first 32 bytes of an ELFROOT3 one: its files are root's (uid and gid
// 0). The packers take the owners from a tar archive's headers (refactor/15-credentials.md).
//
// `path` is the image offset of a NUL-terminated absolute path in the string pool, which runs from
// the end of the record table to pool_end. Paths are normalized ("/a/b": no empty, "." or ".."
// component, no trailing slash, never "/" itself), shorter than KERNEL_PATH_MAX, and the records
// are sorted by path in strictly increasing byte order (strcmp), so each path appears once.
//
// `mode` is the Linux st_mode, type included: a regular file (S_IFREG), whose contents are the
// `length` bytes at `offset`; a symbolic link (S_IFLNK), whose target is those bytes (1 to
// KERNEL_PATH_MAX - 1 of them, no NUL); or a directory (S_IFDIR, length 0). Only the type and the
// permission bits (07777) may be set. Data lies between pool_end and the end of the image; records
// may share it.
//
// A directory need not have a record: every proper prefix of a path that ends before a "/" is a
// directory, with mode 0755 and owned by root unless a record says otherwise. The root is such a directory. A record
// that is not a directory has nothing below it.
//
// ELFROOT1 images have no mode: each record is a regular file with mode 0755, so that the guest
// can run programs from it.
//
// ---- Behavior ---------------------------------------------------------------------------------
//
// core/ follows the symbolic links of the paths it resolves, across mounts (core/fd/files.h). A link
// imagefs follows itself (a path given straight to it) stays inside the image: a relative target
// from the directory holding the link, an absolute one from the image's root, and ".." in a target
// climbs the directories the walk went through, stopping at the root. More than 40 links in one
// lookup is ELOOP.
//
// Opening for writing, truncating and creating fail with EROFS. Files are owned as their records
// say, have no times (0), and inode numbers that stay the same for the life of the image.

#include "indexfs.h"

#include <stddef.h>

// Starts with its index: a pointer to a KernelImageFs is the file system that kernel_indexfs_ops
// mounts (KernelIndexFs).
typedef struct {
    KernelIndexFs index;
    const unsigned char *bytes;
    size_t size;
    size_t count;       // records
    size_t record_size; // 24 (ELFROOT1), 32 (ELFROOT2) or 40 (ELFROOT3)
    // The host's handle of the image file (MmSource.host_file: what a private mapping of it maps),
    // -1 for none (kernel_imagefs_init): with one, a regular file's bytes are that file's from their
    // offset (KernelFileOps.backing), which the loader maps instead of copying where they lie as its
    // host maps (core/task/image.h). The host sets it after kernel_imagefs_init, and keeps it open while
    // the file system is mounted.
    int64_t host_file;
} KernelImageFs;

// Checks the whole image (the format above, every offset and length in bounds) and makes `fs` the
// file system it holds. Returns 0, -LINUX_ENOEXEC when `bytes` is not an image, or -LINUX_EINVAL
// when it is a malformed one.
int kernel_imagefs_init(KernelImageFs *fs, const void *bytes, size_t size);
// Lets go of what the index holds; the bytes stay the host's.
void kernel_imagefs_destroy(KernelImageFs *fs);

// The root directory, for kernel_files_mount with kernel_indexfs_ops.
KernelFsNode kernel_imagefs_root(const KernelImageFs *fs);

// The contents of `file` when it is an open regular file of an imagefs: a range of the image, so
// that a host can map or load it without copying. Returns 0, or -LINUX_EINVAL for any other file.
int kernel_imagefs_contents(const GuestFdResource *file, const void **bytes, size_t *size);

#endif
