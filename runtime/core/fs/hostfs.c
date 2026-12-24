// A host directory as the guest sees it, on every host (hostfs.h).

#include "core/fs/hostfs.h"
#include "core/linux_errno.h"
#include "core/event/shared_pipe.h"
#include "core/instance/instance.h"
#include "core/task/cred.h"

#include <stdatomic.h>
#include <string.h>

static KernelHostfs *of(void *fs) { return fs; }
static const KernelFsOps *lower_ops(const KernelHostfs *hostfs) { return hostfs->lower->ops; }

// ---- Marker files ----------------------------------------------------------------------------

static int marker_type(uint32_t mode) {
    uint32_t type = mode & KERNEL_S_IFMT;
    return type == KERNEL_S_IFIFO || type == KERNEL_S_IFSOCK;
}

// The directory that holds the last component of `path`, as a path below `dir` ("" for `dir`).
static int parent_of(const char *path, char *out, size_t cap) {
    const char *slash = strrchr(path, '/');
    size_t length = slash ? (size_t)(slash - path) : 0;
    if (length >= cap) return -LINUX_ENAMETOOLONG;
    memcpy(out, path, length);
    out[length] = 0;
    return 0;
}

// A record of `path`'s, with `type` and `dir_flags` added to what it holds: its owner and mode stay
// what stat says (a file without a record is the standard user's).
static int add_to_record(KernelHostfs *hostfs, KernelFsNode dir, const char *path, uint32_t type,
                         uint32_t dir_flags) {
    const KernelHostfsLower *lower = hostfs->lower;
    KernelOwner record;
    int has = lower->read_record(hostfs->fs, dir, path, &record);
    if (has < 0) return has;
    if (has && (!type || record.type == type) && (record.dir_flags & dir_flags) == dir_flags) return 0;
    KernelStat status;
    int error = lower_ops(hostfs)->stat(hostfs->fs, dir, path, 1, &status);
    if (error) return error;
    KernelOwner current = has ? record : (KernelOwner){0};
    current.dir_flags |= dir_flags;
    if (type) current.type = type;
    kernel_owner_update(&current, status.uid, status.gid, status.mode & 07777, lower->full_mode, &record);
    return lower->write_record(hostfs->fs, dir, path, &record);
}

static _Atomic uint32_t *markers_generation(const KernelHostfs *hostfs) {
    return hostfs->instance && hostfs->instance->fifos ? &hostfs->instance->fifos->host_markers : NULL;
}

// The flags of the mount's root (KERNEL_OWNER_DIR_*), as of the instance's generation it last read
// them at: they only ever gain bits, and a process that sets one bumps the generation.
static int root_flags(KernelHostfs *hostfs) {
    int flags = atomic_load_explicit(&hostfs->markers, memory_order_acquire);
    const int all = KERNEL_OWNER_DIR_MARKERS | KERNEL_OWNER_DIR_NONLITERAL;
    if (flags >= 0 && (flags & all) == all) return flags;
    _Atomic uint32_t *generation = markers_generation(hostfs);
    uint32_t now = generation ? atomic_load_explicit(generation, memory_order_acquire) : 0;
    if (flags >= 0 && now == atomic_load_explicit(&hostfs->markers_seen, memory_order_relaxed)) return flags;
    KernelOwner root;
    int has = hostfs->lower->read_record ? hostfs->lower->read_record(hostfs->fs, hostfs->root, "", &root) : 0;
    flags = has > 0 ? (int)(root.dir_flags & (uint32_t)all) : 0;
    atomic_store_explicit(&hostfs->markers_seen, now, memory_order_relaxed);
    atomic_store_explicit(&hostfs->markers, flags, memory_order_release);
    return flags;
}

// Whether the host refuses this user the root's record (the host's own "/" for a user who does not
// own it, or a root on a read-only host mount, as systemd's ProtectSystem makes "/", with writable
// mounts below it): then no flag of the root can promise that nothing below it is a marker
// (hostfs.h, "What it costs"). Asked once, of the lower, without writing; a host that keeps no
// records at all is not refusing: it has no markers.
static int root_refuses(KernelHostfs *hostfs) {
    int known = atomic_load_explicit(&hostfs->root_refuses, memory_order_relaxed);
    if (known >= 0) return known;
    int error = hostfs->lower->may_record ? hostfs->lower->may_record(hostfs->fs, hostfs->root, "") : 0;
    known = error == -LINUX_EACCES || error == -LINUX_EPERM || error == -LINUX_EROFS;
    atomic_store_explicit(&hostfs->root_refuses, known, memory_order_relaxed);
    return known;
}

