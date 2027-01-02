// File system calls of a process on the mount table (sys_file.h).

#include "core/perf/perf_abi.h"
#include "core/fd/sys_file.h"
#include "core/task/policy.h"
#include "core/tty/pty.h"
#include "core/task/sys_process.h"
#include "core/abi_wire.h"
#include "core/linux_errno.h"
#include "core/fd/file_io.h"
#include "core/fd/fasync.h"
#include "core/fd/file_lock.h"
#include "core/instance/lease.h"
#include "core/instance/instance.h"
#include "core/audio/dsp.h"
#include "core/gpu/virtgpu.h"
#include "core/net/identity.h"
#include "core/event/pipe.h"
#include "core/event/shared_pipe.h"
#include "core/fs/kernfs.h"
#include "core/fs/sys_mount.h"
#include "core/fd/owner.h"
#include "core/task/sys_cred.h"
#include "core/event/kernel_lock.h"
#include "core/task/task.h"
#include "core/task/call_memory.h"
#include "core/task/clock.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    MODE_TYPE = 0170000,
    MODE_SOCKET = 0140000,
    MODE_LINK = 0120000,
    MODE_REGULAR = 0100000,
    MODE_BLOCK = 0060000,
    MODE_DIRECTORY = 0040000,
    MODE_CHARACTER = 0020000,
    MODE_FIFO = 0010000,
    MODE_SETGID = 02000,
    MODE_SETUGID = 06000,
};

static int is_directory(const KernelStat *status) { return (status->mode & MODE_TYPE) == MODE_DIRECTORY; }

// ---- Guest memory -------------------------------------------------------------------------------

static int put(const GuestMemory *memory, uint64_t address, const void *data, size_t size) {
    if (guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_WRITE) != size) return -LINUX_EFAULT;
    guest_memory_write(memory, address, data, size);
    return 0;
}

static int get(const GuestMemory *memory, uint64_t address, void *data, size_t size) {
    if (guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_READ) != size) return -LINUX_EFAULT;
    guest_memory_read(memory, address, data, size);
    return 0;
}

static int put_stat(const KernelFiles *files, const GuestMemory *memory, uint64_t address, const KernelStat *status) {
    KernelStat visible = *status;
    visible.uid = kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, status->uid);
    visible.gid = kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, status->gid);
    if (kernel_call_machine(kernel_current, files->machine) == GUEST_X86_64) {
        LinuxStatX86_64 value;
        abi_encode_stat_x86_64(&visible, &value);
        return put(memory, address, &value, sizeof(value));
    }
    LinuxStatAArch64 value;
    abi_encode_stat_aarch64(&visible, &value);
    return put(memory, address, &value, sizeof(value));
}

static int put_statfs(const GuestMemory *memory, uint64_t address, const KernelStatfs *status) {
    LinuxStatfs value;
    abi_encode_statfs(status, &value);
    return put(memory, address, &value, sizeof(value));
}

// ---- Paths --------------------------------------------------------------------------------------

static int resolve_at(KernelFiles *files, const GuestMemory *memory, uint64_t dirfd, uint64_t address,
                      unsigned flags, KernelPath *out) {
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, address, name, sizeof(name));
    return error ? error : kernel_path_resolve(files, (int)dirfd, name, flags, out);
}

// Where `path` falls in its mount's fallback (KernelMount.fallback): the path below the fallback's
// prefix. -LINUX_ENOENT when the fallback does not cover it or the mount hides it from the fallback
// (KernelFsOps.hides), KERNEL_RESTART_EXCLUSIVE when it does and the call may not use its file
// system (kernel_files_may_use).
static int fallback_path(const KernelPath *path, char *out, size_t cap) {
    char absolute[KERNEL_PATH_MAX];
    int error = kernel_path_guest_name(path, absolute, sizeof(absolute));
    if (error) return error;
    const char *below = kernel_path_below(absolute, path->mount->fallback->prefix);
    if (!below || (path->mount->ops->hides && path->mount->ops->hides(path->mount->fs, below))) return -LINUX_ENOENT;
    if (strlen(below) >= cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, below);
    return kernel_files_may_use(path->mount->fallback->ops);
}

static int read_only(const KernelPath *path) { return (path->mount->flags & KERNEL_MOUNT_READ_ONLY) != 0; }

// With `link`, a whole path (KernelPath.whole) whose last component is a link to follow answers
// KERNEL_FS_LINK with its target there; without, the walk by component follows it.
static int open_resolved_link(const KernelPath *path, uint64_t kflags, uint32_t mode, const KernelNewOwner *owner,
                              KernelOpened *out, KernelFsLink *link) {
    const KernelMount *mount = path->mount;
    *out = (KernelOpened){0};
    if (path->whole == KERNEL_PATH_OPEN_READ) {
        // O_NOFOLLOW applies only to the last component. The probe can
        // still expand links in the parent and restart in the guest.
        char *redirect = link ? link->target : NULL;
        int result = mount->open_tree(mount->fs, path->rest, kflags, out, redirect);
        if (result == KERNEL_FS_LINK && redirect) link->length = strlen(redirect);
        if (!result) kernel_path_stamp(path, &out->resource);
        return result;
    }
    int error;
    if (path->whole) {
        error = mount->ops->open_whole(mount->fs, path->node, path->rest, kflags, out, link);
    } else if (!mount->ops->open) {
        return -LINUX_ENOENT;
    } else {
        error = mount->ops->open(mount->fs, path->node, path->rest, kflags, mode, owner, out);
        // The open may have slept (a FIFO's), and the table moved meanwhile: a mount taken out
        // since has no lower layer to see to (Linux's open keeps the file of a lazy unmount).
        const KernelMount *lower = (mount = kernel_path_mount(path)) ? mount->fallback : NULL;
        if (error == -LINUX_ENOENT && lower && lower->ops->open && !(kflags & KOPEN_CREAT)) {
            char inside[KERNEL_PATH_MAX];
            int where = fallback_path(path, inside, sizeof(inside));
            if (!where) error = lower->ops->open(lower->fs, lower->root, inside, kflags, mode, owner, out);
            else if (where == KERNEL_RESTART_EXCLUSIVE) error = where;
        }
    }
    if (!error) kernel_path_stamp(path, &out->resource);
    return error;
}

// An open that makes nothing.
static int open_resolved(const KernelPath *path, uint64_t kflags, KernelOpened *out) {
    return open_resolved_link(path, kflags, 0, NULL, out, NULL);
}

static int stat_resource(const GuestFdResource *resource, KernelStat *out) {
    if (resource->ops && resource->ops->stat) return resource->ops->stat(resource->metadata, out);
    // An object without an inode of its own, as Linux reports anonymous inodes.
    *out = (KernelStat){.mode = 0600, .nlink = 1, .blksize = 4096};
    return 0;
}

// Where a stat's file is in the mount tree, for statx: its mount's id (KernelMount.mountinfo_id,
// as /proc/self/mountinfo numbers it; 0 where it is not known, as of a pipe, which no mount has)
// and whether the file is that mount's root (KernelPath.mount_root, GuestFdResource.mount_root).
typedef struct {
    uint32_t mount_id;
    int mount_root;
} StatPlace;

static StatPlace place_of_file(const GuestFdResource *file) {
    return (StatPlace){file->mount_id, file->mount_root != 0};
}

// The stat of what `path` names, and, with `place`, where it is when that is not the path's own
// place: a magic link's file is wherever it was opened.
static int stat_resolved_link(const KernelPath *path, int nofollow, KernelStat *out, KernelFsLink *link,
                              StatPlace *place) {
    const KernelMount *mount = path->mount;
    if (path->whole == KERNEL_PATH_OPEN_READ) return mount->stat_tree(mount->fs, path->rest, 0, out, NULL);
    if (path->whole) return mount->ops->stat_whole(mount->fs, path->node, path->rest, nofollow, out, link);
    if (!mount->ops->stat) return -LINUX_ENOENT;
    int result = mount->ops->stat(mount->fs, path->node, path->rest, nofollow, out);
    const KernelMount *lower = mount->fallback;
    if (result == -LINUX_ENOENT && lower && lower->ops->stat) {
        char inside[KERNEL_PATH_MAX];
        int where = fallback_path(path, inside, sizeof(inside));
        if (!where) result = lower->ops->stat(lower->fs, lower->root, inside, nofollow, out);
        else if (where == KERNEL_RESTART_EXCLUSIVE) result = where;
    }
    if (result == KERNEL_FS_STAT_OPENED) {
        // A magic link: what it names is the open file opening it yields.
        KernelOpened opened;
        result = open_resolved(path, KOPEN_PATH, &opened);
        if (!result) {
            result = stat_resource(kernel_opened_resource(&opened), out);
            if (place) *place = place_of_file(kernel_opened_resource(&opened));
            kernel_opened_release(&opened);
        }
    }
    return result;
}

static int stat_resolved(const KernelPath *path, int nofollow, KernelStat *out) {
    return stat_resolved_link(path, nofollow, out, NULL, NULL);
}

// After a call on a whole path (KERNEL_PATH_WHOLE) gave `error`: 0 when that is the call's answer;
// else what the caller resolves next, *name (KERNEL_PATH_MAX bytes) with *whole as it should be
// (KERNEL_FS_WALK, or a link's target after KERNEL_FS_LINK), and the path is released. `links`
// counts links in previous names. A fallback retries this name from its original count.
// A call that went as far as its wait (KERNEL_PARK, or EINTR from the wait) has answered too: by
// component it would make its side effects twice, a FIFO's open counted again by the other end.
static int resolve_again(KernelPath *path, int error, const KernelFsLink *link, char *name, unsigned *whole,
                         unsigned *links, unsigned walked) {
    if (!path->whole || !error || error == -LINUX_ENOENT || error == -LINUX_ENOTDIR || error == KERNEL_PARK ||
        error == -LINUX_EINTR)
        return 0;
    if (error == KERNEL_FS_LINK && walked < KERNEL_LINKS_MAX && !kernel_path_relink(path, link, name))
        *links = walked + 1;
    else
        *whole = 0;
    kernel_path_release(path);
    return 1;
}

// stat of a path argument, with AT_EMPTY_PATH and a trailing slash. `mount` is where the path
// led, NULL for an open file.
// Open file `fd` for a call that uses it (guest_fd_use): a reference it gives back with
// guest_file_release, -LINUX_EBADF, or KERNEL_RESTART_EXCLUSIVE.
static int use_file(KernelFiles *files, int fd, GuestFileDescription **out) {
    return guest_fd_use(files->table, fd, out);
}

// use_file for a call that may park on the file (kernel_call_file_use): its file `which`.
static int use_call_file(KernelFiles *files, int fd, unsigned which, GuestFileDescription **out) {
    return kernel_call_file_use(kernel_current, files->table, fd, which, out);
}

static int stat_file(KernelFiles *files, int fd, KernelStat *out, StatPlace *place) {
    GuestFileDescription *file;
    int error = use_file(files, fd, &file);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(file);
    error = stat_resource(resource, out);
    if (place && !error) *place = place_of_file(resource);
    guest_file_release(file);
    return error;
}

static int stat_name(KernelFiles *files, int dirfd, char name[KERNEL_PATH_MAX], uint64_t flags,
                     KernelStat *out, const KernelMount **mount, StatPlace *place, char *absolute,
                     size_t capacity) {
    if (mount) *mount = NULL;
    if (place) *place = (StatPlace){0};
    if (!*name && (flags & KERNEL_AT_EMPTY_PATH) && dirfd != KERNEL_AT_FDCWD)
        return stat_file(files, dirfd, out, place);
    KernelPath path;
    KernelFsLink link;
    unsigned walked;
    // A whole-path server can return stat directly but not the resolved guest name.
    unsigned whole = absolute ? 0 : KERNEL_PATH_WHOLE, links = 0;
    StatPlace opened_place = {0}; // a magic link's file's (stat_resolved_link)
    unsigned walk = (flags & KERNEL_AT_EMPTY_PATH ? KERNEL_PATH_EMPTY_OK : 0) |
                    (flags & KERNEL_AT_SYMLINK_NOFOLLOW ? 0 : KERNEL_PATH_FOLLOW);
    int error;
again:
    walked = links;
    error = kernel_path_resolve_whole(files, dirfd, name, walk | whole, &path, out, &walked);
    if (error) return error;
    if (!out->mode)
        error = stat_resolved_link(&path, (flags & KERNEL_AT_SYMLINK_NOFOLLOW) && !path.trailing_slash, out, &link,
                                   &opened_place);
    if (resolve_again(&path, error, &link, name, &whole, &links, walked)) goto again;
    if (!error && path.trailing_slash && !is_directory(out)) error = -LINUX_ENOTDIR;
    if (!error && absolute) error = kernel_path_guest_name(&path, absolute, capacity);
    if (mount) *mount = path.mount;
    if (place && !error)
        *place = path.magic ? opened_place : (StatPlace){path.mountinfo_id, path.mount_root && !*path.rest};
    kernel_path_release(&path);
    return error;
}

static int stat_at(KernelFiles *files, const GuestMemory *memory, uint64_t dirfd, uint64_t address, uint64_t flags,
                   KernelStat *out, const KernelMount **mount) {
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, address, name, sizeof(name));
    if (error) return error;
    return stat_name(files, (int)dirfd, name, flags, out, mount, NULL, NULL, 0);
}

int kernel_files_stat_named(KernelFiles *files, int dirfd, char name[KERNEL_PATH_MAX], unsigned flags,
                            KernelStat *out, const KernelMount **mount, char *absolute, size_t capacity) {
    return stat_name(files, dirfd, name, flags, out, mount, NULL, absolute, capacity);
}

int kernel_files_stat_at(KernelFiles *files, const GuestMemory *memory, int dirfd, uint64_t address,
                         unsigned flags, KernelStat *out, const KernelMount **mount) {
    return stat_at(files, memory, (uint64_t)(int64_t)dirfd, address, flags, out, mount);
}

// ---- Permissions (refactor/15-credentials.md, section 6) ----------------------------------------
//
// core/ decides who may do what to a file, from the stat its file system gives (owner, group and
// mode) and the calling thread's credentials, for every file system but one that decides itself
// (KernelFsOps.decides_permissions). A thread whose capabilities grant every read, write and
// search skips the stats a check would need.

static const KernelCredentials *caller(void) { return kernel_cred_current(); }

// file_remove_privs and do_truncate's ATTR_KILL_SUID and ATTR_KILL_PRIV: what a write, or a change
// of a regular file's size, through the open file `resource` takes from it, for a file system that
// does not do it itself in the change (KernelFileOps.removes_privs: tmpfs does, under the lock its
// chmod takes): a host's file, whose mode the host orders and core/ cannot change in the same step,
// and whose owner record keeps set-ID bits the host does not drop. kernel_mode_without_privs
// takes the set-user-ID bit, and the set-group-ID bit with group execute, from a writer without
// CAP_FSETID; security_inode_killpriv takes the file's capabilities (security.capability) from any
// writer, root too, as Linux's commoncap does. The file system's own primitives change the file:
// the writer needs no permission beyond its write. Linux drops them in the change itself, which no
// owner check stands in front of: a file system that refuses this chmod leaves them, and its errors
// are not the write's (one without attributes has no capabilities to remove).
static void remove_privs(const GuestFdResource *resource) {
    const KernelFileOps *ops = resource->ops;
    // Only a description that may write: another's write or truncation fails, changing nothing.
    int flags = guest_resource_open_flags(resource);
    if (!ops || ops->removes_privs || flags < 0 || (flags & KOPEN_PATH) || (flags & KOPEN_ACCMODE) == KOPEN_RDONLY)
        return;
    KernelStat status;
    if (!ops->stat || ops->stat(resource->metadata, &status) || (status.mode & MODE_TYPE) != MODE_REGULAR) return;
    uint32_t mode = kernel_mode_without_privs(status.mode);
    int changed = 0;
    KernelChange change;
    kernel_files_file_changing(&status, &change);
    if (ops->chmod && mode != (status.mode & 07777) && !kernel_cred_capable(caller(), KERNEL_CAP_FSETID))
        changed = !ops->chmod(resource->metadata, mode);
    if (ops->xattr && ops->xattr(resource->metadata, KXATTR_GET, KERNEL_FCAPS_XATTR, NULL, 0, 0) >= 0)
        changed |= !ops->xattr(resource->metadata, KXATTR_REMOVE, KERNEL_FCAPS_XATTR, NULL, 0, 0);
    if (changed) kernel_files_file_changed(&status);
    kernel_change_end(&change);
}

static int any_bytes(const GuestIOVec *vectors, size_t count) {
    for (size_t index = 0; index < count; ++index)
        if (vectors[index].length) return 1;
    return 0;
}

// The same, once per open file description: its first write. A set-ID bit or a capability that
// another description gives the file afterwards stays through this one's later writes (Linux's
// S_NOSEC is the inode's; refactor/90-known-defects.md).
static void remove_privs_once(GuestFileDescription *file) {
    if (!guest_file_privileges_removed(file)) remove_privs(guest_file_resource(file));
}

int kernel_files_pipe(Instance *instance, GuestFdTable *files, const GuestMemory *memory,
                      uint64_t output, uint64_t flags) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    int fds[2];
    if (guest_memory_prefix(memory, (GuestAddress){output}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
        return -LINUX_EFAULT;
    const KernelCredentials *cred = caller();
    int error = kernel_shared_pipe_create(instance, files, flags, cred->fsuid, cred->fsgid, fds);
    if (error) return error;
    guest_memory_write(memory, output, fds, sizeof(fds));
    return 0;
}

static int decides_itself(const KernelPath *path) {
    const KernelMount *mount = path->mount;
    return mount->ops->decides_permissions && mount->ops->decides_permissions(mount->fs);
}

// No check is needed: the mount decides itself, or the caller's capabilities override every
// mode (and, with `owner_too`, ownership, as the sticky bit and utimes ask).
static int unchecked(const KernelPath *path, int owner_too) {
    const KernelCredentials *cred = caller();
    return decides_itself(path) ||
           (kernel_cred_overrides(cred) && (!owner_too || kernel_cred_capable(cred, KERNEL_CAP_FOWNER)));
}

enum { NO_PARENT = 1 };

// The stat of the directory that holds the last component of `path`: 0, an error, or NO_PARENT
// for a path that names its start directory itself (a mount's root), whose parent core/ does not
// know here.
// The directory that holds `path`'s last component, relative to path->node, into `out`
// (KERNEL_PATH_MAX): "" when it is path->node itself.
static void parent_rest(const KernelPath *path, char *out) {
    strcpy(out, path->rest);
    char *slash = strrchr(out, '/');
    if (slash) *slash = 0;
    else out[0] = 0;
}

static int stat_parent(const KernelPath *path, KernelStat *out) {
    if (!*path->rest) return NO_PARENT;
    if (path->has_status && !strchr(path->rest, '/')) {
        // The walk saw it, as the directory entry cache knows it.
        *out = path->status;
        return 0;
    }
    KernelPath *parent = malloc(sizeof(*parent));
    if (!parent) return -LINUX_ENOMEM;
    *parent = *path;
    parent->node_owned = 0;
    parent->trailing_slash = 0;
    parent_rest(path, parent->buffer);
    parent->rest = parent->buffer;
    int error = stat_resolved(parent, 0, out);
    free(parent);
    return error;
}

// Whether a file the caller makes is the standard user's anyway, whatever its directory: the
// common case of the instance's own user making files (kernel_cred_new_owner).
// Permission `access` (KERNEL_MAY_*) in the directory `dir` that holds `path`'s last component,
// its access ACL included (kernel_fs_permission).
static int dir_permission(const KernelPath *path, const KernelStat *dir, unsigned access) {
    if (!(dir->file_flags & KERNEL_FILE_ACL))
        return kernel_cred_permission(caller(), dir->mode, dir->uid, dir->gid, access);
    char rest[KERNEL_PATH_MAX];
    parent_rest(path, rest);
    return kernel_fs_permission(caller(), path->mount->ops, path->mount->fs, path->node, rest, 0, dir, access);
}

static int plain_owner(const KernelCredentials *cred) {
    const KernelIdentity *standard = kernel_identity();
    return cred->fsuid == standard->uid && cred->fsgid == standard->gid;
}

// Making the entry `path` names: write and search in its directory. *dir is that directory's
// stat, and *have_dir whether there is one, for the new file's owner (new_owner).
static int check_create(const KernelPath *path, KernelStat *dir, int *have_dir) {
    *have_dir = 0;
    const KernelCredentials *cred = caller();
    // Even a caller that may write anywhere needs the directory: a set-group-ID one gives the new
    // file its group (kernel_cred_new_owner), whoever makes it.
    if (decides_itself(path)) return 0;
    int error = stat_parent(path, dir);
    if (error == NO_PARENT || error == -LINUX_ENOENT) return 0; // the call itself fails as it should
    if (error) return error;
    *have_dir = 1;
    if (kernel_cred_overrides(cred)) return 0;
    error = dir_permission(path, dir, KERNEL_MAY_WRITE | KERNEL_MAY_EXECUTE);
    // An entry that is there already is the call's to report (EEXIST for mkdir, as Linux finds it
    // before it checks the directory: `mkdir -p /tmp/x` by a user who cannot write /).
    KernelStat existing;
    if (error && !stat_resolved(path, 1, &existing)) return 0;
    return error;
}

// Who a file the caller makes belongs to (KernelNewOwner): its file-system ids, or its directory's
// group (kernel_cred_new_owner), which may also set or clear the set-group-ID bit of *mode (a type
// and permission bits). The file system makes the file with it, as Linux's inode_init_owner.
static void new_owner(const KernelStat *dir, int have_dir, uint32_t *mode, KernelNewOwner *out) {
    out->umask = 0;
    kernel_cred_new_owner(caller(), have_dir ? dir : NULL, mode, &out->uid, &out->gid);
}

// The permission bits a call that makes a file gives the file system (vfs_prepare_mode): `mode`
// without the caller's `umask`, but where the file system keeps ACLs, which takes it off itself
// unless the directory's default ACL decides (KernelFsOps.posix_acl); `owner` then carries it.
static uint32_t prepare_mode(const KernelPath *path, uint32_t mode, uint32_t umask, KernelNewOwner *owner) {
    if (!path->mount->ops->posix_acl) return mode & ~(umask & 0777);
    owner->umask = umask & 0777;
    return mode;
}

// stamp_owner of a file made with no name (open(O_TMPFILE)) with `made` (07777), through the open
// file itself: its owner, and the set-ID and sticky bits a file system may not have taken from
// the mode (a host directory keeps them in the record, refactor/15-credentials.md section 4).
static void stamp_file_owner(const KernelPath *dir_path, const GuestFdResource *file, const KernelStat *dir,
                             int have_dir, uint32_t made) {
    if (decides_itself(dir_path) || !file->ops || !file->ops->chown || !file->ops->stat) return;
    const KernelCredentials *cred = caller();
    if (plain_owner(cred) && !(have_dir && (dir->mode & MODE_SETGID)) && !(made & 07000)) return;
    KernelStat status;
    if (file->ops->stat(file->metadata, &status)) return;
    uint32_t mode = (status.mode & ~07000u) | (made & 07000), uid, gid;
    kernel_cred_new_owner(cred, have_dir ? dir : NULL, &mode, &uid, &gid);
    if (uid != status.uid || gid != status.gid || mode != status.mode)
        (void)file->ops->chown(file->metadata, uid, gid, mode & 07777);
}

// Removing the entry `path` names (unlink, rmdir, rename's source or the entry it replaces): write
// and search in its directory, and the sticky bit's rule. A missing entry is the call's to report.
static int check_delete(const KernelPath *path) {
    if (unchecked(path, 1)) return 0;
    KernelStat dir, victim;
    int error = stat_parent(path, &dir);
    if (error == NO_PARENT) return 0;
    if (error) return error == -LINUX_ENOENT ? 0 : error;
    error = dir_permission(path, &dir, KERNEL_MAY_WRITE | KERNEL_MAY_EXECUTE);
    if (error || stat_resolved(path, 1, &victim)) return error;
    return kernel_cred_sticky(caller(), &dir, &victim);
}

// A NULL entry checks whether the operation can be restricted by the current policy.
static int policy_named_path(KernelPolicyFileOp op, const KernelPath *entry, uint32_t mode, const char *attribute) {
    if (!kernel_policy_current()) return 0;
    char path[KERNEL_PATH_MAX];
    if (entry) {
        int error = kernel_path_guest_name(entry, path, sizeof(path));
        if (error) return error;
    }
    const KernelPolicyFile file = {
        .path = entry ? path : NULL,
        .mount_path = entry ? kernel_mount_relative_path(entry->mount, path) : NULL,
        .xattr = attribute,
        .mode = mode,
    };
    return kernel_policy_file(op, &file);
}

static int policy_path(KernelPolicyFileOp op, const KernelPath *entry, uint32_t mode) {
    return policy_named_path(op, entry, mode, NULL);
}

static int policy_creation(const KernelPath *path, uint32_t mode) {
    int access = policy_path(KERNEL_POLICY_CREATE, NULL, 0);
    return access <= 0 ? access : policy_path(KERNEL_POLICY_CREATE, path, mode);
}

static int policy_setugid(void) { return kernel_policy_operation(KERNEL_POLICY_SETUGID); }

static uint32_t policy_creation_mode(uint32_t mode) {
    return (mode & MODE_SETUGID) && policy_setugid() ? mode & ~(uint32_t)MODE_SETUGID : mode;
}

static int policy_check_create(const KernelPath *path, uint32_t mode) {
    int access = policy_creation(path, mode);
    if (access <= 0) return access;
    KernelStat status;
    return !stat_resolved(path, 1, &status) ? -LINUX_EEXIST : -LINUX_EPERM;
}

static int policy_check_unlink(const KernelPath *path, int remove_directory) {
    int access = policy_path(KERNEL_POLICY_UNLINK, NULL, 0);
    if (access > 0) access = policy_path(KERNEL_POLICY_UNLINK, path, remove_directory ? MODE_DIRECTORY : 0);
    if (access <= 0) return access;
    KernelStat status;
    int error = stat_resolved(path, 1, &status);
    return error ? error : -LINUX_EPERM;
}

// What opening with `kflags` asks of an existing file (KERNEL_MAY_*).
static unsigned open_access(uint64_t kflags) {
    if (kflags & KOPEN_PATH) return 0;
    unsigned access;
    switch (kflags & KOPEN_ACCMODE) {
    case KOPEN_RDONLY: access = KERNEL_MAY_READ; break;
    case KOPEN_WRONLY: access = KERNEL_MAY_WRITE; break;
    default: access = KERNEL_MAY_READ | KERNEL_MAY_WRITE; break;
    }
    if (kflags & KOPEN_TRUNC) access |= KERNEL_MAY_WRITE;
    return access;
}

static int policy_denied_open(const KernelPath *path, uint64_t kflags) {
    KernelStat status;
    int error = stat_resolved(path, 1, &status);
    if (error) return error;
    if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return -LINUX_EEXIST;
    if (is_directory(&status) && (open_access(kflags) & KERNEL_MAY_WRITE)) return -LINUX_EISDIR;
    if ((status.mode & MODE_TYPE) == MODE_LINK && (kflags & KOPEN_NOFOLLOW)) return -LINUX_ELOOP;
    return -LINUX_EPERM;
}

// Access to file data is authorized when the descriptor is opened. Later I/O uses its rights.
static int policy_open_data(const KernelPath *path, uint64_t *kflags, int *create_only,
                             KernelPolicyFileOp op, unsigned mode) {
    if (!(open_access(*kflags) & mode)) return 0;
    int access = policy_path(op, NULL, 0);
    if (access <= 0) return access;
    KernelStat status;
    int stat_error = stat_resolved(path, 1, &status);
    access = policy_path(op, path, stat_error ? 0 : status.mode);
    if (access < 0) return access;
    if (access) {
        int error = policy_denied_open(path, *kflags);
        if (error != -LINUX_ENOENT || !(*kflags & KOPEN_CREAT)) return error;
    }
    // Resolution has already followed any permitted final symlink. Do not follow a replacement
    // between checking the resolved name and the filesystem's open.
    *kflags |= KOPEN_NOFOLLOW;
    *create_only |= access != 0;
    return 0;
}

static int open_new_file(const KernelPath *path, uint64_t kflags, uint32_t mode, const KernelNewOwner *owner,
                         KernelOpened *opened) {
    const KernelMount *mount = path->mount;
    if (!mount->ops->open_exclusive) return -LINUX_EPERM;
    int error = mount->ops->open_exclusive(mount->fs, path->node, path->rest, kflags | KOPEN_EXCL, mode, owner, opened);
    return error == -LINUX_EEXIST && !(kflags & KOPEN_EXCL) ? policy_denied_open(path, kflags) : error;
}

// open: the access the flags ask of the file `path` names, or, when it does not exist and
// O_CREAT makes it, creating it (*creating, with its directory for stamp_owner).
static int check_open(const KernelPath *path, uint64_t kflags, int nofollow, int search, int *creating, KernelStat *dir,
                      int *have_dir) {
    *creating = *have_dir = 0;
    // A whole path is resolved for a caller that needs no check (core/fd/files.c, "Whole paths").
    if (path->whole || decides_itself(path)) return 0;
    unsigned access = search ? KERNEL_MAY_EXECUTE : open_access(kflags);
    // A device node on a nodev mount opens no device, whoever asks (may_open; O_PATH asks nothing).
    int nodev = (path->mount->flags & KERNEL_MOUNT_NODEV) && access && !search;
    if (!nodev && !(kflags & KOPEN_CREAT) && unchecked(path, 0)) return 0;
    KernelStat status;
    int error = stat_resolved(path, nofollow, &status);
    if (error == -LINUX_ENOENT && (kflags & KOPEN_CREAT)) {
        *creating = 1;
        return check_create(path, dir, have_dir);
    }
    if (error == KERNEL_RESTART_EXCLUSIVE) return error;
    if (error) return 0; // the open reports it
    if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) return 0; // EEXIST
    if (!access) return 0;
    uint32_t type = status.mode & MODE_TYPE;
    if (type == MODE_DIRECTORY && (access & KERNEL_MAY_WRITE)) return 0; // EISDIR, the open's
    if (type == MODE_LINK) return 0; // O_NOFOLLOW: ELOOP, the open's
    if (nodev && (type == MODE_CHARACTER || type == MODE_BLOCK)) return -LINUX_EACCES;
    if (!(kflags & KOPEN_CREAT) && unchecked(path, 0)) return 0;
    if (path->mount->ops->access) {
        // The file system decides, as Linux's inode permission does in generic_permission's place.
        int decided = path->mount->ops->access(path->mount->fs, path->node, path->rest, nofollow, access);
        if (decided != KERNEL_FS_ACCESS_BY_MODE) return decided;
    }
    if (kernel_cred_overrides(caller())) return 0;
    return kernel_fs_permission(caller(), path->mount->ops, path->mount->fs, path->node, path->rest, nofollow, &status,
                                access);
}

