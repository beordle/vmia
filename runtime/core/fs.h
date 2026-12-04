#ifndef ELF_RUNTIME_CORE_FS_H
#define ELF_RUNTIME_CORE_FS_H

// File systems, the mount table and path resolution (refactor/ARCHITECTURE.md, "文件系统和设备";
// refactor/03-files.md, 3c).
//
// Every file system, virtual or host-backed, implements KernelFsOps and is entered in a
// process's mount table. core/ owns everything Linux defines about paths: copying them from
// guest memory, AT_FDCWD and dirfd, AT_EMPTY_PATH, trailing slashes, "." and "..", choosing a
// mount, umask, flag checks and stat encoding.
//
// core/ also follows symbolic links (kernel_path_resolve): it walks a path one component at a
// time, asking the file system of the mount it is in what each component is and what a link
// holds (readlink). A file system with a lookup operation is asked by node, as Linux's
// inode_operations.lookup: "this name in this directory", one call per component, from the
// directory node the previous component produced; its answers are kept in the directory entry
// cache (core/dcache.h, refactor/18-path-resolution.md) as far as its cache policy allows, and
// search permission is checked against the attributes the lookup returned. Without one it is
// asked by path (KernelFsOps.stat without following). A link's target goes on from the directory
// that holds it, or from the guest's root when it is absolute, through whatever mounts it
// crosses; ".." at a mount's root goes to the directory the mount covers. A file system therefore
// sees paths without "." or "..", whose components before the last are directories, never links.
// It follows a link itself only in the last component, and only where core/ leaves that to it: a
// magic link (KERNEL_FS_STAT_OPENED). A host-backed file system must still keep every path it is
// given inside its root.

#include "fd_table.h"
#include "guest.h"
#include "types.h"
#include "waiter.h"

// Mounts in one process's table: the worker's start-up mounts and the instance's run-time ones
// (core/mount_space.h, KERNEL_RUNTIME_MOUNTS).
enum { KERNEL_MOUNT_MAX = 24, KERNEL_PATH_MAX = 4096 };

// A directory inside one file system. The file system decides what the fields mean (a host
// directory descriptor, an in-memory node). Nodes the mount table holds are borrowed; a node a
// file system returns from node_of is owned and given back with node_release.
typedef struct {
    uintptr_t handle;
    uint32_t aux;
} KernelFsNode;

// Who a directory is in its file system: its st_dev and st_ino, what the directory entry cache
// (core/dcache.h) knows its entries by.
typedef struct {
    uint64_t dev, ino;
} KernelNodeId;

// What opening a path produced: a new open file, or an open file that already exists. The second
// is how Linux's magic links behave (/proc/self/fd/N, /dev/stdin): opening one yields the open
// file it names, not a new one. Exactly one of the two is set; `existing` carries a reference.
typedef struct {
    GuestFdResource resource;
    GuestFileDescription *existing;
} KernelOpened;

// What a mounted file system is, for a restore to check that the process it continues finds the
// same one there (KernelFsOps.snapshot, core/snapshot.h).
typedef struct {
    char kind[32];                  // "dir", "procfs", "tmpfs", ...
    char identity[KERNEL_PATH_MAX]; // what tells two of its kind apart, or ""
    // The identity is where it came from, not what it must be: the restore may bind any file
    // system of the same kind there (a host directory, which the restoring worker is given).
    int rebind;
} KernelFsSnapshot;