// Whether a marker may be below the mount's root (hostfs.h, "What it costs").
int kernel_hostfs_markers_possible(KernelHostfs *hostfs) {
    return (root_flags(hostfs) & KERNEL_OWNER_DIR_MARKERS) || root_refuses(hostfs);
}

int kernel_hostfs_nonliteral_possible(KernelHostfs *hostfs) { return root_flags(hostfs) != 0 || root_refuses(hostfs); }

// The mount's root gains `flag`, and the instance's other processes learn of it. 0, or why the root
// cannot take it.
static int root_gains(KernelHostfs *hostfs, uint32_t flag) {
    if ((uint32_t)root_flags(hostfs) & flag) return 0;
    int error = add_to_record(hostfs, hostfs->root, "", 0, flag);
    if (error) return error;
    atomic_fetch_or_explicit(&hostfs->markers, (int)flag, memory_order_release);
    _Atomic uint32_t *generation = markers_generation(hostfs);
    if (generation) atomic_fetch_add_explicit(generation, 1, memory_order_release);
    return 0;
}

// The mount's root says from now on that markers may be below it; one whose record the host refuses
// this user says nothing, and every open in the mount looks.
static int allow_markers(KernelHostfs *hostfs) {
    if (root_flags(hostfs) & KERNEL_OWNER_DIR_MARKERS) return 0;
    return root_refuses(hostfs) ? 0 : root_gains(hostfs, KERNEL_OWNER_DIR_MARKERS);
}

// ---- Files made with their owner ------------------------------------------------------------

// The record a file that `owner` makes with `mode` (type and permissions) needs, of marker type
// `type` (0 for none): 1 with *out, or 0 when it needs none (the standard user's file without
// special bits, which a file without a record is). As Linux gives an inode its owner when it makes
// it (KernelNewOwner), the record is there from the moment the file has its name.
static int new_record(const KernelHostfs *hostfs, const KernelNewOwner *owner, uint32_t mode, uint32_t type,
                      KernelOwner *out) {
    const KernelIdentity *standard = kernel_identity();
    uint32_t uid = owner ? owner->uid : standard->uid, gid = owner ? owner->gid : standard->gid;
    KernelOwner plain;
    int needed = kernel_owner_record(uid, gid, mode & 07777, 0, &plain) || type;
    if (!needed) return 0;
    KernelOwner what = {.type = type};
    kernel_owner_update(&what, uid, gid, mode & 07777, hostfs->lower->full_mode, out);
    return 1;
}

// The lower's create (KernelHostfsLower.create): where it must build the file under a name of its
// own first, the mount's root, or else the directory itself, says before that it may hold such names
// (KERNEL_OWNER_DIR_NONLITERAL), so that no listing shows them.
static int create_with_record(KernelHostfs *hostfs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t kflags,
                              const KernelOwner *record, KernelOpened *out) {
    const KernelHostfsLower *lower = hostfs->lower;
    if (!lower->create) return -LINUX_EOPNOTSUPP;
    int error = lower->create(hostfs->fs, dir, path, mode, kflags, record, out, KERNEL_HOSTFS_STAGE_NONE);
    if (error == KERNEL_HOSTFS_STAGES) {
        error = root_gains(hostfs, KERNEL_OWNER_DIR_NONLITERAL)
                    ? -LINUX_EXDEV
                    : lower->create(hostfs->fs, dir, path, mode, kflags, record, out, KERNEL_HOSTFS_STAGE_ROOT);
    }
    if (error != -LINUX_EXDEV) return error;
    // The root is another of the host's file systems than the directory, or cannot say it: the
    // directory itself.
    char parent[KERNEL_PATH_MAX];
    error = parent_of(path, parent, sizeof(parent));
    if (!error) error = add_to_record(hostfs, dir, parent, 0, KERNEL_OWNER_DIR_NONLITERAL);
    return error ? -LINUX_EOPNOTSUPP
                 : lower->create(hostfs->fs, dir, path, mode, kflags, record, out, KERNEL_HOSTFS_STAGE_DIRECTORY);
}

