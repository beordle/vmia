#ifndef ELF_RUNTIME_CORE_FS_FS_H
#define ELF_RUNTIME_CORE_FS_FS_H

// Interface implemented by each virtual or host-backed file system. Process-local mount views
// and resolution through them are in core/fd/files.h.

#include "core/event/waiter.h"
#include "core/fd/fd_table.h"
#include "core/types.h"

enum { KERNEL_PATH_MAX = 4096 };
enum { KERNEL_DIR_FILE_FLAGS, KERNEL_DIR_STORAGE_LABEL };
enum { KERNEL_STORAGE_LABEL_FOLDERS = 1, KERNEL_STORAGE_LABEL_DATAVAULT = 2 };
enum { KERNEL_STORAGE_LABEL_MAX = 64 };

// A directory inside one file system. The file system decides what the fields mean (a host
// directory descriptor, an in-memory node). Nodes the mount table holds are borrowed; a node a
// file system returns from node_of is owned and given back with node_release.
// The handle is 64 bits on every host, a 32-bit one (wasm32) too: a file system may keep a pointer
// in it (through uintptr_t) or a number of its own (tmpfs: a generation and an index).
typedef struct {
    uint64_t handle;
    uint32_t aux;
} KernelFsNode;

// Who a file or directory is, for the directory entry cache (core/fs/dcache.h), its journal and the locks
// of directories: made by kernel_node_id or kernel_node_id_on alone.
typedef struct {
    uint64_t dev, ino;
} KernelNodeId;

// By the st_dev and st_ino of a stat. Where these are numbers made up for a directory that merges others
// (KERNEL_FILE_BACKING_ID), several may have one number: the file it stands for is part of who it is.
KernelNodeId kernel_node_id(const KernelStat *status);
KernelNodeId kernel_node_id_on(uint64_t dev, uint64_t ino, uint64_t backing_dev, uint64_t backing_ino);

// What opening a path produced: a fresh open file, or a retained reference to an open
// file for a filesystem that provides aliases. Exactly one of the two is set.
typedef struct {
    GuestFdResource resource;
    GuestFileDescription *existing;
} KernelOpened;

// The open file that open produced, and giving it back without installing it.
const GuestFdResource *kernel_opened_resource(const KernelOpened *opened);
void kernel_opened_release(KernelOpened *opened);

// What a mounted file system is, for a restore to check that the process it continues finds the
// same one there (KernelFsOps.snapshot, core/snapshot/snapshot.h).
typedef enum {
    KERNEL_PACK_NONE, KERNEL_PACK_INDEX, KERNEL_PACK_SHA256, KERNEL_PACK_PINNED_SHA256
} KernelPackProof;

typedef struct {
    KernelPackProof pack; // single image, optionally under the private tmpfs root
    char kind[32];                  // "dir", "procfs", "tmpfs", ...
    char identity[KERNEL_PATH_MAX]; // what tells two of its kind apart, or ""
    // The identity is where it came from, not what it must be: the restore may bind any file
    // system of the same kind there (a host directory, which the restoring worker is given).
    int rebind;
    // The runtime supplies it with a device, not the guest (the GPU's drivers, core/fs/gpu_driver.h):
    // its files are the runtime's and are not saved. A restore whose instance has no such device
    // goes on without it; one that has it must have it of the same kind here.
    int supplied;
    // Where its content can be had again, when that is known: the URL a rootfs pack was fetched
    // from or is published at (KernelImageFs.source_url), or "". A snapshot records it beside the
    // mount (SNAPSHOT_ROOT_SOURCE) so that `vmia restore` can find a root it was not given.
    char source[1024];
} KernelFsSnapshot;

