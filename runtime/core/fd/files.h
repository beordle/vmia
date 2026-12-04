#ifndef ELF_RUNTIME_CORE_FD_FILES_H
#define ELF_RUNTIME_CORE_FD_FILES_H

// The file state of a process (refactor/24-core-layout.md, section 1): its mount table, working
// directory, umask and descriptor table, and resolving paths through them. The file system
// interface they lead to is core/fs/fs.h.

#include "../fs/fs.h"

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
    // Who `root` is (KernelNodeId), once path resolution asked (has_root_id: 1 known, 2 being
    // written by a walk that holds the table only for reading: core/fd/files.c, learn).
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
    KernelNodeId id;            // node's identity, when has_id (as KernelMount.has_root_id)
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
    // How many of them are not KernelFsOps.concurrent (kernel_files_concurrent asks every call).
    unsigned exclusive_mounts;
    KernelCwd cwd;
    uint32_t umask;
    // The generation of the instance's mount namespace this table last took in (kernel_files_sync).
    uint32_t space_seen;
    // Bit (n % 64) is set when a mount's prefix is (or was) n bytes long: a walk looks for a
    // mount at a path only when its bit is set (one test per component, core/fd/files.c).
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


#endif