// `fs` is the file system instance given at mount time. `path` is relative to `dir`, has no
// "." or ".." components, no repeated or trailing slash, and is "" for `dir` itself; the
// components before its last are directories (see above). Returns 0 or a negative Linux errno;
// readlink returns the length of the target. A NULL member means the file system does not support
// the operation, which then fails with EPERM (readlink: EINVAL). A file system without stat is
// resolved lexically: core/ cannot see its links, and takes every component as a directory.
typedef struct KernelFsOps {
    int (*open)(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                KernelOpened *out);
    int (*stat)(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out);
    // One step of a walk, as Linux's inode_operations.lookup: what entry `name` of directory `dir`
    // is, without following it (stat with nofollow), and, when `child` is not NULL and the entry
    // is a directory, an owned node of it in *child (given back with node_release). `name` is one
    // component, never "." or "..". Returns 0 or a negative errno (-ENOENT for a missing name).
    // A file system with lookup is walked node by node: each component costs core/ at most this
    // one call, and every other operation is given the last component's name in the directory
    // that holds it, never a path to walk again. It has no magic links (KERNEL_FS_STAT_OPENED).
    // NULL: core/ asks stat of each prefix below the node it started from.
    int (*lookup)(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child);
    // What core/ may keep of what lookup answers (KernelFsCachePolicy, core/dcache.h). NULL: nothing.
    int (*cache_policy)(void *fs);
    // For KERNEL_FS_CACHE_REVALIDATE: whether entry `name` of `dir` is still the file `cached`
    // describes, unchanged (the same st_dev, st_ino and st_ctime, to the nanosecond): 1 when it
    // is, 0 when it is not or cannot be told.
    int (*revalidate)(void *fs, KernelFsNode dir, const char *name, const KernelStat *cached);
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
    // The owner, group and mode bits (07777) of the file: what chown leaves it with, and a new
    // file's owner (refactor/15-credentials.md, section 4). core/ has checked that the caller may.
    // -LINUX_EPERM when the file system cannot record an owner it is given; a symbolic link that
    // cannot hold one keeps the standard user's, without an error. NULL: -EPERM.
    int (*chown)(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                 int nofollow);
    // core/ has applied umask to mkdir's and open's mode, and replaced UTIME_NOW in `times` by
    // the current time; a time whose nsec is KERNEL_UTIME_OMIT stays as it is.
    int (*utimens)(void *fs, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow);
    // The path of `node` inside this file system: "/" for its root, else "/a/b".
    int (*describe)(void *fs, KernelFsNode node, char *out, size_t cap);
    // The directory that `file`, an open file of this file system, is; for openat(dirfd) and
    // fchdir. Returns 0 with an owned node, or -LINUX_ENOTDIR.
    int (*node_of)(void *fs, const GuestFdResource *file, KernelFsNode *out);
    void (*node_release)(void *fs, KernelFsNode node);
    // The path inside this file system of `file`, any open file, for readlink("/proc/self/fd/N"):
    // "/" for its root, else "/a/b", the name it was opened by (or renamed to since). A file
    // whose name was removed answers its last path followed by " (deleted)", as Linux does.
    // Returns -LINUX_ENOENT for a file this file system did not open.
    int (*describe_file)(void *fs, const GuestFdResource *file, char *out, size_t cap);
    // open(O_TMPFILE): a new regular file with no name in directory `path`, which open then
    // treats as open would a file it created (kflags without KOPEN_TMPFILE_BIT; mode has umask
    // applied). NULL when the file system has no unnamed files: EOPNOTSUPP, as Linux.
    int (*tmpfile)(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                   KernelOpened *out);
    // Extended attributes of the file at `path` (its symbolic link itself with `nofollow`), as
    // getxattr(2) and its kin define them: getxattr and listxattr return the value's or list's
    // length (with `cap` 0, the length it would have; -ERANGE when it does not fit), setxattr and
    // removexattr 0. NULL: -EOPNOTSUPP, as Linux answers on a file system without them.
    int64_t (*getxattr)(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name, void *out,
                        size_t cap);
    int (*setxattr)(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name, const void *value,
                    size_t size, int flags);
    int64_t (*listxattr)(void *fs, KernelFsNode dir, const char *path, int nofollow, char *out, size_t cap);
    int (*removexattr)(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name);
    // access(2) of the file at `path` for `mode` (KERNEL_ACCESS_*, not 0), for a file system that
    // decides it itself (FUSE without default_permissions asks its daemon): 0 or a negative errno,
    // or KERNEL_FS_ACCESS_BY_MODE to leave it to core/, which decides from what stat says, as it
    // does for every file system without this slot. A read-only mount was checked already.
    int (*access)(void *fs, KernelFsNode dir, const char *path, int nofollow, unsigned mode);
    // Whether this mount decides every permission itself (FUSE without default_permissions):
    // core/ then checks none of open, create, remove, chmod, chown and utimes for it. NULL: no.
    int (*decides_permissions)(void *fs);
    // Snapshots: what this file system is (KernelFsSnapshot). Returns 0, or a negative Linux errno
    // when its state cannot be recorded (-LINUX_ENOTSUP), with the reason in out->identity when it
    // has one to give. NULL: no snapshot of a process that mounts it.
    int (*snapshot)(void *fs, KernelFsSnapshot *out);
} KernelFsOps;

