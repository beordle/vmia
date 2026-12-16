#ifndef ELF_RUNTIME_CORE_FS_HOSTFS_H
#define ELF_RUNTIME_CORE_FS_HOSTFS_H

// A host directory as the guest sees it, on every host (refactor/29-host-files.md). The host's
// directory file system (host/posix/dir_fs.h, host/win32/dir_fs.h, the macOS launcher's through
// host/darwin/proxy_fs.h) walks, opens and changes the host's files; hostfs adds what Linux has and
// no host directory does, once, for every host:
//
// - FIFOs and sockets the guest makes are marker files (29-host-files.md 2.4, decision 10): a plain
//   host file with the guest's own name whose metadata block (core/fd/owner.h, version 2) says what
//   it is and who owns it. stat and lookup show the type from the block they already read; an open
//   of a FIFO marker is the instance's FIFO of the marker's dev and ino (core/event/shared_pipe.h),
//   an open of a socket marker is ENXIO, as Linux's. A guest AF_UNIX socket never uses a host socket
//   (refactor/14-unix-sockets.md): the marker is its name and identity.
// - A directory that may hold such entries carries KERNEL_OWNER_DIR_NONLITERAL in its own block,
//   set before the entry is made and never cleared: getdents shows a marker's type only where it is
//   set (core/fs/listing.h), so an ordinary directory lists as it did.
//
// A host without an instance (no shared FIFOs) keeps the host's own FIFOs where it has them
// (KernelHostfsLower.native_fifo), so that two processes still meet on one.
//
// Where no record can be written (a host file system without user attributes, or a worker caged
// without them, host/posix/host_file.c), a socket's name is the host's own socket node where the
// host has them (KernelHostfsLower.native_socket): still no host socket is bound to it, and core
// knows the guest's socket by the node's dev and ino as it knows a marker's.
//
// A file is its owner's from the moment it has a name (KernelNewOwner, core/fs/fs.h): one whose owner
// needs a record (anyone but the standard user, or special bits) is made with it in one step
// (KernelHostfsLower.create), never named first and given its owner after, which another process
// would see as the standard user's in between (postgres's backends, making one directory together).
//
// What it costs: stat, lookup and getdents read the block they read already. An open looks at what
// it opened (one fstat, and the record of an empty plain file) only in a mount whose root says that
// markers may be below it (KERNEL_OWNER_DIR_MARKERS, set before the first is made); a mount that
// never had one (a rootfs, a project's directory) opens as the lower does. Processes of one instance
// learn of another's first marker through KernelSharedFifos.host_markers. A mount whose root the host
// refuses this user (the host's own "/" for a user who does not own it, or "/" read-only with
// writable mounts below it, as systemd's ProtectSystem makes it) has no flag to promise
// that no marker is below it: every open there looks (KernelHostfsLower.may_record, asked once).
// Where the host keeps no records, or refuses the user the directory the entry is made in (/tmp,
// sticky and not this user's), a FIFO or socket is the host's own, and a socket's open is not ENXIO
// there (its connect is right: it goes by stat); such a FIFO is the standard user's.
//
// Everything else is the lower file system's, unchanged: hostfs's table has the lower's members,
// NULL where the lower's is NULL, so core/ treats the mount as it treats the lower.

#include "core/fd/owner.h"
#include "core/fs/fs.h"

#include <stdatomic.h>

struct Instance;
struct KernelHostfs;

enum { KERNEL_HOSTFS_STAGE_NONE, KERNEL_HOSTFS_STAGE_ROOT, KERNEL_HOSTFS_STAGE_DIRECTORY };
enum { KERNEL_HOSTFS_STAGES = 1 }; // KernelHostfsLower.create: it must stage, and was not let