// ---- Calls by path ------------------------------------------------------------------------------

// open(O_TMPFILE): an unnamed file in the directory the path names (KernelFsOps.tmpfile).
static int64_t open_tmpfile(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    uint64_t kflags = args[2];
    // As Linux: O_DIRECTORY is part of it, O_CREAT may not be, and the file is opened to write.
    if ((kflags & (KOPEN_TMPFILE | KOPEN_CREAT)) != KOPEN_TMPFILE || (kflags & KOPEN_ACCMODE) == KOPEN_RDONLY)
        return -LINUX_EINVAL;
    // The flags, the name, then the descriptor, as Linux's do_sys_openat2: EMFILE before the path.
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[1], name, sizeof(name));
    if (!error) error = guest_fd_can_add(files->table);
    KernelPath path;
    if (!error) error = kernel_path_resolve(files, (int)args[0], name, KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    const KernelMount *mount = path.mount;
    KernelOpened opened;
    // A directory (O_TMPFILE has O_DIRECTORY), and making a file in it: write and search there.
    KernelStat dir;
    int status = stat_resolved(&path, 0, &dir), have_dir = !status;
    if (status == KERNEL_RESTART_EXCLUSIVE) error = status;
    else if (have_dir && !is_directory(&dir)) error = -LINUX_ENOTDIR;
    else if (have_dir && !unchecked(&path, 0))
        error = kernel_cred_permission(caller(), dir.mode, dir.uid, dir.gid, KERNEL_MAY_WRITE | KERNEL_MAY_EXECUTE);
    if (!error) {
        int access = policy_creation(&path, MODE_REGULAR);
        error = access > 0 ? -LINUX_EPERM : access;
    }
    if (error) {
        kernel_path_release(&path);
        return error;
    }
    uint32_t made = policy_creation_mode((uint32_t)args[3] & 07777 & ~kernel_files_umask(files));
    error = read_only(&path)        ? -LINUX_EROFS
            : !mount->ops->tmpfile ? -LINUX_EOPNOTSUPP
                                   : mount->ops->tmpfile(mount->fs, path.node, path.rest, kflags & ~(uint64_t)KOPEN_TMPFILE,
                                                         made, &opened);
    if (!error) {
        stamp_file_owner(&path, kernel_opened_resource(&opened), &dir, have_dir, made);
        kernel_path_stamp(&path, &opened.resource);
    }
    kernel_path_release(&path);
    return error ? error : kernel_files_install(files->table, &opened, kflags);
}

// Whether what a magic link opened is a file of the mount that holds the link: RESOLVE_NO_XDEV's
// question, which Linux's nd_jump_link asks of the link's target. The mount's file system opened
// it through this mount and not another bind of it (GuestFdResource.mount_id: a pipe or a socket
// is no mount's).
static int opened_on(const KernelPath *path, const KernelOpened *opened) {
    return kernel_opened_resource(opened)->mount_id == path->mountinfo_id;
}

int64_t kernel_files_openat_guarded(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                                    unsigned path_flags, uint64_t guard, unsigned guard_flags) {
    int search = (path_flags & KERNEL_OPEN_SEARCH) != 0;
    path_flags &= ~KERNEL_OPEN_SEARCH;
    uint64_t kflags = args[2];
    if (guard && (kflags & KOPEN_TMPFILE_BIT))
        return -LINUX_EOPNOTSUPP;
    if (kflags & KOPEN_TMPFILE_BIT)
        return path_flags ? -LINUX_EOPNOTSUPP : open_tmpfile(files, memory, args);
    if (kflags & KOPEN_PATH) kflags &= KOPEN_PATH | KOPEN_DIRECTORY | KOPEN_NOFOLLOW | KOPEN_CLOEXEC;
    uint32_t mode = kflags & KOPEN_CREAT ? policy_creation_mode((uint32_t)args[3] & 07777) : 0;
    // O_CREAT with O_EXCL makes the name, so a link there is not followed, as O_NOFOLLOW.
    int exclusive = (kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL);
    unsigned follow = (kflags & KOPEN_NOFOLLOW) || exclusive ? 0 : KERNEL_PATH_FOLLOW;
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[1], name, sizeof(name));
    if (error) return error;
    // The descriptor before the path, as Linux's do_sys_openat2: at RLIMIT_NOFILE, EMFILE, and no
    // file made.
    if ((error = guest_fd_can_add(files->table))) return error;
    // An open that makes nothing may leave a deep path to its file system (KERNEL_PATH_WHOLE).
    unsigned whole = (kflags & KOPEN_CREAT) || path_flags ? 0 : KERNEL_PATH_WHOLE, links = 0;
    if (whole && !(kflags & (KOPEN_TRUNC | KOPEN_PATH)))
        whole |= KERNEL_PATH_OPEN_READ;
    KernelPath path;
    KernelFsLink link;
    unsigned walked;
again:
    walked = links;
    error = kernel_path_resolve_whole(files, (int)args[0], name, follow | path_flags | whole, &path, NULL, &walked);
    if (error) return error;
    if (path.trailing_slash) {
        if (kflags & KOPEN_CREAT) error = -LINUX_EISDIR;
        kflags |= KOPEN_DIRECTORY;
    }
    int create_denied = 0;
    if (!error && (kflags & KOPEN_CREAT)) {
        int access = policy_creation(&path, MODE_REGULAR);
        if (access < 0) error = access;
        else if (access > 0 && exclusive) {
            KernelStat status;
            error = !stat_resolved(&path, 1, &status) ? -LINUX_EEXIST : -LINUX_EPERM;
        } else if (access > 0) {
            // Opening an existing file is still permitted. The actual open must not create
            // the path if another process removes it before the filesystem receives the call.
            kflags &= ~(uint64_t)KOPEN_CREAT;
            create_denied = 1;
        }
    }
    KernelOpened opened = {0};
    uint64_t open_flags = kflags;
    int create_only = 0;
    int creating = 0, have_dir = 0;
    KernelStat dir;
    if (!error)
        error = policy_open_data(&path, &open_flags, &create_only, KERNEL_POLICY_READ_DATA, KERNEL_MAY_READ);
    if (!error)
        error = policy_open_data(&path, &open_flags, &create_only, KERNEL_POLICY_WRITE_DATA, KERNEL_MAY_WRITE);
    if (!error && create_only) error = check_create(&path, &dir, &have_dir);
    else if (!error)
        error = check_open(&path, open_flags, !follow || (open_flags & KOPEN_NOFOLLOW), search, &creating, &dir,
                           &have_dir);
    if (!error && read_only(&path)) {
        // A directory is refused for writing, truncating or creating as it is anywhere (EISDIR, Linux's
        // do_open and may_open), before the mount's being read-only is asked (EROFS, for the rest).
        KernelStat status;
        int writes = (open_access(kflags) & KERNEL_MAY_WRITE) || (kflags & KOPEN_CREAT) || create_only;
        if (writes && !(kflags & KOPEN_PATH) && !exclusive &&
            !stat_resolved(&path, !follow || (kflags & KOPEN_NOFOLLOW), &status) && is_directory(&status))
            error = -LINUX_EISDIR;
        else if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY || (kflags & KOPEN_TRUNC) || create_only) error = -LINUX_EROFS;
        else if (kflags & KOPEN_CREAT) {
            // Only an existing file opens; creating one would need write access.
            error = open_resolved(&path, open_flags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL), &opened);
            if (error == -LINUX_ENOENT) error = -LINUX_EROFS;
            else if (!error && (kflags & KOPEN_EXCL)) {
                kernel_opened_release(&opened);
                error = -LINUX_EEXIST;
            }
            kernel_path_release(&path);
            return error ? error : kernel_files_install(files->table, &opened, kflags);
        }
    }
    // Whoever an O_CREAT makes the file for, from the moment it has its name (KernelNewOwner).
    KernelNewOwner owner;
    uint32_t made = KERNEL_S_IFREG | mode;
    if (open_flags & KOPEN_CREAT) {
        new_owner(&dir, have_dir, &made, &owner);
        made = KERNEL_S_IFREG | prepare_mode(&path, made & 07777, kernel_files_umask(files), &owner);
    }
    // From before the file may be made until it is reported.
    KernelChange change = {0};
    int creates = !error && (create_only || (open_flags & KOPEN_CREAT));
    if (creates) kernel_path_changing(&path, &change);
    if (!error && create_only) {
        error = open_new_file(&path, open_flags, made & 07777, &owner, &opened);
    } else if (!error) {
        error = open_resolved_link(&path, open_flags, made & 07777, open_flags & KOPEN_CREAT ? &owner : NULL,
                                   &opened, &link);
    }
    if (creates) kernel_path_change_end(&path, &change);
    if (!create_only) {
        // open_tree reports an inconclusive probe as KERNEL_FS_WALK.
        // A denied final open must not resolve and open a second time.
        if (path.whole == KERNEL_PATH_OPEN_READ && error == -LINUX_EACCES) {
            kernel_path_release(&path);
            return error;
        }
    }
    if (resolve_again(&path, error, &link, name, &whole, &links, walked)) goto again;
    if (!error && (path_flags & KERNEL_PATH_NO_XDEV) && path.magic && !opened_on(&path, &opened)) {
        kernel_opened_release(&opened);
        error = -LINUX_EXDEV;
    }
    if (create_denied && error == -LINUX_ENOENT) error = -LINUX_EPERM;
    kernel_path_release(&path);
    if (error) return error;
    // An open that conflicts with a lease breaks it, and waits as Linux's do_dentry_open does.
    if ((error = kernel_lease_break(kernel_current, kernel_opened_resource(&opened), kflags))) {
        kernel_opened_release(&opened);
        return error;
    }
    // An existing file that O_TRUNC cut (handle_truncate, not for a file the open made) loses its
    // set-ID bits and capabilities.
    if ((kflags & KOPEN_TRUNC) && !creating)
        remove_privs(kernel_opened_resource(&opened));
    // A session leader without a controlling terminal takes the terminal it opens. What opened
    // with O_DIRECTORY is a directory: no need to ask (a host fstat per opendir).
    if (!opened.existing && !(kflags & (KOPEN_NOCTTY | KOPEN_PATH | KOPEN_DIRECTORY)))
        kernel_terminal_opened(kernel_current, &opened.resource);
    if (!guard) return kernel_files_install(files->table, &opened, kflags);
    if (opened.existing) {
        kernel_opened_release(&opened);
        return -LINUX_EPERM;
    }
    return guest_fd_add_guarded(files->table, opened.resource, guard, guard_flags);
}

int64_t kernel_files_openat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                            unsigned path_flags) {
    return kernel_files_openat_guarded(files, memory, args, path_flags, 0, 0);
}

static int64_t sys_openat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    return kernel_files_openat(files, memory, args, 0);
}

// openat2(dirfd, path, how, size): openat with struct open_how, whose flags it checks where openat
// ignores what it does not know (Linux's build_open_flags), and RESOLVE_* rules for the walk.
typedef struct {
    uint64_t flags, mode, resolve;
} LinuxOpenHow;

enum {
    LINUX_RESOLVE_NO_XDEV = 0x01,
    LINUX_RESOLVE_NO_MAGICLINKS = 0x02,
    LINUX_RESOLVE_NO_SYMLINKS = 0x04,
    LINUX_RESOLVE_BENEATH = 0x08,
    LINUX_RESOLVE_IN_ROOT = 0x10,
    LINUX_RESOLVE_CACHED = 0x20,
    LINUX_OPEN_HOW_SIZE_VER0 = 24,
};

static const uint64_t KOPEN_VALID = KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_EXCL | KOPEN_NOCTTY | KOPEN_TRUNC |
                                    KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_DSYNC | KOPEN_FASYNC | KOPEN_DIRECTORY |
                                    KOPEN_NOFOLLOW | KOPEN_DIRECT | KOPEN_LARGEFILE | KOPEN_NOATIME |
                                    KOPEN_CLOEXEC | KOPEN_SYNC | KOPEN_PATH | KOPEN_TMPFILE;

static int64_t sys_openat2(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    uint64_t size = args[3];
    if (size < LINUX_OPEN_HOW_SIZE_VER0) return -LINUX_EINVAL;
    if (size > memory->page_size) return -LINUX_E2BIG;
    LinuxOpenHow how;
    int error = guest_copy_struct_in(memory, args[2], size, &how, sizeof(how));
    if (error) return error;
    // The flags come in the guest's encoding, which differs on x86-64 only by where four known
    // bits are: what is unknown in one is unknown in the other.
    uint64_t flags = how.flags >> 32 ? how.flags : kernel_open_flags_from_arch(kernel_call_machine(kernel_current, files->machine), how.flags);
    if (flags & ~KOPEN_VALID) return -LINUX_EINVAL;
    if (how.resolve & ~(uint64_t)(LINUX_RESOLVE_CACHED * 2 - 1)) return -LINUX_EINVAL;
    if ((how.resolve & LINUX_RESOLVE_BENEATH) && (how.resolve & LINUX_RESOLVE_IN_ROOT)) return -LINUX_EINVAL;
    if (flags & (KOPEN_CREAT | KOPEN_TMPFILE_BIT)) {
        if (how.mode & ~(uint64_t)07777) return -LINUX_EINVAL;
    } else if (how.mode) {
        return -LINUX_EINVAL;
    }
    if ((flags & (KOPEN_CREAT | KOPEN_DIRECTORY)) == (KOPEN_CREAT | KOPEN_DIRECTORY)) return -LINUX_EINVAL;
    if (flags & KOPEN_TMPFILE_BIT) {
        if ((flags & KOPEN_TMPFILE) != KOPEN_TMPFILE || !(flags & KOPEN_ACCMODE)) return -LINUX_EINVAL;
    } else if ((flags & KOPEN_PATH) &&
               (flags & ~(uint64_t)(KOPEN_PATH | KOPEN_DIRECTORY | KOPEN_NOFOLLOW | KOPEN_CLOEXEC))) {
        return -LINUX_EINVAL;
    }
    // A walk that never waits on a file system is not one this kernel can promise: Linux's answer
    // when it cannot, which callers take as "ask again without".
    if (how.resolve & LINUX_RESOLVE_CACHED) return -LINUX_EAGAIN;
    unsigned path_flags = (how.resolve & LINUX_RESOLVE_NO_XDEV ? KERNEL_PATH_NO_XDEV : 0) |
                          (how.resolve & LINUX_RESOLVE_NO_MAGICLINKS ? KERNEL_PATH_NO_MAGICLINKS : 0) |
                          (how.resolve & LINUX_RESOLVE_NO_SYMLINKS ? KERNEL_PATH_NO_SYMLINKS : 0) |
                          (how.resolve & LINUX_RESOLVE_BENEATH ? KERNEL_PATH_BENEATH : 0) |
                          (how.resolve & LINUX_RESOLVE_IN_ROOT ? KERNEL_PATH_IN_ROOT : 0);
    return kernel_files_openat(files, memory, (const uint64_t[6]){args[0], args[1], flags, how.mode}, path_flags);
}


static int64_t sys_statat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if (args[3] & ~(uint64_t)(KERNEL_AT_SYMLINK_NOFOLLOW | KERNEL_AT_EMPTY_PATH | KERNEL_AT_NO_AUTOMOUNT))
        return -LINUX_EINVAL;
    KernelStat status;
    int error = stat_at(files, memory, args[0], args[1], args[3], &status, NULL);
    return error ? error : put_stat(files, memory, args[2], &status);
}

static int64_t sys_statx(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    uint64_t flags = args[2];
    if ((flags & ~(uint64_t)(KERNEL_AT_EMPTY_PATH | KERNEL_AT_SYMLINK_NOFOLLOW | KERNEL_AT_NO_AUTOMOUNT |
                             KERNEL_AT_STATX_SYNC_TYPE)) ||
        (flags & KERNEL_AT_STATX_SYNC_TYPE) == KERNEL_AT_STATX_SYNC_TYPE || (args[3] & UINT64_C(0x80000000)))
        return -LINUX_EINVAL;
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[1], name, sizeof(name));
    if (error) return error;
    KernelStat status;
    StatPlace place;
    error = stat_name(files, (int)args[0], name, flags, &status, NULL, &place, NULL, 0);
    if (error) return error;
    LinuxStatx value;
    status.uid = kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, status.uid);
    status.gid = kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, status.gid);
    abi_encode_statx(&status, &value);
    if (place.mount_id) { // Linux tells both whatever the mask asks
        value.stx_mask |= LINUX_STATX_MNT_ID;
        value.stx_mnt_id = place.mount_id;
        value.stx_attributes_mask |= LINUX_STATX_ATTR_MOUNT_ROOT;
        if (place.mount_root) value.stx_attributes |= LINUX_STATX_ATTR_MOUNT_ROOT;
    }
    return put(memory, args[4], &value, sizeof(value));
}

static int64_t sys_fstat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    KernelStat status;
    int error = stat_file(files, (int)args[0], &status, NULL);
    return error ? error : put_stat(files, memory, args[1], &status);
}

enum { ACCESS_EXECUTE = 1, ACCESS_WRITE = 2, ACCESS_READ = 4 };

// Whether the guest's user may access a file with `status` as `mode` (ACCESS_*, which are
// KERNEL_ACCESS_*) asks.
static int permitted(const KernelStat *status, unsigned mode) {
    return kernel_fs_permitted(status->mode, status->uid, status->gid, mode);
}

static int policy_access_data(KernelFiles *files, int fd, const char *name, uint64_t flags,
                               KernelPolicyFileOp op) {
    int access = policy_path(op, NULL, 0);
    if (access <= 0) return access;
    int nofollow = (flags & KERNEL_AT_SYMLINK_NOFOLLOW) != 0;
    KernelPath path;
    int error = kernel_path_resolve(files, fd, name, nofollow ? 0 : KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    KernelStat status;
    error = stat_resolved(&path, nofollow && !path.trailing_slash, &status);
    if (!error) {
        access = policy_path(op, &path, status.mode);
        if (access > 0)
            error = path.trailing_slash && !is_directory(&status) ? -LINUX_ENOTDIR : -LINUX_EPERM;
        else
            error = access;
    }
    kernel_path_release(&path);
    return error;
}

// access(2)'s answer for `status`, of `path` (NULL: a file without one, AT_EMPTY_PATH's).
static int access_by_mode(const KernelPath *path, const KernelMount *mount, const KernelStat *status, unsigned mode,
                          uint64_t flags) {
    if ((mode & ACCESS_WRITE) && mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) return -LINUX_EROFS;
    // access(2) asks with the real ids, and the capabilities they bring, unless AT_EACCESS
    // (faccessat's access_override_creds).
    KernelCredentials cred = *kernel_cred_current();
    if (!(flags & KERNEL_AT_EACCESS)) {
        cred.fsuid = cred.uid;
        cred.fsgid = cred.gid;
        if (!(cred.securebits & KERNEL_SECBIT_NOROOT)) cred.cap_effective = cred.uid ? 0 : cred.cap_permitted;
    }
    if (!path) return kernel_cred_permission(&cred, status->mode, status->uid, status->gid, (unsigned)mode);
    return kernel_fs_permission(&cred, path->mount->ops, path->mount->fs, path->node, path->rest,
                                (flags & KERNEL_AT_SYMLINK_NOFOLLOW) != 0, status, mode);
}

static int64_t sys_accessat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    uint64_t mode = args[2];
    if (mode & ~(uint64_t)7) return -LINUX_EINVAL;
    if (args[3] & ~(uint64_t)(KERNEL_AT_EACCESS | KERNEL_AT_SYMLINK_NOFOLLOW | KERNEL_AT_EMPTY_PATH))
        return -LINUX_EINVAL;
    if (mode) {
        // A file system that decides access itself (KernelFsOps.access).
        char name[KERNEL_PATH_MAX];
        int error = guest_copy_string(memory, args[1], name, sizeof(name));
        if (error) return error;
        if (*name && (mode & ACCESS_READ)) {
            error = policy_access_data(files, (int)args[0], name, args[3], KERNEL_POLICY_READ_DATA);
            if (error) return error;
        }
        if (*name && (mode & ACCESS_WRITE)) {
            error = policy_access_data(files, (int)args[0], name, args[3], KERNEL_POLICY_WRITE_DATA);
            if (error) return error;
        }
        KernelPath path;
        if (*name) {
            // A tree probe can resolve a non-link and fetch its mode together.
            // Leave the final link for any filesystem-specific access operation.
            KernelStat leaf;
            error = kernel_path_resolve_stat(files, (int)args[0], name, KERNEL_PATH_ACCESS, &path, &leaf);
            if (error) return error;
            int result = KERNEL_FS_ACCESS_BY_MODE;
            if (path.mount->ops->access) {
                if ((mode & ACCESS_WRITE) && read_only(&path)) result = -LINUX_EROFS;
                else result = path.mount->ops->access(path.mount->fs, path.node, path.rest,
                                                      (args[3] & KERNEL_AT_SYMLINK_NOFOLLOW) != 0, (unsigned)mode);
            } else if (leaf.mode) {
                result = path.trailing_slash && !is_directory(&leaf) ? -LINUX_ENOTDIR :
                         access_by_mode(&path, path.mount, &leaf, (unsigned)mode, args[3]);
            } else if (!stat_resolved(&path, (args[3] & KERNEL_AT_SYMLINK_NOFOLLOW) != 0, &leaf) &&
                       (leaf.file_flags & KERNEL_FILE_ACL)) {
                // An access ACL is the file system's to give, through the path.
                result = path.trailing_slash && !is_directory(&leaf) ? -LINUX_ENOTDIR :
                         access_by_mode(&path, path.mount, &leaf, (unsigned)mode, args[3]);
            }
            kernel_path_release(&path);
            if (result != KERNEL_FS_ACCESS_BY_MODE) return result;
        }
    }
    KernelStat status;
    const KernelMount *mount;
    int error = stat_at(files, memory, args[0], args[1], args[3], &status, &mount);
    if (error || !mode) return error;
    return access_by_mode(NULL, mount, &status, (unsigned)mode, args[3]);
}