// A file system with the node of the directory that stands for its root: a layer of an overlay
// (core/fs/overlayfs.h), what an index keeps the names of (core/fs/indexfs.h).
typedef struct {
    const KernelFsOps *ops;
    void *fs;
    KernelFsNode root;
} KernelFsLayer;

enum { KERNEL_FS_ACCESS_BY_MODE = 1 };

// What stat returns, instead of 0 or an errno, for a magic link that it is asked to follow: the
// file system cannot know what the open file the link names is, so the caller stats the result
// of opening the path (KernelOpened.existing) instead.
enum { KERNEL_FS_STAT_OPENED = 1 };

enum { KERNEL_UTIME_OMIT = (1 << 30) - 2 }; // Linux UTIME_OMIT
enum { KERNEL_RENAME_NOREPLACE = 1, KERNEL_RENAME_EXCHANGE = 2 }; // rename's flags, as Linux's

enum { KERNEL_MOUNT_READ_ONLY = 1, KERNEL_MOUNT_NOSUID = 2, KERNEL_MOUNT_NODEV = 4, KERNEL_MOUNT_NOEXEC = 8 };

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
    // A mount the instance's mount namespace made at run time (core/mount_space.h): its record's
    // id, and the type that attached its file system; 0 and NULL for the worker's own mounts.
    uint32_t runtime_id;
    const struct KernelFsType *type;
    // Its record is gone (umount): no path leads into it any more, but the working directory
    // may still be in it, as after Linux's lazy unmount.
    int detached;
    // Who `root` is (KernelNodeId), once path resolution asked (has_root_id).
    KernelNodeId root_id;
    int has_root_id;
    // strlen(prefix): a walk compares only a path of this length with the prefix.
    uint32_t prefix_length;
} KernelMount;

struct KernelDentry;

typedef struct {
    const KernelMount *mount;
    KernelFsNode node;
    int node_owned;             // 0 when node is the mount's root
    struct KernelDentry *dentry; // holds node, when the directory entry cache does (core/dcache.h)
    KernelNodeId id;            // node's identity, when has_id
    int has_id;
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
    // The generation of the instance's mount namespace this table last took in (kernel_files_sync).
    uint32_t space_seen;
    // Bit (n % 64) is set when a mount's prefix is (or was) n bytes long: a walk looks for a
    // mount at a path only when its bit is set (one test per component, core/fs.c).
    uint64_t prefix_lengths;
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
    // node is the directory entry cache's (core/dcache.h), which this reference holds; with
    // node_owned, kernel_path_release gives the reference back instead of the node.
    struct KernelDentry *dentry;
    // Who node is (has_id), and its stat as the walk saw it (has_status): what a permission check
    // of the directory reads instead of asking the file system again.
    KernelNodeId id;
    int has_id, has_status;
    KernelStat status;
    const char *rest;         // relative to node; points into buffer
    int trailing_slash;       // the path ended in "/": it must name a directory
    char buffer[KERNEL_PATH_MAX];
} KernelPath;

// How kernel_path_resolve treats the path's last component.
enum {
    KERNEL_PATH_EMPTY_OK = 1, // AT_EMPTY_PATH: "" names dirfd itself
    // A symbolic link in the last component is followed (open without O_NOFOLLOW, stat, chdir,
    // execve). Without it the link itself is meant, unless the path ends in a slash.
    KERNEL_PATH_FOLLOW = 2,
    // The call works on the last component's name in its directory (mkdir, unlink, rename, link's
    // new name, symlink, mknod): a link there is never followed, even before a trailing slash.
    KERNEL_PATH_ENTRY = 4,
};

