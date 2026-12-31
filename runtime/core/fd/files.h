#ifndef ELF_RUNTIME_CORE_FILES_H
#define ELF_RUNTIME_CORE_FILES_H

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
// cache (core/fs/dcache.h, refactor/18-path-resolution.md) as far as its cache policy allows, and
// search permission is checked against the attributes the lookup returned. Without one it is
// asked by path (KernelFsOps.stat without following). A link's target goes on from the directory
// that holds it, or from the guest's root when it is absolute, through whatever mounts it
// crosses; ".." at a mount's root goes to the directory the mount covers. A file system therefore
// sees paths without "." or "..", whose components before the last are directories, never links.
// It follows a link itself only in the last component, and only where core/ leaves that to it: a
// magic link (KERNEL_FS_STAT_OPENED). A host-backed file system must still keep every path it is
// given inside its root.

#include "core/event/waiter.h"
#include "core/fs/fs.h"

// Mounts in one process's table: the worker's start-up mounts and the instance's run-time ones.
// KERNEL_MOUNT_PREFIX: bytes of the path a mount covers, its NUL included (mount(2) answers
// ENAMETOOLONG beyond).
enum { KERNEL_MOUNT_MAX = 96, KERNEL_MOUNT_ROOT_MAX = 192, KERNEL_MOUNT_PREFIX = 256 };

// A single probe from the mount root for a regular file, directory or link
// with searchable ancestors. -LINUX_ENOENT means the name was absent.
// KERNEL_FS_WALK requests a normal walk.
// With a non-NULL redirect buffer, KERNEL_FS_LINK gives the next absolute
// guest path after expanding a link. This is only used at the guest root.
// KERNEL_TREE_NOFOLLOW asks for the final link's stat. KERNEL_TREE_READLINK
// can return KERNEL_FS_RAW_LINK with its original contents in redirect.
typedef int (*KernelTreeStat)(void *fs, const char *path, unsigned flags, KernelStat *out, char *redirect);

// For a directory path, return the backing device and the relative prefix
// length of the highest directory on that same device in this single walk.
typedef int (*KernelTreeVolume)(void *fs, const char *path, uint64_t *device, size_t *prefix);

// Like stat_tree, for a read-only open by a caller with search override.
// Under KOPEN_NOFOLLOW only an intermediate link may redirect the walk.
// Return KERNEL_FS_WALK for an inconclusive probe. EACCES is the final
// open's permission error and will not be retried by component.
typedef int (*KernelTreeOpen)(void *fs, const char *path, uint64_t kflags, KernelOpened *out, char *redirect);

struct KernelMount;
typedef int (*KernelTreeCross)(void *fs, const char *parent, const struct KernelMount *mounted,
                               const char *suffix, KernelStat *out);

typedef struct KernelMount {
    char prefix[KERNEL_MOUNT_PREFIX]; // where it is mounted, "/" or "/a/b"
    const KernelFsOps *ops;
    void *fs;
    KernelFsNode root;
    unsigned flags;
    // Asked by open and stat when this mount answers ENOENT for a path at or below the fallback's
    // own prefix: a read-only lower layer, such as default /etc files under a root file system
    // that lacks them, or the host's devices under the kernel's /dev. Not in the mount table.
    const struct KernelMount *fallback;
    // A mount the instance's mount namespace made at run time (core/fs/mount_space.h): its record's
    // id, and the type that attached its file system; 0 and NULL for the worker's own mounts.
    uint32_t runtime_id;
    uint32_t mountinfo_id; // stable across changes of the order in the table
    const struct KernelFsType *type;
    uint32_t bind_origin;
    char bind_root[KERNEL_MOUNT_ROOT_MAX]; // absolute path inside the source filesystem
    // Its record is gone (umount): no path leads into it any more, but the working directory
    // may still be in it, as after Linux's lazy unmount.
    int detached;
    // Who `root` is (KernelNodeId), once path resolution asked (has_root_id: 1 known, 2 being
    // written by a walk that holds the table only for reading: core/fd/files.c, learn).
    KernelNodeId root_id;
    int has_root_id;
    // strlen(prefix): a walk compares only a path of this length with the prefix.
    uint32_t prefix_length;
    KernelTreeStat stat_tree;
    KernelTreeVolume volume_tree;
    // Validate the parent on this tree and stat a suffix on another
    // mount of the same server. No links or reuse between requests.
    KernelTreeCross stat_crossing;
    KernelTreeOpen open_tree;
} KernelMount;

