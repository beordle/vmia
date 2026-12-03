#ifndef ELF_RUNTIME_CORE_FS_H
#define ELF_RUNTIME_CORE_FS_H

// File systems, the mount table and path resolution (refactor/ARCHITECTURE.md, "文件系统和设备";
// refactor/03-files.md, 3c).
//
// Every file system, virtual or host-backed, implements KernelFsOps and is entered in a
// process's mount table. core/ owns everything Linux defines about paths: copying them from
// guest memory, AT_FDCWD and dirfd, AT_EMPTY_PATH, trailing slashes, "." and "..", choosing a
// mount, umask, flag checks and stat encoding. A file system only resolves a relative path below
// one of its own directories, and never sees "..": core/ resolves it first. Symbolic links are
// the file system's to follow, and a host-backed file system must keep them inside its root.

#include "fd_table.h"
#include "guest.h"
#include "types.h"
#include "waiter.h"

enum { KERNEL_MOUNT_MAX = 16, KERNEL_PATH_MAX = 4096 };

// A directory inside one file system. The file system decides what the fields mean (a host
// directory descriptor, an in-memory node). Nodes the mount table holds are borrowed; a node a
// file system returns from node_of is owned and given back with node_release.
typedef struct {
    uintptr_t handle;
    uint32_t aux;
} KernelFsNode;

// What opening a path produced: a new open file, or an open file that already exists. The second
// is how Linux's magic links behave (/proc/self/fd/N, /dev/stdin): opening one yields the open
// file it names, not a new one. Exactly one of the two is set; `existing` carries a reference.
typedef struct {
    GuestFdResource resource;
    GuestFileDescription *existing;
} KernelOpened;

// `fs` is the file system instance given at mount time. `path` is relative to `dir`, has no
// "." or ".." components, no repeated or trailing slash, and is "" for `dir` itself. Returns 0
// or a negative Linux errno; readlink returns the length of the target. A NULL member means the
// file system does not support the operation, which then fails with EPERM (readlink: EINVAL).
typedef struct KernelFsOps {
    int (*open)(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                KernelOpened *out);
    int (*stat)(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out);
    int (*statfs)(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out);
    int64_t (*readlink)(void *fs, KernelFsNode dir, const char *path, char *out, size_t cap);
    int (*mkdir)(void *fs, KernelFsNode dir, const char *path, uint32_t mode);
    int (*mknod)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device);
    int (*unlink)(void *fs, KernelFsNode dir, const char *path, int remove_directory);
    int (*rename)(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                  unsigned flags);
    int (*link)(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                int follow);
    int (*symlink)(void *fs, const char *target, KernelFsNode dir, const char *path);
    int (*chmod)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow);
    // core/ has applied umask to mkdir's and open's mode, and replaced UTIME_NOW in `times` by
    // the current time; a time whose nsec is KERNEL_UTIME_OMIT stays as it is.
    int (*utimens)(void *fs, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow);
    // The path of `node` inside this file system: "/" for its root, else "/a/b".
    int (*describe)(void *fs, KernelFsNode node, char *out, size_t cap);
    // The directory that `file`, an open file of this file system, is; for openat(dirfd) and
    // fchdir. Returns 0 with an owned node, or -LINUX_ENOTDIR.
    int (*node_of)(void *fs, const GuestFdResource *file, KernelFsNode *out);
    void (*node_release)(void *fs, KernelFsNode node);
} KernelFsOps;

// What stat returns, instead of 0 or an errno, for a magic link that it is asked to follow: the
// file system cannot know what the open file the link names is, so the caller stats the result
// of opening the path (KernelOpened.existing) instead.
enum { KERNEL_FS_STAT_OPENED = 1 };

enum { KERNEL_UTIME_OMIT = (1 << 30) - 2 }; // Linux UTIME_OMIT
enum { KERNEL_RENAME_NOREPLACE = 1, KERNEL_RENAME_EXCHANGE = 2 }; // rename's flags, as Linux's

enum { KERNEL_MOUNT_READ_ONLY = 1 };