// A host directory that cannot make a file and its record in one step (no create, or a host file
// system that has neither unnamed files nor an exclusive rename): the file first, then its record,
// as every host did before.
static int record_after(KernelHostfs *hostfs, KernelFsNode dir, const char *path, const KernelOwner *record) {
    return hostfs->lower->write_record(hostfs->fs, dir, path, record);
}

// mknod of a FIFO or socket: an empty plain file whose record says what it is, in a directory that
// says it may hold one. A FIFO without an instance, and a FIFO or socket where the host keeps no
// records, or in a directory whose record the host refuses this user (/tmp, sticky, not this
// user's), is the host's own, where the host has them.
static int make_marker(KernelHostfs *hostfs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                       const KernelNewOwner *owner) {
    const KernelFsOps *ops = lower_ops(hostfs);
    int fifo = (mode & KERNEL_S_IFMT) == KERNEL_S_IFIFO;
    int native = ops->mknod && (fifo ? hostfs->lower->native_fifo : hostfs->lower->native_socket);
    if (!ops->open || !ops->stat || !hostfs->lower->read_record || !hostfs->lower->write_record)
        return native ? ops->mknod(hostfs->fs, dir, path, mode, device, owner) : -LINUX_EPERM;
    if (fifo && !markers_generation(hostfs))
        return native ? ops->mknod(hostfs->fs, dir, path, mode, device, owner) : -LINUX_EPERM;
    int error = allow_markers(hostfs);
    if (error && native) return ops->mknod(hostfs->fs, dir, path, mode, device, owner);
    if (error && fifo) return error;
    char parent[KERNEL_PATH_MAX];
    error = parent_of(path, parent, sizeof(parent));
    // The directory first: a reader that sees the entry sees the flag (hostfs.h).
    if (!error) error = add_to_record(hostfs, dir, parent, 0, KERNEL_OWNER_DIR_NONLITERAL);
    if (error && native && error != -LINUX_ENOENT && error != -LINUX_ENOTDIR)
        return ops->mknod(hostfs->fs, dir, path, mode, device, owner);
    if (error) return error;
    KernelOwner record;
    new_record(hostfs, owner, mode, mode & KERNEL_S_IFMT, &record);
    error = create_with_record(hostfs, dir, path, KERNEL_S_IFREG | (mode & 07777), 0, &record, NULL);
    if (error != -LINUX_EOPNOTSUPP) return error;
    KernelOpened made;
    error = ops->open(hostfs->fs, dir, path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL | KOPEN_NOFOLLOW | KOPEN_CLOEXEC,
                      mode & 07777, NULL, &made);
    if (error) return error;
    kernel_opened_release(&made);
    error = record_after(hostfs, dir, path, &record);
    // A host that keeps no record cannot have the marker: no plain file is left in its place.
    if (error && ops->unlink) ops->unlink(hostfs->fs, dir, path, 0);
    return error;
}

// What an open of a marker file is: the instance's FIFO, or ENXIO for a socket (Linux's open of
// one). `opened` is the lower's open of the plain file, given back here when it is a marker.
static int open_marker(KernelHostfs *hostfs, uint64_t kflags, KernelOpened *opened) {
    if (opened->existing || (kflags & (KOPEN_PATH | KOPEN_DIRECTORY)) || !hostfs->lower->marker ||
        !kernel_hostfs_markers_possible(hostfs))
        return 0;
    KernelStat status;
    uint32_t type = hostfs->lower->marker(hostfs->fs, &opened->resource, &status);
    if (!type) return 0;
    kernel_opened_release(opened);
    *opened = (KernelOpened){0};
    if (type == KERNEL_S_IFSOCK) return -LINUX_ENXIO;
    return kernel_host_fifo_open(hostfs->instance, &status, (unsigned)kflags, hostfs->block, &opened->resource);
}

int kernel_hostfs_open_marker(KernelHostfs *hostfs, uint64_t kflags, KernelOpened *opened) {
    return open_marker(hostfs, kflags, opened);
}

// ---- The table ---------------------------------------------------------------------------------