// `fs` is the file system instance given at mount time. `path` is relative to `dir`, has no
// "." or ".." components, no repeated or trailing slash, and is "" for `dir` itself; the
// components before its last are directories (see above). Returns 0 or a negative Linux errno;
// readlink returns the length of the target. A NULL member means the file system does not support
// the operation, which then fails with EPERM (readlink: EINVAL). A file system without stat is
// resolved lexically: core/ cannot see its links, and takes every component as a directory.
// KernelFsOps.open_whole and stat_whole: the path is not one to open in one call (KERNEL_FS_WALK),
// or its last component is a symbolic link to follow (KERNEL_FS_LINK, its target in KernelFsLink).
enum { KERNEL_FS_WALK = 2, KERNEL_FS_LINK = 3, KERNEL_FS_RAW_LINK = 4 };
// A tree probe can return the final link's own metadata (NOFOLLOW) or its
// unmodified contents (READLINK). Intermediate links always need core/.
enum { KERNEL_TREE_SEARCH_ALL = 1, KERNEL_TREE_NOFOLLOW = 2, KERNEL_TREE_READLINK = 4, KERNEL_TREE_OPEN_FILE = 8 };
typedef struct KernelFsLink {
    char target[KERNEL_PATH_MAX]; // `length` bytes and a NUL
    size_t length;
} KernelFsLink;

struct Instance;

// Who a file that a call makes belongs to, as core/ decides it before the file system makes it
// (core/task/cred.h, kernel_cred_new_owner: the caller's fsuid, and its fsgid or a set-group-ID
// directory's group), as Linux's VFS gives the file system the owner of the inode it makes
// (inode_init_owner): the file is theirs from the moment it has a name, and no other process ever
// sees it as anyone else's. A file system that keeps owners makes the file with this one in the same
// step it gives it its name (refactor/15-credentials.md, section 4); one whose owners are not its
// own (procfs, FUSE: its daemon's) ignores it. NULL: a call made for no task (an index, a listing,
// an overlay's own entries), whose files are the file system's default owner's.
typedef struct {
    uint32_t uid, gid;
    uint32_t umask; // the caller's, for a file system with KernelFsOps.posix_acl; 0 for another
} KernelNewOwner;