static int64_t sys_statfs(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    KernelPath path;
    int error = resolve_at(files, memory, (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    KernelStatfs status = {.f_type = 0x01021994, .f_bsize = 4096, .f_namelen = 255, .f_frsize = 4096};
    const KernelMount *mount = path.mount;
    if (mount->ops->statfs) error = mount->ops->statfs(mount->fs, path.node, path.rest, &status);
    kernel_path_release(&path);
    return error ? error : put_statfs(memory, args[1], &status);
}

static int64_t sys_fstatfs(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    GuestFileDescription *file;
    int error = use_file(files, (int)args[0], &file);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(file);
    KernelStatfs status = {.f_type = 0x01021994, .f_bsize = 4096, .f_namelen = 255, .f_frsize = 4096};
    error = resource->ops && resource->ops->statfs ? resource->ops->statfs(resource->metadata, &status) : 0;
    guest_file_release(file);
    return error ? error : put_statfs(memory, args[1], &status);
}

static int64_t sys_readlinkat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if ((int64_t)args[3] <= 0) return -LINUX_EINVAL;
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[1], name, sizeof(name));
    if (error) return error;
    char target[KERNEL_PATH_MAX];
    int fd = (int)args[0];
    int64_t result;
    if (!*name) {
        if (fd == KERNEL_AT_FDCWD) return -LINUX_ENOENT;
        const GuestFdResource *resource = guest_fd_get(files->table, fd);
        if (!resource) return -LINUX_EBADF;
        if (!resource->ops || !resource->ops->readlink) return -LINUX_ENOENT;
        result = resource->ops->readlink(resource->metadata, target, sizeof(target));
    } else {
        KernelPath path;
        error = kernel_path_resolve_readlink(files, fd, name, &path, target);
        if (error) return error;
        const KernelMount *mount = path.mount;
        result = *target ? (int64_t)strlen(target)
                 : path.trailing_slash ? -LINUX_EINVAL
                 : mount->ops->readlink ? mount->ops->readlink(mount->fs, path.node, path.rest, target, sizeof(target))
                                        : -LINUX_EINVAL;
        kernel_path_release(&path);
    }
    if (result < 0) return result;
    size_t size = (size_t)result < args[3] ? (size_t)result : (size_t)args[3];
    error = put(memory, args[2], target, size);
    return error ? error : (int64_t)size;
}

// A path that is changed: resolved, on a writable mount, and not a mount point.
static int resolve_change(KernelFiles *files, const GuestMemory *memory, uint64_t dirfd, uint64_t address,
                          unsigned flags, KernelPath *path) {
    int error = resolve_at(files, memory, dirfd, address, flags, path);
    if (error) return error;
    if (read_only(path)) error = -LINUX_EROFS;
    else if (!*path->rest && path->node.handle == path->mount->root.handle) error = -LINUX_EBUSY;
    if (error) kernel_path_release(path);
    return error;
}

int kernel_files_mkdir(KernelPath *path, uint32_t mode, uint32_t umask) {
    const KernelMount *mount = path->mount;
    KernelStat dir;
    int have_dir;
    int error = check_create(path, &dir, &have_dir);
    if (!error) error = policy_check_create(path, MODE_DIRECTORY);
    // As Linux's vfs_mkdir: the permission bits and the sticky bit of the mode; set-group-ID only
    // from a set-group-ID parent (new_owner), set-user-ID never.
    mode = MODE_DIRECTORY | policy_creation_mode(mode & 01777);
    KernelNewOwner owner;
    new_owner(&dir, have_dir, &mode, &owner);
    mode = (mode & ~07777u) | prepare_mode(path, mode & 07777, umask, &owner);
    if (!error) {
        KernelChange change;
        kernel_path_changing(path, &change);
        error = mount->ops->mkdir ? mount->ops->mkdir(mount->fs, path->node, path->rest, mode & 07777, &owner)
                                  : -LINUX_EPERM;
        kernel_path_change_end(path, &change);
    }
    return error;
}

static int64_t sys_mkdirat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    KernelPath path;
    int error = resolve_change(files, memory, args[0], args[1], KERNEL_PATH_ENTRY, &path);
    if (error) return error == -LINUX_EBUSY ? -LINUX_EEXIST : error;
    error = kernel_files_mkdir(&path, (uint32_t)args[2] & 07777, kernel_files_umask(files));
    kernel_path_release(&path);
    return error;
}

int kernel_files_mknod(KernelPath *path, uint32_t mode, uint64_t device, uint32_t umask) {
    const KernelMount *mount = path->mount;
    if (read_only(path)) return -LINUX_EROFS;
    if (!*path->rest && path->node.handle == mount->root.handle) return -LINUX_EEXIST;
    KernelStat dir;
    int have_dir;
    int error = check_create(path, &dir, &have_dir);
    if (!error) error = policy_check_create(path, mode);
    if (!error && (mode & MODE_SETUGID)) {
        int access = policy_setugid();
        if (access) error = access > 0 ? -LINUX_EPERM : access;
    }
    KernelNewOwner owner;
    new_owner(&dir, have_dir, &mode, &owner);
    mode = (mode & ~07777u) | prepare_mode(path, mode & 07777, umask, &owner);
    if (!error) {
        KernelChange change;
        kernel_path_changing(path, &change);
        error = mount->ops->mknod ? mount->ops->mknod(mount->fs, path->node, path->rest, mode, device, &owner)
                                  : -LINUX_EPERM;
        kernel_path_change_end(path, &change);
    }
    return error;
}

static int64_t sys_mknodat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    uint32_t type = (uint32_t)args[2] & MODE_TYPE;
    uint32_t mode = (uint32_t)args[2] & 07777;
    switch (type) {
    case 0:
    case MODE_REGULAR: {
        int64_t fd = sys_openat(files, memory, (const uint64_t[6]){args[0], args[1],
                                KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL | KOPEN_CLOEXEC, (uint32_t)args[2] & 07777});
        return fd < 0 ? fd : guest_fd_close(files->table, (int)fd);
    }
    case MODE_FIFO:
    case MODE_SOCKET:
        break;
    case MODE_CHARACTER:
    case MODE_BLOCK:
        // A device node asks CAP_MKNOD (vfs_mknod), but overlayfs's whiteout, the character device 0:0.
        if ((type == MODE_BLOCK || (uint32_t)args[3]) && !kernel_cred_capable(caller(), KERNEL_CAP_MKNOD))
            return -LINUX_EPERM;
        break;
    default:
        return -LINUX_EINVAL;
    }
    KernelPath path;
    int error = resolve_change(files, memory, args[0], args[1], KERNEL_PATH_ENTRY, &path);
    if (error) return error == -LINUX_EBUSY ? -LINUX_EEXIST : error;
    error = kernel_files_mknod(&path, type | mode, args[3], kernel_files_umask(files));
    kernel_path_release(&path);
    return error;
}

int64_t kernel_files_unlinkat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                              unsigned path_flags) {
    if (args[2] & ~(uint64_t)KERNEL_AT_REMOVEDIR) return -LINUX_EINVAL;
    int remove_directory = (args[2] & KERNEL_AT_REMOVEDIR) != 0;
    KernelPath path;
    int error = resolve_change(files, memory, args[0], args[1], KERNEL_PATH_ENTRY | path_flags, &path);
    if (error) return error == -LINUX_EBUSY && !remove_directory ? -LINUX_EISDIR : error;
    const KernelMount *mount = path.mount;
    if (path_flags & KERNEL_PATH_NO_SYMLINKS) {
        KernelStat status;
        if (!stat_resolved(&path, 1, &status) && (status.mode & MODE_TYPE) == MODE_LINK) {
            kernel_path_release(&path);
            return -LINUX_ELOOP;
        }
    }
    if (path.trailing_slash && !remove_directory) {
        KernelStat status;
        error = stat_resolved(&path, 1, &status);
        if (!error) error = is_directory(&status) ? -LINUX_EISDIR : -LINUX_ENOTDIR;
    } else if (!(error = check_delete(&path)) && !(error = policy_check_unlink(&path, remove_directory))) {
        KernelChange change;
        kernel_path_changing(&path, &change);
        error = mount->ops->unlink ? mount->ops->unlink(mount->fs, path.node, path.rest, remove_directory)
                                   : -LINUX_EPERM;
        kernel_path_change_end(&path, &change);
    }
    kernel_path_release(&path);
    return error;
}

// Two paths of one operation: both changed, both in one mount. The first is resolved as
// `from_flags` say, the second names an entry.
static int resolve_pair(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6], unsigned from_flags,
                        KernelPath *from, KernelPath *to) {
    int error = resolve_change(files, memory, args[0], args[1], from_flags, from);
    if (error) return error;
    error = resolve_change(files, memory, args[2], args[3], KERNEL_PATH_ENTRY, to);
    if (!error && from->mount != to->mount) {
        kernel_path_release(to);
        error = -LINUX_EXDEV;
    }
    if (error) kernel_path_release(from);
    return error;
}

// Whether two paths of one mount are entries of the same directory.
static int same_directory(const KernelPath *a, const KernelPath *b) {
    if (a->node.handle != b->node.handle || a->node.aux != b->node.aux) return 0;
    const char *end_a = strrchr(a->rest, '/'), *end_b = strrchr(b->rest, '/');
    size_t length_a = end_a ? (size_t)(end_a - a->rest) : 0, length_b = end_b ? (size_t)(end_b - b->rest) : 0;
    return length_a == length_b && !strncmp(a->rest, b->rest, length_a);
}

// rename: removing the source from its directory, and making or replacing the target in its
// own; a directory that moves to another directory changes its "..", which needs write in it.
static int check_rename(const KernelPath *from, const KernelPath *to, unsigned flags) {
    if (unchecked(from, 1)) return 0;
    int error = check_delete(from);
    if (error) return error;
    KernelStat target, source;
    if (!stat_resolved(to, 1, &target) || (flags & KERNEL_RENAME_EXCHANGE)) {
        error = check_delete(to);
    } else {
        KernelStat dir;
        int have_dir;
        error = check_create(to, &dir, &have_dir);
    }
    if (error || stat_resolved(from, 1, &source) || !is_directory(&source) || same_directory(from, to)) return error;
    return kernel_cred_permission(caller(), source.mode, source.uid, source.gid, KERNEL_MAY_WRITE);
}

static int policy_rename_flags(const KernelPath *from, const KernelPath *to, unsigned *flags) {
    int access = policy_path(KERNEL_POLICY_UNLINK, NULL, 0);
    if (access <= 0) return access;
    access = policy_path(KERNEL_POLICY_UNLINK, from, 0);
    if (access < 0) return access;
    KernelStat status;
    if (access > 0) {
        int error = stat_resolved(from, 1, &status);
        if (error) return error;
        if ((*flags & KERNEL_RENAME_NOREPLACE) && !stat_resolved(to, 1, &status)) return -LINUX_EEXIST;
        return -LINUX_EPERM;
    }
    if (*flags & KERNEL_RENAME_NOREPLACE) return 0;
    access = policy_path(KERNEL_POLICY_UNLINK, to, 0);
    if (access <= 0) return access;
    if (*flags & KERNEL_RENAME_EXCHANGE) {
        int error = stat_resolved(to, 1, &status);
        return error ? error : -LINUX_EPERM;
    }
    // The backend must guarantee it cannot replace a destination that another process
    // creates before the rename reaches the filesystem.
    *flags |= KERNEL_RENAME_NOREPLACE;
    return 1;
}

static int sandbox_rename_create(const KernelPath *from, const KernelPath *to, unsigned flags) {
    // A pathname identifies the source by name until the filesystem executes the rename.
    // Check that the destination permits any type that the filesystem might find there.
    int access = policy_creation(to, 0);
    if (!access && (flags & KERNEL_RENAME_EXCHANGE)) access = policy_creation(from, 0);
    if (access <= 0) return access;
    KernelStat status;
    int error = stat_resolved(from, 1, &status);
    if (error) return error;
    if ((flags & KERNEL_RENAME_NOREPLACE) && !stat_resolved(to, 1, &status)) return -LINUX_EEXIST;
    if (flags & KERNEL_RENAME_EXCHANGE) {
        error = stat_resolved(to, 1, &status);
        if (error) return error;
    }
    return -LINUX_EPERM;
}

static int64_t sys_renameat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    unsigned flags = (unsigned)args[4];
    if (flags & ~(unsigned)(KERNEL_RENAME_NOREPLACE | KERNEL_RENAME_EXCHANGE)) return -LINUX_EINVAL;
    if ((flags & KERNEL_RENAME_NOREPLACE) && (flags & KERNEL_RENAME_EXCHANGE)) return -LINUX_EINVAL;
    KernelPath from, to;
    int error = resolve_pair(files, memory, args, KERNEL_PATH_ENTRY, &from, &to);
    if (error) return error;
    const KernelMount *mount = from.mount;
    error = check_rename(&from, &to, flags);
    if (!error) error = sandbox_rename_create(&from, &to, flags);
    int exclusive = 0;
    if (!error) {
        exclusive = policy_rename_flags(&from, &to, &flags);
        if (exclusive < 0) error = exclusive;
    }
    if (!error) {
        KernelChange leaving, arriving;
        kernel_path_changing(&from, &leaving);
        kernel_path_changing(&to, &arriving);
        error = mount->ops->rename ? mount->ops->rename(mount->fs, from.node, from.rest, to.node, to.rest, flags)
                                   : -LINUX_EPERM;
        kernel_path_change_end(&from, &leaving);
        kernel_path_change_end(&to, &arriving);
    }
    if (exclusive > 0 && error == -LINUX_EEXIST) error = -LINUX_EPERM;
    kernel_path_release(&to);
    kernel_path_release(&from);
    return error;
}

// linkat of open file `file`, to the path (args[2], args[3]) names (KernelFsOps.link_file).
static int link_open_file(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                          const GuestFdResource *file) {
    KernelPath to;
    int error = resolve_change(files, memory, args[2], args[3], KERNEL_PATH_ENTRY, &to);
    if (error) return error;
    const KernelMount *mount = to.mount;
    KernelStat dir;
    int have_dir;
    KernelStat status;
    error = to.trailing_slash ? -LINUX_ENOENT : check_create(&to, &dir, &have_dir);
    uint32_t mode = 0;
    if (!error && !stat_resource(file, &status)) {
        mode = status.mode & MODE_TYPE;
        if (is_directory(&status)) error = -LINUX_EPERM;
        else error = kernel_cred_may_link(caller(), &status);
    }
    if (!error) error = policy_check_create(&to, mode);
    if (!error) {
        KernelChange change;
        kernel_path_changing(&to, &change);
        error = mount->ops->link_file ? mount->ops->link_file(mount->fs, file, to.node, to.rest) : -LINUX_EPERM;
        kernel_path_change_end(&to, &change);
    }
    kernel_path_release(&to);
    return error;
}

// Whether `path`, resolved following its last component, is a magic link (/proc/self/fd/N): what
// it names is an open file, which open gives (*opened).
static int magic_link_open(const KernelPath *path, KernelOpened *opened) {
    const KernelMount *mount = path->mount;
    KernelStat status;
    if (!mount->ops->stat || mount->ops->stat(mount->fs, path->node, path->rest, 0, &status) != KERNEL_FS_STAT_OPENED)
        return 0;
    return open_resolved(path, KOPEN_PATH, opened) ? 0 : 1;
}

static int64_t sys_linkat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if (args[4] & ~(uint64_t)(KERNEL_AT_SYMLINK_FOLLOW | KERNEL_AT_EMPTY_PATH)) return -LINUX_EINVAL;
    int follow = (args[4] & KERNEL_AT_SYMLINK_FOLLOW) != 0;
    if (args[4] & KERNEL_AT_EMPTY_PATH) {
        char name[2];
        int error = guest_copy_string(memory, args[1], name, sizeof(name));
        if (error && error != -LINUX_ENAMETOOLONG) return error;
        if (!error && !*name) {
            // The open file olddirfd is: what Linux lets only CAP_DAC_READ_SEARCH do.
            if (!kernel_cred_capable(caller(), KERNEL_CAP_DAC_READ_SEARCH)) return -LINUX_ENOENT;
            GuestFileDescription *file;
            if ((error = use_file(files, (int)args[0], &file))) return error;
            error = link_open_file(files, memory, args, guest_file_resource(file));
            guest_file_release(file);
            return error;
        }
    }
    KernelPath from, to;
    if (follow) {
        int error = resolve_at(files, memory, args[0], args[1], KERNEL_PATH_FOLLOW, &from);
        if (error) return error;
        KernelOpened opened;
        int magic = magic_link_open(&from, &opened);
        kernel_path_release(&from);
        if (magic) {
            error = link_open_file(files, memory, args, kernel_opened_resource(&opened));
            kernel_opened_release(&opened);
            return error;
        }
    }
    int error = resolve_change(files, memory, args[0], args[1], follow ? KERNEL_PATH_FOLLOW : 0, &from);
    if (error) return error;
    // As Linux's do_linkat: whether the old name is there (its lookup), then the new name's path and
    // the name itself (filename_create: EEXIST), then whether both are of one mount (EXDEV), then
    // protected_hardlinks on what the old name is (may_linkat), and only then whether the caller may
    // write the new name's directory (vfs_link's may_create).
    KernelStat existing, source;
    error = stat_resolved(&from, !follow && !from.trailing_slash, &source);
    if (!error && from.trailing_slash && (source.mode & 0170000) != 0040000) error = -LINUX_ENOTDIR;
    if (!error) error = resolve_change(files, memory, args[2], args[3], KERNEL_PATH_ENTRY, &to);
    if (error) {
        kernel_path_release(&from);
        return error;
    }
    const KernelMount *mount = from.mount;
    KernelStat dir;
    int have_dir;
    if (to.trailing_slash) error = -LINUX_ENOENT;
    if (!error && !stat_resolved(&to, 1, &existing)) error = -LINUX_EEXIST;
    if (!error && from.mount != to.mount) error = -LINUX_EXDEV;
    if (!error && !unchecked(&from, 1))
        error = kernel_cred_may_link(caller(), &source);
    if (!error) error = check_create(&to, &dir, &have_dir);
    if (!error) error = policy_check_create(&to, 0); // A pathname source may change before the link runs.
    if (!error) {
        KernelChange change;
        kernel_path_changing(&to, &change);
        error = mount->ops->link ? mount->ops->link(mount->fs, from.node, from.rest, to.node, to.rest, follow)
                                 : -LINUX_EPERM;
        kernel_path_change_end(&to, &change);
    }
    kernel_path_release(&to);
    kernel_path_release(&from);
    return error;
}

static int64_t sys_symlinkat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    char target[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[0], target, sizeof(target));
    if (error) return error;
    if (!*target) return -LINUX_ENOENT;
    KernelPath path;
    error = resolve_change(files, memory, args[1], args[2], KERNEL_PATH_ENTRY, &path);
    if (error) return error == -LINUX_EBUSY ? -LINUX_EEXIST : error;
    const KernelMount *mount = path.mount;
    KernelStat dir;
    int have_dir = 0;
    error = path.trailing_slash ? -LINUX_ENOENT : check_create(&path, &dir, &have_dir);
    if (!error) error = policy_check_create(&path, MODE_LINK);
    uint32_t mode = MODE_LINK | 0777;
    KernelNewOwner owner;
    new_owner(&dir, have_dir, &mode, &owner);
    if (!error) {
        KernelChange change;
        kernel_path_changing(&path, &change);
        error = mount->ops->symlink ? mount->ops->symlink(mount->fs, target, path.node, path.rest, &owner)
                                    : -LINUX_EPERM;
        kernel_path_change_end(&path, &change);
    }
    kernel_path_release(&path);
    return error;
}

static int policy_metadata_path(KernelPolicyFileOp op, const KernelPath *path, int *nofollow,
                                 const char *attribute) {
    int access = policy_named_path(op, NULL, 0, attribute);
    if (access <= 0) return access;
    KernelStat status;
    int error = stat_resolved(path, 1, &status);
    if (error) return error;
    if (path->trailing_slash && !is_directory(&status)) return -LINUX_ENOTDIR;
    access = policy_named_path(op, path, status.mode, attribute);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    // The path walker already resolved permitted final symlinks. Keep the mutation at that name.
    *nofollow = 1;
    return 0;
}

// Use the executable held by the kernel, even if the caller arrived through another name.
static const char *policy_exec_subject(const KernelFiles *files, char path[KERNEL_PATH_MAX]) {
    for (unsigned i = 0; i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        if (mount->ops != &kernel_procfs_ops) continue;
        const KernelProcFs *proc = kernel_procfs_process(mount->fs);
        if (!proc->exe_file) break;
        const GuestFdResource *file = guest_file_resource(proc->exe_file);
        KernelStat status;
        if (!kernel_file_stat(proc->exe_file, &status) && status.nlink &&
            !kernel_files_describe_file(files, file, path, KERNEL_PATH_MAX)) return path;
        break;
    }
    return NULL;
}

static int policy_open_file(const KernelFiles *files, KernelPolicyFileOp op,
                                    const GuestFdResource *file, uint16_t *release_policy, const char *attribute) {
    int access = policy_named_path(op, NULL, 0, attribute);
    if (access <= 0) return access;
    if (!files) return -LINUX_EPERM;
    if (!file) return -LINUX_EBADF;
    KernelStat status;
    char path[KERNEL_PATH_MAX];
    KernelPolicyFile resolved = {.xattr = attribute};
    if (access != KERNEL_POLICY_EXEC_LEAVES || !release_policy) {
        const KernelMount *mount;
        if (!file->ops || !file->ops->stat || file->ops->stat(file->metadata, &status) || !status.nlink ||
            kernel_files_describe_file_mount(files, file, path, sizeof(path), &mount)) return -LINUX_EPERM;
        resolved.path = path;
        resolved.mount_path = kernel_mount_relative_path(mount, path);
        resolved.mode = status.mode;
    }
    if (release_policy) {
        char subject[KERNEL_PATH_MAX];
        const char *subject_path = resolved.path ? policy_exec_subject(files, subject) : NULL;
        access = kernel_policy_current()->exec(kernel_current->process, op, &resolved, subject_path, release_policy);
    } else {
        access = kernel_policy_file(op, &resolved);
    }
    return access > 0 ? -LINUX_EPERM : access;
}

static int policy_fd(const KernelFiles *files, KernelPolicyFileOp op, int fd) {
    return policy_open_file(files, op, files ? guest_fd_get(files->table, fd) : NULL, NULL, NULL);
}

int kernel_files_check_exec_map(const KernelFiles *files, int fd) {
    return policy_fd(files, KERNEL_POLICY_MAP_EXECUTABLE, fd);
}

int kernel_files_check_exec(const KernelFiles *files, const GuestFileDescription *file, int interpreter,
                            uint16_t *release_policy) {
    KernelPolicyFileOp operation = interpreter ? KERNEL_POLICY_EXEC_INTERPRETER :
                                                           KERNEL_POLICY_EXEC;
    *release_policy = 0;
    return policy_open_file(files, operation, guest_file_resource(file), release_policy, NULL);
}

// A positive result means the existing mode can be returned without a mutation.
static int policy_chmod_mode(uint32_t mode, int stat_error, const KernelStat *status) {
    int access = policy_setugid();
    if (access <= 0) return access;
    if (stat_error) return stat_error;
    if (!((mode | status->mode) & MODE_SETUGID)) return 0;
    // A backend chmod takes the complete mode. Restrict it even when the sampled
    // old bits match the request, since another worker can change them before the call.
    return mode == (status->mode & 07777) ? 1 : -LINUX_EPERM;
}

static int chmod_open_file(KernelFiles *files, const GuestFdResource *resource, uint32_t mode) {
    if (kernel_files_read_only(files, resource)) return -LINUX_EROFS;
    if (!resource->ops || !resource->ops->chmod) return -LINUX_EPERM;
    int error = policy_open_file(files, KERNEL_POLICY_WRITE_MODE, resource, NULL, NULL);
    if (error) return error;
    KernelStat status;
    int stat_error = resource->ops->stat ? resource->ops->stat(resource->metadata, &status) : -LINUX_EOPNOTSUPP;
    if (!stat_error) {
        if ((status.mode & MODE_TYPE) == MODE_LINK) return -LINUX_EOPNOTSUPP;
        error = kernel_cred_may_chmod(caller(), &status, &mode);
        if (error) return error;
    }
    error = policy_chmod_mode(mode, stat_error, &status);
    if (error) return error > 0 ? 0 : error;
    KernelChange change = {0};
    if (!stat_error) kernel_files_file_changing(&status, &change);
    error = resource->ops->chmod(resource->metadata, mode);
    if (!error && !stat_error) kernel_files_file_changed(&status);
    kernel_change_end(&change);
    return error;
}

static int64_t sys_fchmod(KernelFiles *files, const uint64_t args[6]) {
    const GuestFdResource *resource = guest_fd_get(files->table, (int)args[0]);
    if (!resource) return -LINUX_EBADF;
    if (resource->ops && resource->ops->get_flags && (resource->ops->get_flags(resource->metadata) & KOPEN_PATH))
        return -LINUX_EBADF;
    return chmod_open_file(files, resource, (uint32_t)args[1] & 07777);
}

// fchmodat2(dirfd, path, mode, flags); fchmodat and chmod come with flags 0.
static int64_t sys_fchmodat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    uint64_t flags = args[3];
    if (flags & ~(uint64_t)(KERNEL_AT_SYMLINK_NOFOLLOW | KERNEL_AT_EMPTY_PATH)) return -LINUX_EINVAL;
    uint32_t mode = (uint32_t)args[2] & 07777;
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[1], name, sizeof(name));
    if (error) return error;
    if (!*name && (flags & KERNEL_AT_EMPTY_PATH) && (int)args[0] != KERNEL_AT_FDCWD) {
        const GuestFdResource *resource = guest_fd_get(files->table, (int)args[0]);
        return resource ? chmod_open_file(files, resource, mode) : -LINUX_EBADF;
    }
    KernelPath path;
    error = kernel_path_resolve(files, (int)args[0], name,
                                (flags & KERNEL_AT_EMPTY_PATH ? KERNEL_PATH_EMPTY_OK : 0) |
                                    (flags & KERNEL_AT_SYMLINK_NOFOLLOW ? 0 : KERNEL_PATH_FOLLOW),
                                &path);
    if (error) return error;
    const KernelMount *mount = path.mount;
    int nofollow = (flags & KERNEL_AT_SYMLINK_NOFOLLOW) && !path.trailing_slash;
    KernelOpened opened;
    if (!nofollow && magic_link_open(&path, &opened)) {
        error = chmod_open_file(files, kernel_opened_resource(&opened), mode);
        kernel_opened_release(&opened);
        kernel_path_release(&path);
        return error;
    }
    KernelStat status;
    error = policy_metadata_path(KERNEL_POLICY_WRITE_MODE, &path, &nofollow, NULL);
    if (error) { kernel_path_release(&path); return error; }
    int stat_error = stat_resolved(&path, nofollow, &status);
    if (read_only(&path)) error = -LINUX_EROFS;
    // A symbolic link's mode cannot change, as on Linux.
    else if (nofollow && !stat_error && (status.mode & MODE_TYPE) == MODE_LINK)
        error = -LINUX_EOPNOTSUPP;
    else if (!decides_itself(&path) && !stat_error) error = kernel_cred_may_chmod(caller(), &status, &mode);
    if (!error) {
        error = policy_chmod_mode(mode, stat_error, &status);
        if (error > 0) error = 0;
        else if (!error) {
            KernelChange change;
            kernel_path_changing(&path, &change);
            error = mount->ops->chmod ? mount->ops->chmod(mount->fs, path.node, path.rest, mode, nofollow) : -LINUX_EPERM;
            kernel_path_change_end(&path, &change);
        }
    }
    kernel_path_release(&path);
    return error;
}