struct KernelDentry;

typedef struct {
    const KernelMount *mount;
    KernelFsNode node;
    int node_owned;             // 0 when node is the mount's root
    struct KernelDentry *dentry; // holds node, when the directory entry cache does (core/fs/dcache.h)
    KernelNodeId id;            // node's identity, when has_id (as KernelMount.has_root_id)
    int has_id;
    char path[KERNEL_PATH_MAX]; // absolute guest path, recorded at chdir
} KernelCwd;

// Filesystem state shared by CLONE_FS inside a worker. The mount view holds the
// backend references used by cwd and root. The mount namespace lives in the instance.
typedef struct KernelFsContext {
    _Atomic unsigned refs;
    KernelMount mounts[KERNEL_MOUNT_MAX]; // longest prefix first
    unsigned mount_count;
    KernelCwd cwd;
    KernelCwd root; // the retained directory set by chroot, or the mount namespace root
    GuestFileDescription *root_file;
    GuestFileDescription *cwd_file; // runtime mount backing the working directory
    int root_unavailable; // failure to duplicate a rooted mount must fail closed
    uint32_t umask;
    // The generation of the instance's mount namespace this table last took in (kernel_files_sync).
    uint32_t space_seen;
    // Changes whenever entries of `mounts` move (a mount put in, one taken out), under the table's
    // lock for writing: what a KernelPath kept across a sleep compares (kernel_path_mount).
    uint32_t layout;
    struct Instance *mount_instance;
    struct KernelMountSpace *mount_space;
    uint32_t next_mountinfo_id;
    // Bit (n % 64) is set when a mount's prefix is (or was) n bytes long: a walk looks for a
    // mount at a path only when its bit is set (one test per component, core/fd/files.c).
    uint64_t prefix_lengths;
} KernelFsContext;

typedef struct KernelFiles {
    GuestFdTable *table;
    struct KernelFdTableShare *table_share;
    GuestMachine machine;
    KernelFsContext *fs;
    struct KernelTmpFs *shm_objects;
    // Drop and retake the process locks around a call that blocks in the host.
    const KernelBlockHooks *block;
} KernelFiles;

static inline uint32_t kernel_files_umask(const KernelFiles *files) {
    return files->fs->umask;
}

// getcwd: the working directory's path as the process's root sees it, with its NUL in `out`;
// returns that length, -LINUX_ENOENT, -LINUX_ERANGE, or KERNEL_RESTART_EXCLUSIVE (the root of a
// chroot asked of a file system the call may not use: kernel_files_may_use below).
int kernel_files_cwd_name(const KernelFiles *files, char *out, size_t size);
// The process's root directory (chroot's, or the mount namespace's "/") as the mount namespace
// sees it, with its NUL in `out`: the length with the NUL, or a negative errno.
int kernel_files_root_name(const KernelFiles *files, char *out, size_t size);
int kernel_files_set_root(KernelFiles *files, const KernelMount *mount, KernelOpened *opened);