// An open that may make the file (KOPEN_CREAT) for an owner it needs a record for: made with it
// (create_with_record), or, when the name is taken and the open is not exclusive, the file there.
static int open_creating(KernelHostfs *hostfs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                         const KernelOwner *record, KernelOpened *out) {
    const KernelFsOps *ops = lower_ops(hostfs);
    uint64_t existing = kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL);
    // An existing file is opened as it is; the name may come and go meanwhile, so a few times.
    for (int tries = 0; tries < 8; ++tries) {
        int error = create_with_record(hostfs, dir, path, KERNEL_S_IFREG | (mode & 07777), kflags, record, out);
        if (error == -LINUX_EOPNOTSUPP) {
            // Made first, then given its record (record_after).
            error = ops->open(hostfs->fs, dir, path, kflags | KOPEN_EXCL, mode, NULL, out);
            if (!error) {
                int recorded = record_after(hostfs, dir, path, record);
                if (recorded) {
                    kernel_opened_release(out);
                    *out = (KernelOpened){0};
                    if (ops->unlink) ops->unlink(hostfs->fs, dir, path, 0);
                    return recorded;
                }
                return 0;
            }
        }
        if (error != -LINUX_EEXIST || (kflags & KOPEN_EXCL)) return error;
        error = ops->open(hostfs->fs, dir, path, existing, mode, NULL, out);
        if (error != -LINUX_ENOENT) return error ? error : open_marker(hostfs, existing, out);
    }
    return -LINUX_EEXIST;
}

// A file made with `mode` whose record would only hold its set-ID and sticky bits, on a host that
// keeps no record (EPERM, refactor/15-credentials.md section 4): made without them, as a file
// system that cannot store them (vfat) makes it. 1 when that is the case.
static int drops_special_bits(const KernelHostfs *hostfs, const KernelNewOwner *owner, uint32_t mode, int error) {
    KernelOwner plain;
    return error == -LINUX_EPERM && (mode & KERNEL_OWNER_SPECIAL_BITS) &&
           !new_record(hostfs, owner, mode & ~(uint32_t)KERNEL_OWNER_SPECIAL_BITS, 0, &plain);
}

static int hostfs_open(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                       const KernelNewOwner *owner, KernelOpened *out) {
    KernelHostfs *hostfs = of(fs);
    KernelOwner record;
    if ((kflags & KOPEN_CREAT) && hostfs->lower->write_record && new_record(hostfs, owner, mode, 0, &record)) {
        int error = open_creating(hostfs, dir, path, kflags, mode, &record, out);
        if (!drops_special_bits(hostfs, owner, mode, error)) return error;
        mode &= ~(uint32_t)KERNEL_OWNER_SPECIAL_BITS;
    }
    int error = lower_ops(hostfs)->open(hostfs->fs, dir, path, kflags, mode, owner, out);
    return error ? error : open_marker(hostfs, kflags, out);
}

static int hostfs_open_exclusive(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                                 const KernelNewOwner *owner, KernelOpened *out) {
    KernelHostfs *hostfs = of(fs);
    uint64_t flags = kflags | KOPEN_CREAT | KOPEN_EXCL;
    KernelOwner record;
    if (hostfs->lower->write_record && new_record(hostfs, owner, mode, 0, &record)) {
        int error = open_creating(hostfs, dir, path, flags, mode, &record, out);
        if (!drops_special_bits(hostfs, owner, mode, error)) return error;
        mode &= ~(uint32_t)KERNEL_OWNER_SPECIAL_BITS;
    }
    int error = lower_ops(hostfs)->open_exclusive(hostfs->fs, dir, path, flags, mode, owner, out);
    return error ? error : open_marker(hostfs, flags, out);
}

static int hostfs_mkdir(void *fs, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    KernelHostfs *hostfs = of(fs);
    const KernelFsOps *ops = lower_ops(hostfs);
    KernelOwner record;
    if (!hostfs->lower->write_record || !new_record(hostfs, owner, mode, 0, &record))
        return ops->mkdir(hostfs->fs, dir, path, mode, owner);
    int error = create_with_record(hostfs, dir, path, KERNEL_S_IFDIR | (mode & 07777), 0, &record, NULL);
    if (error == -LINUX_EOPNOTSUPP) {
        error = ops->mkdir(hostfs->fs, dir, path, mode, owner);
        if (!error && (error = record_after(hostfs, dir, path, &record)) && ops->unlink)
            ops->unlink(hostfs->fs, dir, path, 1);
    }
    if (!drops_special_bits(hostfs, owner, mode, error)) return error;
    return ops->mkdir(hostfs->fs, dir, path, mode & ~(uint32_t)KERNEL_OWNER_SPECIAL_BITS, owner);
}