typedef struct KernelFsOps {
    // `owner` is who a file that the open makes (KOPEN_CREAT) belongs to (KernelNewOwner).
    int (*open)(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                const KernelNewOwner *owner, KernelOpened *out);
    // Open with O_CREAT|O_EXCL, guaranteeing a new file even if the name is found or
    // replaced concurrently. Used when a policy only authorizes creating the file.
    int (*open_exclusive)(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                          const KernelNewOwner *owner, KernelOpened *out);
    int (*stat)(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out);
    // open of `path`, one or more components below `dir`, with the host walking all of them in
    // one call that follows no symbolic link (core/fd/files.c, "Whole paths"): what a deep path
    // costs on a host file system, one call instead of one per component. For an open that makes
    // nothing (no O_CREAT or O_TMPFILE). 0, -ENOENT and -ENOTDIR are the open's answer. When the
    // last component is a link the open follows, and `link` is not NULL, KERNEL_FS_LINK with its
    // target in *link: core/ follows it. KERNEL_FS_WALK, or any other error, is not an answer:
    // core/ walks the path component by component (a link on the way, which only core/ may
    // follow). Optional.
    int (*open_whole)(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, KernelOpened *out,
                      struct KernelFsLink *link);
    // stat of `path` as open_whole opens it: the last component itself with `nofollow`, else what
    // it names (KERNEL_FS_LINK for a link). Optional, with open_whole.
    int (*stat_whole)(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out,
                      struct KernelFsLink *link);
    // One step of a walk, as Linux's inode_operations.lookup: what entry `name` of directory `dir`
    // is, without following it (stat with nofollow), and, when `child` is not NULL and the entry
    // is a directory, an owned node of it in *child (given back with node_release). `name` is one
    // component, never "." or "..". Returns 0 or a negative errno (-ENOENT for a missing name).
    // A file system with lookup is walked node by node: each component costs core/ at most this
    // one call, and every other operation is given the last component's name in the directory
    // that holds it, never a path to walk again. It has no magic links (KERNEL_FS_STAT_OPENED).
    // NULL: core/ asks stat of each prefix below the node it started from.
    int (*lookup)(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child);
    // Like lookup, but may omit directory file flags. Only for identity
    // checks or when the caller reads those flags itself. Optional.
    int (*lookup_identity)(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child);
    // Like lookup, for intermediate directory traversal where the caller only needs
    // to distinguish a directory (returning an owned node in *child with S_IFDIR in
    // out->mode) from a non-directory, symlink, or whiteout; full stat/owner metadata
    // may be omitted when the entry is a directory. Optional.
    int (*lookup_dir)(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child);
    // Optional shortcut through directories strictly below dir. Every component
    // must be a directory, never a link. On success transfer an owned node,
    // otherwise the caller walks normally. Only for callers with search override.
    int (*descend)(void *fs, KernelFsNode dir, const char *path, KernelFsNode *child);
    // Optional complete getdents64 snapshot for a one-shot directory walk.
    // Return -LINUX_EOVERFLOW without consuming anything if it does not fit.
    int64_t (*list_small)(void *fs, KernelFsNode dir, void *buffer, size_t capacity);
    // What core/ may keep of what lookup answers (KernelFsCachePolicy, core/fs/dcache.h). NULL: nothing.
    int (*cache_policy)(void *fs);
    // For KERNEL_FS_CACHE_REVALIDATE: whether entry `name` of `dir` is still the file `cached`
    // describes, unchanged (the same st_dev, st_ino and st_ctime, to the nanosecond): 1 when it
    // is, 0 when it is not or cannot be told.
    int (*revalidate)(void *fs, KernelFsNode dir, const char *name, const KernelStat *cached);
    int (*statfs)(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out);
    // The statistics request waits for a guest userspace filesystem server.
    int statfs_needs_server;
    int64_t (*readlink)(void *fs, KernelFsNode dir, const char *path, char *out, size_t cap);
    int (*mkdir)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner);
    int (*mknod)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                 const KernelNewOwner *owner);
    int (*unlink)(void *fs, KernelFsNode dir, const char *path, int remove_directory);
    int (*rename)(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                  unsigned flags);
    int (*link)(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                int follow);
    int (*symlink)(void *fs, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner);
    // linkat of an open file, which core/ was given rather than a path (a magic link such as
    // /proc/self/fd/N followed with AT_SYMLINK_FOLLOW, or AT_EMPTY_PATH): the file gets the name
    // `path` in `dir`. -LINUX_EXDEV for a file this file system did not open; -LINUX_ENOENT for
    // one that has no name left, unless open(O_TMPFILE) without O_EXCL made it (Linux's
    // I_LINKABLE, which the link ends). NULL: EPERM.
    int (*link_file)(void *fs, const GuestFdResource *file, KernelFsNode dir, const char *path);
    int (*chmod)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow);
    // The owner, group and mode bits (07777) of the file: what chown leaves it with
    // (refactor/15-credentials.md, section 4). core/ has checked that the caller may.
    // -LINUX_EPERM when the file system cannot record an owner it is given; a symbolic link that
    // cannot hold one keeps the standard user's, without an error. NULL: -EPERM.
    int (*chown)(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                 int nofollow);
    // core/ has applied umask to mkdir's and open's mode, and replaced UTIME_NOW in `times` by
    // the current time; a time whose nsec is KERNEL_UTIME_OMIT stays as it is.
    int (*utimens)(void *fs, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow);
    // Set metadata on the directory node itself. The syscall has checked credentials.
    int (*set_dir_attribute)(void *fs, KernelFsNode dir, unsigned attribute, uint32_t value, const char *label);
    // Set BSD/Darwin file flags (KERNEL_FILE_*) on a path (directory, regular file, or symlink).
    int (*set_file_flags)(void *fs, KernelFsNode dir, const char *path, uint32_t value, int nofollow);
    // The path of `node` inside this file system: "/" for its root, else "/a/b". A directory whose
    // name was removed may answer -LINUX_ENOENT (tmpfs) or its last path (a host directory, whose
    // path may then end in the host's " (deleted)"): callers resolve ".." from it (core/fd/files.c)
    // and must not take either answer as its being removed; its status (nlink 0) says that.
    int (*describe)(void *fs, KernelFsNode node, char *out, size_t cap);
    // The directory that `file`, an open file of this file system, is; for openat(dirfd) and
    // fchdir. Returns 0 with an owned node, -LINUX_ENOTDIR, or another negative errno for a directory
    // it opened that it has no node for any more (overlayfs's removed one: -LINUX_ENOENT).
    int (*node_of)(void *fs, const GuestFdResource *file, KernelFsNode *out);
    void (*node_release)(void *fs, KernelFsNode node);
    // `owns` says whether this file system opened `file`: what a file that no walk of this
    // process opened (one received from another process) is claimed by (kernel_files_file_mount).
    // A file of this file system that travels between processes of the instance as a host
    // handle (SCM_RIGHTS, core/net/unix_socket.c) is one, and `adopt` makes `handle`, the host's copy of such a file another process sent,
    // this process's open file of the same file system again (it takes `handle`), so that it is
    // the directory, path and file it was there: fchdir, openat and /proc/self/fd answer for it
    // as Linux does. NULL: the file arrives as a plain host file.
    int (*owns)(void *fs, const GuestFdResource *file);
    int (*adopt)(void *fs, int64_t handle, uint64_t kflags, GuestFdResource *out);
    // A file of this file system that travels as its shared open file description
    // (KERNEL_REMADE_BY_MOUNT, core/fd/shared_status.h): the file of description `id` for a process
    // of `instance` that holds it already, from the identity the description keeps or `identity`
    // (KernelFileOps.share). NULL: no such files.
    int (*adopt_description)(void *fs, struct Instance *instance, KernelObjectId id, uint64_t identity,
                             GuestFdResource *out);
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
    // The permission of the file at `path` for `mode` (KERNEL_ACCESS_*, not 0), Linux's
    // inode_operations.permission, for a file system that decides it itself: FUSE without
    // default_permissions asks its daemon, procfs's sysctls answer by capability (proc_sys_permission).
    // access(2) and open ask it; 0 or a negative errno, or KERNEL_FS_ACCESS_BY_MODE to leave it to
    // core/, which decides from what stat says, as it does for every file system without this slot.
    // A read-only mount was checked already. The path walk asks it too, for search permission in
    // each directory it passes (`mode` KERNEL_ACCESS_EXECUTE | KERNEL_ACCESS_LOOKUP, Linux's MAY_EXEC
    // of a lookup, without MAY_ACCESS or MAY_CHDIR): procfs lets a process into its own fd directory
    // (proc_fd_permission), FUSE without default_permissions checks nothing there (fuse_permission).
    int (*access)(void *fs, KernelFsNode dir, const char *path, int nofollow, unsigned mode);
    // Whether this mount decides every permission itself (FUSE without default_permissions):
    // core/ then checks none of open, create, remove, chmod, chown and utimes for it. NULL: no.
    int (*decides_permissions)(void *fs);
    // Whether this file system's ENOENT for `path`, relative to the prefix of the mount's lower
    // layer (KernelMount.fallback), is final: the lower layer is not asked for it. NULL: never.
    int (*hides)(void *fs, const char *path);
    // Snapshots: what this file system is (KernelFsSnapshot). Returns 0, or a negative Linux errno
    // when its state cannot be recorded (-LINUX_ENOTSUP), with the reason in out->identity when it
    // has one to give. NULL: no snapshot of a process that mounts it.
    int (*snapshot)(void *fs, KernelFsSnapshot *out);
    // Nonzero: its operations may run beside each other in one process, under KernelLocks.files
    // held for reading (KSYS_LOCK_PATH), the way they already run beside other processes'; its
    // state is the host's or under locks of its own. Without it, a call that reaches this file
    // system (its path leads into the mount, it starts at a directory of it, or it asks the mount
    // about an open file) runs again holding the tables alone (core/fd/files.h,
    // kernel_files_may_use); the calls that do not reach it are not affected.
    uint8_t concurrent;
    // Nonzero: its files may have POSIX ACLs (Linux's SB_POSIXACL; core/fs/posix_acl.h). core/
    // then gives a call that makes a file the mode without the caller's umask, and the umask in
    // KernelNewOwner: the file system takes it off unless the directory's default ACL decides the
    // new file's permissions (posix_acl_create).
    uint8_t posix_acl;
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