int kernel_files_init(KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                      const KernelBlockHooks *block);
int kernel_files_share_table(KernelFiles *files);
int kernel_files_unshare_table(KernelFiles *files);
struct KernelProcess;
// The descriptor table of `process` (KernelProcess.files), or NULL where it has no files.
GuestFdTable *kernel_process_fds(const struct KernelProcess *process);
// The machine of the process `files` is of, which its first program decides once its file is
// found (as Linux's personality, which load_elf_binary sets): the flags of open and fcntl are that
// machine's.
void kernel_files_set_machine(KernelFiles *files, GuestMachine machine);
// Adds a mount; the root mount "/" sets the working directory to "/". Returns the entry, or NULL
// when the table is full or the prefix is not a normalized absolute path.
KernelMount *kernel_files_mount(KernelFiles *files, const char *prefix, const KernelFsOps *ops, void *fs,
                                KernelFsNode root, unsigned flags);

// A path resolved to a directory of one mount and a path below it.
typedef struct KernelPath {
    const KernelMount *mount;
    KernelFsNode node;
    int node_owned;           // release node with kernel_path_release
    // node is the directory entry cache's (core/fs/dcache.h), which this reference holds; with
    // node_owned, kernel_path_release gives the reference back instead of the node.
    struct KernelDentry *dentry;
    // Who node is (has_id), and its stat as the walk saw it (has_status): what a permission check
    // of the directory reads instead of asking the file system again.
    KernelNodeId id;
    int has_id, has_status;
    KernelStat status;
    const char *rest;         // relative to node; points into buffer
    int trailing_slash;       // the path ended in "/": it must name a directory
    // rest is the whole rest of the path, for KernelFsOps.open_whole and stat_whole
    // (KERNEL_PATH_WHOLE): it may hold links, which only core/ may follow, so no other operation
    // is given it. buffer then holds the whole guest path, which ends with rest
    // (kernel_path_relink). KERNEL_PATH_OPEN_READ uses the mount's tree
    // probes. A definitive EACCES from open_tree ends the request.
    int whole;
    // The last component is a magic link (KERNEL_FS_STAT_OPENED), which opens what it names: a
    // file that may be on another mount than `mount` (openat2's RESOLVE_NO_XDEV looks).
    int magic;
    // The walk ended on its mount's root, with nothing of the path left (rest empty): what statx
    // reports as STATX_ATTR_MOUNT_ROOT, which follows the mount, not the file (a bind mount's
    // source is no root where it is).
    int mount_root;
    // A call may sleep holding a path without the process's locks (kernel_block_begin: the open of
    // a FIFO waits for its other end), and another thread may change the mount table meanwhile,
    // which moves its entries: `mount` is then not this path's entry any more. So the path keeps
    // the file system node is of, which kernel_path_release lets go of it through, and who its
    // mount is (KernelMount.mountinfo_id), by which kernel_path_mount finds the entry again.
    const KernelFsOps *node_ops;
    void *node_fs;
    const KernelFsContext *context;
    uint32_t layout, mountinfo_id;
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
    // The caller opens the path, making nothing, or stats it: where it can, the walk leaves the
    // components after where it is to the file system to walk in one call (KernelPath.whole,
    // KernelFsOps.open_whole and stat_whole). A result of KERNEL_FS_WALK from either, or any
    // error but ENOENT and ENOTDIR, sends the caller to resolve the path again without it.
    KERNEL_PATH_WHOLE = 8,
    KERNEL_PATH_NO_SYMLINKS = 16,
    KERNEL_PATH_OPEN_READ = 32, // allow open_tree (see KernelTreeOpen)
    KERNEL_PATH_ACCESS = 64, // keep the parent and final name for a filesystem access callback
    // openat2's RESOLVE_* (0x100 is KERNEL_OPEN_SEARCH's): the walk stays below where it starts,
    // its scope, and fails with EXDEV where it would leave it (BENEATH: "..", absolute paths and
    // links, magic links), or takes the scope as its root (IN_ROOT: "/" and ".." there stay in
    // it); it crosses no mount (NO_XDEV); it follows no magic link (NO_MAGICLINKS: ELOOP). Each
    // turns the shortcuts of whole paths off: the walk goes component by component.
    KERNEL_PATH_BENEATH = 0x200,
    KERNEL_PATH_IN_ROOT = 0x400,
    KERNEL_PATH_NO_XDEV = 0x800,
    KERNEL_PATH_NO_MAGICLINKS = 0x1000,
    KERNEL_PATH_SCOPED = KERNEL_PATH_BENEATH | KERNEL_PATH_IN_ROOT,
    KERNEL_PATH_RESOLVE = KERNEL_PATH_SCOPED | KERNEL_PATH_NO_XDEV | KERNEL_PATH_NO_MAGICLINKS,
};