// fchown(fd, owner, group).
static int chown_ids(uint64_t guest_uid, uint64_t guest_gid, uint32_t *uid, uint32_t *gid) {
    *uid = kernel_cred_canonical_id(kernel_current, KERNEL_UID_MAP, (uint32_t)guest_uid);
    *gid = kernel_cred_canonical_id(kernel_current, KERNEL_GID_MAP, (uint32_t)guest_gid);
    if ((*uid == UINT32_MAX && (uint32_t)guest_uid != UINT32_MAX) ||
        (*gid == UINT32_MAX && (uint32_t)guest_gid != UINT32_MAX)) return -LINUX_EINVAL;
    return 0;
}

static int64_t sys_fchown(KernelFiles *files, const uint64_t args[6]) {
    const GuestFdResource *resource = guest_fd_get(files->table, (int)args[0]);
    if (!resource) return -LINUX_EBADF;
    if (kernel_files_read_only(files, resource)) return -LINUX_EROFS;
    KernelStat status;
    if (!resource->ops || !resource->ops->stat || !resource->ops->chown) return -LINUX_EPERM;
    int error = policy_fd(files, KERNEL_POLICY_WRITE_OWNER, (int)args[0]);
    if (!error) error = resource->ops->stat(resource->metadata, &status);
    if (error) return error;
    uint32_t uid, gid, mode;
    if ((error = chown_ids(args[1], args[2], &uid, &gid))) return error;
    if ((error = kernel_cred_may_chown(caller(), &status, &uid, &gid, &mode))) return error;
    KernelChange change;
    kernel_files_file_changing(&status, &change);
    error = resource->ops->chown(resource->metadata, uid, gid, mode);
    if (!error) kernel_files_file_changed(&status);
    kernel_change_end(&change);
    return error;
}

// fchownat(dirfd, path, owner, group, flags); chown and lchown come with AT_FDCWD.
static int64_t sys_fchownat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    uint64_t flags = args[4];
    if (flags & ~(uint64_t)(KERNEL_AT_SYMLINK_NOFOLLOW | KERNEL_AT_EMPTY_PATH)) return -LINUX_EINVAL;
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[1], name, sizeof(name));
    if (error) return error;
    if (!*name && (flags & KERNEL_AT_EMPTY_PATH) && (int)args[0] != KERNEL_AT_FDCWD)
        return sys_fchown(files, (const uint64_t[6]){args[0], args[2], args[3]});
    KernelPath path;
    error = kernel_path_resolve(files, (int)args[0], name,
                                (flags & KERNEL_AT_EMPTY_PATH ? KERNEL_PATH_EMPTY_OK : 0) |
                                    (flags & KERNEL_AT_SYMLINK_NOFOLLOW ? 0 : KERNEL_PATH_FOLLOW),
                                &path);
    if (error) return error;
    const KernelMount *mount = path.mount;
    int nofollow = (flags & KERNEL_AT_SYMLINK_NOFOLLOW) && !path.trailing_slash;
    KernelStat status;
    uint32_t uid, gid, mode = 0;
    error = chown_ids(args[2], args[3], &uid, &gid);
    if (!error) error = policy_metadata_path(KERNEL_POLICY_WRITE_OWNER, &path, &nofollow, NULL);
    if (error) { kernel_path_release(&path); return error; }
    if (read_only(&path)) error = -LINUX_EROFS;
    else if (!(error = stat_resolved(&path, nofollow, &status))) {
        if (decides_itself(&path)) {
            // Its daemon decides; ids it is not given stay.
            mode = status.mode & 07777;
            if (uid == (uint32_t)KERNEL_ID_KEEP) uid = status.uid;
            if (gid == (uint32_t)KERNEL_ID_KEEP) gid = status.gid;
        } else {
            error = kernel_cred_may_chown(caller(), &status, &uid, &gid, &mode);
        }
    }
    if (!error) {
        KernelChange change;
        kernel_path_changing(&path, &change);
        error = mount->ops->chown ? mount->ops->chown(mount->fs, path.node, path.rest, uid, gid, mode, nofollow)
                                  : -LINUX_EPERM;
        kernel_path_change_end(&path, &change);
    }
    kernel_path_release(&path);
    return error;
}

// Decode Linux's three timestamp layouts into the common timespec representation.
static int read_times(const GuestMemory *memory, uint64_t address, unsigned layout, KernelTimespec times[2]) {
    enum { MICROSECONDS = 1000000 };
    int64_t words[4];
    if (get(memory, address, words, layout == KERNEL_TIMES_UTIMBUF ? 2 * sizeof(*words) : sizeof(words)))
        return -LINUX_EFAULT;
    for (int i = 0; i < 2; ++i) {
        if (layout == KERNEL_TIMES_UTIMBUF) {
            times[i] = (KernelTimespec){words[i], 0};
        } else if (layout == KERNEL_TIMES_TIMEVAL) {
            if (words[2 * i + 1] < 0 || words[2 * i + 1] >= MICROSECONDS) return -LINUX_EINVAL;
            times[i] = (KernelTimespec){words[2 * i], words[2 * i + 1] * 1000};
        } else {
            times[i] = (KernelTimespec){words[2 * i], words[2 * i + 1]};
        }
    }
    return 0;
}

int64_t kernel_files_set_times(KernelFiles *files, const GuestMemory *memory, int fd, uint64_t address,
                               uint64_t flags, const KernelTimespec requested[2]) {
    if (!files) return -LINUX_ENOSYS;
    if (flags & ~(uint64_t)(KERNEL_AT_SYMLINK_NOFOLLOW | KERNEL_AT_EMPTY_PATH)) return -LINUX_EINVAL;
    KernelTimespec times[2] = {{0, KERNEL_UTIME_NOW}, {0, KERNEL_UTIME_NOW}};
    if (requested) memcpy(times, requested, sizeof(times));
    int explicit_times = 0;
    for (unsigned i = 0; i < 2; ++i) {
        int64_t nsec = times[i].nsec;
        if (nsec == KERNEL_UTIME_NOW || nsec == KERNEL_UTIME_OMIT) continue;
        if (nsec < 0 || nsec >= 1000000000) return -LINUX_EINVAL;
        explicit_times = 1;
    }
    int touch = times[0].nsec == KERNEL_UTIME_NOW && times[1].nsec == KERNEL_UTIME_NOW;
    int nothing = times[0].nsec == KERNEL_UTIME_OMIT && times[1].nsec == KERNEL_UTIME_OMIT;
    int64_t now_ns = kernel_clock_realtime_ns();
    KernelTimespec now = {now_ns / INT64_C(1000000000), now_ns % INT64_C(1000000000)};
    for (unsigned i = 0; i < 2; ++i)
        if (times[i].nsec == KERNEL_UTIME_NOW) times[i] = now;

    char name[KERNEL_PATH_MAX] = "";
    if (address) {
        int error = guest_copy_string(memory, address, name, sizeof(name));
        if (error) return error;
    }
    if (!address || (!*name && (flags & KERNEL_AT_EMPTY_PATH))) {
        // futimens: the open file itself
        if (fd == KERNEL_AT_FDCWD) return address ? -LINUX_ENOENT : -LINUX_EFAULT;
        const GuestFdResource *resource = guest_fd_get(files->table, fd);
        if (!resource) return -LINUX_EBADF;
        if (nothing) return 0;
        if (kernel_files_read_only(files, resource)) return -LINUX_EROFS;
        int error = policy_fd(files, KERNEL_POLICY_WRITE_TIMES, fd);
        if (error) return error;
        KernelStat status;
        int have_stat = resource->ops && resource->ops->stat && !resource->ops->stat(resource->metadata, &status);
        if (have_stat) {
            error = kernel_cred_may_utimes(caller(), &status, explicit_times, touch);
            if (error) return error;
        }
        KernelChange change = {0};
        if (have_stat) kernel_files_file_changing(&status, &change);
        error = resource->ops && resource->ops->utimens ? resource->ops->utimens(resource->metadata, times)
                                                        : -LINUX_EPERM;
        if (!error && have_stat) kernel_files_file_changed(&status);
        kernel_change_end(&change);
        return error;
    }
    KernelPath path;
    int nofollow = (flags & KERNEL_AT_SYMLINK_NOFOLLOW) != 0;
    int error = kernel_path_resolve(files, fd, name, nofollow ? 0 : KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    const KernelMount *mount = path.mount;
    KernelStat status;
    if (!nothing) {
        error = policy_metadata_path(KERNEL_POLICY_WRITE_TIMES, &path, &nofollow, NULL);
        if (!error && read_only(&path)) error = -LINUX_EROFS;
        if (!error && !unchecked(&path, 1) && !stat_resolved(&path, nofollow, &status))
            error = kernel_cred_may_utimes(caller(), &status, explicit_times, touch);
        if (!error) {
            KernelChange change;
            kernel_path_changing(&path, &change);
            error = mount->ops->utimens ? mount->ops->utimens(mount->fs, path.node, path.rest, times, nofollow)
                                        : -LINUX_EPERM;
            kernel_path_change_end(&path, &change);
        }
    }
    kernel_path_release(&path);
    return error;
}

static int64_t sys_utimensat(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if (args[3] & ~(uint64_t)(KERNEL_AT_SYMLINK_NOFOLLOW | KERNEL_AT_EMPTY_PATH)) return -LINUX_EINVAL;
    KernelTimespec times[2];
    int error = args[2] ? read_times(memory, args[2], (unsigned)args[4], times) : 0;
    if (error) return error;
    return kernel_files_set_times(files, memory, (int)args[0], args[1], args[3], args[2] ? times : NULL);
}

// ---- The working directory and umask --------------------------------------------------------------

int kernel_files_chdir(KernelFiles *files, const char *name) {
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, name, KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    const KernelMount *mount = path.mount;
    // Search permission on the new working directory (MAY_EXEC | MAY_CHDIR).
    KernelStat target;
    if (!unchecked(&path, 0) && !stat_resolved(&path, 0, &target) && (target.mode & 0170000) == 0040000 &&
        (error = kernel_cred_permission(caller(), target.mode, target.uid, target.gid, KERNEL_MAY_EXECUTE))) {
        kernel_path_release(&path);
        return error;
    }
    if (!*path.rest) {
        // The start directory itself, or a mount's root.
        return kernel_files_set_cwd_path(files, &path);
    }
    KernelOpened opened;
    error = open_resolved(&path, KOPEN_PATH | KOPEN_DIRECTORY, &opened);
    kernel_path_release(&path);
    if (error) return error;
    KernelFsNode node;
    error = mount->ops->node_of ? mount->ops->node_of(mount->fs, kernel_opened_resource(&opened), &node)
                                : -LINUX_ENOTDIR;
    kernel_opened_release(&opened);
    return error ? error : kernel_files_set_cwd(files, mount, node, 1);
}

// fchdir: the same search permission as chdir asks of the directory (Linux's fchdir,
// file_permission(MAY_EXEC | MAY_CHDIR)), checked on the open directory's stat.
static int64_t sys_fchdir(KernelFiles *files, int fd) {
    if (!kernel_cred_overrides(caller())) {
        GuestFileDescription *file = guest_fd_acquire(files->table, fd);
        if (!file) return -LINUX_EBADF;
        KernelStat status;
        int error = kernel_file_stat(file, &status);
        guest_file_release(file);
        if (!error && (status.mode & 0170000) == 0040000 &&
            (error = kernel_cred_permission(caller(), status.mode, status.uid, status.gid, KERNEL_MAY_EXECUTE)))
            return error;
    }
    return kernel_files_fchdir(files, fd);
}

static int64_t sys_chdir(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, args[0], name, sizeof(name));
    return error ? error : kernel_files_chdir(files, name);
}

int kernel_files_chroot_path(KernelFiles *files, const char *name) {
    if (!files || !name || !name[0]) return -LINUX_EINVAL;
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, name, KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    KernelStat status;
    error = stat_resolved(&path, 0, &status);
    if (!error && !is_directory(&status)) error = -LINUX_ENOTDIR;
    KernelOpened opened;
    if (!error) error = open_resolved(&path, KOPEN_PATH | KOPEN_DIRECTORY, &opened);
    const KernelMount *mount = path.mount;
    kernel_path_release(&path);
    return error ? error : kernel_files_set_root(files, mount, &opened);
}

int64_t kernel_files_chroot(KernelFiles *files, const GuestMemory *memory, uint64_t address) {
    if (!files) return -LINUX_ENOSYS;
    char name[KERNEL_PATH_MAX];
    int error = guest_copy_string(memory, address, name, sizeof(name));
    if (error) return error;
    KernelPath path;
    error = kernel_path_resolve(files, KERNEL_AT_FDCWD, name, KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    KernelStat status;
    error = stat_resolved(&path, 0, &status);
    if (!error && !is_directory(&status)) error = -LINUX_ENOTDIR;
    if (!error && !unchecked(&path, 0)) error = kernel_cred_permission(caller(), status.mode, status.uid, status.gid,
                                                                      KERNEL_MAY_EXECUTE);
    if (!error && !kernel_cred_effective_cap(caller(), KERNEL_CAP_SYS_CHROOT)) error = -LINUX_EPERM;
    if (!error) {
        int access = policy_path(KERNEL_POLICY_CHROOT, NULL, 0);
        if (access > 0) access = policy_path(KERNEL_POLICY_CHROOT, &path, status.mode);
        if (access) error = access < 0 ? access : -LINUX_EPERM;
    }
    KernelOpened opened;
    if (!error) error = open_resolved(&path, KOPEN_PATH | KOPEN_DIRECTORY, &opened);
    const KernelMount *mount = path.mount;
    kernel_path_release(&path);
    return error ? error : kernel_files_set_root(files, mount, &opened);
}

static int64_t sys_getcwd(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    char path[KERNEL_PATH_MAX + sizeof("(unreachable)")];
    int size = kernel_files_cwd_name(files, path, sizeof(path));
    if (size < 0) return size;
    if (args[1] < (unsigned)size) return -LINUX_ERANGE;
    int error = put(memory, args[0], path, (size_t)size);
    return error ? error : size;
}

// ---- Calls on open files --------------------------------------------------------------------------

// The open file `fd` with the KernelFileOps slot an operation needs; `missing` when it has none.
#define WITH_SLOT(files, fd, slot, missing)                                       \
    const GuestFdResource *resource = guest_fd_get((files)->table, (int)(fd));    \
    if (!resource) return -LINUX_EBADF;                                           \
    if (!resource->ops || !resource->ops->slot) return (missing);                 \
    void *object = resource->metadata;

static int opened_file_flags(const GuestFdResource *resource) {
    if (!resource) return -LINUX_EBADF;
    int flags = guest_resource_open_flags(resource);
    return flags >= 0 && (flags & KOPEN_PATH) ? -LINUX_EBADF : flags;
}

int kernel_files_map_check(const KernelFiles *files, int fd, uint64_t prot, uint64_t flags) {
    enum { MAP_SHARED = 1, MAP_PRIVATE = 2, MAP_SHARED_VALIDATE = 3, MAP_TYPE = 0xf, PROT_WRITE = 2 };
    GuestFileDescription *file = files ? guest_fd_acquire(files->table, fd) : NULL;
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    int open_flags = opened_file_flags(resource), result = 0;
    unsigned access = open_flags < 0 ? 0 : (unsigned)open_flags & KOPEN_ACCMODE;
    switch (flags & MAP_TYPE) {
    case MAP_SHARED: case MAP_SHARED_VALIDATE:
        if ((prot & PROT_WRITE) && access == KOPEN_RDONLY) result = -LINUX_EACCES;
        // fall through
    case MAP_PRIVATE:
        if (!result && access == KOPEN_WRONLY) result = -LINUX_EACCES;
        break;
    default: result = -LINUX_EINVAL;
    }
    if (open_flags < 0) result = open_flags;
    if (!result && resource->ops && resource->ops->maps_anonymous)
        result = resource->ops->maps_anonymous(resource->metadata) != 0;
    guest_file_release(file);
    return result;
}

// The records getdents64 wrote (linux_dirent64), rewritten in place as the old getdents writes
// them (linux_dirent): the name one byte earlier, and the type in the record's last byte. Each
// record keeps its length: both layouts take 8 + 8 + 2 bytes, the name, its NUL and the type,
// rounded up to 8.
static void old_dirents(unsigned char *records, size_t length) {
    enum { NAME = 18 }; // offsetof(linux_dirent, d_name), where linux_dirent64 has d_type
    for (size_t at = 0; length - at > NAME;) {
        unsigned char *record = records + at;
        uint16_t size;
        memcpy(&size, record + 16, sizeof(size));
        if (size <= NAME + 1 || size > length - at) break;
        unsigned char type = record[NAME];
        memmove(record + NAME, record + NAME + 1, size - NAME - 1u);
        record[size - 1] = type;
        at += size;
    }
}

// getdents64(fd, buffer, size); with args[3], the old getdents.
// Under KSYS_LOCK_PATH: two of them may read one open directory at once, so the position is
// under its own lock (guest_file_position_lock), as Linux's f_pos_lock.
static int64_t sys_getdents(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    GuestFileDescription *file;
    int error = use_file(files, (int)args[0], &file);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(file);
    int flags = opened_file_flags(resource);
    if (flags < 0) {
        guest_file_release(file);
        return flags;
    }
    // The count is an int's worth (Linux's getdents, which counts what is left in an int). Linux
    // copies record by record and stops at the first it cannot copy: what is writable of the buffer
    // is what records go in, and a first record that does not fit there for a fault is EFAULT.
    uint32_t count = (uint32_t)args[2];
    size_t asked = count < GUEST_STREAM_CHUNK ? count : GUEST_STREAM_CHUNK;
    size_t capacity = guest_memory_prefix(memory, (GuestAddress){args[1]}, asked, GUEST_WRITE);
    // A C library's usual buffer (musl's 2 KiB, glibc's 32 KiB) on the stack when it is small.
    unsigned char small[4096];
    void *buffer = NULL;
    int64_t result = !resource->ops || !resource->ops->getdents ? -LINUX_ENOTDIR
                     : count > INT32_MAX ? -LINUX_EINVAL
                     : asked && !capacity ? -LINUX_EFAULT
                     : !(buffer = capacity <= sizeof(small) ? small : malloc(capacity)) ? -LINUX_ENOMEM
                                                                                          : 0;
    if (!result) {
        guest_file_position_lock(file);
        result = resource->ops->getdents(resource->metadata, buffer, capacity);
        guest_file_position_unlock(file);
        if (result == -LINUX_EINVAL && capacity < asked) result = -LINUX_EFAULT;
    }
    guest_file_release(file);
    if (result > 0 && args[3]) old_dirents(buffer, (size_t)result);
    // Asked again: the address space may have changed while the lock was waited for.
    if (result > 0 && guest_memory_prefix(memory, (GuestAddress){args[1]}, (size_t)result, GUEST_WRITE) != (size_t)result)
        result = -LINUX_EFAULT;
    if (result > 0) guest_memory_write(memory, args[1], buffer, (size_t)result);
    if (buffer && buffer != small) free(buffer);
    return result;
}

static int64_t sys_lseek(KernelFiles *files, const uint64_t args[6]) {
    GuestFileDescription *file;
    int64_t result = use_file(files, (int)args[0], &file);
    if (result) return result;
    const GuestFdResource *resource = guest_file_resource(file);
    const KernelFileOps *ops = resource->ops;
    if (args[2] > 4) result = -LINUX_EINVAL; // SEEK_SET .. SEEK_HOLE
    else if (!ops || !ops->lseek) result = -LINUX_ESPIPE;
    else if (guest_file_atomic_position(file) & KERNEL_POSITION_ATOMIC) {
        guest_file_position_lock(file);
        result = ops->lseek(resource->metadata, (int64_t)args[1], (int)args[2]);
        guest_file_position_unlock(file);
    } else {
        result = ops->lseek(resource->metadata, (int64_t)args[1], (int)args[2]);
    }
    guest_file_release(file);
    return result;
}

int kernel_file_positioned_error(GuestFileDescription *file, int writing) {
    int flags = guest_file_access(file);
    if (flags < 0) return flags;
    if (flags & KOPEN_PATH) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    const KernelFileOps *ops = resource->ops;
    if (!ops || (writing ? !ops->pwrite : !ops->pread)) return -LINUX_ESPIPE;
    if (ops->positioned_io) {
        int error = ops->positioned_io(resource->metadata);
        if (error) return error;
    }
    unsigned access = (unsigned)flags & KOPEN_ACCMODE;
    return (writing ? access == KOPEN_RDONLY : access == KOPEN_WRONLY) ? -LINUX_EBADF : 0;
}

static int64_t transfer_at(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                           size_t count, int writing, int64_t offset);

int64_t kernel_files_transfer_at(GuestFileDescription *file, const GuestMemory *memory, const GuestIOVec *vectors,
                                 size_t count, int writing, int64_t offset) {
    if (writing && any_bytes(vectors, count)) remove_privs_once(file);
    int atomic = guest_file_atomic_position(file) & KERNEL_POSITION_PREAD;
    if (atomic) guest_file_position_lock(file);
    int64_t result = transfer_at(memory, *guest_file_resource(file), vectors, count, writing, offset);
    if (atomic) guest_file_position_unlock(file);
    return result;
}

static int64_t transfer_at(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                           size_t count, int writing, int64_t offset) {
    size_t total = 0;
    for (size_t index = 0; index < count; ++index) total += (size_t)vectors[index].length;
    if (!total) return 0;
    int64_t held;
    if (!writing && count == 1 && guest_read_held(memory, resource, vectors[0].base, total, offset, &held))
        return held;
    KernelTransfer taken = kernel_transfer_take(total < GUEST_STREAM_CHUNK ? total : GUEST_STREAM_CHUNK);
    unsigned char *buffer = taken.bytes;
    if (!buffer) return -LINUX_ENOMEM;
    size_t done = 0;
    int64_t result = 0;
    int stopped = 0; // by an error, or a transfer shorter than asked
    for (size_t index = 0; index < count && !stopped; ++index) {
        size_t length = (size_t)vectors[index].length;
        for (size_t at = 0; at < length && !stopped;) {
            size_t chunk = length - at < GUEST_STREAM_CHUNK ? length - at : GUEST_STREAM_CHUNK;
            if (writing) {
                guest_memory_read(memory, vectors[index].base.value + at, buffer, chunk);
                result = resource.ops->pwrite(resource.metadata, buffer, chunk, offset + (int64_t)done);
            } else {
                result = resource.ops->pread(resource.metadata, buffer, chunk, offset + (int64_t)done);
                // Through the backend: the range may hold code it translated.
                if (result > 0 && guest_copy_out_prefix(memory, (GuestAddress){vectors[index].base.value + at}, buffer,
                                                        (size_t)result) != (size_t)result)
                    result = -LINUX_EFAULT;
            }
            stopped = result <= 0 || (size_t)result < chunk;
            if (result > 0) done += (size_t)result, at += (size_t)result;
        }
    }
    kernel_transfer_give(taken);
    return done ? (int64_t)done : result;
}

static int64_t sys_pread_pwrite(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6], int writing) {
    int64_t offset = (int64_t)args[3];
    if (offset < 0) return -LINUX_EINVAL;
    GuestFileDescription *file;
    int64_t result = use_file(files, (int)(uint32_t)args[0], &file);
    if (result) return result;
    result = kernel_file_positioned_error(file, writing);
    if (!result) {
        size_t max_count = (size_t)INT32_MAX & ~(memory->page_size - 1);
        size_t requested = args[2] > max_count ? max_count : (size_t)args[2];
        GuestAddress address = {args[1]};
        size_t valid = requested
            ? guest_memory_prefix(memory, address, requested, writing ? GUEST_READ : GUEST_WRITE) : 0;
        GuestIOVec vector = {address, valid};
        result = requested && !valid ? -LINUX_EFAULT
                                     : kernel_files_transfer_at(file, memory, &vector, 1, writing, offset);
    }
    guest_file_release(file);
    return result;
}

static int set_open_flags(const GuestFdResource *resource, unsigned flags) {
    return resource->ops && resource->ops->set_flags ? resource->ops->set_flags(resource->metadata, flags) : 0;
}

static int64_t sys_ftruncate(KernelFiles *files, const uint64_t args[6]) {
    if ((int64_t)args[1] < 0) return -LINUX_EINVAL;
    GuestFileDescription *file;
    int error = use_file(files, (int)args[0], &file);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(file);
    int64_t result = -LINUX_EINVAL;
    if (resource->ops && resource->ops->ftruncate) {
        result = resource->ops->ftruncate(resource->metadata, (int64_t)args[1]);
        if (!result) remove_privs(resource);
    }
    guest_file_release(file);
    return result;
}

// truncate: the file at the path, opened for writing as Linux requires of it, is cut to length.
static int64_t sys_truncate(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if ((int64_t)args[1] < 0) return -LINUX_EINVAL;
    KernelPath path;
    int error = resolve_at(files, memory, (uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], KERNEL_PATH_FOLLOW, &path);
    if (error) return error;
    KernelStat status;
    error = stat_resolved(&path, 0, &status);
    if (!error) {
        if (is_directory(&status)) error = -LINUX_EISDIR;
        else if (path.trailing_slash) error = -LINUX_ENOTDIR;
        else if ((status.mode & MODE_TYPE) != MODE_REGULAR) error = -LINUX_EINVAL;
        else if (read_only(&path)) error = -LINUX_EROFS;
        else if (!unchecked(&path, 0))
            error = kernel_cred_permission(caller(), status.mode, status.uid, status.gid, KERNEL_MAY_WRITE);
    }
    KernelOpened opened;
    uint64_t flags = KOPEN_WRONLY | KOPEN_NOCTTY | KOPEN_NONBLOCK;
    int create_only = 0;
    if (!error)
        error = policy_open_data(&path, &flags, &create_only, KERNEL_POLICY_WRITE_DATA, KERNEL_MAY_WRITE);
    if (!error) error = open_resolved(&path, flags, &opened);
    kernel_path_release(&path);
    if (error) return error;
    const GuestFdResource *resource = kernel_opened_resource(&opened);
    // vfs_truncate breaks leases as an open for writing does (without O_NONBLOCK: it waits). It has
    // changed nothing yet, so the wait parks (core/event/park.h): the file opened here goes, and
    // the call runs again from the start, the breaks it started still started.
    int was_open = kernel_park_open(kernel_current);
    error = kernel_lease_break(kernel_current, resource, KOPEN_WRONLY);
    kernel_park_close(kernel_current, was_open);
    if (!error)
        error = resource->ops && resource->ops->ftruncate ? resource->ops->ftruncate(resource->metadata, (int64_t)args[1])
                                                          : -LINUX_EINVAL;
    if (!error) remove_privs(resource);
    kernel_opened_release(&opened);
    return error;
}