typedef struct KernelHostfsLower {
    const KernelFsOps *ops;
    // The metadata block of `path` below `dir` ("" for `dir` itself), its last component not
    // followed: 1 with *out, 0 when it has none, or a negative Linux errno.
    int (*read_record)(void *fs, KernelFsNode dir, const char *path, KernelOwner *out);
    // Writes it (NULL removes it): 0, -LINUX_EPERM where the host keeps none, or a negative errno.
    int (*write_record)(void *fs, KernelFsNode dir, const char *path, const KernelOwner *record);
    // Whether this process may write that block, writing nothing: 0, -LINUX_EACCES or -LINUX_EPERM
    // where the host refuses this user, -LINUX_EROFS on a read-only host mount, -LINUX_EOPNOTSUPP
    // where it keeps none. Optional: NULL is a yes.
    int (*may_record)(void *fs, KernelFsNode dir, const char *path);
    // Whether `file`, which the lower's open made, is a marker: a plain host file whose record has a
    // type. Returns the type (KERNEL_S_IFIFO, KERNEL_S_IFSOCK) with the guest's stat of it in
    // *status, or 0 for any other file (a host FIFO of the host's own among them).
    uint32_t (*marker)(void *fs, const GuestFdResource *file, KernelStat *status);
    // Makes `path` below `dir` (a new name: -LINUX_EEXIST when it is taken, and nothing replaced)
    // a regular file or a directory, as `mode`'s type says, with permissions `mode` and metadata
    // block `record`, in one step that no other process sees half done: the name appears with its
    // record. A regular file is opened with `kflags` (without KOPEN_CREAT and KOPEN_EXCL) into *out,
    // or closed when `out` is NULL. Where the host must build it under a name of its own first and
    // rename it into place (a directory on a POSIX host; any file without unnamed files), `stage`
    // says where: KERNEL_HOSTFS_STAGE_NONE, not at all (it answers KERNEL_HOSTFS_STAGES, and hostfs
    // flags the root first); _ROOT, in a directory of its mount's root (-LINUX_EXDEV when that is on
    // another of the host's file systems than `dir`); _DIRECTORY, in `dir` itself. Such names begin
    // with ".vu~" (core/fs/namecodec.h). -LINUX_EOPNOTSUPP where it cannot do it in one step (no
    // exclusive rename). Optional.
    int (*create)(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t kflags, const KernelOwner *record,
                  KernelOpened *out, int stage);
    // The host keeps no permission bits (Windows): a record holds them all (KERNEL_OWNER_FULL_MODE).
    unsigned full_mode : 1;
    // The host has FIFOs of its own (mknod), for a process without an instance.
    unsigned native_fifo : 1;
    // The host has socket nodes of its own (mknod S_IFSOCK), for a mount that cannot hold markers.
    unsigned native_socket : 1;
    // Optional: tells file system `fs` which hostfs is over it, for its directories' listings to ask
    // kernel_hostfs_markers_possible before they read records (core/fs/listing.h).
    void (*attach)(void *fs, struct KernelHostfs *hostfs);
} KernelHostfsLower;

typedef struct KernelHostfs {
    KernelFsOps ops; // what the mount uses: the lower's members, through hostfs
    const KernelHostfsLower *lower;
    void *fs; // the lower file system
    KernelFsNode root; // the lower's root, whose block says whether markers may be below it
    struct Instance *instance; // whose FIFOs a FIFO marker opens; NULL, or one not joined yet: none
    const KernelBlockHooks *block;
    // KERNEL_OWNER_DIR_MARKERS of the root: -1 not read yet, 0 clear (as of `markers_seen`), 1 set.
    // The root's KERNEL_OWNER_DIR_MARKERS and KERNEL_OWNER_DIR_NONLITERAL as last read (-1: not yet),
    // at the instance's generation `markers_seen` (KernelSharedFifos.host_markers).
    _Atomic int markers;
    _Atomic uint32_t markers_seen;
    // Whether the host refuses this user the root's block (KernelHostfsLower.may_record): -1 not
    // asked yet, 0, 1. Then every open in the mount looks for a marker.
    _Atomic int root_refuses;
} KernelHostfs;

// Puts hostfs over file system `fs` of `lower`, whose root is `root`. `instance` may be joined later;
// it is looked at when a FIFO opens.
void kernel_hostfs_init(KernelHostfs *hostfs, const KernelHostfsLower *lower, void *fs, KernelFsNode root,
                        struct Instance *instance, const KernelBlockHooks *block);
static inline const KernelFsOps *kernel_hostfs_ops(const KernelHostfs *hostfs) { return &hostfs->ops; }
// Whether a marker file may be below the mount's root (hostfs.h, "What it costs"): what an open
// and a listing look at before they look for one.
int kernel_hostfs_markers_possible(KernelHostfs *hostfs);
// Whether anything below the mount's root may be other than its name and type say (a marker file, a
// staging name of create's): what a listing looks at before it reads records (core/fs/listing.h).
int kernel_hostfs_nonliteral_possible(KernelHostfs *hostfs);
// The lower file system of a mount that is hostfs's over `lower`, or NULL for any other mount.
void *kernel_hostfs_lower_of(const KernelFsOps *ops, void *fs, const KernelHostfsLower *lower);
// Converts an already-opened lower regular file into a FIFO/socket if it is a hostfs marker.
int kernel_hostfs_open_marker(KernelHostfs *hostfs, uint64_t kflags, KernelOpened *opened);

#endif