typedef struct KernelMount {
    char prefix[64];          // where it is mounted, "/" or "/a/b"
    const KernelFsOps *ops;
    void *fs;
    KernelFsNode root;
    unsigned flags;
    // Asked by open and stat when this mount answers ENOENT for a path at or below the fallback's
    // own prefix: a read-only lower layer, such as default /etc files under a root file system
    // that lacks them, or the host's devices under the kernel's /dev. Not in the mount table.
    const struct KernelMount *fallback;
} KernelMount;

typedef struct {
    const KernelMount *mount;
    KernelFsNode node;
    int node_owned;             // 0 when node is the mount's root
    char path[KERNEL_PATH_MAX]; // absolute guest path, recorded at chdir
} KernelCwd;

// The file state of one process: its descriptor table, its view of the mount table, its working
// directory and umask. Stage 2 makes these members of KernelProcess.
typedef struct KernelFiles {
    GuestFdTable *table;
    GuestMachine machine;
    KernelMount mounts[KERNEL_MOUNT_MAX]; // longest prefix first
    unsigned mount_count;
    KernelCwd cwd;
    uint32_t umask;
    // Drop and retake the process locks around a call that blocks in the host.
    const KernelBlockHooks *block;
} KernelFiles;

void kernel_files_init(KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                       const KernelBlockHooks *block);
// Adds a mount; the root mount "/" sets the working directory to "/". Returns the entry, or NULL
// when the table is full or the prefix is not a normalized absolute path.
KernelMount *kernel_files_mount(KernelFiles *files, const char *prefix, const KernelFsOps *ops, void *fs,
                                KernelFsNode root, unsigned flags);

// A path resolved to a directory of one mount and a path below it.
typedef struct {
    const KernelMount *mount;
    KernelFsNode node;
    int node_owned;           // release node with kernel_path_release
    const char *rest;         // relative to node; points into buffer
    int trailing_slash;       // the path ended in "/": it must name a directory
    char buffer[KERNEL_PATH_MAX];
} KernelPath;

enum { KERNEL_PATH_EMPTY_OK = 1 }; // AT_EMPTY_PATH: "" names dirfd itself

// The mount a normalized absolute path is in, with the path below the mount's prefix; NULL when
// no mount holds it.
const KernelMount *kernel_files_find_mount(const KernelFiles *files, const char *path, const char **rest);
// The absolute guest path of the directory open as `fd`.
int kernel_files_directory_path(KernelFiles *files, int fd, char *out, size_t cap);
// Makes directory `node` of `mount` the working directory, recording its path as the file system
// describes it; takes `node` in every case when `owned`. Returns 0 or a negative errno.
int kernel_files_set_cwd(KernelFiles *files, const KernelMount *mount, KernelFsNode node, int owned);
// Makes the directory open as `fd` the working directory.
int kernel_files_fchdir(KernelFiles *files, int fd);
// Gives what open produced the lowest free descriptor (O_CLOEXEC from kflags), taking it over
// in every case. Returns the descriptor or a negative errno.
int kernel_files_install(GuestFdTable *table, KernelOpened *opened, uint64_t kflags);
// The open file that open produced, and giving it back without installing it.
const GuestFdResource *kernel_opened_resource(const KernelOpened *opened);
void kernel_opened_release(KernelOpened *opened);

// Resolves `path` (a host string) relative to dirfd (KERNEL_AT_FDCWD or a descriptor).
int kernel_path_resolve(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out);
void kernel_path_release(KernelPath *path);
// Joins `path` to `cwd` when it is relative and normalizes the result lexically: an absolute
// path with no ".", "..", repeated or trailing slashes ("/" stays "/"). Sets *dir_required when
// `path` ends in a slash. "" is -LINUX_ENOENT.
int kernel_path_normalize(const char *cwd, const char *path, char *out, size_t cap, int *dir_required);
// The part of normalized `path` below `prefix` ("" for the prefix itself), or NULL when `path` is
// not at or below it.
const char *kernel_path_below(const char *path, const char *prefix);

#endif