// Blocks are the host file system's to allocate: mode 0 makes the file cover the range, and
// FALLOC_FL_KEEP_SIZE has nothing left to do. musl's posix_fallocate relies on this call.
static int64_t sys_fallocate(KernelFiles *files, const uint64_t args[6]) {
    enum { KEEP_SIZE = 1 };
    GuestFileDescription *file;
    int error = use_file(files, (int)args[0], &file);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(file);
    int64_t offset = (int64_t)args[2], length = (int64_t)args[3];
    if (offset < 0 || length <= 0 || offset > INT64_MAX - length) {
        guest_file_release(file);
        return -LINUX_EINVAL;
    }
    if (args[1] & ~(uint64_t)KEEP_SIZE) {
        guest_file_release(file);
        return -LINUX_EOPNOTSUPP;
    }
    KernelStat status;
    error = stat_resource(resource, &status);
    if (!error) {
        if ((status.mode & MODE_TYPE) == MODE_DIRECTORY) error = -LINUX_EISDIR;
        else if ((status.mode & MODE_TYPE) == MODE_FIFO) error = -LINUX_ESPIPE;
        else if ((status.mode & MODE_TYPE) != MODE_REGULAR || !resource->ops || !resource->ops->ftruncate)
            error = -LINUX_ENODEV;
        else if ((guest_resource_open_flags(resource) & KOPEN_ACCMODE) == KOPEN_RDONLY) error = -LINUX_EBADF;
        else if (!(args[1] & KEEP_SIZE) && offset + length > status.size) {
            error = resource->ops->ftruncate(resource->metadata, offset + length);
            if (!error) remove_privs(resource);
        }
    }
    guest_file_release(file);
    return error;
}

static int64_t sys_fsync(KernelFiles *files, const uint64_t args[6]) {
    GuestFileDescription *file;
    int error = use_file(files, (int)args[0], &file);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(file);
    if (resource->ops && resource->ops->fsync) error = resource->ops->fsync(resource->metadata, 0);
    guest_file_release(file);
    return error;
}

// ---- Advisory locks -----------------------------------------------------------------------------
//
// The file takes them in the host when it can (KernelFileOps.flock, .lock), so that they hold
// against other processes too; otherwise core/ keeps them for the process (file_lock.h). The open
// file is held while a lock waits with the process locks dropped, so that it outlives the wait.

// Which file `resource` is, to locks: its device and inode, or its address for an object without.
static KernelFileId lock_file_id(const GuestFdResource *resource) {
    KernelStat status;
    if (resource->ops && resource->ops->stat && !resource->ops->stat(resource->metadata, &status))
        return (KernelFileId){status.dev, status.ino};
    return (KernelFileId){UINT64_MAX, (uint64_t)(uintptr_t)resource->metadata};
}

// The process a lock is for: the caller's, or the one a snapshot restores.
static KernelProcess *calling_process(void) { return kernel_current ? kernel_current->process : NULL; }

static int lock_in_instance(KernelFiles *files, KernelProcess *process, const GuestFdResource *resource,
                            KernelLockKind kind, KernelLockMode mode, int type, int64_t start, int64_t end,
                            KernelLockRecord *conflict) {
    Instance *instance = process ? process->instance : NULL;
    if (!instance || !resource->ops || !resource->ops->lock_description)
        return -LINUX_ENOSYS;
    KernelObjectId id = {0};
    int shared = resource->ops->lock_description(resource->metadata, kind == KERNEL_LOCK_POSIX ? NULL : &id);
    if (shared <= 0) return shared ? shared : -LINUX_ENOSYS;
    KernelStat stat;
    int error = stat_resource(resource, &stat);
    if (error) return error;
    KernelLockRecord request = {.file = {stat.dev, stat.ino}, .start = start, .end = end, .kind = kind,
                                .owner = kind == KERNEL_LOCK_POSIX ? (uint64_t)guest_fd_lock_owner(files->table, process->pid) :
                                         kernel_lock_description_owner(id),
                                .pid = kind == KERNEL_LOCK_POSIX ? process->pid : -1,
                                .lock_namespace = (uint16_t)resource->ops->lock_namespace};
    return kernel_instance_file_lock(instance, &request, mode, type, conflict, files->block);
}

// flock(2) `operation` on `file` for `process`: in the instance's table, the host's, or core/'s.
static int flock_file(KernelFiles *files, KernelProcess *process, GuestFileDescription *file, int operation) {
    const GuestFdResource *resource = guest_file_resource(file);
    KernelLockMode mode = operation & LINUX_LOCK_NB ? KERNEL_LOCK_TRY : KERNEL_LOCK_WAIT;
    int type = kernel_flock_type(operation);
    int result = lock_in_instance(files, process, resource, KERNEL_LOCK_FLOCK, mode, type, 0, INT64_MAX, NULL);
    if (result == -LINUX_ENOSYS && resource->ops && resource->ops->flock)
        result = resource->ops->flock(resource->metadata, operation);
    if (result == -LINUX_ENOSYS) {
        int64_t start = 0, end = INT64_MAX;
        result = kernel_file_lock(lock_file_id(resource), file, 1, mode, &type, &start, &end, files->block);
    }
    return result;
}

static int64_t sys_flock(KernelFiles *files, const uint64_t args[6]) {
    int fd = (int)args[0];
    GuestFileDescription *file;
    int error = use_file(files, fd, &file);
    if (error) return error;
    int flags = opened_file_flags(guest_file_resource(file));
    if (flags < 0) {
        guest_file_release(file);
        return flags;
    }
    int operation = (int)args[1];
    int kind = operation & ~LINUX_LOCK_NB;
    if (kind != LINUX_LOCK_SH && kind != LINUX_LOCK_EX && kind != LINUX_LOCK_UN) {
        guest_file_release(file);
        return -LINUX_EINVAL;
    }
    // A lock that has to wait parks (core/event/park.h); the call has changed nothing then.
    int was_open = kernel_park_open(kernel_current);
    int result = flock_file(files, calling_process(), file, operation);
    kernel_park_close(kernel_current, was_open);
    guest_file_release(file);
    return result;
}

// A record lock that core/ keeps: `request` as fcntl `command` gives it, made absolute.
static int lock_in_core(KernelFiles *files, KernelProcess *process, const GuestFdResource *resource,
                        const GuestFileDescription *file, int command, LinuxFlock *request, int *instance_pid) {
    int host_lock = resource->ops && resource->ops->lock;
    if (host_lock && !resource->ops->lock_description) {
        int result = resource->ops->lock(resource->metadata, command, request);
        if (result != -LINUX_ENOSYS) return result;
        host_lock = 0;
    }
    int64_t base = 0;
    if (request->whence == 1) { // SEEK_CUR
        base = resource->ops && resource->ops->lseek ? resource->ops->lseek(resource->metadata, 0, 1) : -LINUX_ESPIPE;
        if (base == -LINUX_ESPIPE) {
            // Pipe and socket positions stay at zero, which fcntl can use for a lock range.
            KernelStat status;
            if (!stat_resource(resource, &status) &&
                ((status.mode & MODE_TYPE) == MODE_FIFO || (status.mode & MODE_TYPE) == MODE_SOCKET))
                base = 0;
        }
        if (base < 0) return (int)base;
    } else if (request->whence == 2) { // SEEK_END
        KernelStat status;
        int error = stat_resource(resource, &status);
        if (error) return error;
        base = status.size;
    }
    int64_t start, end;
    int error = kernel_lock_range(request, base, &start, &end);
    if (error) return error;
    int ofd = command >= LINUX_F_OFD_GETLK;
    KernelLockMode mode = kernel_lock_mode(command);
    int type = request->type;
    KernelLockRecord found;
    int result = lock_in_instance(files, process, resource, ofd ? KERNEL_LOCK_OFD : KERNEL_LOCK_POSIX,
                                  mode, type, start, end, &found);
    if (result != -LINUX_ENOSYS) {
        *instance_pid = 1;
        if (mode == KERNEL_LOCK_TEST && (result == 0 || result == -LINUX_EAGAIN)) {
            kernel_lock_report(request, result ? &found : NULL);
            return 0;
        }
        return result;
    }
    if (host_lock) {
        result = resource->ops->lock(resource->metadata, command, request);
        if (result != -LINUX_ENOSYS) return result;
    }
    result = kernel_file_lock(lock_file_id(resource), ofd ? file : NULL, 0, mode, &type, &start, &end, files->block);
    if (!result && mode == KERNEL_LOCK_TEST) {
        // Every lock core/ records is an open file description's: Linux reports pid -1.
        KernelLockRecord conflict = {.start = start, .end = end, .pid = -1, .write = type == LINUX_F_WRLCK};
        kernel_lock_report(request, type == LINUX_F_UNLCK ? NULL : &conflict);
    }
    return result;
}

// F_GETLK, F_SETLK, F_SETLKW and their F_OFD_ forms, operating on a host-memory LinuxFlock.
int64_t kernel_files_fcntl_lock(KernelFiles *files, int fd, int command, LinuxFlock *lock) {
    if (!files || !files->table || !lock) return -LINUX_EBADF;
    const GuestFdResource *check = guest_fd_get(files->table, fd);
    int flags = opened_file_flags(check);
    if (flags < 0) return flags;
    LinuxFlock request = *lock;
    int testing = command == LINUX_F_GETLK || command == LINUX_F_OFD_GETLK;
    if (request.type != LINUX_F_RDLCK && request.type != LINUX_F_WRLCK && request.type != LINUX_F_UNLCK)
        return -LINUX_EINVAL;
    if ((testing && request.type == LINUX_F_UNLCK) || request.whence < 0 || request.whence > 2 ||
        (command >= LINUX_F_OFD_GETLK && request.pid))
        return -LINUX_EINVAL;
    GuestFileDescription *file = guest_fd_acquire(files->table, fd);
    const GuestFdResource *resource = guest_file_resource(file);
    int access = flags & KOPEN_ACCMODE;
    LinuxFlock answer = request;
    int result;
    int instance_pid = 0;
    if (!testing && ((request.type == LINUX_F_RDLCK && access == KOPEN_WRONLY) ||
                     (request.type == LINUX_F_WRLCK && access == KOPEN_RDONLY))) {
        result = -LINUX_EBADF; // a lock needs the access it guards
    } else {
        int was_open = testing ? 0 : kernel_park_open(kernel_current);
        result = lock_in_core(files, calling_process(), resource, file, command, &answer, &instance_pid);
        if (!testing) kernel_park_close(kernel_current, was_open);
    }
    if (!result && !testing && command < LINUX_F_OFD_GETLK && request.type != LINUX_F_UNLCK && kernel_current) {
        files->table->posix_lock_pid = guest_fd_lock_owner(files->table, kernel_current->process->pid);
        // A blocking request can complete after another thread closed or replaced its FD.
        if (guest_fd_file(files->table, fd) != file) {
            kernel_file_locks_close_fd(files->table, resource);
            result = -LINUX_EBADF;
        }
    }
    guest_file_release(file);
    if (result || !testing) return result;
    if (answer.type == LINUX_F_UNLCK) {
        request.type = LINUX_F_UNLCK;
        *lock = request;
        return 0;
    }
    if (!instance_pid && answer.pid > 0) answer.pid = kernel_pid_of_host(answer.pid);
    *lock = answer;
    return 0;
}

// F_GETLK, F_SETLK, F_SETLKW and their F_OFD_ forms, with the struct flock at `address`.
static int64_t sys_fcntl_lock(KernelFiles *files, const GuestMemory *memory, int fd, int flags,
                              int command, uint64_t address) {
    (void)flags;
    LinuxFlock request;
    if (get(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    int64_t result = kernel_files_fcntl_lock(files, fd, command, &request);
    int testing = command == LINUX_F_GETLK || command == LINUX_F_OFD_GETLK;
    if (result || !testing) return result;
    return put(memory, address, &request, sizeof(request));
}

// ---- Locks a snapshot saves ----------------------------------------------------------------------
//
// Where flock_file and lock_in_core took a lock, it is listed from: the instance's table, the
// host's (KernelFileOps.held_locks), or core/'s own.

int kernel_files_locks_held(KernelFiles *files, KernelProcess *process, const GuestFileDescription *file,
                            KernelHeldLock *held, size_t capacity) {
    const GuestFdResource *resource = guest_file_resource(file);
    const KernelFileOps *ops = resource->ops;
    size_t count = kernel_file_locks_held(file, held, capacity);
    size_t room = count < capacity ? capacity - count : 0;
    Instance *instance = process->instance;
    if (ops && ops->lock_description && instance && instance->file_locks && atomic_load(&instance->file_locks->used) &&
        ops->lock_description(resource->metadata, NULL) > 0) {
        // A description that holds a lock of its own has its instance identity already; asking
        // for it gives one to a description that does not, which then holds none.
        KernelObjectId id = {0};
        int shared = ops->lock_description(resource->metadata, &id);
        if (shared < 0) return shared;
        KernelStat stat;
        int error = stat_resource(resource, &stat);
        if (error) return error;
        count += kernel_instance_file_locks_held(instance, (KernelFileId){stat.dev, stat.ino}, ops->lock_namespace,
                                                 kernel_lock_description_owner(id),
                                                 guest_fd_lock_owner(files->table, process->pid), held + count,
                                                 room);
    } else if (ops && (ops->flock || ops->lock) && !ops->lock_description) {
        int listed = ops->held_locks ? ops->held_locks(resource->metadata, held + count, room) : -LINUX_ENOSYS;
        // A host that cannot tell leaves its locks unsaved (refactor/11-snapshot.md, "文件锁").
        if (listed > 0) count += (size_t)listed;
        else if (listed < 0 && listed != -LINUX_ENOSYS) return listed;
    }
    return count > INT32_MAX ? -LINUX_ENOLCK : (int)count;
}

int kernel_files_lock_retake(KernelFiles *files, KernelProcess *process, GuestFileDescription *file,
                             const KernelHeldLock *lock) {
    if (lock->start < 0 || lock->end < lock->start || lock->kind > KERNEL_LOCK_FLOCK) return -LINUX_EINVAL;
    if (lock->kind == KERNEL_LOCK_FLOCK)
        return flock_file(files, process, file, (lock->write ? LINUX_LOCK_EX : LINUX_LOCK_SH) | LINUX_LOCK_NB);
    LinuxFlock request = {.type = lock->write ? LINUX_F_WRLCK : LINUX_F_RDLCK, .whence = 0, .start = lock->start,
                          .len = lock->end == INT64_MAX ? 0 : lock->end - lock->start + 1};
    int instance_pid = 0;
    int command = lock->kind == KERNEL_LOCK_OFD ? LINUX_F_OFD_SETLK : LINUX_F_SETLK;
    int result = lock_in_core(files, process, guest_file_resource(file), file, command, &request, &instance_pid);
    if (!result && lock->kind == KERNEL_LOCK_POSIX)
        files->table->posix_lock_pid = guest_fd_lock_owner(files->table, process->pid);
    return result;
}

static int64_t fcntl_pipe_capacity(const GuestFdResource *resource, int resize, uint32_t requested) {
    KernelStat status;
    int error = stat_resource(resource, &status);
    if (error) return error;
    if ((status.mode & MODE_TYPE) != MODE_FIFO) return -LINUX_EBADF;

    uint32_t capacity = 0;
    if (resize) {
        if (requested > (UINT32_C(1) << 31)) return -LINUX_EINVAL;
        // Linux rounds to a power of two and needs at least one guest page.
        capacity = 4096;
        while (capacity < requested) capacity <<= 1;
    }
    if (!resource->ops || !resource->ops->pipe_capacity) return -LINUX_EOPNOTSUPP;
    return resource->ops->pipe_capacity(resource->metadata, capacity);
}

// Whether the file has no fasync operation, so that O_ASYNC is never set on it (KernelFileOps.no_fasync).
static int no_fasync(const GuestFdResource *resource) { return resource->ops && resource->ops->no_fasync; }

// File-level fcntl commands. core/syscall.c handles descriptor duplication and FD flags.
static int64_t sys_fcntl(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    enum { GETFL = 3, SETFL = 4, SETPIPE_SZ = 1031, GETPIPE_SZ = 1032 };
    int fd = (int)args[0];
    if (args[1] == GETFL) {
        // The one command of these that core/syscall.c runs under KSYS_LOCK_PATH.
        GuestFileDescription *file = guest_fd_acquire(files->table, fd);
        if (!file) return -LINUX_EBADF;
        int flags = guest_resource_open_flags(guest_file_resource(file));
        if (flags >= 0 && !(flags & KOPEN_PATH) && kernel_fasync_file_on(file)) flags |= (int)KOPEN_FASYNC;
        guest_file_release(file);
        return flags;
    }
    const GuestFdResource *resource = guest_fd_get(files->table, fd);
    if (!resource) return -LINUX_EBADF;
    int flags = guest_resource_open_flags(resource);
    if (flags < 0) return flags;
    if (flags & KOPEN_PATH) return -LINUX_EBADF;
    switch (args[1]) {
    case SETFL: {
        unsigned changeable = KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_FASYNC | KOPEN_DIRECT | KOPEN_NOATIME;
        // O_ASYNC: signal-driven I/O (core/fd/fasync.h), which the file's own flags need not keep;
        // never set on a file without it (KernelFileOps.no_fasync), as Linux's setfl ignores it.
        int async = (args[2] & KOPEN_FASYNC) != 0;
        if (no_fasync(resource)) {
            changeable &= ~(unsigned)KOPEN_FASYNC;
        } else if (kernel_current) {
            int error = kernel_fasync_set(kernel_current, files->table, fd, async);
            if (error) return error;
        }
        return set_open_flags(resource, ((unsigned)flags & ~changeable) | ((unsigned)args[2] & changeable));
    }
    case LINUX_F_SETOWN:
    case LINUX_F_GETOWN:
    case LINUX_F_SETOWN_EX:
    case LINUX_F_GETOWN_EX:
    case LINUX_F_SETSIG:
    case LINUX_F_GETSIG:
        if (!kernel_current) return args[1] == LINUX_F_SETOWN || args[1] == LINUX_F_GETOWN ? 0 : -LINUX_EINVAL;
        return kernel_fasync_fcntl(kernel_current, files->table, memory, fd, (unsigned)args[1], args[2]);
    case LINUX_F_SETLEASE:
    case LINUX_F_GETLEASE:
        return kernel_lease_fcntl(kernel_current, files->table, fd, (unsigned)args[1], args[2]);
    case LINUX_F_GETLK:
    case LINUX_F_SETLK:
    case LINUX_F_SETLKW:
    case LINUX_F_OFD_GETLK:
    case LINUX_F_OFD_SETLK:
    case LINUX_F_OFD_SETLKW:
        return sys_fcntl_lock(files, memory, fd, flags, (int)args[1], args[2]);
    case SETPIPE_SZ:
    case GETPIPE_SZ:
        return fcntl_pipe_capacity(resource, args[1] == SETPIPE_SZ, (uint32_t)args[2]);
    default:
        return resource->ops && resource->ops->fcntl
            ? resource->ops->fcntl(resource->metadata, (uint32_t)args[1], args[2]) : -LINUX_EINVAL;
    }
}

static void release_file(void *file);

// A socket, of whatever kind: what Linux's sock_ioctl serves (its stat says S_IFSOCK).
static int is_socket(const GuestFdResource *resource) {
    KernelStat status;
    return !stat_resource(resource, &status) && (status.mode & MODE_TYPE) == MODE_SOCKET;
}

// What the park keeps of a call's open files (kernel_call_file_use): one tag for each.
static const char call_file_tags[2];

// The call's file `which` that its parked run kept, NULL when it did not park with one.
static GuestFileDescription *parked_call_file(KernelTask *task, unsigned which) {
    assert(which < sizeof(call_file_tags));
    return kernel_park_again(task) ? kernel_park_reclaim(task, &call_file_tags[which]) : NULL;
}

int kernel_call_file_use(KernelTask *task, GuestFdTable *table, int fd, unsigned which, GuestFileDescription **out) {
    GuestFileDescription *parked = parked_call_file(task, which);
    if (parked) {
        *out = parked; // the reference the park kept
        return 0;
    }
    return guest_fd_use(table, fd, out);
}

int kernel_call_file_keep(KernelTask *task, unsigned which, GuestFileDescription *file) {
    assert(which < sizeof(call_file_tags));
    return kernel_park_keep(task, guest_file_retain(file), release_file, &call_file_tags[which]);
}

int64_t kernel_call_file_park(KernelTask *task, int was_open, GuestFileDescription *file, int64_t result) {
    kernel_park_close(task, was_open);
    if (result != KERNEL_PARK) return result;
    int error = kernel_call_file_keep(task, 0, file);
    return error ? error : result;
}

static int64_t device_ioctl(GuestFileDescription *description, const GuestMemory *memory,
                             uint32_t request, uint64_t argument) {
    KernelTask *task = kernel_current;
    const GuestFdResource *resource = guest_file_resource(description);
    int was_open = kernel_park_open(task);
    int64_t result = resource->ops->ioctl_guest(resource->metadata, memory, request, argument);
    result = kernel_call_file_park(task, was_open, description, result);
    guest_file_release(description);
    return result;
}

static int64_t sys_ioctl(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    // Requests passed to the file, with the size and direction of their argument in guest memory.
    // A size of 0 is a request whose argument is a value, which the file gets as a uint64_t.
    static const struct {
        uint32_t request, size;
        int output;
    } requests[] = {
        {KERNEL_TCGETS, 36, 1},    {KERNEL_TCSETS, 36, 0},    {KERNEL_TCSETSW, 36, 0},
        {KERNEL_TCSETSF, 36, 0},   {KERNEL_TCGETS2, 44, 1},   {KERNEL_TCSETS2, 44, 0},
        {KERNEL_TCSETSW2, 44, 0},  {KERNEL_TCSETSF2, 44, 0},  {KERNEL_TIOCGPGRP, 4, 1},  {KERNEL_TIOCSPGRP, 4, 0},
        {KERNEL_TIOCGWINSZ, 8, 1}, {KERNEL_TIOCSWINSZ, 8, 0}, {KERNEL_FIONREAD, 4, 1},
        {KERNEL_SIOCGSTAMP, 16, 1}, {KERNEL_SIOCGSTAMPNS, 16, 1},
        {KERNEL_SIOCGSTAMP_NEW, 16, 1}, {KERNEL_SIOCGSTAMPNS_NEW, 16, 1},
        {KERNEL_TIOCGSID, 4, 1},   {KERNEL_TIOCGPTN, 4, 1},   {KERNEL_TIOCSPTLCK, 4, 0},
        {KERNEL_TIOCMGET, 4, 1},   {KERNEL_TIOCOUTQ, 4, 1},   {KERNEL_SIOCATMARK, 4, 1},   {KERNEL_TIOCMSET, 4, 0},
        {KERNEL_TIOCMBIS, 4, 0},   {KERNEL_TIOCMBIC, 4, 0},   {KERNEL_TCFLSH, 0, 0},
        {KERNEL_TIOCEXCL, 0, 0},   {KERNEL_TIOCNXCL, 0, 0},
        {KERNEL_TIOCSBRK, 0, 0},   {KERNEL_TIOCCBRK, 0, 0},
        {KERNEL_TIOCSCTTY, 0, 0},  {KERNEL_TIOCNOTTY, 0, 0},  {KERNEL_TIOCGPTPEER, 0, 0},
        {KERNEL_TCSBRK, 0, 0},     {KERNEL_TCSBRKP, 0, 0},    {KERNEL_TCXONC, 0, 0},
        {KERNEL_TIOCGETD, 4, 1},   {KERNEL_TIOCSETD, 4, 0},   {KERNEL_TIOCGPTLCK, 4, 1},
        {KERNEL_TIOCPKT, 4, 0},    {KERNEL_TIOCGPKT, 4, 1},
        {LINUX_PERF_IOC_ENABLE, 0, 0}, {LINUX_PERF_IOC_DISABLE, 0, 0},
        {LINUX_PERF_IOC_RESET, 0, 0}, {LINUX_PERF_IOC_SET_OUTPUT, 0, 0},
        {LINUX_PERF_IOC_SET_FILTER, 0, 0}, {LINUX_PERF_IOC_ID, 8, 1},
        {LINUX_PERF_IOC_REFRESH, 0, 0}, {LINUX_PERF_IOC_PERIOD, 8, 0}, {LINUX_PERF_IOC_PAUSE_OUTPUT, 0, 0},
        {KERNEL_FUSE_DEV_IOC_CLONE, 4, 0}, {KERNEL_FUSE_DEV_IOC_BACKING_OPEN, 16, 0},
        {KERNEL_FUSE_DEV_IOC_BACKING_CLOSE, 4, 0},
        {KERNEL_NS_GET_USERNS, 0, 0}, {KERNEL_NS_GET_PARENT, 0, 0},
        {KERNEL_NS_GET_NSTYPE, 0, 0}, {KERNEL_NS_GET_OWNER_UID, 4, 1},
    };
    uint32_t request = (uint32_t)args[1];
    GuestFileDescription *parked = parked_call_file(kernel_current, 0);
    if (parked) return device_ioctl(parked, memory, request, args[2]);
    int fd = (int)args[0];
    const GuestFdResource *resource = guest_fd_get(files->table, fd);
    int current = opened_file_flags(resource);
    if (current < 0) return current;
    switch (request) {
    case KERNEL_FIOCLEX: return guest_fd_set_flags(files->table, fd, GUEST_FD_CLOEXEC);
    case KERNEL_FIONCLEX: return guest_fd_set_flags(files->table, fd, 0);
    case KERNEL_FIONBIO: {
        int32_t enable;
        if (get(memory, args[2], &enable, sizeof(enable))) return -LINUX_EFAULT;
        unsigned flags = enable ? (unsigned)current | KOPEN_NONBLOCK : (unsigned)current & ~KOPEN_NONBLOCK;
        return set_open_flags(resource, flags);
    }
    case KERNEL_FIOASYNC: { // O_ASYNC, as fcntl's F_SETFL sets it (nginx's channels to its workers)
        int32_t enable;
        if (get(memory, args[2], &enable, sizeof(enable))) return -LINUX_EFAULT;
        // A file without fasync never has O_ASYNC: setting it is ENOTTY (Linux's ioctl_fioasync).
        if (no_fasync(resource)) return enable ? -LINUX_ENOTTY : 0;
        if (kernel_current) {
            int error = kernel_fasync_set(kernel_current, files->table, fd, enable != 0);
            if (error) return error;
        }
        unsigned flags = enable ? (unsigned)current | KOPEN_FASYNC : (unsigned)current & ~KOPEN_FASYNC;
        return set_open_flags(resource, flags);
    }
    // A socket's owner by ioctl, as fcntl's F_SETOWN and F_GETOWN (core/fd/fasync.h) set and read it;
    // on any other file these are not ioctls of its.
    case KERNEL_FIOSETOWN:
    case KERNEL_SIOCSPGRP:
        if (is_socket(resource) && kernel_current) {
            int32_t owner;
            if (get(memory, args[2], &owner, sizeof(owner))) return -LINUX_EFAULT;
            return kernel_fasync_fcntl(kernel_current, files->table, memory, fd, LINUX_F_SETOWN, (uint64_t)(int64_t)owner);
        }
        break;
    case KERNEL_FIOGETOWN:
    case KERNEL_SIOCGPGRP:
        if (is_socket(resource) && kernel_current) {
            // The owner, a group's as its id negated, as F_GETOWN answers it: never an error here.
            int32_t value = (int32_t)kernel_fasync_fcntl(kernel_current, files->table, memory, fd, LINUX_F_GETOWN, 0);
            return put(memory, args[2], &value, sizeof(value)) ? -LINUX_EFAULT : 0;
        }
        break;
    }
    // Generic descriptor controls and read-only terminal geometry do not require a vnode ioctl grant.
    if (request != KERNEL_FIONREAD && request != KERNEL_TIOCGWINSZ && resource->kind != GUEST_FILE_SOCKET) {
        int error = policy_fd(files, KERNEL_POLICY_IOCTL, fd);
        if (error) return error;
    }
    if (resource->ops && resource->ops->ioctl_guest) {
        GuestFileDescription *description = guest_fd_acquire(files->table, fd);
        return description ? device_ioctl(description, memory, request, args[2]) : -LINUX_EBADF;
    }
    if (kernel_ashmem_file(resource)) return kernel_ashmem_ioctl(resource, memory, request, args[2]);
    if (kernel_camera_file(resource)) return kernel_camera_ioctl(resource, memory, request, args[2]);
    if (kernel_audio_file(resource)) return kernel_audio_ioctl(resource, memory, request, args[2]);
    if (kernel_gpu_file(resource)) {
        int was_open = kernel_park_open(kernel_current);
        int64_t gpu_result = kernel_gpu_ioctl(resource, memory, files->table, request, args[2]);
        kernel_park_close(kernel_current, was_open);
        return gpu_result;
    }
    // TIOCGPTPEER makes a descriptor: the core's pseudo-terminals answer it with the caller's table.
    if (request == KERNEL_TIOCGPTPEER && kernel_pty_file(resource)) return kernel_pty_open_peer(resource, args[2], files->table);
    // The interface ioctls, which any socket answers, from the guest's network identity.
    if (kernel_net_ioctl_request(request)) {
        KernelStat status;
        if (!resource->ops || !resource->ops->stat || resource->ops->stat(resource->metadata, &status) ||
            (status.mode & 0170000u) != 0140000u)
            return -LINUX_ENOTTY;
        unsigned access = kernel_policy_operation(KERNEL_POLICY_LINK_ADDRESS) ? KERNEL_NET_HIDE_LINK : 0;
        if (kernel_cred_capable(caller(), KERNEL_CAP_NET_ADMIN)) access |= KERNEL_NET_ADMIN;
        return kernel_net_ioctl(kernel_current->process->instance, memory, request, args[2], access);
    }
    // Job control on the process table's terminals (core/task/sys_process.h, "Terminals"), in guest
    // ids; other terminals answer these themselves.
    switch (request) {
    case KERNEL_TIOCSPGRP: case KERNEL_TIOCGPGRP: case KERNEL_TIOCSCTTY: case KERNEL_TIOCNOTTY: case KERNEL_TIOCGSID: {
        int32_t value = 0;
        if (request == KERNEL_TIOCSPGRP && get(memory, args[2], &value, sizeof(value))) return -LINUX_EFAULT;
        int64_t result = kernel_terminal_ioctl(kernel_current, resource, request, &value);
        if (result == -LINUX_ENOSYS) break;
        if (!result && (request == KERNEL_TIOCGPGRP || request == KERNEL_TIOCGSID) &&
            put(memory, args[2], &value, sizeof(value)))
            return -LINUX_EFAULT;
        return result;
    }
    case KERNEL_TCSETS: case KERNEL_TCSETSW: case KERNEL_TCSETSF:
    case KERNEL_TCSETS2: case KERNEL_TCSETSW2: case KERNEL_TCSETSF2: {
        int error = kernel_terminal_access(kernel_current, resource, KERNEL_TERMINAL_CHANGE);
        if (error) return error;
        break;
    }
    }
    // PIDFD_GET_INFO, an extensible request: its size is the caller's struct's, the first
    // version's or more, and the file answers the first version (LinuxPidfdInfo), of which the caller
    // gets as much as its size holds and zeros past it, as Linux's copy_struct_to_user. The file
    // reads the mask the caller asks with, and gets no buffer (NULL) when the caller gave none.
    enum { IOC_SIZE_SHIFT = 16, IOC_SIZE_MASK = 0x3fffu << IOC_SIZE_SHIFT };
    if ((request & ~IOC_SIZE_MASK) == (KERNEL_PIDFD_GET_INFO & ~IOC_SIZE_MASK) &&
        (request & IOC_SIZE_MASK) >> IOC_SIZE_SHIFT >= sizeof(LinuxPidfdInfo)) {
        if (!resource->ops || !resource->ops->ioctl) return -LINUX_ENOTTY;
        if (!args[2]) return resource->ops->ioctl(resource->metadata, KERNEL_PIDFD_GET_INFO, NULL);
        LinuxPidfdInfo info = {0};
        if (get(memory, args[2], &info.mask, sizeof(info.mask))) return -LINUX_EFAULT;
        int64_t result = resource->ops->ioctl(resource->metadata, KERNEL_PIDFD_GET_INFO, &info);
        if (result < 0) return result;
        size_t size = (request & IOC_SIZE_MASK) >> IOC_SIZE_SHIFT;
        static const unsigned char zeros[64];
        if (put(memory, args[2], &info, sizeof(info))) return -LINUX_EFAULT;
        for (size_t done = sizeof(info); done < size; done += sizeof(zeros)) {
            size_t piece = size - done < sizeof(zeros) ? size - done : sizeof(zeros);
            if (put(memory, args[2] + done, zeros, piece)) return -LINUX_EFAULT;
        }
        return result;
    }
    for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        if (requests[i].request != request) continue;
        if (!resource->ops || !resource->ops->ioctl) return -LINUX_ENOTTY;
        if (!requests[i].size) {
            uint64_t value = args[2];
            return resource->ops->ioctl(resource->metadata, request, &value);
        }
        unsigned char argument[64] = {0};
        if (!requests[i].output && get(memory, args[2], argument, requests[i].size)) return -LINUX_EFAULT;
        // An output is written once the file answered, as Linux's drivers put_user theirs: a file
        // that does not know the request says so (ENOTTY) whatever the pointer. These requests
        // only read state, so a fault after the answer changes nothing.
        int64_t result = resource->ops->ioctl(resource->metadata, request, argument);
        if (result >= 0 && requests[i].output && put(memory, args[2], argument, requests[i].size))
            return -LINUX_EFAULT;
        return result;
    }
    return -LINUX_ENOTTY;
}

// ---- Extended attributes ------------------------------------------------------------------------

// The file an xattr call names (args[0] and args[5], KFILE_XATTR_*). A descriptor is named by the
// path its mount describes it by (KernelFsOps.describe_file): one no mount describes has none.
static int xattr_file(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6],
                      KernelPath *path, int *nofollow) {
    char name[KERNEL_PATH_MAX];
    int error;
    uint64_t form = args[5] & KFILE_XATTR_FORM_MASK;
    *nofollow = form == KFILE_XATTR_LINK;
    if (form == KFILE_XATTR_FD) {
        GuestFileDescription *desc;
        int fd_err = use_file(files, (int)args[0], &desc);
        if (fd_err) return fd_err;
        int desc_err = kernel_files_describe_file(files, guest_file_resource(desc), name, sizeof(name));
        guest_file_release(desc);
        if (desc_err) return -LINUX_EOPNOTSUPP;
        *nofollow = 1;
    } else if ((error = guest_copy_string(memory, args[0], name, sizeof(name)))) {
        return error;
    }
    unsigned flags = *nofollow ? KERNEL_PATH_ENTRY : KERNEL_PATH_FOLLOW;
    return kernel_path_resolve(files, KERNEL_AT_FDCWD, name, flags, path);
}