// The absolute guest path of `file`, an open file of any mount's file system, or of a mount's
// lower layer (KernelMount.fallback), that describes its files (KernelFsOps.describe_file).
// Returns 0, or -LINUX_ENOENT when no mount knows the file.
int kernel_files_describe_file(const KernelFiles *files, const GuestFdResource *file, char *out, size_t cap);

// The mount a normalized absolute path is in, with the path below the mount's prefix; NULL when
// no mount holds it.
const KernelMount *kernel_files_find_mount(const KernelFiles *files, const char *path, const char **rest);
// The absolute guest path of the directory open as `fd`.
int kernel_files_directory_path(KernelFiles *files, int fd, char *out, size_t cap);
// Makes directory `node` of `mount` the working directory, recording its path as the file system
// describes it; takes `node` in every case when `owned`. Returns 0 or a negative errno.
int kernel_files_set_cwd(KernelFiles *files, const KernelMount *mount, KernelFsNode node, int owned);
// Makes the directory a resolved path names, with nothing left to walk (path->rest ""), the
// working directory; takes the path's node in every case.
int kernel_files_set_cwd_path(KernelFiles *files, KernelPath *path);
// Makes the directory open as `fd` the working directory.
int kernel_files_fchdir(KernelFiles *files, int fd);
// Gives what open produced the lowest free descriptor (O_CLOEXEC from kflags), taking it over
// in every case. Returns the descriptor or a negative errno.
int kernel_files_install(GuestFdTable *table, KernelOpened *opened, uint64_t kflags);
// What fork leaves to the open files (KernelFileOps.after_fork): called by a host that forks, in
// the parent (in_child 0) once the child exists and in the child (in_child 1) once the process
// table knows it as its own guest process (kernel_process_forked) and before it runs guest code,
// with the process's files as the child has them. Each open file description is told once,
// however many descriptors refer to it; in the child, the descriptors of one that fails close.
void kernel_files_after_fork(KernelFiles *files, int in_child);
// A process of its own in the same host process (a vfork child: core/vfork.h): `copy` gets the
// mount table, working directory (a reference of its own) and umask of `files`, with descriptor
// table `table`; the mounts the instance's namespace made it attaches anew. kernel_files_release
// gives back what a copy holds. kernel_files_move gives `to` (with its own descriptor table) what
// `from` holds, letting go of what `to` held, and leaves `from` holding nothing.
void kernel_files_copy(const KernelFiles *files, KernelFiles *copy, GuestFdTable *table);
void kernel_files_release(KernelFiles *files);
void kernel_files_move(KernelFiles *to, KernelFiles *from);
// Before the host's fork, in the parent, with the child's guest pid (KernelFileOps.fork_prepare):
// each open file description once. With `undo`, after a fork that failed. 0, or the first
// failure (-ENFILE: the instance's table of holders is full) with nothing left prepared.
int kernel_files_fork_prepare(KernelFiles *files, int32_t child, int undo);
// The open file that open produced, and giving it back without installing it.
const GuestFdResource *kernel_opened_resource(const KernelOpened *opened);
void kernel_opened_release(KernelOpened *opened);