// The guest path to resolve next for a whole path (KernelPath.whole) whose last component is a
// link to `link` (KERNEL_FS_LINK), into `out` of KERNEL_PATH_MAX bytes: the target from the
// directory that holds the link. That directory's path has no links (the file system walked it),
// so a ".." at the start of the target is its parent, as the walk would find. 0, -LINUX_ENOENT for
// an empty target, or -LINUX_ENAMETOOLONG.
int kernel_path_relink(const KernelPath *path, const struct KernelFsLink *link, char *out);

// ---- Calls that hold the tables only for reading ------------------------------------------------
//
// A KSYS_LOCK_PATH call (core/event/kernel_lock.h) runs beside the other path calls of its process,
// so it may use only file systems that allow that (KernelFsOps.concurrent). Whether it may is
// decided by each mount it reaches, never by what else is mounted: path resolution asks as it
// enters a mount (the root, the working directory's, a dirfd's, the one a component, a ".." or a
// link's target leads into), and so do the calls that ask the mounts about an open file
// (KernelFsOps.node_of, .describe_file) and those that ask a mount's fallback. A file system that
// is not concurrent makes the call return KERNEL_RESTART_EXCLUSIVE at that point, before it changed
// anything (what it learned on the way, cached entries and identities, holds either way); the
// dispatcher then runs it again holding the tables alone. Every function below that resolves a
// path or asks the mounts may return it.

// 0, or KERNEL_RESTART_EXCLUSIVE when the calling system call holds the tables only for reading
// and a file system of `ops` may not be used so.
int kernel_files_may_use(const KernelFsOps *ops);

// The absolute guest path of `file`, an open file of any mount's file system, or of a mount's
// lower layer (KernelMount.fallback), that describes its files (KernelFsOps.describe_file).
// Returns 0, -LINUX_ENOENT when no mount knows the file, or KERNEL_RESTART_EXCLUSIVE.
int kernel_files_describe_file(const KernelFiles *files, const GuestFdResource *file, char *out, size_t cap);
// Also returns the guest mount presenting the file. A mount's lower layer shares its namespace.
int kernel_files_describe_file_mount(const KernelFiles *files, const GuestFdResource *file, char *out, size_t cap,
                                     const KernelMount **owner);
// The part of an absolute guest path below a known mount, with a leading slash.
const char *kernel_mount_relative_path(const KernelMount *mount, const char *path);

// The mount a normalized absolute path is in, with the path below the mount's prefix; NULL when
// no mount holds it.
const KernelMount *kernel_files_find_mount(const KernelFiles *files, const char *path, const char **rest);
// Resolve name and ownership using the same retained directory node.
int kernel_files_directory_info(KernelFiles *files, int fd, char *out, size_t cap, KernelStat *status);
// Whether an open file of the process holds the mount `id` (GuestFdResource.mount_id): a
// detached mount stays in the table while one does, as Linux's mount lives while a file's f_path
// refers to it.
int kernel_files_has_mount_fd(const KernelFiles *files, uint32_t id);
// The mount open file `file` is of: the one it was opened through (GuestFdResource.mount_id),
// attached or detached, or, for a file of no path, the attached mount whose file system claims it
// (KernelFsOps.owns). NULL when none is.
const KernelMount *kernel_files_file_mount(const KernelFiles *files, const GuestFdResource *file);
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
typedef int (*KernelDirectoryAttributeCheck)(void *context, const char *path, const char *mount_path,
                                             const KernelStat *status);