static int64_t get_open_xattr(KernelFiles *files, const GuestFdResource *file, const char *name,
                             void *buffer, size_t size) {
    int error = policy_open_file(files, KERNEL_POLICY_READ_XATTR, file, NULL, name);
    if (error) return error;
    if (!file->ops || !file->ops->getxattr) return -LINUX_EOPNOTSUPP;
    KernelStat status;
    error = stat_resource(file, &status);
    if (!error) error = kernel_cred_permission(caller(), status.mode, status.uid, status.gid, KERNEL_MAY_READ);
    if (error) return error;
    return file->ops->getxattr(file->metadata, name, buffer, size);
}

static int64_t get_path_xattr(KernelFiles *files, const KernelPath *path, const char *name,
                             void *buffer, size_t size) {
    int nofollow = 1;
    int error = policy_metadata_path(KERNEL_POLICY_READ_XATTR, path, &nofollow, name);
    if (error) return error;
    const KernelFsOps *ops = path->mount->ops;
    if (ops->getxattr)
        return ops->getxattr(path->mount->fs, path->node, path->rest, nofollow, name, buffer, size);

    KernelOpened opened;
    unsigned flags = KOPEN_PATH | KOPEN_NOFOLLOW | KOPEN_NONBLOCK;
    if (path->trailing_slash) flags |= KOPEN_DIRECTORY;
    error = open_resolved(path, flags, &opened);
    if (error) return error;
    int64_t result = get_open_xattr(files, kernel_opened_resource(&opened), name, buffer, size);
    kernel_opened_release(&opened);
    return result;
}

static int xattr_name(const GuestMemory *memory, uint64_t address, char *out) {
    int error = guest_copy_string(memory, address, out, KXATTR_NAME_MAX + 1);
    if (error == -LINUX_ENAMETOOLONG || (!error && !*out)) return -LINUX_ERANGE;
    return error;
}

// A setxattr or removexattr of security.capability on the file with stat `status`: CAP_SETFCAP
// over it, and a set's value as the file system keeps it (kernel_cred_file_caps_set).
static int fcaps_write(KernelFileCall op, const KernelStat *status, unsigned char *value, size_t *size) {
    return op == KFILE_SETXATTR ? kernel_cred_file_caps_set(kernel_current, status, value, size)
                                : kernel_cred_file_caps_remove(kernel_current, status);
}

static const char unprefixed_xattr_prefix[] = "user.guest.";

static int xattr_unprefixed_map(const char *name, char out[KXATTR_NAME_MAX + 1]) {
    if (!strncmp(name, "user.", 5) || !strncmp(name, "security.", 9) ||
        !strncmp(name, "system.", 7) || !strncmp(name, "trusted.", 8))
        return 0;
    size_t plen = sizeof(unprefixed_xattr_prefix) - 1;
    size_t nlen = strlen(name);
    if (plen + nlen > KXATTR_NAME_MAX) return 0;
    memcpy(out, unprefixed_xattr_prefix, plen);
    memcpy(out + plen, name, nlen + 1);
    return 1;
}

static int64_t xattr_path_apply(KernelFiles *files, const KernelPath *path, int nofollow, KernelFileCall op,
                                const char *name, unsigned char *buffer, size_t size, int flags) {
    const KernelFsOps *ops = path->mount->ops;
    void *fs = path->mount->fs;
    switch (op) {
    case KFILE_SETXATTR:
        if (read_only(path)) return -LINUX_EROFS;
        return ops->setxattr ? ops->setxattr(fs, path->node, path->rest, nofollow, name, buffer, size, flags)
                             : -LINUX_EOPNOTSUPP;
    case KFILE_GETXATTR:
        return get_path_xattr(files, path, name, buffer, size);
    case KFILE_LISTXATTR:
        return ops->listxattr ? ops->listxattr(fs, path->node, path->rest, nofollow, (char *)buffer, size)
                              : -LINUX_EOPNOTSUPP;
    default:
        if (read_only(path)) return -LINUX_EROFS;
        return ops->removexattr ? ops->removexattr(fs, path->node, path->rest, nofollow, name)
                                : -LINUX_EOPNOTSUPP;
    }
}

// An attribute call on the file args[0] names (a descriptor, or a path with args[5]), with its
// name and value or list already in core's memory (`buffer`, `size`).
// `fcaps`: the call is on security.capability, whose set or removal asks CAP_SETFCAP over the file
// and rewrites a set's value (which has room for KERNEL_FCAPS_MAX) as the file system is to keep it
// (kernel_cred_file_caps_set), once the file is found and before it is changed.
static int64_t xattr_at(KernelFiles *files, const GuestMemory *memory, KernelFileCall op, const uint64_t args[6],
                        const char *name, unsigned char *buffer, size_t size, int fcaps) {
    int64_t result;
    const int writing = op == KFILE_SETXATTR || op == KFILE_REMOVEXATTR;
    const int restricted = writing && policy_named_path(KERNEL_POLICY_WRITE_XATTR, NULL, 0, name);
    const int restricted_list = op == KFILE_LISTXATTR && policy_path(KERNEL_POLICY_READ_XATTR, NULL, 0);
    // These attributes may change an ACL on the filesystem backing the guest path.
    const int acl = writing && (!strcmp(name, "com.apple.system.Security") ||
        !strcmp(name, "system.posix_acl_access") || !strcmp(name, "system.posix_acl_default"));
    const int restricted_acl = acl && policy_path(KERNEL_POLICY_WRITE_ACL, NULL, 0);
    const int unprefixed_fallback = (args[5] & KFILE_XATTR_UNPREFIXED) && !fcaps && op != KFILE_LISTXATTR;
    if ((args[5] & KFILE_XATTR_FORM_MASK) == KFILE_XATTR_FD) {
        GuestFileDescription *desc;
        int fd_err = use_file(files, (int)args[0], &desc);
        if (fd_err) return fd_err;
        const GuestFdResource *file = guest_file_resource(desc);
        if (op == KFILE_GETXATTR && file->ops && file->ops->getxattr) {
            result = get_open_xattr(files, file, name, buffer, size);
            char mapped[KXATTR_NAME_MAX + 1];
            if (unprefixed_fallback && result == -LINUX_EOPNOTSUPP && xattr_unprefixed_map(name, mapped))
                result = get_open_xattr(files, file, mapped, buffer, size);
            guest_file_release(desc);
            return result;
        }
        if (writing && kernel_files_read_only(files, file)) {
            guest_file_release(desc);
            return -LINUX_EROFS;
        }
        result = policy_open_file(files, writing ? KERNEL_POLICY_WRITE_XATTR
                                                         : KERNEL_POLICY_READ_XATTR, file, NULL, name);
        if (!result && restricted_acl)
            result = policy_open_file(files, KERNEL_POLICY_WRITE_ACL, file, NULL, NULL);
        if (!result && fcaps && writing && file->ops && file->ops->xattr) {
            KernelStat status;
            result = stat_resource(file, &status);
            if (!result) result = fcaps_write(op, &status, buffer, &size);
        }
        if (result) {
            guest_file_release(desc);
            return result;
        }
        if (file->ops && file->ops->xattr) {
            KernelXattrOperation operation = op == KFILE_SETXATTR ? KXATTR_SET : op == KFILE_GETXATTR ? KXATTR_GET
                                           : op == KFILE_LISTXATTR ? KXATTR_LIST : KXATTR_REMOVE;
            // An ACL is the file's mode too, which the path cache keeps; other attributes it does not.
            KernelStat status;
            KernelChange change = {0};
            int cached = acl && !stat_resource(file, &status);
            if (cached) kernel_files_file_changing(&status, &change);
            result = file->ops->xattr(file->metadata, operation, name, buffer, size, (unsigned)args[4]);
            char mapped[KXATTR_NAME_MAX + 1];
            if (unprefixed_fallback && result == -LINUX_EOPNOTSUPP && xattr_unprefixed_map(name, mapped)) {
                int64_t perr = policy_open_file(files, writing ? KERNEL_POLICY_WRITE_XATTR
                                                               : KERNEL_POLICY_READ_XATTR, file, NULL, mapped);
                result = perr ? perr : file->ops->xattr(file->metadata, operation, mapped, buffer, size, (unsigned)args[4]);
            }
            if (cached) kernel_files_file_changed(&status);
            kernel_change_end(&change);
            guest_file_release(desc);
            return result;
        }
        guest_file_release(desc);
    }
    KernelPath path;
    int nofollow;
    int error = xattr_file(files, memory, args, &path, &nofollow);
    if (error) return error;
    if (restricted) error = policy_metadata_path(KERNEL_POLICY_WRITE_XATTR, &path, &nofollow, name);
    if (!error && restricted_acl) error = policy_metadata_path(KERNEL_POLICY_WRITE_ACL, &path, &nofollow, NULL);
    if (!error && restricted_list) error = policy_metadata_path(KERNEL_POLICY_READ_XATTR, &path, &nofollow, NULL);
    if (error) {
        kernel_path_release(&path);
        return error;
    }
    if (fcaps && writing && !read_only(&path)) {
        KernelStat status;
        error = stat_resolved(&path, nofollow, &status);
        if (!error) error = fcaps_write(op, &status, buffer, &size);
        if (error) {
            kernel_path_release(&path);
            return error;
        }
    }
    KernelChange change = {0};
    if (acl) kernel_path_changing(&path, &change);
    result = xattr_path_apply(files, &path, nofollow, op, name, buffer, size, (int)args[4]);
    // Guests whose personality allows unprefixed xattr names (e.g. com.apple.*) fail with
    // EOPNOTSUPP on Linux hosts because Linux VFS requires a namespace prefix; retry under
    // "user.guest." on the already-resolved path so missing attrs return ENODATA without a second walk.
    char mapped[KXATTR_NAME_MAX + 1];
    if (unprefixed_fallback && result == -LINUX_EOPNOTSUPP && xattr_unprefixed_map(name, mapped)) {
        int map_err = writing && policy_named_path(KERNEL_POLICY_WRITE_XATTR, NULL, 0, mapped)
                          ? policy_metadata_path(KERNEL_POLICY_WRITE_XATTR, &path, &nofollow, mapped)
                          : 0;
        result = map_err ? map_err : xattr_path_apply(files, &path, nofollow, op, mapped, buffer, size, (int)args[4]);
    }
    if (acl) kernel_path_change_end(&path, &change);
    kernel_path_release(&path);
    return result;
}

// security.capability (core/task/cred.h), as Linux's commoncap does it around every file system,
// with the rules of core/task/sys_cred.h: a value is taken only from a caller with CAP_SETFCAP over
// the file, revision 2 or 3, and kept with its root id canonical (cap_convert_nscap); read back as
// the reader sees it (cap_inode_getsecurity); removing it takes CAP_SETFCAP too
// (cap_inode_removexattr).
static int64_t fcaps_xattr(KernelFiles *files, const GuestMemory *memory, KernelFileCall op, const uint64_t args[6],
                           unsigned char *buffer, size_t size) {
    if (op == KFILE_REMOVEXATTR) return xattr_at(files, memory, op, args, KERNEL_FCAPS_XATTR, buffer, size, 1);
    unsigned char value[KERNEL_FCAPS_MAX];
    if (op == KFILE_SETXATTR) {
        if (size != KERNEL_FCAPS_SIZE_V2 && size != KERNEL_FCAPS_SIZE_V3) return -LINUX_EINVAL;
        memcpy(value, buffer, size);
        return xattr_at(files, memory, op, args, KERNEL_FCAPS_XATTR, value, size, 1);
    }
    // Read whole, converted, then as much as the caller asked for.
    int64_t got = xattr_at(files, memory, op, args, KERNEL_FCAPS_XATTR, value, sizeof(value), 1);
    if (got == -LINUX_ERANGE) got = -LINUX_EINVAL; // a stored value longer than any revision
    if (got < 0) return got;
    int64_t length = kernel_cred_file_caps_get(kernel_current, value, (size_t)got);
    if (length < 0) return length;
    if (size && (size_t)length > size) return -LINUX_ERANGE;
    if (size) memcpy(buffer, value, (size_t)length);
    return length;
}

static int64_t sys_xattr(KernelFiles *files, const GuestMemory *memory, KernelFileCall op, const uint64_t args[6]) {
    char name[KXATTR_NAME_MAX + 1] = "";
    int error = op == KFILE_LISTXATTR ? 0 : xattr_name(memory, args[1], name);
    if (error) return error;
    // Where the value or list goes or comes from, and its size.
    uint64_t address = op == KFILE_LISTXATTR ? args[1] : args[2];
    size_t size = (size_t)(op == KFILE_LISTXATTR ? args[2] : args[3]);
    if (op == KFILE_SETXATTR && size > KXATTR_VALUE_MAX) return -LINUX_E2BIG;
    if (op == KFILE_SETXATTR && (args[4] & ~(uint64_t)(KXATTR_CREATE | KXATTR_REPLACE)))
        return -LINUX_EINVAL;
    if (op != KFILE_SETXATTR && size > KXATTR_VALUE_MAX) size = KXATTR_VALUE_MAX;
    unsigned char stack_buf[512];
    unsigned char *heap_buf = NULL;
    unsigned char *buffer = NULL;
    if (op != KFILE_REMOVEXATTR) {
        if (size <= sizeof(stack_buf)) {
            buffer = stack_buf;
        } else {
            heap_buf = malloc(size);
            if (!heap_buf) return -LINUX_ENOMEM;
            buffer = heap_buf;
        }
    }
    if (op == KFILE_SETXATTR && size && get(memory, address, buffer, size)) {
        free(heap_buf);
        return -LINUX_EFAULT;
    }
    // The attribute that records a host file's owner is the kernel's, not the guest's (core/fd/owner.h).
    // Rootless storage labels can only be applied via the sandbox MAC syscall, not set/removed directly.
    if (!strcmp(name, KERNEL_OWNER_XATTR)) {
        free(heap_buf);
        return op == KFILE_GETXATTR ? -LINUX_ENODATA : -LINUX_EPERM;
    }
    if (!strcmp(name, "com.apple.rootless") && (op == KFILE_SETXATTR || op == KFILE_REMOVEXATTR)) {
        free(heap_buf);
        return -LINUX_EPERM;
    }
    int64_t result = !strcmp(name, KERNEL_FCAPS_XATTR) ? fcaps_xattr(files, memory, op, args, buffer, size)
                                                        : xattr_at(files, memory, op, args, name, buffer, size, 0);
    if ((args[5] & KFILE_XATTR_UNPREFIXED) && op == KFILE_LISTXATTR && result > 0 && size) {
        size_t plen = sizeof(unprefixed_xattr_prefix) - 1;
        size_t out_len = 0;
        size_t src = 0;
        size_t total = (size_t)result <= size ? (size_t)result : size;
        while (src < total) {
            size_t len = strnlen((const char *)buffer + src, total - src);
            if (src + len >= total) break;
            const char *entry = (const char *)buffer + src;
            size_t entry_len = len + 1;
            if (len > plen && !memcmp(entry, unprefixed_xattr_prefix, plen)) {
                entry += plen;
                entry_len -= plen;
            }
            memmove(buffer + out_len, entry, entry_len);
            out_len += entry_len;
            src += len + 1;
        }
        result = (int64_t)out_len;
    }
    if (result > 0 && size && (op == KFILE_GETXATTR || op == KFILE_LISTXATTR)) {
        if ((size_t)result > size) result = -LINUX_ERANGE;
        else if (put(memory, address, buffer, (size_t)result)) result = -LINUX_EFAULT;
    }
    free(heap_buf);
    return result;
}

// ---- Copies between open files ----------------------------------------------------------------------
//
// sendfile, copy_file_range and fadvise64, for every file on every host, as Linux answers them:
// core/ checks what Linux checks, then reads the one open file and writes the other in the worker,
// through one buffer, without a trip through the guest (a program that falls back to read and
// write makes two calls per chunk, and a buffer of its own). Where both are files of a host that
// copies between them itself (KernelFileOps.copy_range: Linux's copy_file_range), the host does,
// its kernel moving the bytes or sharing the blocks.

enum {
    COPY_CHUNK = 64 * 1024,
    COPY_MAX = 0x7ffff000, // Linux's MAX_RW_COUNT: the most one call moves
};

// One end of a copy: an open file, and where in it: at *offset (moved on by what is copied), or,
// with no offset, at its position, which the copy holds (guest_file_position_lock) where Linux does.
//
// splice and tee say more of an end. `wait`: whether it waits for its file, as a read or write of it
// does (COPY_WAITS), only before the copy has moved anything (COPY_WAITS_FIRST: the pipe end of a
// splice, which waits for data or room once), or never (COPY_NO_WAIT). `take`, of a source that is
// a pipe: its bytes stay in it until written (COPY_PEEK_DROP), so that a short write leaves the rest
// where it was, as Linux's splice moves the pipe's buffers; or stay there (COPY_PEEK: tee).
typedef enum { COPY_WAITS, COPY_WAITS_FIRST, COPY_NO_WAIT } CopyWait;
typedef enum { COPY_READ, COPY_PEEK_DROP, COPY_PEEK } CopyTake;

typedef struct {
    GuestFileDescription *file;
    const GuestFdResource *resource;
    int64_t *offset;
    CopyWait wait;
    CopyTake take;
} CopyEnd;

static int copy_waits(const CopyEnd *end, size_t done) {
    return end->wait == COPY_WAITS || (end->wait == COPY_WAITS_FIRST && !done);
}

// Reads from the source what comes after the `done` bytes the copy has moved.
static int64_t copy_read(const KernelFiles *files, const CopyEnd *from, void *buffer, size_t length, size_t done) {
    const GuestFdResource *resource = from->resource;
    if (from->take == COPY_PEEK && done) // tee's later chunks: past what it copied, without a wait
        return resource->ops->pipe_peek(resource->metadata, buffer, length, done);
    if (from->take != COPY_READ)
        return kernel_file_transfer(*resource, KERNEL_FILE_PEEK, buffer, length, copy_waits(from, done),
                                    files->block);
    if (!from->offset)
        return kernel_file_transfer(*resource, KERNEL_FILE_READ, buffer, length, copy_waits(from, done),
                                    files->block);
    int64_t got = resource->ops->pread(resource->metadata, buffer, length, *from->offset);
    if (got > 0) *from->offset += got;
    return got;
}