// Resolves `path` (a host string) relative to dirfd (KERNEL_AT_FDCWD or a descriptor), following
// symbolic links before the last component, and in it as `flags` (KERNEL_PATH_*) say, across
// mounts; more than KERNEL_LINKS_MAX links is ELOOP. The result names the last component, which
// need not exist, by a directory of its mount and the path below it; a path that ends at a
// directory ("/", "a/..") has no last component, and its rest names the directory. A component
// before the last that is missing or not a directory fails with the file system's error, except
// where a mount's fallback or a deeper mount may still hold the path: the rest is then taken as
// it is written.
int kernel_path_resolve(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out);
void kernel_path_release(KernelPath *path);
// After a call that changed the entry `path` names (made, removed or renamed it, or changed its
// mode, owner or attributes), once its file system made the change: what the directory entry
// cache (core/dcache.h) knew of it is forgotten, in this process and, through the instance's
// journal, in the others.
void kernel_path_changed(const KernelPath *path);
// The same for a file known by its stat alone (fchmod, fchown, fsetxattr of an open file).
void kernel_files_file_changed(const KernelStat *status);
// For a file system that changes entries no call of core/ names (overlayfs: a copy-up, a whiteout
// it took away): entry `name` of directory `dir`, as kernel_path_changed reports it; and directory
// `dir` itself became something else in its file system (kernel_dcache_changed_node, core/dcache.h).
void kernel_files_entry_changed(KernelNodeId dir, const char *name);
void kernel_files_node_changed(KernelNodeId dir);
// Joins `path` to `cwd` when it is relative and normalizes the result lexically: an absolute
// path with no ".", "..", repeated or trailing slashes ("/" stays "/"). Sets *dir_required when
// `path` ends in a slash. "" is -LINUX_ENOENT.
int kernel_path_normalize(const char *cwd, const char *path, char *out, size_t cap, int *dir_required);
// The part of normalized `path` below `prefix` ("" for the prefix itself), or NULL when `path` is
// not at or below it.
const char *kernel_path_below(const char *path, const char *prefix);


// ---- Helpers for file systems -----------------------------------------------------------------

// Whether a file whose st_mode, owner and group are `mode`, `uid` and `gid` grants the calling
// thread every access in `access` (KERNEL_ACCESS_*), as Linux's generic_permission decides with
// the thread's file-system ids, groups and capabilities (core/cred.h). Returns 0 or -LINUX_EACCES.
enum { KERNEL_ACCESS_EXECUTE = 1, KERNEL_ACCESS_WRITE = 2, KERNEL_ACCESS_READ = 4 };
int kernel_fs_permitted(uint32_t mode, uint32_t uid, uint32_t gid, unsigned access);

// Walking a path inside a file system, the part every file system that follows symbolic links
// shares (KernelFsOps: links are the file system's to follow). The walk hands out the
// components of the path one at a time; when one names a symbolic link that is to be followed,
// kernel_walk_follow puts the link's target in front of what is left. The file system keeps
// track of the directory it is in.
enum { KERNEL_NAME_MAX = 255, KERNEL_LINKS_MAX = 40 }; // Linux's NAME_MAX and MAXSYMLINKS

typedef enum {
    KERNEL_WALK_END,    // no component is left
    KERNEL_WALK_NAME,   // `name` is the next component
    KERNEL_WALK_DOT,    // "." (only a link's target has one: core removes them from paths)
    KERNEL_WALK_DOTDOT, // ".." (likewise)
} KernelWalkStep;

typedef struct {
    char name[KERNEL_NAME_MAX + 1]; // the component kernel_walk_next returned, NUL-terminated
    size_t length;
    // Set with each step: no component follows the one returned. A file system follows a
    // symbolic link in the last component only when the operation asks to.
    int last;
    // Set at KERNEL_WALK_END: the path ended in a slash (a link's target did), so what it names
    // must be a directory.
    int trailing_slash;
    unsigned links; // symbolic links followed so far
    const char *cursor;
    char pending[KERNEL_PATH_MAX];
} KernelWalk;

// Starts walking `path`, a path relative to where the file system starts. Returns 0 or
// -LINUX_ENAMETOOLONG.
int kernel_walk_init(KernelWalk *walk, const char *path);
// The next component (KernelWalkStep), or -LINUX_ENAMETOOLONG for a name longer than NAME_MAX.
// Every step but KERNEL_WALK_END needs the walk to be in a directory: ENOTDIR otherwise.
int kernel_walk_next(KernelWalk *walk);
// Continues the walk with `target` (`length` bytes, the target of the symbolic link the last
// step named) in front of what is left of the path. Returns 1 when the target is absolute (the
// walk goes on from the root), 0 when it is relative (from the directory that holds the link),
// -LINUX_ELOOP past KERNEL_LINKS_MAX links, -LINUX_ENOENT for an empty target, or
// -LINUX_ENAMETOOLONG.
int kernel_walk_follow(KernelWalk *walk, const char *target, size_t length);

#endif