// The check receives the path and status of the same retained directory that will be modified.
int kernel_files_set_dir_attribute(KernelFiles *files, int fd, unsigned attribute, uint32_t value, const char *label,
                                  KernelDirectoryAttributeCheck check, void *context);
// Sets BSD/Darwin file flags on a path (`path != NULL`) or open descriptor (`path == NULL`).
int kernel_files_set_file_flags(KernelFiles *files, int fd, const char *path, uint32_t value, int nofollow,
                                KernelDirectoryAttributeCheck check, void *context);
// A file that travels between processes of the instance (KernelFsOps.owns): the key of the mount
// whose file system opened `file`, which the receiving process finds its own copy of the mount by
// (0: none), and the receiver's side, which makes that mount's open file again: of `handle`, the
// host's copy of the file (.adopt; it takes `handle`; -LINUX_ENOENT, `handle` untouched, when this
// process has no such mount or it adopts nothing), or of a shared description it holds
// (.adopt_description, core/fd/shared_status.h; -LINUX_ESTALE when there is no such mount). Mounts of the worker's start-up table have the
// same mountinfo id in every process of the instance, wherever later mounts put them in its table;
// those of the instance's mount namespace their record's id.
uint32_t kernel_files_mount_key(const KernelFiles *files, const GuestFdResource *file);
uint32_t kernel_files_mount_flags(const KernelFiles *files, const GuestFdResource *file);
// Whether open file `file` lies where nothing is changed (GuestFdResource.read_only, or a read-only
// mount): its mode, owner, times and attributes then answer EROFS, and so does opening it again to write.
// The host is no judge of that: it opened the file to read and would change these all the same.
int kernel_files_read_only(const KernelFiles *files, const GuestFdResource *file);
int kernel_files_adopt(const KernelFiles *files, uint32_t key, int64_t handle, uint64_t kflags, GuestFdResource *out);
int kernel_files_adopt_description(const KernelFiles *files, uint32_t key, struct Instance *instance, KernelObjectId id,
                                   uint64_t identity, GuestFdResource *out);
// Gives what open produced the lowest free descriptor (O_CLOEXEC from kflags), taking it over
// in every case. Returns the descriptor or a negative errno.
int kernel_files_install(GuestFdTable *table, KernelOpened *opened, uint64_t kflags);
// What fork leaves to the open files (KernelFileOps.after_fork): called by a host that forks, in
// the parent (in_child 0) once the child exists and in the child (in_child 1) once the process
// table knows it as its own guest process (kernel_process_forked) and before it runs guest code,
// with the process's files as the child has them. Each open file description is told once,
// however many descriptors refer to it; in the child, the descriptors of one that fails close.
void kernel_files_after_fork(KernelFiles *files, int in_child);
// The same for a fork by a thread with files of its own (`also`, as kernel_files_fork_prepare_with's),
// in the parent and in the child: the child, once it has its own pid and before the thread's files
// become its process's (kernel_task_files_become_process), so that what only the process's held is
// let go of as a child's copy, not as the parent's.
void kernel_files_after_fork_with(KernelFiles *files, KernelFiles *also, int in_child);
// A new process in the same worker retains the context with CLONE_FS. Otherwise
// it gets private cwd, root, and umask, and reattaches runtime mounts as needed.
int kernel_files_inherit(const KernelFiles *files, KernelFiles *child, GuestFdTable *table, int share);
// Release a context reference, or transfer it to another file state with its own descriptor table.
void kernel_files_release(KernelFiles *files);
void kernel_files_move(KernelFiles *to, KernelFiles *from, GuestFdTable *own_table);
// Before the host's fork, in the parent, with the child's guest pid (KernelFileOps.fork_prepare):
// each open file description once. With `undo`, after a fork that failed. 0, or the first
// failure (-ENFILE: the instance's table of holders is full) with nothing left prepared.
int kernel_files_fork_prepare(KernelFiles *files, int32_t child, int undo);
// The same for a fork by a thread whose files are not its process's (`also`, kernel_task_files of
// a thread made without CLONE_FILES or CLONE_FS): the child takes the thread's, and lets go of the
// process's (kernel_task_files_become_process), so it holds each description of both until then.
int kernel_files_fork_prepare_with(KernelFiles *files, KernelFiles *also, int32_t child, int undo);
// Resolves `path` (a host string) relative to dirfd (KERNEL_AT_FDCWD or a descriptor), following
// symbolic links before the last component, and in it as `flags` (KERNEL_PATH_*) say, across
// mounts; more than KERNEL_LINKS_MAX links is ELOOP. The result names the last component, which
// need not exist, by a directory of its mount and the path below it; a path that ends at a
// directory ("/", "a/..") has no last component, and its rest names the directory. A component
// before the last that is missing or not a directory fails with the file system's error, except
// where a mount's fallback or a deeper mount may still hold the path: the rest is then taken as
// it is written. KERNEL_RESTART_EXCLUSIVE when it leads into a mount the call may not use (see
// above), with nothing to release.
int kernel_path_resolve(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out);
// Start with *links already followed and return the count including this walk.
// Keep it only when replacing the path with a link target. leaf is optional.
int kernel_path_resolve_whole(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out,
                              KernelStat *leaf, unsigned *links);