static int64_t copy_write(const KernelFiles *files, const CopyEnd *to, const void *buffer, size_t length,
                          size_t done) {
    if (!to->offset) {
        int64_t written = kernel_file_transfer(*to->resource, KERNEL_FILE_WRITE, (void *)buffer, length,
                                               copy_waits(to, done), files->block);
        // What a pseudo-terminal's master types may signal its foreground group.
        if (written > 0) kernel_terminal_typed(kernel_current, to->resource, buffer, (size_t)written);
        return written;
    }
    int64_t put_count = to->resource->ops->pwrite(to->resource->metadata, buffer, length, *to->offset);
    if (put_count > 0) *to->offset += put_count;
    return put_count;
}

// Read `back` bytes that were not written: the source's offset or position goes back by them, so
// that it has moved by what the copy moved, as Linux's. A pipe's bytes were never taken.
static void copy_unread(const CopyEnd *from, size_t back) {
    if (from->take != COPY_READ) return;
    if (from->offset) *from->offset -= (int64_t)back;
    else if (from->resource->ops->lseek) from->resource->ops->lseek(from->resource->metadata, -(int64_t)back, 1);
}

// How much of a chunk the copy may read: into a pipe, from a source that cannot put back what the
// pipe does not take (a socket, a terminal), no more than the pipe has room for, as Linux's splice
// reads into the pipe's free buffers. A source with an offset or a position puts back; a pipe's
// bytes stay where they were (COPY_PEEK_DROP). 0 or the room's error (EAGAIN: full, EPIPE).
static int64_t copy_bound(const KernelFiles *files, const CopyEnd *from, const CopyEnd *to, size_t *want,
                          size_t done) {
    const KernelFileOps *ops = to->resource->ops;
    if (!ops->pipe_room || from->take != COPY_READ || from->offset || from->resource->ops->lseek) return 0;
    int64_t room = kernel_file_transfer(*to->resource, KERNEL_FILE_ROOM, NULL, 0, copy_waits(to, done),
                                        files->block);
    if (room < 0) return room;
    if ((uint64_t)room < *want) *want = (size_t)room;
    return 0;
}

// Two pipes of one kind (KernelFileOps.pipe_link): Linux's do_tee and splice_pipe_to_pipe. It waits,
// as the pipe ends wait, for bytes in the source and then for room in the target, and links what
// both allow under both pipes' locks at once: no reader or writer of either comes between what it
// sees and what it moves. One between the waits and the link can leave it nothing to do (EAGAIN):
// it waits again, as Linux's does after its own prep, unless an end does not wait.
static int64_t copy_linked(const KernelFiles *files, const CopyEnd *from, const CopyEnd *to, size_t length) {
    const GuestFdResource *source = from->resource, *target = to->resource;
    for (;;) {
        unsigned char probe;
        int64_t ready = kernel_file_transfer(*source, KERNEL_FILE_PEEK, &probe, 1, copy_waits(from, 0), files->block);
        if (ready <= 0) return ready;
        ready = kernel_file_transfer(*target, KERNEL_FILE_ROOM, NULL, 0, copy_waits(to, 0), files->block);
        if (ready < 0) return ready;
        int64_t linked = source->ops->pipe_link(source->metadata, target->metadata, length, from->take == COPY_PEEK_DROP);
        if (linked != -LINUX_EAGAIN || !copy_waits(from, 0) || !copy_waits(to, 0)) return linked;
    }
}

// Copies up to `length` bytes, in the host where it can, else chunk by chunk: what was copied, or
// the error of the first chunk. Stops at the end of the source, at a short write (a nonblocking
// pipe or socket that is full), and between chunks for a signal to deliver.
//
// A write that waits for room (a pipe, a terminal) parks where the call may (core/event/park.h), as
// a blocking write does (transfer_at_position): what was read and not written goes back to the
// source, what earlier runs of the call (`already`) and this one copied is recorded, and the call
// returns KERNEL_PARK, to go on from there when it runs again (copy_parking).
static int64_t copy_between(const KernelFiles *files, const CopyEnd *from, const CopyEnd *to, size_t length,
                            int64_t already) {
    const KernelFileOps *ops = from->resource->ops;
    if (ops == to->resource->ops && ops->copy_range) {
        int64_t copied = ops->copy_range(from->resource->metadata, from->offset, to->resource->metadata, to->offset,
                                         length);
        if (copied != -LINUX_EXDEV) return copied;
    }
    if (from->take != COPY_READ && ops == to->resource->ops && ops->pipe_link)
        return copy_linked(files, from, to, length);
    // A regular file's short read is no end: the copy reads on until a read finds none, as Linux's
    // splice_direct_to_actor (a file copied into itself grows as it is read). Other sources end it.
    KernelStat source;
    int to_end = from->take == COPY_READ && !stat_resource(from->resource, &source) &&
                 (source.mode & MODE_TYPE) == MODE_REGULAR;
    size_t chunk = length < COPY_CHUNK ? length : COPY_CHUNK, done = 0;
    unsigned char *buffer = kernel_call_alloc(chunk);
    if (!buffer) return -LINUX_ENOMEM;
    int64_t error = 0;
    while (done < length) {
        if (done && kernel_current && kernel_signal_deliverable(kernel_current)) break;
        size_t want = length - done < chunk ? length - done : chunk;
        if ((error = copy_bound(files, from, to, &want, done))) break;
        int64_t got = copy_read(files, from, buffer, want, done);
        if (got <= 0) {
            error = got;
            break;
        }
        size_t put_count = 0;
        while (put_count < (size_t)got) {
            int64_t wrote = copy_write(files, to, buffer + put_count, (size_t)got - put_count, done + put_count);
            if (wrote <= 0) {
                error = wrote;
                break;
            }
            put_count += (size_t)wrote;
        }
        if (from->take == COPY_PEEK_DROP && put_count) from->resource->ops->pipe_drop(from->resource->metadata, put_count);
        done += put_count;
        if (put_count < (size_t)got) {
            copy_unread(from, (size_t)got - put_count);
            if (error == KERNEL_PARK) {
                if (already + (int64_t)done) kernel_park_progress(kernel_current, already + (int64_t)done);
                kernel_call_free(buffer);
                return KERNEL_PARK;
            }
            break;
        }
        if ((size_t)got < want && !to_end) break;
    }
    kernel_call_free(buffer);
    return done ? (int64_t)done : error;
}

static void release_file(void *file) { guest_file_release(file); }

// Whether a blocking write to the file that parks goes on from the call's progress when it runs
// again: a pipe's (FIFO's) and a terminal's, which Linux writes whole. A file that parks with
// progress of its own (an AF_UNIX stream send, core/net/unix_socket.c) keeps it, and its writer
// does not park on top of it.
static int resumes_with_call(const GuestFdResource *resource) {
    KernelStat status;
    return !stat_resource(resource, &status) &&
           ((status.mode & MODE_TYPE) == MODE_FIFO || kernel_pty_file(resource));
}

// copy_between for a call that may park while it waits for room in `to` (sendfile into a pipe or a
// terminal): what the call copied in all its runs, or KERNEL_PARK with the file it waits on kept
// until the call is over, whatever a close beside it does. An offset of the guest's (`offset_at`,
// 0: none) has moved by what was copied when the call parks: the run again reads it from there.
static int64_t copy_parking(const KernelFiles *files, const GuestMemory *memory, const CopyEnd *from,
                            const CopyEnd *to, size_t length, uint64_t offset_at) {
    KernelTask *task = resumes_with_call(to->resource) ? kernel_current : NULL; // else it waits in place
    int64_t already = task ? kernel_park_redo(task) : -1;
    if (already < 0) already = 0;
    if ((uint64_t)already >= length) return already;
    int was_open = task ? kernel_park_open(task) : 0;
    int64_t result = copy_between(files, from, to, length - (size_t)already, already);
    if (task) kernel_park_close(task, was_open);
    if (result == KERNEL_PARK) {
        // The wait may be the source's (a splice from a pipe waits for data): both files stay.
        int error = kernel_call_file_keep(task, 1, to->file);
        if (!error) error = kernel_call_file_keep(task, 0, from->file);
        if (!error && offset_at && put(memory, offset_at, from->offset, sizeof(*from->offset))) error = -LINUX_EFAULT;
        // Not parked after all: what was copied is the answer, as a wait a signal ends.
        return error ? (already ? already : error) : KERNEL_PARK;
    }
    if (!already) return result;
    return result > 0 ? already + result : already; // an error after progress: the progress
}

// Holds the positions a copy moves: of each end that has no offset and whose file Linux moves one
// call at a time (KERNEL_POSITION_ATOMIC); one lock for two ends of one open file, and two in the
// order of their addresses, so that two copies the other way round do not wait for each other.
static void copy_positions(const CopyEnd *a, const CopyEnd *b, int lock) {
    GuestFileDescription *files[2] = {
        !a->offset && (guest_file_atomic_position(a->file) & KERNEL_POSITION_ATOMIC) ? a->file : NULL,
        !b->offset && (guest_file_atomic_position(b->file) & KERNEL_POSITION_ATOMIC) ? b->file : NULL,
    };
    if (files[0] == files[1]) files[1] = NULL;
    if (files[0] && files[1] && (uintptr_t)files[1] < (uintptr_t)files[0]) {
        GuestFileDescription *first = files[1];
        files[1] = files[0];
        files[0] = first;
    }
    for (int i = 0; i < 2; ++i) {
        GuestFileDescription *file = files[lock ? i : 1 - i];
        if (!file) continue;
        if (lock) guest_file_position_lock(file);
        else guest_file_position_unlock(file);
    }
}

// The guest's offset at `address` (0: none) into *value, for an end that has one. 0, -EFAULT or
// `negative` for a negative offset (sendfile's EINVAL, copy_file_range's EOVERFLOW).
static int copy_offset(const GuestMemory *memory, uint64_t address, int64_t *value, int negative) {
    if (!address) return 0;
    if (guest_copy_in(memory, address, value, sizeof(*value))) return -LINUX_EFAULT;
    return *value < 0 ? negative : 0;
}

// What a copy asks of an end, once: its open flags and its stat. 0 or the error of either.
typedef struct {
    int flags;
    KernelStat status;
} CopyFacts;

static int copy_facts(const GuestFdResource *resource, CopyFacts *out) {
    out->flags = opened_file_flags(resource);
    return out->flags < 0 ? out->flags : stat_resource(resource, &out->status);
}