enum { KERNEL_UTIME_OMIT = (1 << 30) - 2, KERNEL_UTIME_NOW = (1 << 30) - 1 };
enum { KERNEL_RENAME_NOREPLACE = 1, KERNEL_RENAME_EXCHANGE = 2 }; // rename's flags, as Linux's

enum { KERNEL_MOUNT_READ_ONLY = 1, KERNEL_MOUNT_NOSUID = 2, KERNEL_MOUNT_NODEV = 4, KERNEL_MOUNT_NOEXEC = 8 };

// The open file that open produced, and giving it back without installing it.
const GuestFdResource *kernel_opened_resource(const KernelOpened *opened);
void kernel_opened_release(KernelOpened *opened);

// Invalidates cached entries for a file known by its stat (fchmod, fchown, fsetxattr).
void kernel_files_file_changed(const KernelStat *status);
// For a file system that changes entries no call of core/ names (overlayfs: a copy-up, a whiteout
// it took away): entry `name` of directory `dir`, as kernel_path_changed reports it; and directory
// `dir` itself became something else in its file system (kernel_dcache_changed_node, core/fs/dcache.h).
void kernel_files_entry_changed(KernelNodeId dir, const char *name);
void kernel_files_node_changed(KernelNodeId dir);

// A change under way, which the whole instance knows of (core/fs/dcache.h, "Changes under way"):
// from before its effect until after its report. Zeroed says nothing.
typedef struct {
    struct KernelDcacheChanges *table;
    uint32_t place;
} KernelChange;
// The three above, about to be made; kernel_change_end once they are reported, or did not happen.
void kernel_files_file_changing(const KernelStat *status, KernelChange *change);
void kernel_files_entry_changing(KernelNodeId dir, const char *name, KernelChange *change);
void kernel_files_node_changing(KernelNodeId dir, KernelChange *change);
void kernel_change_end(KernelChange *change);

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
// the thread's file-system ids, groups and capabilities (core/task/cred.h). Returns 0 or -LINUX_EACCES.
// KERNEL_ACCESS_LOOKUP marks KernelFsOps.access's question of the path walk; it is no access.
enum { KERNEL_ACCESS_EXECUTE = 1, KERNEL_ACCESS_WRITE = 2, KERNEL_ACCESS_READ = 4, KERNEL_ACCESS_LOOKUP = 8 };
int kernel_fs_permitted(uint32_t mode, uint32_t uid, uint32_t gid, unsigned access);

// generic_permission for core/: whether `status`, the stat of `path` under `dir` of the file system
// `ops` and `fs`, grants `cred` every access in `access` (KERNEL_MAY_*), by its mode or, where the
// file system reports an access ACL (KERNEL_FILE_ACL), by the ACL it gives as getxattr's
// system.posix_acl_access, which it is asked for only then. 0 or -LINUX_EACCES.
struct KernelCredentials;
int kernel_fs_permission(const struct KernelCredentials *cred, const KernelFsOps *ops, void *fs, KernelFsNode dir,
                         const char *path, int nofollow, const KernelStat *status, unsigned access);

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