// Also returns the path walked, in the instance's root coordinates. Do not pass KERNEL_PATH_WHOLE.
int kernel_path_resolve_absolute(KernelFiles *files, const char *path, unsigned flags, KernelPath *out,
                                  char *absolute, size_t cap);
// A resolved entry's absolute name in the guest mount namespace, including a missing last component.
int kernel_path_guest_name(const KernelPath *path, char *out, size_t size);
// A metadata caller may reuse a fresh final stat from this walk. On
// success leaf->mode is zero when the caller still has to stat the result.
int kernel_path_resolve_stat(KernelFiles *files, int dirfd, const char *path, unsigned flags,
                             KernelPath *out, KernelStat *leaf);
// On success a nonempty target holds the link text. Otherwise use the
// returned path for the normal filesystem readlink operation.
int kernel_path_resolve_readlink(KernelFiles *files, int dirfd, const char *path, KernelPath *out,
                                 char target[KERNEL_PATH_MAX]);
void kernel_path_release(KernelPath *path);
// The entry of `path`'s mount as the table holds it now: path->mount, unless the call slept and
// the table moved meanwhile (KernelPath.layout), when it is found again; NULL when it is gone. For
// what a call does with the mount after an operation that may sleep (an open).
const KernelMount *kernel_path_mount(const KernelPath *path);
// Records in `file`, just opened by walking `path`, the mount it was opened through and whether it
// is that mount's root (GuestFdResource.mount_id, mount_root). A magic link's file keeps its own:
// it is the file the link names, opened through whatever mount that was.
void kernel_path_stamp(const KernelPath *path, GuestFdResource *file);
// After a call that changed the entry `path` names (made, removed or renamed it, or changed its
// mode, owner or attributes), once its file system made the change: what the directory entry
// cache (core/fs/dcache.h) knew of it is forgotten, in this process and, through the instance's
// journal, in the others.
void kernel_path_changed(const KernelPath *path);
// Around a call to the file system that may change what `path` names, so that no process of the
// instance goes by what it knew of it meanwhile (core/fs/dcache.h, "Changes under way"):
// kernel_path_change_end reports it, when the call failed too: a file system may have made something
// and taken it away again, and another process may have seen it in between.
// kernel_path_changing learns who the path's directory is, when the walk did not (has_id).
void kernel_path_changing(KernelPath *path, KernelChange *change);
void kernel_path_change_end(const KernelPath *path, KernelChange *change);

#endif