static int hostfs_open_whole(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, KernelOpened *out,
                             KernelFsLink *link) {
    KernelHostfs *hostfs = of(fs);
    int error = lower_ops(hostfs)->open_whole(hostfs->fs, dir, path, kflags, out, link);
    return error ? error : open_marker(hostfs, kflags, out);
}

static int hostfs_mknod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                        const KernelNewOwner *owner) {
    KernelHostfs *hostfs = of(fs);
    if (marker_type(mode)) return make_marker(hostfs, dir, path, mode, device, owner);
    const KernelFsOps *ops = lower_ops(hostfs);
    return ops->mknod ? ops->mknod(hostfs->fs, dir, path, mode, device, owner) : -LINUX_EPERM;
}

// A marker moved or linked into another directory: that directory may hold one from now on.
static void mark_destination(KernelHostfs *hostfs, KernelFsNode to, const char *to_path) {
    KernelStat status;
    char parent[KERNEL_PATH_MAX];
    if (!lower_ops(hostfs)->stat(hostfs->fs, to, to_path, 1, &status) && marker_type(status.mode) &&
        !parent_of(to_path, parent, sizeof(parent)))
        (void)add_to_record(hostfs, to, parent, 0, KERNEL_OWNER_DIR_NONLITERAL);
}

static int hostfs_rename(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                         unsigned flags) {
    KernelHostfs *hostfs = of(fs);
    int error = lower_ops(hostfs)->rename(hostfs->fs, from, from_path, to, to_path, flags);
    if (!error && hostfs->lower->read_record && kernel_hostfs_markers_possible(hostfs)) mark_destination(hostfs, to, to_path);
    return error;
}

static int hostfs_link(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                       int follow) {
    KernelHostfs *hostfs = of(fs);
    int error = lower_ops(hostfs)->link(hostfs->fs, from, from_path, to, to_path, follow);
    if (!error && hostfs->lower->read_record && kernel_hostfs_markers_possible(hostfs)) mark_destination(hostfs, to, to_path);
    return error;
}

// The rest is the lower's.

static int hostfs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->stat(h->fs, dir, path, nofollow, out);
}
static int hostfs_stat_whole(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out,
                             KernelFsLink *link) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->stat_whole(h->fs, dir, path, nofollow, out, link);
}
static int hostfs_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->lookup(h->fs, dir, name, out, child);
}
static int64_t hostfs_list_small(void *fs, KernelFsNode dir, void *buffer, size_t capacity) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->list_small(h->fs, dir, buffer, capacity);
}