// sendfile(out_fd, in_fd, offset, count): from a file with a position (not a pipe or socket) to any
// open file.
static int64_t sys_sendfile(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    GuestFileDescription *out_file, *in_file;
    int64_t result = use_call_file(files, (int)(uint32_t)args[1], 0, &in_file);
    if (result) return result;
    if ((result = use_call_file(files, (int)(uint32_t)args[0], 1, &out_file))) {
        guest_file_release(in_file);
        return result;
    }
    const GuestFdResource *in = guest_file_resource(in_file), *out = guest_file_resource(out_file);
    int64_t offset = 0;
    int out_flags = opened_file_flags(out);
    if (out_flags < 0) result = out_flags;
    else if ((out_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) result = -LINUX_EBADF;
    else if (out_flags & KOPEN_APPEND) result = -LINUX_EINVAL;
    else if ((result = kernel_file_positioned_error(in_file, 0))) result = result == -LINUX_EBADF ? result : -LINUX_EINVAL;
    else if ((int64_t)args[3] < 0) result = -LINUX_EINVAL; // rw_verify_area
    else result = copy_offset(memory, args[2], &offset, -LINUX_EINVAL);
    // A directory has nothing to splice from (no splice_read): EINVAL, not read's EISDIR.
    KernelStat in_status;
    if (!result && !stat_resource(in, &in_status) && (in_status.mode & MODE_TYPE) == MODE_DIRECTORY)
        result = -LINUX_EINVAL;
    size_t count = args[3] > COPY_MAX ? COPY_MAX : (size_t)args[3];
    if (!result && count) {
        CopyEnd from = {in_file, in, args[2] ? &offset : NULL, COPY_WAITS, COPY_READ},
                to = {out_file, out, NULL, COPY_WAITS, COPY_READ};
        copy_positions(&from, &to, 1);
        result = copy_parking(files, memory, &from, &to, count, args[2]);
        copy_positions(&from, &to, 0);
        if (result != KERNEL_PARK && args[2] && put(memory, args[2], &offset, sizeof(offset))) result = -LINUX_EFAULT;
    }
    guest_file_release(out_file);
    guest_file_release(in_file);
    return result;
}

// What copy_file_range asks of the two files, as Linux's generic_copy_file_checks: 0 or the error.
static int64_t copy_range_checks(const GuestFdResource *in, const CopyFacts *a, const GuestFdResource *out,
                                 const CopyFacts *b) {
    if ((a->flags & KOPEN_ACCMODE) == KOPEN_WRONLY || (b->flags & KOPEN_ACCMODE) == KOPEN_RDONLY ||
        (b->flags & KOPEN_APPEND))
        return -LINUX_EBADF;
    uint32_t in_type = a->status.mode & MODE_TYPE, out_type = b->status.mode & MODE_TYPE;
    if (in_type == MODE_DIRECTORY || out_type == MODE_DIRECTORY) return -LINUX_EISDIR;
    if (in_type != MODE_REGULAR || out_type != MODE_REGULAR || !in->ops->pread || !out->ops->pwrite)
        return -LINUX_EINVAL;
    return 0;
}

// Where an end without an offset is now (its position), for the check of copy_file_range within
// one file.
static int64_t copy_position(const CopyEnd *end) {
    if (end->offset) return *end->offset;
    const KernelFileOps *ops = end->resource->ops;
    return ops->lseek ? ops->lseek(end->resource->metadata, 0, 1) : -LINUX_ESPIPE;
}

// copy_file_range(fd_in, off_in, fd_out, off_out, len, flags): between two regular files.
static int64_t sys_copy_file_range(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if (args[5]) return -LINUX_EINVAL;
    GuestFileDescription *in_file, *out_file;
    int64_t result = use_call_file(files, (int)(uint32_t)args[0], 0, &in_file);
    if (result) return result;
    if ((result = use_call_file(files, (int)(uint32_t)args[2], 1, &out_file))) {
        guest_file_release(in_file);
        return result;
    }
    const GuestFdResource *in = guest_file_resource(in_file), *out = guest_file_resource(out_file);
    int64_t in_offset = 0, out_offset = 0;
    CopyFacts a, b;
    result = copy_facts(in, &a);
    if (!result) result = copy_facts(out, &b);
    if (!result) result = copy_range_checks(in, &a, out, &b);
    if (!result) result = copy_offset(memory, args[1], &in_offset, -LINUX_EOVERFLOW);
    if (!result) result = copy_offset(memory, args[3], &out_offset, -LINUX_EOVERFLOW);
    size_t length = args[4] > COPY_MAX ? COPY_MAX : (size_t)args[4];
    if (!result && length) {
        CopyEnd from = {in_file, in, args[1] ? &in_offset : NULL, COPY_WAITS, COPY_READ},
                to = {out_file, out, args[3] ? &out_offset : NULL, COPY_WAITS, COPY_READ};
        copy_positions(&from, &to, 1);
        // Within one file, the two ranges may not overlap.
        if (a.status.dev == b.status.dev && a.status.ino == b.status.ino) {
            int64_t start = copy_position(&from), end = copy_position(&to);
            if (start < 0 || end < 0) result = start < 0 ? start : end;
            else if (start < end + (int64_t)length && end < start + (int64_t)length) result = -LINUX_EINVAL;
        }
        // Between regular files: nothing waits for room.
        if (!result) result = copy_between(files, &from, &to, length, 0);
        copy_positions(&from, &to, 0);
        if (result > 0 && ((args[1] && put(memory, args[1], &in_offset, sizeof(in_offset))) ||
                           (args[3] && put(memory, args[3], &out_offset, sizeof(out_offset)))))
            result = -LINUX_EFAULT;
    }
    guest_file_release(out_file);
    guest_file_release(in_file);
    return result;
}

// splice and tee, as Linux's do_splice and do_tee: one end, or both, a pipe (KernelFileOps.pipe_peek);
// the other any open file splice can read or write, at its offset or position. The copy is
// copy_between's: a pipe's bytes leave it only once written (COPY_PEEK_DROP), tee's never
// (COPY_PEEK); the pipe end waits for data or room once, unless SPLICE_F_NONBLOCK or its own
// O_NONBLOCK, and the other end as its own reads and writes do.
enum { SPLICE_F_NONBLOCK = 2, SPLICE_F_ALL = 15 }; // MOVE, NONBLOCK, MORE, GIFT: hints but NONBLOCK

static int splice_pipe(const GuestFdResource *resource) {
    return resource->ops && resource->ops->pipe_peek && resource->ops->pipe_drop && resource->ops->pipe_room;
}

// The two ends of a splice or tee, once their descriptors are looked up: EBADF where Linux's
// f_mode says so, EINVAL for the same pipe at both ends.
static int64_t splice_ends(const GuestFdResource *in, CopyFacts *a, const GuestFdResource *out, CopyFacts *b) {
    int64_t result = copy_facts(in, a);
    if (!result) result = copy_facts(out, b);
    if (result) return result;
    if ((a->flags & KOPEN_ACCMODE) == KOPEN_WRONLY || (b->flags & KOPEN_ACCMODE) == KOPEN_RDONLY)
        return -LINUX_EBADF;
    if (splice_pipe(in) && splice_pipe(out) && a->status.dev == b->status.dev && a->status.ino == b->status.ino)
        return -LINUX_EINVAL;
    return 0;
}

static CopyWait splice_pipe_wait(uint64_t flags, int nonblock) {
    return (flags & SPLICE_F_NONBLOCK) || nonblock ? COPY_NO_WAIT : COPY_WAITS_FIRST;
}

// The end of a splice that is not a pipe: EINVAL where splice cannot read or write it (a directory,
// an offset into a file without one, appending, a range past the largest offset: Linux's
// rw_verify_area), else 0. `offset`: the guest's, or NULL.
static int64_t splice_file_checks(const GuestFdResource *resource, const CopyFacts *facts, int writing,
                                  const int64_t *offset, size_t length) {
    if ((facts->status.mode & MODE_TYPE) == MODE_DIRECTORY) return -LINUX_EINVAL;
    if (offset && (writing ? !resource->ops->pwrite : !resource->ops->pread)) return -LINUX_EINVAL;
    if (writing && (facts->flags & KOPEN_APPEND)) return -LINUX_EINVAL;
    if (offset && (uint64_t)*offset + length > (uint64_t)INT64_MAX) return -LINUX_EINVAL;
    return 0;
}

// splice(fd_in, off_in, fd_out, off_out, len, flags).
static int64_t sys_splice(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if (!args[4]) return 0;
    if (args[5] & ~(uint64_t)SPLICE_F_ALL) return -LINUX_EINVAL;
    GuestFileDescription *in_file, *out_file;
    int64_t result = use_call_file(files, (int)(uint32_t)args[0], 0, &in_file);
    if (result) return result;
    if ((result = use_call_file(files, (int)(uint32_t)args[2], 1, &out_file))) {
        guest_file_release(in_file);
        return result;
    }
    const GuestFdResource *in = guest_file_resource(in_file), *out = guest_file_resource(out_file);
    int in_pipe = splice_pipe(in), out_pipe = splice_pipe(out);
    int64_t in_offset = 0, out_offset = 0;
    CopyFacts a, b;
    if ((in_pipe && args[1]) || (out_pipe && args[3])) result = -LINUX_ESPIPE;
    if (!result) result = copy_offset(memory, args[1], &in_offset, -LINUX_EINVAL);
    if (!result) result = copy_offset(memory, args[3], &out_offset, -LINUX_EINVAL);
    if (!result) result = splice_ends(in, &a, out, &b);
    if (!result && !in_pipe && !out_pipe) result = -LINUX_EINVAL;
    size_t length = args[4] > COPY_MAX ? COPY_MAX : (size_t)args[4];
    if (!result && !in_pipe) result = splice_file_checks(in, &a, 0, args[1] ? &in_offset : NULL, length);
    if (!result && !out_pipe) result = splice_file_checks(out, &b, 1, args[3] ? &out_offset : NULL, length);
    if (!result) {
        // Linux's: of two pipes, either one's O_NONBLOCK; else the pipe end's.
        int nonblock = ((in_pipe ? a.flags : 0) | (out_pipe ? b.flags : 0)) & KOPEN_NONBLOCK;
        CopyEnd from = {in_file, in, args[1] ? &in_offset : NULL, COPY_WAITS, COPY_READ},
                to = {out_file, out, args[3] ? &out_offset : NULL, COPY_WAITS, COPY_READ};
        if (in_pipe) from.wait = splice_pipe_wait(args[5], nonblock), from.take = COPY_PEEK_DROP;
        if (out_pipe) to.wait = splice_pipe_wait(args[5], nonblock);
        copy_positions(&from, &to, 1);
        result = copy_parking(files, memory, &from, &to, length, 0);
        copy_positions(&from, &to, 0);
        if (result >= 0 && ((args[1] && put(memory, args[1], &in_offset, sizeof(in_offset))) ||
                            (args[3] && put(memory, args[3], &out_offset, sizeof(out_offset)))))
            result = -LINUX_EFAULT;
    }
    guest_file_release(out_file);
    guest_file_release(in_file);
    return result;
}

// tee(fd_in, fd_out, len, flags): from one pipe into another, leaving the bytes in the first.
static int64_t sys_tee(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if (args[3] & ~(uint64_t)SPLICE_F_ALL) return -LINUX_EINVAL;
    if (!args[2]) return 0;
    GuestFileDescription *in_file, *out_file;
    int64_t result = use_call_file(files, (int)(uint32_t)args[0], 0, &in_file);
    if (result) return result;
    if ((result = use_call_file(files, (int)(uint32_t)args[1], 1, &out_file))) {
        guest_file_release(in_file);
        return result;
    }
    const GuestFdResource *in = guest_file_resource(in_file), *out = guest_file_resource(out_file);
    CopyFacts a, b;
    result = splice_ends(in, &a, out, &b);
    if (!result && (!splice_pipe(in) || !splice_pipe(out))) result = -LINUX_EINVAL;
    if (!result) {
        CopyWait wait = splice_pipe_wait(args[3], (a.flags | b.flags) & KOPEN_NONBLOCK);
        CopyEnd from = {in_file, in, NULL, wait, COPY_PEEK}, to = {out_file, out, NULL, wait, COPY_READ};
        result = copy_parking(files, memory, &from, &to, args[2] > COPY_MAX ? COPY_MAX : (size_t)args[2], 0);
    }
    guest_file_release(out_file);
    guest_file_release(in_file);
    return result;
}

// fadvise64(fd, offset, len, advice): advice only, which every file takes as given; Linux's
// errors.
static int64_t sys_fadvise(KernelFiles *files, const uint64_t args[6]) {
    enum { POSIX_FADV_NOREUSE = 5 };
    GuestFileDescription *file;
    int64_t result = use_file(files, (int)(uint32_t)args[0], &file);
    if (result) return result;
    KernelStat status;
    // A FIFO (a pipe) has nothing to advise on: ESPIPE; any other file takes the advice.
    if (!stat_resource(guest_file_resource(file), &status) && (status.mode & MODE_TYPE) == MODE_FIFO)
        result = -LINUX_ESPIPE;
    else if ((int64_t)args[2] < 0 || args[3] > POSIX_FADV_NOREUSE) result = -LINUX_EINVAL;
    guest_file_release(file);
    return result;
}

// readahead(fd, offset, count): fadvise's POSIX_FADV_WILLNEED, which every file takes as given, of
// a file open for reading (else EBADF) that has pages to read ahead: a regular file or a block
// device (else EINVAL), as Linux's ksys_readahead.
static int64_t sys_readahead(KernelFiles *files, const uint64_t args[6]) {
    GuestFileDescription *file;
    int64_t result = use_file(files, (int)(uint32_t)args[0], &file);
    if (result) return result;
    CopyFacts facts;
    result = copy_facts(guest_file_resource(file), &facts);
    if (!result) {
        uint32_t type = facts.status.mode & MODE_TYPE;
        if ((facts.flags & KOPEN_ACCMODE) == KOPEN_WRONLY) result = -LINUX_EBADF;
        else if ((type != MODE_REGULAR && type != MODE_BLOCK) || (int64_t)args[2] < 0) result = -LINUX_EINVAL;
    }
    guest_file_release(file);
    return result;
}

// ---- Entry points -----------------------------------------------------------------------------------

int64_t kernel_files_operation(KernelFiles *files, const GuestMemory *memory, KernelFileCall op,
                               const uint64_t args[6]) {
    switch (op) {
    case KFILE_OPENAT: {
        // An open has made nothing when it waits: for the other end of a FIFO, which parks
        // (core/event/park.h).
        int was_open = kernel_park_open(kernel_current);
        int64_t result = sys_openat(files, memory, args);
        kernel_park_close(kernel_current, was_open);
        return result;
    }
    case KFILE_OPENAT2: {
        int was_open = kernel_park_open(kernel_current);
        int64_t result = sys_openat2(files, memory, args);
        kernel_park_close(kernel_current, was_open);
        return result;
    }
    case KFILE_FSTAT: return sys_fstat(files, memory, args);
    case KFILE_STATAT: return sys_statat(files, memory, args);
    case KFILE_STATX: return sys_statx(files, memory, args);
    case KFILE_STATFS: return sys_statfs(files, memory, args);
    case KFILE_FSTATFS: return sys_fstatfs(files, memory, args);
    case KFILE_PREAD: return sys_pread_pwrite(files, memory, args, 0);
    case KFILE_PWRITE: return sys_pread_pwrite(files, memory, args, 1);
    case KFILE_SENDFILE: return sys_sendfile(files, memory, args);
    case KFILE_COPY_FILE_RANGE: return sys_copy_file_range(files, memory, args);
    case KFILE_SPLICE: return sys_splice(files, memory, args);
    case KFILE_TEE: return sys_tee(files, memory, args);
    case KFILE_FADVISE: return sys_fadvise(files, args);
    case KFILE_READAHEAD: return sys_readahead(files, args);
    case KFILE_FCHMOD: return sys_fchmod(files, args);
    case KFILE_LSEEK: return sys_lseek(files, args);
    case KFILE_FCNTL: return sys_fcntl(files, memory, args);
    case KFILE_IOCTL: return sys_ioctl(files, memory, args);
    case KFILE_GETDENTS: return sys_getdents(files, memory, args);
    case KFILE_ACCESSAT: return sys_accessat(files, memory, args);
    case KFILE_GETCWD: return sys_getcwd(files, memory, args);
    case KFILE_CHDIR: return sys_chdir(files, memory, args);
    case KFILE_FCHDIR: return sys_fchdir(files, (int)args[0]);
    case KFILE_UNLINKAT: return kernel_files_unlinkat(files, memory, args, 0);
    case KFILE_MKDIRAT: return sys_mkdirat(files, memory, args);
    case KFILE_MKNODAT: return sys_mknodat(files, memory, args);
    case KFILE_UMASK: {
        uint32_t previous = files->fs->umask;
        files->fs->umask = (uint32_t)args[0] & 0777;
        return previous;
    }
    case KFILE_RENAMEAT: return sys_renameat(files, memory, args);
    case KFILE_LINKAT: return sys_linkat(files, memory, args);
    case KFILE_SYMLINKAT: return sys_symlinkat(files, memory, args);
    case KFILE_READLINKAT: return sys_readlinkat(files, memory, args);
    case KFILE_FCHMODAT: return sys_fchmodat(files, memory, args);
    case KFILE_FCHOWN: return sys_fchown(files, args);
    case KFILE_FCHOWNAT: return sys_fchownat(files, memory, args);
    case KFILE_UTIMENSAT: return sys_utimensat(files, memory, args);
    case KFILE_FSYNC: return sys_fsync(files, args);
    case KFILE_FTRUNCATE: return sys_ftruncate(files, args);
    case KFILE_FALLOCATE: return sys_fallocate(files, args);
    case KFILE_FLOCK: return sys_flock(files, args);
    case KFILE_TRUNCATE: return sys_truncate(files, memory, args);
    case KFILE_MOUNT: return kernel_sys_mount(files, memory, args);
    case KFILE_UMOUNT: return kernel_sys_umount(files, memory, args);
    case KFILE_SETXATTR: case KFILE_GETXATTR: case KFILE_LISTXATTR: case KFILE_REMOVEXATTR:
        return sys_xattr(files, memory, op, args);
    default: return -LINUX_ENOSYS;
    }
}

static int64_t stream_transfer(const void *context, GuestFdResource resource, void *buffer, size_t count,
                               int writing) {
    const KernelFiles *files = context;
    if (!writing) return kernel_file_read(resource, buffer, count, files->block);
    int64_t written = kernel_file_write(resource, buffer, count, files->block);
    // What a pseudo-terminal's master types may signal its foreground group.
    if (written > 0) kernel_terminal_typed(kernel_current, &resource, buffer, (size_t)written);
    return written;
}

static int64_t transfer_at_position(KernelFiles *files, GuestFdResource resource, const GuestMemory *memory,
                                    const GuestIOVec *vectors, size_t count, int writing, int scalar);

int64_t kernel_files_transfer(KernelFiles *files, GuestFileDescription *file, const GuestMemory *memory,
                              const GuestIOVec *vectors, size_t count, int writing, int scalar) {
    GuestFdResource resource = *guest_file_resource(file);
    // A background group's read or write on its terminal (core/task/sys_process.h, "Terminals").
    int error = kernel_terminal_access(kernel_current, &resource, writing ? KERNEL_TERMINAL_WRITE : KERNEL_TERMINAL_READ);
    if (error) return error;
    if (writing && any_bytes(vectors, count)) remove_privs_once(file);
    int atomic = guest_file_atomic_position(file) & KERNEL_POSITION_ATOMIC;
    if (atomic) guest_file_position_lock(file);
    int64_t result = transfer_at_position(files, resource, memory, vectors, count, writing, scalar);
    if (atomic) guest_file_position_unlock(file);
    return result;
}

static int64_t transfer_at_position(KernelFiles *files, GuestFdResource resource, const GuestMemory *memory,
                                    const GuestIOVec *vectors, size_t count, int writing, int scalar) {
    if (scalar && !vectors[0].length && resource.ops &&
        (writing ? resource.ops->check_empty_write : resource.ops->check_empty_read)) {
        unsigned char unused;
        return stream_transfer(files, resource, &unused, 0, writing);
    }
    // A blocking pipe write that parked once it had written some (below) goes on from there; so
    // does one to a terminal of the instance's, which Linux's n_tty_write also writes whole. A
    // file that parks with progress of its own (an AF_UNIX stream send) goes on by itself.
    int64_t resumed = writing ? kernel_park_redo(kernel_current) : -1;
    if (resumed > 0 && !resumes_with_call(&resource)) resumed = -1;
    int64_t done = resumed > 0 ? resumed
        : writing ? guest_stream_writev(memory, resource, vectors, count, stream_transfer, files)
                  : guest_stream_readv(memory, resource, vectors, count, stream_transfer, files);
    // The staging limit is not a short I/O result for regular files, for files that move all they
    // are asked for (KernelFileOps.whole_transfers) or for blocking pipe writes. A blocking pipe
    // write can also fill the available space partway through a staging chunk.
    size_t limit = guest_stream_limit(resource), wanted = 0;
    for (size_t index = 0; index < count; ++index) wanted += (size_t)vectors[index].length;
    KernelStat status;
    if (done <= 0 || wanted <= (size_t)done || (!writing && done != (int64_t)limit) ||
        stat_resource(&resource, &status))
        return done;
    unsigned type = status.mode & MODE_TYPE;
    int blocking_pipe = writing && (type == MODE_FIFO || kernel_pty_file(&resource)) &&
                        !(guest_resource_open_flags(&resource) & KOPEN_NONBLOCK);
    int whole = resource.ops && resource.ops->whole_transfers;
    if (!blocking_pipe && (done != (int64_t)limit || (type != MODE_REGULAR && !whole)))
        return done;
    GuestIOVec *rest = malloc(count * sizeof(*rest));
    if (!rest) return done;
    memcpy(rest, vectors, count * sizeof(*rest));
    size_t first = 0, moved = (size_t)done;
    for (int64_t pass = done; pass > 0 && moved < wanted && (blocking_pipe || pass == (int64_t)limit);) {
        if ((blocking_pipe || whole) && kernel_current && kernel_signal_deliverable(kernel_current)) break;
        // Skip what the last pass moved.
        for (size_t skip = (size_t)pass; skip && first < count; ++first) {
            if (rest[first].length > skip) {
                rest[first].base.value += skip;
                rest[first].length -= skip;
                break;
            }
            skip -= (size_t)rest[first].length;
        }
        pass = writing ? guest_stream_writev(memory, resource, rest + first, count - first, stream_transfer, files)
                       : guest_stream_readv(memory, resource, rest + first, count - first, stream_transfer, files);
        if (pass > 0) moved += (size_t)pass;
        // It waits for room: the call parks with what it wrote, and carries on from there when it
        // runs again, or returns it if a signal ends the wait (core/event/park.h).
        if (pass == KERNEL_PARK) {
            kernel_park_progress(kernel_current, (int64_t)moved);
            free(rest);
            return KERNEL_PARK;
        }
    }
    free(rest);
    return (int64_t)moved;
}

int kernel_file_stat(const GuestFileDescription *file, KernelStat *out) {
    const GuestFdResource *resource = guest_file_resource(file);
    return resource ? stat_resource(resource, out) : -LINUX_EBADF;
}

int64_t kernel_file_caps_value(const GuestFileDescription *file, unsigned char value[KERNEL_FCAPS_MAX]) {
    const GuestFdResource *resource = guest_file_resource(file);
    if (!resource || !resource->ops) return -LINUX_EBADF;
    return resource->ops->getxattr
               ? resource->ops->getxattr(resource->metadata, KERNEL_FCAPS_XATTR, value, KERNEL_FCAPS_MAX)
           : resource->ops->xattr
               ? resource->ops->xattr(resource->metadata, KXATTR_GET, KERNEL_FCAPS_XATTR, value, KERNEL_FCAPS_MAX, 0)
               : -LINUX_ENODATA;
}

// Reads `size` bytes of `resource` from `offset`, or as many as there are: their count, or an errno.
static int64_t read_up_to(const GuestFdResource *resource, unsigned char *out, size_t size, int64_t offset) {
    size_t done = 0;
    while (done < size) {
        int64_t result = resource->ops->pread(resource->metadata, out + done, size - done, offset + (int64_t)done);
        if (result < 0) return result;
        if (!result) break;
        assert((size_t)result <= size - done); // a pread returns no more than it was asked for
        done += (size_t)result;
    }
    return (int64_t)done;
}

int kernel_file_load(GuestFileDescription *file, KernelFileBytes *bytes) {
    *bytes = (KernelFileBytes){0};
    // Before the stat: a write after it then comes after this time (core/task/image.h).
    int64_t read_ns = kernel_clock_realtime_ns();
    const GuestFdResource *resource = guest_file_resource(file);
    KernelStat status;
    int error = stat_resource(resource, &status);
    if (!error && (status.mode & MODE_TYPE) != MODE_REGULAR) error = -LINUX_EACCES;
    if (!error) error = permitted(&status, ACCESS_EXECUTE);
    if (!error && (!resource->ops || !resource->ops->pread)) error = -LINUX_EACCES;
    if (error) return error;
    size_t length = (size_t)status.size;
    const unsigned char *view = length && resource->ops->view && resource->ops->unview ?
        resource->ops->view(resource->metadata, length) : NULL;
    if (view) {
        *bytes = (KernelFileBytes){.data = view, .size = length, .unview = resource->ops->unview,
                                   .status = status, .read_ns = read_ns};
        return 0;
    }
    unsigned char *copy = malloc(length ? length : 1);
    if (!copy) return -LINUX_ENOMEM;
    int64_t got = read_up_to(resource, copy, length, 0);
    if (got < 0) {
        free(copy);
        return (int)got;
    }
    length = (size_t)got; // it may be shorter than it was
    *bytes = (KernelFileBytes){.data = copy, .size = length, .status = status, .read_ns = read_ns};
    return 0;
}

void kernel_file_bytes_release(KernelFileBytes *bytes) {
    if (bytes->unview) bytes->unview(bytes->data, bytes->size);
    else free((void *)bytes->data);
    *bytes = (KernelFileBytes){0};
}

static int files_open(KernelFiles *files, const char *path, uint64_t kflags, GuestFileDescription **file,
                      int check_read) {
    KernelPath resolved;
    unsigned follow = check_read && (kflags & KOPEN_NOFOLLOW) ? 0 : KERNEL_PATH_FOLLOW;
    unsigned tree = kflags == KOPEN_RDONLY ? KERNEL_PATH_OPEN_READ : 0;
    const uint64_t requested = kflags;
    int error;
again:
    kflags = requested;
    error = kernel_path_resolve(files, KERNEL_AT_FDCWD, path, follow | tree, &resolved);
    if (error) return error;
    KernelOpened opened;
    // A trailing slash ("/" itself among them) names a directory, as O_DIRECTORY does.
    if (resolved.trailing_slash) kflags |= KOPEN_DIRECTORY;
    int create_only = 0;
    if (check_read)
        error = policy_open_data(&resolved, &kflags, &create_only, KERNEL_POLICY_READ_DATA, KERNEL_MAY_READ);
    if (!error)
        error = policy_open_data(&resolved, &kflags, &create_only, KERNEL_POLICY_WRITE_DATA, KERNEL_MAY_WRITE);
    if (!error) error = create_only ? open_new_file(&resolved, kflags, 0, NULL, &opened)
                                    : open_resolved(&resolved, kflags, &opened);
    int retry = resolved.whole && error == KERNEL_FS_WALK;
    kernel_path_release(&resolved);
    if (retry) {
        tree = 0;
        goto again;
    }
    if (error) return error;
    *file = opened.existing ? opened.existing : guest_file_create(files->table, opened.resource);
    return *file ? 0 : -LINUX_ENOMEM;
}

int kernel_files_open(KernelFiles *files, const char *path, uint64_t kflags, GuestFileDescription **file) {
    return files_open(files, path, kflags, file, 0);
}

int kernel_files_open_action(KernelFiles *files, const char *path, uint64_t kflags, GuestFileDescription **file) {
    return files_open(files, path, kflags, file, 1);
}

int kernel_files_load(KernelFiles *files, const char *path, KernelFileBytes *bytes, GuestFileDescription **file) {
    GuestFileDescription *program;
    int error = kernel_files_open(files, path, KOPEN_RDONLY, &program);
    if (error) return error;
    error = kernel_file_load(program, bytes);
    if (error || !file) guest_file_release(program);
    else *file = program;
    return error;
}

int kernel_files_exists(KernelFiles *files, const char *path) {
    GuestFileDescription *file;
    if (kernel_files_open(files, path, KOPEN_PATH, &file)) return 0;
    guest_file_release(file);
    return 1;
}

int kernel_files_read(KernelFiles *files, const char *path, size_t limit, unsigned char **data, size_t *size) {
    enum { FIRST = 16384 };
    *data = NULL;
    *size = 0;
    GuestFileDescription *file;
    int error = kernel_files_open(files, path, KOPEN_RDONLY | KOPEN_NONBLOCK, &file);
    if (error) return error;
    const GuestFdResource *resource = guest_file_resource(file);
    KernelStat status;
    error = stat_resource(resource, &status);
    if (!error && (status.mode & MODE_TYPE) != MODE_REGULAR) error = -LINUX_EACCES;
    if (!error && (!resource->ops || !resource->ops->pread)) error = -LINUX_EACCES;
    // To the end of the file rather than to its size: a generated one (procfs) says 0.
    unsigned char *bytes = NULL;
    size_t done = 0, room = 0;
    while (!error && done == room && room < limit) {
        size_t next = room ? room * 2 : status.size > 0 ? (size_t)status.size + 1 : FIRST;
        if (next > limit) next = limit;
        unsigned char *grown = realloc(bytes, next + 1);
        if (!grown) {
            error = -LINUX_ENOMEM;
            break;
        }
        bytes = grown;
        room = next;
        int64_t got = read_up_to(resource, bytes + done, room - done, (int64_t)done);
        if (got < 0) error = (int)got;
        else done += (size_t)got;
    }
    guest_file_release(file);
    if (!error && !bytes && !(bytes = malloc(1))) error = -LINUX_ENOMEM; // limit 0
    if (error) {
        free(bytes);
        return error;
    }
    assert(done <= room); // `room` bytes and one more are there
    bytes[done] = 0;
    *data = bytes;
    *size = done;
    return 0;
}

static int sendfile_hdtr_iovs(KernelFiles *files, GuestFileDescription *out_file, const GuestMemory *memory,
                              uint64_t iov_addr, int32_t iov_cnt, int64_t *total_sent) {
    if (iov_cnt == 0) return 0;
    if (iov_cnt < 0 || iov_cnt > 1024) return -LINUX_EINVAL;
    size_t bytes = (size_t)iov_cnt * sizeof(GuestIOVec);
    GuestIOVec *iovs = kernel_call_alloc(bytes);
    if (!iovs) return -LINUX_ENOMEM;
    int error = get(memory, iov_addr, iovs, bytes);
    for (int32_t i = 0; !error && i < iov_cnt; ++i) {
        if (iovs[i].length > COPY_MAX ||
            guest_memory_prefix(memory, iovs[i].base, (size_t)iovs[i].length, GUEST_READ) !=
                (size_t)iovs[i].length)
            error = -LINUX_EFAULT;
    }
    if (!error) {
        int64_t wrote = kernel_files_transfer(files, out_file, memory, iovs, (size_t)iov_cnt, 1, 0);
        if (wrote < 0) error = (int)wrote;
        else *total_sent += wrote;
    }
    kernel_call_free(iovs);
    return error;
}

int64_t kernel_files_sendfile_bsd(KernelFiles *files, const GuestMemory *memory, const uint64_t args[6]) {
    if (!files) return -LINUX_ENOSYS;
    if (args[5]) return -LINUX_EINVAL;
    int64_t offset = (int64_t)args[2];
    if (offset < 0 || !args[3]) return -LINUX_EINVAL;
    int64_t requested_len = 0;
    if (get(memory, args[3], &requested_len, sizeof(requested_len))) return -LINUX_EFAULT;
    if (requested_len < 0) return -LINUX_EINVAL;

    GuestFileDescription *in_file = NULL, *out_file = NULL;
    int64_t result = use_call_file(files, (int)(uint32_t)args[0], 0, &in_file);
    if (result) return result;
    if ((result = use_call_file(files, (int)(uint32_t)args[1], 1, &out_file))) {
        guest_file_release(in_file);
        return result;
    }

    int64_t total_sent = 0;
    const GuestFdResource *in = guest_file_resource(in_file), *out = guest_file_resource(out_file);
    CopyFacts a, b;
    result = copy_facts(out, &b);
    if (!result) {
        if ((b.status.mode & MODE_TYPE) != MODE_SOCKET) result = -LINUX_ENOTSOCK;
        else if ((b.flags & KOPEN_ACCMODE) == KOPEN_RDONLY) result = -LINUX_EBADF;
    }
    if (!result) result = copy_facts(in, &a);
    if (!result) {
        if ((a.flags & KOPEN_ACCMODE) == KOPEN_WRONLY) result = -LINUX_EBADF;
        else if ((a.status.mode & MODE_TYPE) != MODE_REGULAR || !in->ops->pread) result = -LINUX_EINVAL;
    }

    typedef struct {
        uint64_t headers;
        int32_t hdr_cnt;
        int32_t pad0;
        uint64_t trailers;
        int32_t trl_cnt;
        int32_t pad1;
    } DarwinSfHdtr;
    DarwinSfHdtr hdtr = {0};
    if (!result && args[4]) {
        if (get(memory, args[4], &hdtr, sizeof(hdtr))) result = -LINUX_EFAULT;
        else if (hdtr.hdr_cnt < 0 || hdtr.trl_cnt < 0) result = -LINUX_EINVAL;
    }

    if (!result && args[4] && hdtr.hdr_cnt > 0)
        result = sendfile_hdtr_iovs(files, out_file, memory, hdtr.headers, hdtr.hdr_cnt, &total_sent);

    if (!result) {
        uint64_t remaining = requested_len > 0
            ? (uint64_t)requested_len
            : (offset < a.status.size ? (uint64_t)(a.status.size - offset) : 0);
        int64_t file_off = offset;
        while (remaining > 0) {
            size_t chunk = remaining > COPY_MAX ? COPY_MAX : (size_t)remaining;
            CopyEnd from = {.file = in_file, .resource = in, .offset = &file_off}, to = {.file = out_file, .resource = out};
            int64_t done = copy_between(files, &from, &to, chunk, 0);
            if (done > 0) {
                total_sent += done;
                remaining -= (uint64_t)done;
                if ((size_t)done < chunk) break;
            } else if (done == 0) {
                break;
            } else {
                result = done;
                break;
            }
        }
    }

    if (!result && args[4] && hdtr.trl_cnt > 0)
        result = sendfile_hdtr_iovs(files, out_file, memory, hdtr.trailers, hdtr.trl_cnt, &total_sent);

    if (put(memory, args[3], &total_sent, sizeof(total_sent)) && !result) result = -LINUX_EFAULT;
    guest_file_release(out_file);
    guest_file_release(in_file);
    return result;
}

int64_t kernel_files_clonefileat(KernelFiles *files, const GuestMemory *memory,
                                 int src_dirfd, uint64_t src_path,
                                 int dst_dirfd, uint64_t dst_path, uint32_t flags) {
    if (!files) return -LINUX_ENOSYS;
    const uint32_t valid = KERNEL_CLONE_NOFOLLOW | KERNEL_CLONE_NOOWNERCOPY | KERNEL_CLONE_ACL |
                           KERNEL_CLONE_NOFOLLOW_ANY | KERNEL_CLONE_RESOLVE_BENEATH;
    if (flags & ~valid) return -LINUX_EINVAL;
    if (flags & KERNEL_CLONE_RESOLVE_BENEATH) return -LINUX_EOPNOTSUPP;
    unsigned path_flags = (flags & KERNEL_CLONE_NOFOLLOW_ANY) ? KERNEL_PATH_NO_SYMLINKS : 0;

    GuestFileDescription *src_fd_file = NULL;
    KernelOpened src_opened = {0};
    const GuestFdResource *src_res = NULL;
    KernelStat src_stat = {0};
    char link_target[KERNEL_PATH_MAX];
    int is_symlink = 0;
    int error = 0;

    if (!src_path) {
        error = use_file(files, src_dirfd, &src_fd_file);
        if (error) return error;
        src_res = guest_file_resource(src_fd_file);
        CopyFacts facts;
        error = copy_facts(src_res, &facts);
        if (!error) {
            src_stat = facts.status;
            if ((src_stat.mode & MODE_TYPE) != MODE_REGULAR) error = -LINUX_EOPNOTSUPP;
            else if ((facts.flags & KOPEN_ACCMODE) == KOPEN_WRONLY || !src_res->ops->pread) error = -LINUX_EBADF;
        }
        if (error) {
            guest_file_release(src_fd_file);
            return error;
        }
    } else {
        unsigned src_follow = (flags & (KERNEL_CLONE_NOFOLLOW | KERNEL_CLONE_NOFOLLOW_ANY)) ? 0 : KERNEL_PATH_FOLLOW;
        KernelPath src_resolved;
        error = resolve_at(files, memory, (uint64_t)(int64_t)src_dirfd, src_path, src_follow | path_flags,
                           &src_resolved);
        if (error) return error;
        error = stat_resolved(&src_resolved, 1, &src_stat);
        if (!error) {
            uint32_t type = src_stat.mode & MODE_TYPE;
            if (type == MODE_LINK) {
                is_symlink = 1;
                int64_t n = src_resolved.mount->ops->readlink
                    ? src_resolved.mount->ops->readlink(src_resolved.mount->fs, src_resolved.node,
                                                        src_resolved.rest, link_target, sizeof(link_target) - 1)
                    : -LINUX_EINVAL;
                if (n < 0) error = (int)n;
                else link_target[n] = '\0';
            } else if (type == MODE_REGULAR) {
                uint64_t kflags = KOPEN_RDONLY;
                int create_only = 0, creating = 0, have_dir = 0;
                KernelStat dir;
                error = policy_open_data(&src_resolved, &kflags, &create_only,
                                          KERNEL_POLICY_READ_DATA, KERNEL_MAY_READ);
                if (!error) error = check_open(&src_resolved, kflags, 1, 0, &creating, &dir, &have_dir);
                if (!error) error = open_resolved(&src_resolved, kflags, &src_opened);
                if (!error) {
                    src_res = kernel_opened_resource(&src_opened);
                    if (!src_res->ops->pread) error = -LINUX_EINVAL;
                }
            } else {
                error = -LINUX_EOPNOTSUPP;
            }
        }
        kernel_path_release(&src_resolved);
        if (error) {
            kernel_opened_release(&src_opened);
            return error;
        }
    }

    KernelPath dst_resolved;
    error = resolve_change(files, memory, (uint64_t)(int64_t)dst_dirfd, dst_path,
                           KERNEL_PATH_ENTRY | path_flags, &dst_resolved);
    if (error) {
        if (error == -LINUX_EBUSY) error = -LINUX_EEXIST;
        kernel_opened_release(&src_opened);
        if (src_fd_file) guest_file_release(src_fd_file);
        return error;
    }

    KernelStat dst_dir;
    int have_dst_dir = 0;
    error = dst_resolved.trailing_slash ? -LINUX_ENOENT : check_create(&dst_resolved, &dst_dir, &have_dst_dir);
    if (!error) error = policy_check_create(&dst_resolved, is_symlink ? MODE_LINK : MODE_REGULAR);

    uint32_t final_mode = is_symlink ? 0777u : (src_stat.mode & 01777u);
    uint32_t made = (is_symlink ? MODE_LINK : MODE_REGULAR) | final_mode;
    KernelNewOwner owner;
    new_owner(&dst_dir, have_dst_dir, &made, &owner);
    if (!(flags & KERNEL_CLONE_NOOWNERCOPY) && kernel_cred_capable(caller(), KERNEL_CAP_CHOWN)) {
        owner.uid = src_stat.uid;
        owner.gid = src_stat.gid;
    }

    if (!error) {
        KernelChange change;
        kernel_path_changing(&dst_resolved, &change);
        if (is_symlink) {
            error = dst_resolved.mount->ops->symlink
                ? dst_resolved.mount->ops->symlink(dst_resolved.mount->fs, link_target,
                                                   dst_resolved.node, dst_resolved.rest, &owner)
                : -LINUX_EPERM;
            if (!error) {
                if (dst_resolved.mount->ops->utimens) {
                    KernelTimespec times[2] = {src_stat.atime, src_stat.mtime};
                    (void)dst_resolved.mount->ops->utimens(dst_resolved.mount->fs, dst_resolved.node,
                                                           dst_resolved.rest, times, 1);
                }
            }
        } else {
            uint32_t create_mode = (final_mode | 0200u) & 0777u;
            KernelOpened dst_opened = {0};
            error = open_resolved_link(&dst_resolved, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL,
                                       create_mode, &owner, &dst_opened, NULL);
            if (!error) {
                const GuestFdResource *dst_res = kernel_opened_resource(&dst_opened);
                int64_t src_off = 0, dst_off = 0;
                CopyEnd from = {.resource = src_res, .offset = &src_off};
                CopyEnd to = {.resource = dst_res, .offset = dst_res->ops->pwrite ? &dst_off : NULL};
                for (;;) {
                    int64_t copied = copy_between(files, &from, &to, COPY_MAX, 0);
                    if (copied < 0) {
                        error = (int)copied;
                        break;
                    }
                    if (copied == 0) break;
                }
                if (!error) {
                    if (final_mode != create_mode && dst_res->ops->chmod)
                        (void)dst_res->ops->chmod(dst_res->metadata, final_mode);
                    if (dst_res->ops->utimens) {
                        KernelTimespec times[2] = {src_stat.atime, src_stat.mtime};
                        (void)dst_res->ops->utimens(dst_res->metadata, times);
                    }
                }
                kernel_opened_release(&dst_opened);
                if (error) {
                    if (dst_resolved.mount->ops->unlink)
                        (void)dst_resolved.mount->ops->unlink(dst_resolved.mount->fs, dst_resolved.node,
                                                              dst_resolved.rest, 0);
                }
            }
        }
        kernel_path_change_end(&dst_resolved, &change);
    }

    kernel_path_release(&dst_resolved);
    kernel_opened_release(&src_opened);
    if (src_fd_file) guest_file_release(src_fd_file);
    return error;
}

int kernel_files_mkdir_path(KernelFiles *files, const char *path, uint32_t mode) {
    if (!files || !path || path[0] != '/') return -LINUX_EINVAL;
    char buf[KERNEL_PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(buf)) return -LINUX_ENAMETOOLONG;
    memcpy(buf, path, len + 1u);
    for (size_t i = 1u; i <= len; ++i) {
        if (buf[i] != '/' && buf[i] != '\0') continue;
        char saved = buf[i];
        buf[i] = '\0';
        char step[KERNEL_PATH_MAX];
        memcpy(step, buf, i + 1u);
        KernelPath kp = {0};
        int err = kernel_path_resolve(files, KERNEL_AT_FDCWD, step, KERNEL_PATH_ENTRY, &kp);
        if (!err) {
            (void)kernel_files_mkdir(&kp, mode & 07777u, 0);
            kernel_path_release(&kp);
        }
        buf[i] = saved;
    }
    return 0;
}