static int hostfs_lookup_identity(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->lookup_identity(h->fs, dir, name, out, child);
}
static int hostfs_cache_policy(void *fs) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->cache_policy(h->fs);
}
static int hostfs_revalidate(void *fs, KernelFsNode dir, const char *name, const KernelStat *cached) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->revalidate(h->fs, dir, name, cached);
}
static int hostfs_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->statfs(h->fs, dir, path, out);
}
static int64_t hostfs_readlink(void *fs, KernelFsNode dir, const char *path, char *out, size_t cap) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->readlink(h->fs, dir, path, out, cap);
}
static int hostfs_unlink(void *fs, KernelFsNode dir, const char *path, int remove_directory) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->unlink(h->fs, dir, path, remove_directory);
}
// A host's own symbolic link keeps no record: the standard user's (refactor/15-credentials.md).
static int hostfs_symlink(void *fs, const char *target, KernelFsNode dir, const char *path,
                          const KernelNewOwner *owner) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->symlink(h->fs, target, dir, path, owner);
}
static int hostfs_link_file(void *fs, const GuestFdResource *file, KernelFsNode dir, const char *path) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->link_file(h->fs, file, dir, path);
}
static int hostfs_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->chmod(h->fs, dir, path, mode, nofollow);
}
static int hostfs_chown(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                        int nofollow) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->chown(h->fs, dir, path, uid, gid, mode, nofollow);
}
static int hostfs_utimens(void *fs, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->utimens(h->fs, dir, path, times, nofollow);
}
static int hostfs_describe(void *fs, KernelFsNode node, char *out, size_t cap) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->describe(h->fs, node, out, cap);
}
static int hostfs_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->node_of(h->fs, file, out);
}
static void hostfs_node_release(void *fs, KernelFsNode node) {
    KernelHostfs *h = of(fs);
    lower_ops(h)->node_release(h->fs, node);
}
static int hostfs_owns(void *fs, const GuestFdResource *file) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->owns(h->fs, file);
}
static int hostfs_adopt(void *fs, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->adopt(h->fs, handle, kflags, out);
}
static int hostfs_adopt_description(void *fs, struct Instance *instance, KernelObjectId id, uint64_t identity,
                                    GuestFdResource *out) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->adopt_description(h->fs, instance, id, identity, out);
}
static int hostfs_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->describe_file(h->fs, file, out, cap);
}
static int hostfs_tmpfile(void *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                          KernelOpened *out) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->tmpfile(h->fs, dir, path, kflags, mode, out);
}
static int64_t hostfs_getxattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name, void *out,
                               size_t cap) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->getxattr(h->fs, dir, path, nofollow, name, out, cap);
}
static int hostfs_setxattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name,
                           const void *value, size_t size, int flags) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->setxattr(h->fs, dir, path, nofollow, name, value, size, flags);
}
static int64_t hostfs_listxattr(void *fs, KernelFsNode dir, const char *path, int nofollow, char *out, size_t cap) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->listxattr(h->fs, dir, path, nofollow, out, cap);
}
static int hostfs_removexattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->removexattr(h->fs, dir, path, nofollow, name);
}
static int hostfs_access(void *fs, KernelFsNode dir, const char *path, int nofollow, unsigned mode) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->access(h->fs, dir, path, nofollow, mode);
}
static int hostfs_decides_permissions(void *fs) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->decides_permissions(h->fs);
}
static int hostfs_snapshot(void *fs, KernelFsSnapshot *out) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->snapshot(h->fs, out);
}
static int hostfs_set_dir_attribute(void *fs, KernelFsNode dir, unsigned attribute, uint32_t value,
                                    const char *label) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->set_dir_attribute(h->fs, dir, attribute, value, label);
}
static int hostfs_set_file_flags(void *fs, KernelFsNode dir, const char *path, uint32_t value, int nofollow) {
    KernelHostfs *h = of(fs);
    return lower_ops(h)->set_file_flags(h->fs, dir, path, value, nofollow);
}

#define TAKE(member) .member = lower->ops->member ? hostfs_##member : NULL

void kernel_hostfs_init(KernelHostfs *hostfs, const KernelHostfsLower *lower, void *fs, KernelFsNode root,
                        struct Instance *instance, const KernelBlockHooks *block) {
    *hostfs = (KernelHostfs){
        .ops = {
            TAKE(open), TAKE(open_exclusive), TAKE(stat), TAKE(open_whole), TAKE(stat_whole), TAKE(lookup),
            TAKE(lookup_identity), TAKE(list_small), TAKE(cache_policy),
            TAKE(revalidate), TAKE(statfs), .statfs_needs_server = lower->ops->statfs_needs_server, TAKE(readlink), TAKE(mkdir), TAKE(unlink), TAKE(rename), TAKE(link),
            TAKE(symlink), TAKE(link_file), TAKE(chmod), TAKE(chown), TAKE(utimens), TAKE(set_dir_attribute), TAKE(set_file_flags), TAKE(describe), TAKE(node_of),
            TAKE(node_release), TAKE(owns), TAKE(adopt), TAKE(adopt_description), TAKE(describe_file),
            TAKE(tmpfile), TAKE(getxattr), TAKE(setxattr), TAKE(listxattr), TAKE(removexattr), TAKE(access),
            TAKE(decides_permissions), TAKE(snapshot),
            // FIFOs and sockets: markers wherever the lower can open and stat (make_marker).
            .mknod = lower->ops->mknod || (lower->ops->open && lower->ops->stat) ? hostfs_mknod : NULL,
            .concurrent = lower->ops->concurrent,
        },
        .lower = lower,
        .fs = fs,
        .root = root,
        .instance = instance,
        .block = block,
        .markers = -1,
        .root_refuses = -1,
    };
    if (lower->attach) lower->attach(fs, hostfs);
}

void *kernel_hostfs_lower_of(const KernelFsOps *ops, void *fs, const KernelHostfsLower *lower) {
    const KernelHostfs *hostfs = fs;
    return fs && ops == &hostfs->ops && hostfs->lower == lower ? hostfs->fs : NULL;
}
