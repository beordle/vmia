// A directory of a POSIX host as a guest file system (dir_fs.h).

#include "core/fd/owner.h"
#include "dir_fs.h"
#include "host_file.h"
#include "waiting_call.h"
#include "host/posix/errno_map.h"
#include "../../core/host_unnamed.h"

#include <errno.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#if defined(__APPLE__) || defined(__linux__)
#include <sys/xattr.h>
#endif
#include <unistd.h>
#include <sys/syscall.h>

// How a walk opens the directories it passes through: without needing read permission where the
// host can.
#ifdef O_PATH
#define DIRECTORY_FLAGS (O_PATH | O_DIRECTORY | O_CLOEXEC)
#elif defined(O_SEARCH)
#define DIRECTORY_FLAGS (O_SEARCH | O_DIRECTORY | O_CLOEXEC)
#else
#define DIRECTORY_FLAGS (O_RDONLY | O_DIRECTORY | O_CLOEXEC)
#endif

static int failure(void) { return -linux_errno_from_posix(errno); }

static const DirFsBrokerOps *dir_fs_broker;

void dir_fs_set_broker(const DirFsBrokerOps *ops) { dir_fs_broker = ops; }

static int sys_openat(int dir, const char *name, int flags, mode_t mode) {
    if (dir_fs_broker) return dir_fs_broker->openat(dir, name, flags, (unsigned)mode);
    return openat(dir, name, flags, mode);
}

static int sys_fstatat(int dir, const char *name, struct stat *st, int flags) {
    if (dir_fs_broker) return dir_fs_broker->fstatat(dir, name, st, sizeof(*st), flags);
    return fstatat(dir, name, st, flags);
}

static ssize_t sys_readlinkat(int dir, const char *name, char *buf, size_t cap) {
    if (dir_fs_broker) return dir_fs_broker->readlinkat(dir, name, buf, cap);
    return readlinkat(dir, name, buf, cap);
}

static int sys_mkdirat(int dir, const char *name, mode_t mode) {
    if (dir_fs_broker) return dir_fs_broker->mkdirat(dir, name, (unsigned)mode);
    return mkdirat(dir, name, mode);
}

static int sys_unlinkat(int dir, const char *name, int flags) {
    if (dir_fs_broker) return dir_fs_broker->unlinkat(dir, name, flags);
    return unlinkat(dir, name, flags);
}

static int sys_utimensat(int dir, const char *name, const struct timespec times[2], int flags) {
    if (dir_fs_broker) return dir_fs_broker->utimensat(dir, name, times, sizeof(struct timespec) * 2, flags);
    return utimensat(dir, name, times, flags);
}

static int sys_symlinkat(const char *target, int dir, const char *name) {
    if (dir_fs_broker) return dir_fs_broker->symlinkat(target, dir, name);
    return symlinkat(target, dir, name);
}

static int sys_linkat(int from, const char *from_name, int to, const char *to_name, int flags) {
    if (dir_fs_broker) return dir_fs_broker->linkat(from, from_name, to, to_name, flags);
    return linkat(from, from_name, to, to_name, flags);
}

// What may wait for long when it opens a file: the open of a FIFO, until its other end is open too.
// A guest signal ends that wait (waiting_call.h); an open with O_PATH opens nothing, and does not.
#ifdef O_PATH
#define OPEN_WAITS(flags) (!((flags) & O_PATH))
#else
#define OPEN_WAITS(flags) 1
#endif

#if defined(SYS_openat) || defined(__linux__)
// After a waiting open that a signal ended (EINTR): whether what `path` names is a file whose open
// waits, so that Linux's would end with EINTR too. A signal may end the call before it begins,
// whatever the file; Linux's open of a regular file or a directory does not wait and is not ended,
// and is made again as a call that does not wait.
static int open_interrupted(int dir, const char *path) {
    struct stat status;
    int waits = fstatat(dir, path, &status, 0) || S_ISFIFO(status.st_mode) || S_ISCHR(status.st_mode);
    errno = EINTR;
    return waits;
}
#endif

// openat, as a call that may wait; where the host's headers number no openat, as the C library's.
static int open_at(int dir, const char *path, int flags, mode_t mode) {
    if (dir_fs_broker) return dir_fs_broker->openat(dir, path, flags, (unsigned)mode);
#ifdef SYS_openat
    if (OPEN_WAITS(flags)) {
        const uint64_t args[6] = {(uint64_t)(int64_t)dir, (uint64_t)(uintptr_t)path, (uint64_t)(unsigned)flags, mode};
        int fd = (int)host_posix_waiting_call(SYS_openat, args);
        if (fd >= 0 || errno != EINTR || open_interrupted(dir, path)) return fd;
    }
#endif
    return openat(dir, path, flags, mode);
}

// An open file of this file system.
static int open_host(DirFs *fs, int fd, GuestFdResource *out) {
    int error = host_file_open(fd, fs, fs->block, out);
    if (!error) host_file_set_hostfs(out, fs->hostfs);
    return error;
}

static void block_begin(const DirFs *fs) {
    if (fs->block && fs->block->unlock_before_sleep) fs->block->unlock_before_sleep(fs->block->ctx);
}

static void block_end(const DirFs *fs) {
    if (fs->block && fs->block->lock_after_sleep) fs->block->lock_after_sleep(fs->block->ctx);
}

// ---- Walking a path inside the root ------------------------------------------------------------

// The directories a walk went through, as a stack of descriptors: ".." pops one instead of asking
// the host, so a path cannot climb above the root. fds[0] is where the walk started; above a
// start below the root, ".." climbs with the host's ".." until it reaches the root, once the start
// is known to still be below it (below_root).
typedef struct {
    int fds[KERNEL_PATH_MAX / 2];
    size_t depth;      // fds[0..depth] are the walk's directories
    int bottom_owned;  // fds[0] was opened by climbing, and is closed with the walk
    int bottom_is_root;
    // Where the walk ended: `name` relative to fds[depth], "." for that directory itself. The
    // host call must not follow `name` when `nofollow` is set.
    const char *name;
    int nofollow;
    // Set by a walk that left a link in the last component unfollowed (walk_path's `lazy`): the
    // call tries `name` without following, and walks again with `follow` when it was a link.
    int unresolved;
    // fds[1] is the directory of the last component, which openat2 reached in one call
    // (walk_beneath): the directories between are not on the stack.
    int beneath;
    KernelWalk steps; // the components and the links followed (core/fs/fs.h)
} Walk;

static int walk_top(const Walk *walk) { return walk->fds[walk->depth]; }

static void close_dir_fd(int fd) {
    if (dir_fs_broker && dir_fs_broker->forget_dir) dir_fs_broker->forget_dir(fd);
    close(fd);
}

static void walk_reset(const DirFs *fs, Walk *walk) {
    while (walk->depth) close_dir_fd(walk->fds[walk->depth--]);
    if (walk->bottom_owned) close_dir_fd(walk->fds[0]);
    walk->fds[0] = fs->root;
    walk->bottom_owned = 0;
    walk->bottom_is_root = 1;
}

static void walk_close(Walk *walk) {
    while (walk->depth) close_dir_fd(walk->fds[walk->depth--]);
    if (walk->bottom_owned) close_dir_fd(walk->fds[0]);
    walk->bottom_owned = 0;
}

static int same_file(const struct stat *status, dev_t dev, ino_t ino) {
    return status->st_dev == dev && status->st_ino == ino;
}

// Whether host directory `dir` is still below the root: a guest directory node can be moved out of
// it on the host, and climbing from there must not reach the host's files. Returns 0 when it is
// below, -LINUX_ENOENT when it no longer is in this file system.
static int below_root(const DirFs *fs, int dir) {
    int here = dup(dir);
    if (here < 0) return failure();
    int error = -LINUX_ENOENT;
    for (;;) {
        struct stat status, above;
        if (fstat(here, &status)) {
            error = failure();
            break;
        }
        if (same_file(&status, fs->root_dev, fs->root_ino)) {
            error = 0;
            break;
        }
        int parent = openat(here, "..", DIRECTORY_FLAGS);
        if (parent < 0) {
            error = failure();
            break;
        }
        close(here);
        here = parent;
        if (fstat(here, &above)) {
            error = failure();
            break;
        }
        if (same_file(&above, status.st_dev, status.st_ino)) break; // the host's root
    }
    close(here);
    return error;
}

static int walk_up(const DirFs *fs, Walk *walk) {
    if (walk->depth) {
        close(walk->fds[walk->depth--]);
        return 0;
    }
    if (walk->bottom_is_root) return 0;
    if (!walk->bottom_owned) {
        // Climbing above where the walk started: only once it is known to be below the root.
        int error = below_root(fs, walk->fds[0]);
        if (error) return error;
    }
    struct stat here, above;
    if (fstat(walk->fds[0], &here)) return failure();
    if (same_file(&here, fs->root_dev, fs->root_ino)) {
        walk_reset(fs, walk);
        return 0;
    }
    int parent = openat(walk->fds[0], "..", DIRECTORY_FLAGS);
    if (parent < 0) return failure();
    if (fstat(parent, &above)) {
        int error = failure();
        close(parent);
        return error;
    }
    if (same_file(&above, here.st_dev, here.st_ino)) {
        // The host's root, never passing this one: the start left it while the walk climbed.
        close(parent);
        return -LINUX_ENOENT;
    }
    if (walk->bottom_owned) close(walk->fds[0]);
    walk->fds[0] = parent;
    walk->bottom_owned = 1;
    if (same_file(&above, fs->root_dev, fs->root_ino)) walk_reset(fs, walk);
    return 0;
}

// Walks `path` from `dir`. With `follow`, a symbolic link in the last component is followed too;
// with `lazy` as well, the walk does not look whether the last component is a link (core/ followed
// the links it saw, so it rarely is one): it sets walk->unresolved, and the call, which then
// does not follow, finds out itself and walks again (walk_again).
// Release the walk with walk_close whatever this returns.
static int walk_steps(const DirFs *fs, KernelFsNode dir, const char *path, int follow, int lazy, int fast,
                      Walk *walk);

static int walk_lazily(const DirFs *fs, KernelFsNode dir, const char *path, int follow, int lazy, Walk *walk) {
    return walk_steps(fs, dir, path, follow, lazy, 1, walk);
}

#if defined(__linux__) && defined(SYS_openat2)
// Linux: the directories of `path` before its last component, in one call. openat2 walks them as
// the walk below would: RESOLVE_IN_ROOT from the root (an absolute link starts again at the root,
// ".." stops there) and RESOLVE_BENEATH from a directory below it (an absolute link or a ".."
// above the start fails with EXDEV, and the walk below takes over); no magic links. The rule that
// makes one call enough: a path a file system is given never crosses a guest mount (core/ finds
// the mounts on the way first, core/fd/files.h), so everything below `dir` is this file system's.
#ifdef __ANDROID__
// Android's untrusted_app seccomp filter kills processes with SIGSYS on SYS_openat2 (437).
static _Atomic int no_openat2 = 1;
#else
static _Atomic int no_openat2; // this host has none
#endif

// openat2 of `path` below `dir`, kept inside the root as the walk below keeps it.
static int open_beneath(const DirFs *fs, int dir, const char *path, uint64_t flags, uint64_t mode) {
    if (no_openat2 || dir_fs_broker) return -1;
    struct {
        uint64_t flags, mode, resolve;
    } how = {.flags = flags, .mode = mode,
             .resolve = (dir == fs->root ? 0x10 /* RESOLVE_IN_ROOT */ : 0x08 /* RESOLVE_BENEATH */) |
                        0x02 /* RESOLVE_NO_MAGICLINKS */};
    const uint64_t args[6] = {(uint64_t)(int64_t)dir, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)&how,
                              sizeof(how)};
    int fd = OPEN_WAITS(flags) ? (int)host_posix_waiting_call(SYS_openat2, args) : -1;
    if (!OPEN_WAITS(flags) || (fd < 0 && errno == EINTR && !open_interrupted(dir, path)))
        fd = (int)syscall(SYS_openat2, dir, path, &how, sizeof(how));
    if (fd < 0 && errno == ENOSYS) no_openat2 = 1;
    return fd;
}

// Returns the directory's descriptor, or -1 when the walk below must do it (any failure: the
// walk then reports it as it would have).
static int walk_beneath(const DirFs *fs, int dir, const char *path) {
    const char *last = strrchr(path, '/');
    if (!last || last == path) return -1;
    char prefix[KERNEL_PATH_MAX];
    size_t length = (size_t)(last - path);
    memcpy(prefix, path, length);
    prefix[length] = 0;
    return open_beneath(fs, dir, prefix, DIRECTORY_FLAGS, 0);
}

// Opening a path of several components whose last is not followed, in one call: an index of an
// immutable layer (core/fs/indexfs.h) opens its files by their path from the root. The rule of
// walk_beneath makes it right; any failure (a link on the way, a missing name) is left to the walk,
// which reports it as it always does. For a confined root and an existing file only (no O_CREAT).
// Returns the descriptor or -1.
static int open_whole(const DirFs *fs, int dir, const char *path, int flags) {
    return open_beneath(fs, dir, path, (uint64_t)(unsigned)(flags | O_NOFOLLOW), 0);
}
#else
static int walk_beneath(const DirFs *fs, int dir, const char *path) {
    (void)fs, (void)dir, (void)path;
    return -1;
}

static int open_whole(const DirFs *fs, int dir, const char *path, int flags) {
    (void)fs, (void)dir, (void)path, (void)flags;
    return -1;
}
#endif

static int walk_steps(const DirFs *fs, KernelFsNode dir, const char *path, int follow, int lazy, int fast,
                      Walk *walk) {
    walk->fds[0] = (int)dir.handle;
    walk->depth = 0;
    walk->bottom_owned = 0;
    walk->bottom_is_root = walk->fds[0] == fs->root;
    walk->nofollow = 0;
    walk->unresolved = 0;
    walk->beneath = 0;
    if (!fs->confined && !dir_fs_broker) {
        // The host's own root: the host resolves the path as Linux would.
        walk->name = *path ? path : ".";
        walk->nofollow = !follow;
        return 0;
    }

    // One name in `dir`, as core/ gives every call on a file system it walks node by node: nothing
    // to walk, unless a link there is to be followed now.
    size_t single = strcspn(path, "/");
    if (single && !path[single] && single <= KERNEL_NAME_MAX && strcmp(path, ".") && strcmp(path, "..")) {
        walk->name = path;
        walk->nofollow = 1;
        walk->unresolved = follow && lazy;
        if (!follow || lazy) return 0;
    }

    KernelWalk *steps = &walk->steps;
    const char *rest = path;
    int beneath = fast ? walk_beneath(fs, walk->fds[0], path) : -1;
    if (beneath >= 0) {
        walk->fds[++walk->depth] = beneath;
        walk->beneath = 1;
        rest = strrchr(path, '/') + 1;
    }
    int error = kernel_walk_init(steps, rest);
    if (error) return error;
    for (;;) {
        int step = kernel_walk_next(steps);
        if (step < 0) return step;
        if (step == KERNEL_WALK_END) {
            walk->name = ".";
            return 0;
        }
        if (step == KERNEL_WALK_DOT) continue;
        if (step == KERNEL_WALK_DOTDOT) {
            if ((error = walk_up(fs, walk))) return error;
            continue;
        }
        walk->name = steps->name;
        walk->nofollow = 1;
        int final = steps->last;
        if (final && !follow) return 0;
        if (final && lazy && !steps->links) {
            walk->unresolved = 1;
            return 0;
        }

        int parent = walk_top(walk);
        error = 0;
        if (!final) {
            int fd = sys_openat(parent, steps->name, DIRECTORY_FLAGS | O_NOFOLLOW, 0);
            if (fd >= 0) {
                if (walk->depth + 1 == sizeof(walk->fds) / sizeof(walk->fds[0])) {
                    close(fd);
                    return -LINUX_ENAMETOOLONG;
                }
                walk->fds[++walk->depth] = fd;
                continue;
            }
            // A symbolic link fails as not a directory (or a loop, by host).
            if (errno != ENOTDIR && errno != ELOOP && errno != EMLINK) return failure();
            error = failure();
        }
        char target[KERNEL_PATH_MAX];
        ssize_t size = sys_readlinkat(parent, steps->name, target, sizeof(target));
        if (size < 0) {
            // Not a link: the last component is what the walk ends at, missing or not.
            if (final && (errno == EINVAL || errno == ENOENT)) return 0;
            return error ? error : failure();
        }
        if ((size_t)size == sizeof(target)) return -LINUX_ENAMETOOLONG;
        if (walk->beneath) {
            // A link where openat2 left the walk: its ".." needs the directories openat2 went
            // through, which only the step by step walk keeps.
            walk_close(walk);
            return walk_steps(fs, dir, path, follow, lazy, 0, walk);
        }
        int absolute = kernel_walk_follow(steps, target, (size_t)size);
        if (absolute < 0) return absolute;
        if (absolute) walk_reset(fs, walk);
    }
}

static int walk_path(const DirFs *fs, KernelFsNode dir, const char *path, int follow, Walk *walk) {
    return walk_lazily(fs, dir, path, follow, 0, walk);
}

// The last component of a lazy walk was a link: walks `path` again, following it.
static int walk_again(const DirFs *fs, KernelFsNode dir, const char *path, Walk *walk) {
    walk_close(walk);
    return walk_path(fs, dir, path, 1, walk);
}

// ---- File system operations -----------------------------------------------------------------

#if defined(__APPLE__) || defined(__linux__)
static ssize_t fd_getxattr(int fd, const char *attr, void *value, size_t size) {
#ifdef __APPLE__
    return fgetxattr(fd, attr, value, size, 0, 0);
#else
    return host_file_internal_xattr_opath(fd, KXATTR_GET, attr, value, size);
#endif
}

static int fd_setxattr(int fd, const char *attr, const void *value, size_t size) {
#ifdef __APPLE__
    return fsetxattr(fd, attr, value, size, 0, 0);
#else
    return host_file_internal_xattr_opath(fd, KXATTR_SET, attr, (void *)value, size) < 0 ? -1 : 0;
#endif
}

static int fd_removexattr(int fd, const char *attr) {
#ifdef __APPLE__
    return fremovexattr(fd, attr, 0);
#else
    return host_file_internal_xattr_opath(fd, KXATTR_REMOVE, attr, NULL, 0) < 0 ? -1 : 0;
#endif
}

static int is_noattr_or_unsupported_errno(int err) {
#ifdef __APPLE__
    return err == ENOATTR || err == ENOTSUP || err == EOPNOTSUPP;
#else
    return err == ENODATA || err == EOPNOTSUPP;
#endif
}

static int is_noattr_errno(int err) {
#ifdef __APPLE__
    return err == ENOATTR;
#else
    return err == ENODATA;
#endif
}

typedef struct {
    int parent;
    const char *name;
    int nofollow;
} DirFlagsReadCtx;

static int read_dir_flags_fd_cb(void *context, uint32_t *out) {
    const DirFlagsReadCtx *c = context;
    uint32_t value = 0;
    ssize_t got = fd_getxattr(c->parent, "user.vmia.dirflags", &value, sizeof(value));
    if (got < 0) {
        if (!is_noattr_or_unsupported_errno(errno)) return -LINUX_EIO;
        *out = 0;
        return 0;
    }
    if (got != (ssize_t)sizeof(value) || (value & ~(KERNEL_FILE_NOUNLINK | KERNEL_FILE_DATAVAULT)))
        return -LINUX_EIO;
    *out = value;
    return 0;
}

static int read_dir_flags_at_cb(void *context, uint32_t *out) {
    const DirFlagsReadCtx *c = context;
    *out = 0;
#ifdef __linux__
    if (!dir_fs_broker) {
        uint32_t value = 0;
        ssize_t got = host_xattr_at(c->parent, c->name, c->nofollow, KXATTR_GET,
                                    "user.vmia.dirflags", &value, sizeof(value), 0);
        if (got < 0) return is_noattr_or_unsupported_errno(errno) ? 0 : -LINUX_EIO;
        if (got != (ssize_t)sizeof(value) || (value & ~(KERNEL_FILE_NOUNLINK | KERNEL_FILE_DATAVAULT)))
            return -LINUX_EIO;
        *out = value;
        return 0;
    }
#endif
    int fd = sys_openat(c->parent, c->name, DIRECTORY_FLAGS | (c->nofollow ? O_NOFOLLOW : 0), 0);
    if (fd >= 0) {
        DirFlagsReadCtx fctx = {.parent = fd};
        (void)read_dir_flags_fd_cb(&fctx, out);
        close(fd);
    }
    return 0;
}

static void apply_dir_flags_fd(int fd, KernelStat *out) {
    DirFlagsReadCtx ctx = {.parent = fd};
    uint32_t flags = 0;
    if (!kernel_dir_flags_resolve(out, read_dir_flags_fd_cb, &ctx, &flags))
        out->file_flags = flags;
}

static void apply_dir_flags_at(int parent, const char *name, int nofollow, uint32_t mode, KernelStat *out) {
    (void)mode;
    if (!strcmp(name, ".")) {
        apply_dir_flags_fd(parent, out);
        return;
    }
    DirFlagsReadCtx ctx = {.parent = parent, .name = name, .nofollow = nofollow};
    uint32_t flags = 0;
    if (!kernel_dir_flags_resolve(out, read_dir_flags_at_cb, &ctx, &flags))
        out->file_flags = flags;
}
#endif

static uid_t cached_host_uid(void) {
    static _Atomic int ready;
    static uid_t uid;
    if (!atomic_load_explicit(&ready, memory_order_acquire)) {
        uid = getuid();
        atomic_store_explicit(&ready, 1, memory_order_release);
    }
    return uid;
}

static int fs_lookup_identity(void *opaque, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    (void)opaque;
    int parent = (int)dir.handle;
    struct stat status;
    if (child) {
        // One name below a directory of the file system, not a link: still inside the root.
        int fd = sys_openat(parent, name, DIRECTORY_FLAGS | O_NOFOLLOW, 0);
        if (fd >= 0) {
            if (fstat(fd, &status)) {
                int error = failure();
                close(fd);
                return error;
            }
            host_stat_to_kernel(&status, out);
            if (status.st_uid == cached_host_uid()) host_owner_apply_at(fd, ".", 1, out);
            *child = (KernelFsNode){.handle = (uintptr_t)fd};
            return 0;
        }
        int open_err = errno;
        if (open_err == ENOENT || open_err == ENAMETOOLONG || open_err == EBADF)
            return -linux_errno_from_posix(open_err);
        if (sys_fstatat(parent, name, &status, AT_SYMLINK_NOFOLLOW)) return failure();
        if (S_ISDIR(status.st_mode)) return -linux_errno_from_posix(open_err);
        host_stat_to_kernel(&status, out);
        if (status.st_uid == cached_host_uid()) host_owner_apply_at(parent, name, 1, out);
        return 0;
    }
    if (sys_fstatat(parent, name, &status, AT_SYMLINK_NOFOLLOW)) return failure();
    host_stat_to_kernel(&status, out);
    if (status.st_uid == cached_host_uid()) host_owner_apply_at(parent, name, 1, out);
    return 0;
}

static int fs_lookup(void *opaque, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    int error = fs_lookup_identity(opaque, dir, name, out, child);
#if defined(__APPLE__) || defined(__linux__)
    if (!error && ((DirFs *)opaque)->confined && S_ISDIR(out->mode)) {
        if (child) apply_dir_flags_fd((int)child->handle, out);
        else apply_dir_flags_at((int)dir.handle, name, 1, out->mode, out);
    }
#endif
    return error;
}

// The host refuses its user a file it owns that core/ let the guest open (root, whose
// CAP_DAC_OVERRIDE opens a 0000 file; refactor/15-credentials.md, section 4): the owner's bits the
// open needs are lent to the file for the call, and taken back. A regular file or a directory only
// (no FIFO, whose open waits). The descriptor, or -1 with errno (EACCES where nothing was lent).
static int open_lent(int dir, const char *name, int flags, int nofollow) {
    int access = flags & O_ACCMODE;
    mode_t needed = (access != O_WRONLY ? S_IRUSR : 0) | (access != O_RDONLY || (flags & O_TRUNC) ? S_IWUSR : 0);
    struct stat status;
    if (sys_fstatat(dir, name, &status, nofollow ? AT_SYMLINK_NOFOLLOW : 0) || status.st_uid != geteuid() ||
        !(S_ISREG(status.st_mode) || S_ISDIR(status.st_mode)) || (status.st_mode & needed) == needed ||
        host_file_fchmodat(dir, name, (status.st_mode & 07777) | needed, nofollow)) {
        errno = EACCES;
        return -1;
    }
    int fd = open_at(dir, name, flags | (nofollow ? O_NOFOLLOW : 0), 0);
    int saved = errno;
    (void)host_file_fchmodat(dir, name, status.st_mode & 07777, nofollow);
    errno = saved;
    return fd;
}

static int fs_open(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                   const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    DirFs *fs = opaque;
    *out = (KernelOpened){0};
    int flags = host_open_flags(kflags);
    if (flags < 0) return -LINUX_EOPNOTSUPP;
    int exclusive = (kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL);
    Walk walk;
    int follow = !(kflags & KOPEN_NOFOLLOW) && !exclusive;
    // Opening a FIFO waits for the other end, without the process's locks (block_begin): only an
    // open that may wait lets go of them, since what the caller resolved under them may change
    // meanwhile (core/fd/files.h, KernelPath).
    // One that only makes a new file, or only opens a directory, never waits, and its caller may count
    // on that (core/fs/dir_lock.h).
    int waits = OPEN_WAITS(flags) && !exclusive && !(kflags & KOPEN_DIRECTORY);
    if (!follow && !(kflags & KOPEN_CREAT) && fs->confined && strchr(path, '/')) {
        if (waits) block_begin(fs);
        int fd = open_whole(fs, (int)dir.handle, path, flags);
        if (waits) block_end(fs);
        if (fd >= 0) return open_host(fs, fd, &out->resource);
    }
    // O_PATH with O_NOFOLLOW opens a link itself instead of failing: that one walks at once.
    int error = walk_lazily(fs, dir, path, follow, !(kflags & KOPEN_PATH), &walk);
    for (int again = 0; !error; again = 1) {
        int nofollow = walk.nofollow ? O_NOFOLLOW : 0;
#ifdef __APPLE__
        if (kflags & KOPEN_PATH) {
            flags |= O_EVTONLY;
            // O_SYMLINK opens the link itself. The host rejects it combined with O_NOFOLLOW.
            if (nofollow) nofollow = O_SYMLINK;
            flags &= ~O_NOFOLLOW;
        }
#endif
        if (waits) block_begin(fs);
        mode_t bits = (mode_t)(mode & HOST_FILE_PERMISSIONS);
        int fd = waits ? open_at(walk_top(&walk), walk.name, flags | nofollow, bits)
                       : sys_openat(walk_top(&walk), walk.name, flags | nofollow, bits);
        error = fd < 0 ? failure() : 0;
        if (waits) block_end(fs);
        if (error == -LINUX_EACCES && !(kflags & KOPEN_PATH)) {
            fd = open_lent(walk_top(&walk), walk.name, flags & ~(O_CREAT | O_EXCL), walk.nofollow);
            error = fd < 0 ? failure() : 0;
        }
        if (error == -LINUX_ELOOP && walk.unresolved && !again) {
            // A link where the call follows one.
            error = walk_again(fs, dir, path, &walk);
            continue;
        }
        if (!error) error = open_host(fs, fd, &out->resource);
        break;
    }
    walk_close(&walk);
    return error;
}

#if (defined(__linux__) && defined(SYS_openat2)) || defined(O_NOFOLLOW_ANY)
#define WHOLE_PATHS 1
// KernelFsOps.open_whole and stat_whole: the host walks the whole path and refuses every link
// (Linux: openat2 with RESOLVE_NO_SYMLINKS, but the last component's with O_PATH | O_NOFOLLOW,
// which opens the link itself; macOS: O_NOFOLLOW_ANY), and so never leaves `dir`: the path has no
// ".." and no link to leave by (Linux also says so, RESOLVE_BENEATH). The descriptor, or -1 with
// errno.
static int open_no_links(const DirFs *fs, int dir, const char *path, int flags) {
    int waits = OPEN_WAITS(flags);
    if (waits) block_begin(fs);
#ifdef __linux__
    int fd = -1;
    if (dir_fs_broker) {
        if (dir_fs_broker->open_no_links) fd = dir_fs_broker->open_no_links(dir, path, flags);
        else errno = ENOSYS;
    } else if (no_openat2) {
        errno = ENOSYS;
    } else {
        struct {
            uint64_t flags, mode, resolve;
        } how = {.flags = (uint64_t)(unsigned)flags,
                 .resolve = 0x08 /* RESOLVE_BENEATH */ | 0x04 /* RESOLVE_NO_SYMLINKS */ | 0x02 /* RESOLVE_NO_MAGICLINKS */};
        const uint64_t args[6] = {(uint64_t)(int64_t)dir, (uint64_t)(uintptr_t)path, (uint64_t)(uintptr_t)&how,
                                  sizeof(how)};
        fd = waits ? (int)host_posix_waiting_call(SYS_openat2, args) : -1;
        if (!waits || (fd < 0 && errno == EINTR && !open_interrupted(dir, path)))
            fd = (int)syscall(SYS_openat2, dir, path, &how, sizeof(how));
        if (fd < 0 && errno == ENOSYS) no_openat2 = 1;
    }
#else
    // Darwin rejects O_NOFOLLOW together with O_NOFOLLOW_ANY. The latter
    // covers the leaf too. Keep the original flags for fs_open_whole's
    // decision to return a link or ask for a component walk.
    int fd = open_at(dir, path, (flags & ~O_NOFOLLOW) | O_NOFOLLOW_ANY, 0);
#endif
    int error = errno;
    if (waits) block_end(fs);
    errno = error;
    return fd;
}

// What a whole path's failure `error` (an errno) tells core/: the open's answer, or to walk.
static int whole_failure(int error) {
    return error == ENOENT || error == ENOTDIR ? -linux_errno_from_posix(error) : KERNEL_FS_WALK;
}

// The directory that holds the last component of `path`, in one call: *parent (closed with
// close_parent) and the last component's name. 0 or whole_failure's.
static int open_parent(const DirFs *fs, KernelFsNode dir, const char *path, int *parent, const char **last) {
    const char *slash = strrchr(path, '/');
    *parent = (int)dir.handle;
    *last = slash ? slash + 1 : path;
    if (!slash) return 0;
    char prefix[KERNEL_PATH_MAX];
    memcpy(prefix, path, (size_t)(slash - path));
    prefix[slash - path] = 0;
    *parent = open_no_links(fs, (int)dir.handle, prefix, DIRECTORY_FLAGS);
    return *parent < 0 ? whole_failure(errno) : 0;
}

static void close_parent(KernelFsNode dir, int parent) {
    if (parent != (int)dir.handle) close(parent);
}

// KERNEL_FS_LINK with the target of link `last` in `parent`, or KERNEL_FS_WALK.
static int read_link(int parent, const char *last, KernelFsLink *link) {
    ssize_t size = link ? sys_readlinkat(parent, last, link->target, sizeof(link->target)) : -1;
    if (size < 0 || (size_t)size >= sizeof(link->target)) return KERNEL_FS_WALK;
    link->target[size] = 0;
    link->length = (size_t)size;
    return KERNEL_FS_LINK;
}

static int fs_open_whole(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, KernelOpened *out,
                         KernelFsLink *link) {
    DirFs *fs = opaque;
    *out = (KernelOpened){0};
    int flags = host_open_flags(kflags);
    if (flags < 0) return KERNEL_FS_WALK;
    int fd = open_no_links(fs, (int)dir.handle, path, flags);
    if (fd >= 0) return open_host(fs, fd, &out->resource);
    int error = errno;
    if (error != ELOOP || (flags & O_NOFOLLOW)) return whole_failure(error);
    // A link: the last component, which the open follows, or one before it (core/ walks).
    if (dir_fs_broker && dir_fs_broker->stat_whole && link) {
        struct stat ignored;
        size_t link_len = 0;
        int rc = dir_fs_broker->stat_whole((int)dir.handle, path, 0, &ignored, sizeof(ignored), NULL, 0, NULL,
                                           link->target, sizeof(link->target), &link_len);
        if (rc == 1 && link_len < sizeof(link->target)) {
            link->target[link_len] = 0;
            link->length = link_len;
            return KERNEL_FS_LINK;
        }
        return KERNEL_FS_WALK;
    }
    int parent;
    const char *last;
    if (open_parent(fs, dir, path, &parent, &last)) return KERNEL_FS_WALK;
    int result = read_link(parent, last, link);
    close_parent(dir, parent);
    return result;
}

// The directory first, then the last component in it: a link there is told by its stat, without
// a failure first.
static int fs_stat_whole(void *opaque, KernelFsNode dir, const char *path, int nofollow, KernelStat *out,
                         KernelFsLink *link) {
    if (dir_fs_broker && dir_fs_broker->stat_whole) {
        struct stat status;
        unsigned char owner_buf[KERNEL_OWNER_MAX];
        size_t owner_len = 0, link_len = 0;
        int rc = dir_fs_broker->stat_whole((int)dir.handle, path, nofollow, &status, sizeof(status),
                                           owner_buf, sizeof(owner_buf), &owner_len,
                                           link ? link->target : NULL, link ? sizeof(link->target) : 0, &link_len);
        if (rc < 0) return whole_failure(errno);
        if (rc == 1) {
            if (!link || link_len >= sizeof(link->target)) return KERNEL_FS_WALK;
            link->target[link_len] = 0;
            link->length = link_len;
            return KERNEL_FS_LINK;
        }
        host_stat_to_kernel(&status, out);
        if (status.st_uid == cached_host_uid() && (S_ISREG(status.st_mode) || S_ISDIR(status.st_mode))) {
            KernelOwner owner;
            if (owner_len > 0 && !kernel_owner_decode(owner_buf, owner_len, &owner))
                kernel_owner_apply(out, &owner);
            else
                kernel_owner_apply(out, NULL);
        }
        return 0;
    }
    int parent;
    const char *last;
    int error = open_parent(opaque, dir, path, &parent, &last);
    if (error) return error;
    struct stat status;
    if (sys_fstatat(parent, last, &status, AT_SYMLINK_NOFOLLOW)) {
        error = whole_failure(errno);
    } else if (S_ISLNK(status.st_mode) && !nofollow) {
        error = read_link(parent, last, link);
    } else {
        host_stat_to_kernel(&status, out);
        if (status.st_uid == cached_host_uid()) host_owner_apply_at(parent, last, 1, out);
    }
    close_parent(dir, parent);
    return error;
}
#endif

static int describe_fd(const DirFs *fs, int fd, char *out, size_t cap);

// open(O_TMPFILE): an unnamed file of the host's in the directory `path` names (core/host_unnamed.h).
static int fs_tmpfile(void *opaque, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      KernelOpened *out) {
    DirFs *fs = opaque;
    *out = (KernelOpened){0};
    Walk walk;
    int error = walk_path(fs, dir, path, 1, &walk);
    int directory = error ? -1 : sys_openat(walk_top(&walk), walk.name, DIRECTORY_FLAGS, 0);
    if (!error && directory < 0) error = failure();
    walk_close(&walk);
    int64_t file;
    char origin[KERNEL_PATH_MAX];
#if defined(__linux__) && defined(O_TMPFILE)
    if (!error && dir_fs_broker) {
        // A caged worker opens nothing itself: the broker makes the file in the directory it is sent.
        int flags = host_open_flags(kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_DIRECTORY));
        int made = flags < 0 ? -1 : dir_fs_broker->openat(directory, ".", flags | O_TMPFILE, mode & HOST_FILE_PERMISSIONS);
        if (flags < 0) error = -LINUX_EOPNOTSUPP;
        else if (made < 0) {
            error = failure();
            if (!error) error = -LINUX_EIO; // a failure that left errno alone: the file is not there
        } else {
            file = made;
        }
    } else
#endif
    if (!error) error = host_unnamed_create(directory, kflags, mode, &file);
    int described = error ? -1 : describe_fd(fs, directory, origin, sizeof(origin));
    if (directory >= 0) close(directory);
    if (!error) error = open_host(fs, (int)file, &out->resource);
    if (!error) host_file_note_unnamed(&out->resource, described ? NULL : origin);
    return error;
}

// An open file of this file system gets a name (KernelFsOps.link_file, core/host_unnamed.h).
static int fs_link_file(void *opaque, const GuestFdResource *file, KernelFsNode to, const char *to_path) {
    DirFs *fs = opaque;
    if (host_file_owner(file) != fs) return -LINUX_EXDEV;
    Walk walk;
    int error = walk_path(fs, to, to_path, 0, &walk);
    if (!error && dir_fs_broker)
        error = dir_fs_broker->link_file(host_file_fd(file), walk_top(&walk), walk.name) ? failure() : 0;
    else if (!error)
        error = host_unnamed_link(host_file_fd(file), walk_top(&walk), walk.name);
    walk_close(&walk);
    return error;
}

static int fs_stat(void *opaque, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    DirFs *fs = opaque;
    struct stat status;
#if defined(__APPLE__) && defined(AT_SYMLINK_NOFOLLOW_ANY) && defined(AT_RESOLVE_BENEATH)
    // A two-name miss (e.g. an absent opacity marker) needs no new
    // descriptor. Let the ordinary walk handle links, dot components,
    // unsupported hosts and every positive result, including owner records.
    if (fs->confined && !dir_fs_broker && nofollow) {
        const char *slash = strchr(path, '/');
        if (slash && slash > path && slash - path <= KERNEL_NAME_MAX && slash[1] &&
            !strchr(slash + 1, '/') && strlen(slash + 1) <= KERNEL_NAME_MAX &&
            strncmp(path, "./", 2) && strncmp(path, "../", 3) && strcmp(slash + 1, ".") && strcmp(slash + 1, "..") &&
            sys_fstatat((int)dir.handle, path, &status, AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH) && errno == ENOENT)
            return -LINUX_ENOENT;
    }
#endif
    Walk walk;
    int error = walk_lazily(fs, dir, path, !nofollow, 1, &walk);
    if (!error && sys_fstatat(walk_top(&walk), walk.name, &status, walk.nofollow ? AT_SYMLINK_NOFOLLOW : 0))
        error = failure();
    if (!error && walk.unresolved && S_ISLNK(status.st_mode)) {
        error = walk_again(fs, dir, path, &walk);
        if (!error && sys_fstatat(walk_top(&walk), walk.name, &status, walk.nofollow ? AT_SYMLINK_NOFOLLOW : 0))
            error = failure();
    }
    if (!error) {
        host_stat_to_kernel(&status, out);
        if (status.st_uid == cached_host_uid()) host_owner_apply_at(walk_top(&walk), walk.name, walk.nofollow, out);
#if defined(__APPLE__) || defined(__linux__)
        if (fs->confined && S_ISDIR(status.st_mode))
            apply_dir_flags_at(walk_top(&walk), walk.name, walk.nofollow, (uint32_t)status.st_mode, out);
#endif
    }
    walk_close(&walk);
    return error;
}

static int fs_statfs(void *opaque, KernelFsNode dir, const char *path, KernelStatfs *out) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, 1, &walk);
    if (!error) {
        int fd = sys_openat(walk_top(&walk), walk.name,
                            host_open_flags(KOPEN_PATH | KOPEN_NONBLOCK) | (walk.nofollow ? O_NOFOLLOW : 0), 0);
        struct statvfs status;
        if (fd < 0) error = failure();
        else if (fstatvfs(fd, &status)) error = failure();
        else host_statfs_to_kernel(&status, out);
        if (fd >= 0) close(fd);
    }
    walk_close(&walk);
    return error;
}

static int64_t fs_readlink(void *opaque, KernelFsNode dir, const char *path, char *out, size_t cap) {
    DirFs *fs = opaque;
    Walk walk;
    int64_t result = walk_path(fs, dir, path, 0, &walk);
    if (!result) {
        ssize_t size = sys_readlinkat(walk_top(&walk), walk.name, out, cap);
        result = size < 0 ? failure() : size;
    }
    walk_close(&walk);
    return result;
}

static int fs_mkdir(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
    if (!error && sys_mkdirat(walk_top(&walk), walk.name, (mode_t)(mode & HOST_FILE_PERMISSIONS))) error = failure();
    walk_close(&walk);
    return error;
}

static int fs_mknod(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                 const KernelNewOwner *owner) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    (void)device;
    DirFs *fs = opaque;
    if (!S_ISFIFO(mode) && !S_ISSOCK(mode)) return -LINUX_EPERM;
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
#ifdef __linux__
    // A host FIFO or socket keeps no record: no set-ID or sticky bit (as host_owner_chmod_at).
    mode &= (uint32_t)S_IFMT | HOST_FILE_PERMISSIONS;
    if (!error && (dir_fs_broker ? dir_fs_broker->mknodat(walk_top(&walk), walk.name, mode)
                                 : mknodat(walk_top(&walk), walk.name, (mode_t)mode, 0)))
        error = failure();
#else
    if (!error && !S_ISFIFO(mode)) error = -LINUX_EPERM;
    if (!error && mkfifoat(walk_top(&walk), walk.name, (mode_t)(mode & HOST_FILE_PERMISSIONS))) error = failure();
#endif
    walk_close(&walk);
    return error;
}

static int fs_unlink(void *opaque, KernelFsNode dir, const char *path, int remove_directory) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
    if (!error && sys_unlinkat(walk_top(&walk), walk.name, remove_directory ? AT_REMOVEDIR : 0)) {
        error = failure();
#ifdef __APPLE__
        // Darwin refuses to unlink a directory with EPERM; Linux says EISDIR, which callers use
        // to retry with AT_REMOVEDIR.
        struct stat status;
        if (error == -LINUX_EPERM && !remove_directory &&
            !fstatat(walk_top(&walk), walk.name, &status, AT_SYMLINK_NOFOLLOW) && S_ISDIR(status.st_mode))
            error = -LINUX_EISDIR;
#endif
    }
    walk_close(&walk);
    return error;
}

static int rename_entries(int from, const char *from_name, int to, const char *to_name, unsigned flags) {
    if (dir_fs_broker) return dir_fs_broker->renameat2(from, from_name, to, to_name, flags);
    if (!flags) return renameat(from, from_name, to, to_name);
#if defined(__linux__) && defined(SYS_renameat2)
    // Linux's flags are KERNEL_RENAME_*.
    return (int)syscall(SYS_renameat2, from, from_name, to, to_name, flags);
#elif defined(__APPLE__)
    unsigned host = (flags & KERNEL_RENAME_NOREPLACE ? RENAME_EXCL : 0) | (flags & KERNEL_RENAME_EXCHANGE ? RENAME_SWAP : 0);
    return renameatx_np(from, from_name, to, to_name, host);
#else
    (void)from, (void)from_name, (void)to, (void)to_name;
    errno = EINVAL;
    return -1;
#endif
}

static int fs_rename(void *opaque, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                     unsigned flags) {
    DirFs *fs = opaque;
    Walk source, target;
    int error = walk_path(fs, from, from_path, 0, &source);
    int target_error = walk_path(fs, to, to_path, 0, &target);
    if (!error) error = target_error;
    if (!error && rename_entries(walk_top(&source), source.name, walk_top(&target), target.name, flags))
        error = failure();
    walk_close(&target);
    walk_close(&source);
    return error;
}

#ifdef __ANDROID__
// Android SELinux denies linkat() for untrusted_app on app_data_file (EACCES).
// Fall back to copying a regular file (or duplicating a symlink when nofollow)
// into the target path with O_CREAT|O_EXCL so EEXIST/EPERM-on-dir semantics hold.
static int android_link_copy_fallback(int from_dir, const char *from_name, int to_dir, const char *to_name,
                                      int nofollow) {
    struct stat st;
    if (sys_fstatat(from_dir, from_name, &st, nofollow ? AT_SYMLINK_NOFOLLOW : 0)) return failure();
    if (S_ISDIR(st.st_mode)) return -LINUX_EPERM;
    if (S_ISLNK(st.st_mode)) {
        char target[PATH_MAX];
        ssize_t n = sys_readlinkat(from_dir, from_name, target, sizeof(target) - 1);
        if (n < 0) return failure();
        target[n] = '\0';
        return sys_symlinkat(target, to_dir, to_name) ? failure() : 0;
    }
    if (!S_ISREG(st.st_mode)) return -LINUX_EPERM;
    int sfd = sys_openat(from_dir, from_name, O_RDONLY | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0), 0);
    if (sfd < 0) return failure();
    int dfd = sys_openat(to_dir, to_name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
                         (mode_t)(st.st_mode & HOST_FILE_PERMISSIONS));
    if (dfd < 0) {
        int err = failure();
        close(sfd);
        return err;
    }
    uint8_t buf[65536];
    int err = 0;
    for (;;) {
        ssize_t r = read(sfd, buf, sizeof(buf));
        if (r == 0) break;
        if (r < 0) {
            if (errno == EINTR) continue;
            err = failure();
            break;
        }
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(dfd, buf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                err = failure();
                break;
            }
            off += (size_t)w;
        }
        if (err) break;
    }
    close(sfd);
    if (close(dfd) && !err) err = failure();
    if (err) (void)sys_unlinkat(to_dir, to_name, 0);
    return err;
}
#endif

static int fs_link(void *opaque, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                   int follow) {
    DirFs *fs = opaque;
    Walk source, target;
    int error = walk_path(fs, from, from_path, follow, &source);
    int target_error = walk_path(fs, to, to_path, 0, &target);
    if (!error) error = target_error;
    if (!error && sys_linkat(walk_top(&source), source.name, walk_top(&target), target.name,
                             source.nofollow ? 0 : AT_SYMLINK_FOLLOW)) {
#ifdef __ANDROID__
        if (errno == EACCES || errno == EPERM) {
            error = android_link_copy_fallback(walk_top(&source), source.name, walk_top(&target), target.name,
                                               source.nofollow);
        } else {
            error = failure();
        }
#else
        error = failure();
#endif
    }
    walk_close(&target);
    walk_close(&source);
    return error;
}

static int fs_symlink(void *opaque, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner) {
    (void)owner; // kept by the file system above it (core/fs/hostfs.h)
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
    if (!error && sys_symlinkat(target, walk_top(&walk), walk.name)) error = failure();
    walk_close(&walk);
    return error;
}

static int fs_chmod(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, !nofollow, &walk);
    struct stat status;
    // Linux cannot change a symbolic link's mode; hosts that can would follow it with flags 0.
    if (!error && walk.nofollow && !sys_fstatat(walk_top(&walk), walk.name, &status, AT_SYMLINK_NOFOLLOW) &&
        S_ISLNK(status.st_mode))
        error = -LINUX_EOPNOTSUPP;
    // The record first (the set-ID and sticky bits), then the host's permission bits.
    if (!error) error = host_owner_chmod_at(walk_top(&walk), walk.name, walk.nofollow, mode);
    walk_close(&walk);
    return error;
}

static int fs_chown(void *opaque, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                    int nofollow) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, !nofollow, &walk);
    if (!error) {
        // Through the broker for a caged worker: host_owner_chown_at's calls are host_file.h's.
        error = host_owner_chown_at(walk_top(&walk), walk.name, walk.nofollow, uid, gid, mode);
    }
    walk_close(&walk);
    return error;
}

static int fs_utimens(void *opaque, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                      int nofollow) {
    DirFs *fs = opaque;
    struct timespec host[2];
    host_times_from_kernel(times, host);
    Walk walk;
    int error = walk_path(fs, dir, path, !nofollow, &walk);
    if (!error && sys_utimensat(walk_top(&walk), walk.name, host, walk.nofollow ? AT_SYMLINK_NOFOLLOW : 0))
        error = failure();
    walk_close(&walk);
    return error;
}

// The host path of an open descriptor.
static int host_path_of(int fd, char *out, size_t cap) {
#if defined(__linux__)
    ssize_t size;
    if (dir_fs_broker && dir_fs_broker->fdpath) {
        size = dir_fs_broker->fdpath(fd, out, cap);
    } else {
        char link[48];
        snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", fd);
        size = readlink(link, out, cap);
    }
    if (size < 0) return failure();
    if ((size_t)size == cap) return -LINUX_ENAMETOOLONG;
    out[size] = 0;
    return out[0] == '/' ? 0 : -LINUX_ENOENT;
#elif defined(__APPLE__)
    char path[PATH_MAX];
    if (fcntl(fd, F_GETPATH, path)) return failure();
    if (strlen(path) >= cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, path);
    return 0;
#else
    (void)fd, (void)out, (void)cap;
    return -LINUX_ENOENT;
#endif
}

static int describe_fd(const DirFs *fs, int fd, char *out, size_t cap) {
    char path[KERNEL_PATH_MAX];
    int error = host_path_of(fd, path, sizeof(path));
    if (error) return error;
    const char *inside = kernel_path_below(path, fs->host_path);
    if (!inside) return -LINUX_ENOENT; // moved out of the root
    if (strlen(inside) + 2 > cap) return -LINUX_ENAMETOOLONG;
    out[0] = '/';
    strcpy(out + 1, inside);
    return 0;
}

static int fs_describe(void *opaque, KernelFsNode node, char *out, size_t cap) {
    return describe_fd(opaque, (int)node.handle, out, cap);
}

// The host knows where the file is now, so a rename shows; a file moved out of the root, or
// whose name was removed, has no path inside the file system.
static int fs_describe_file(void *opaque, const GuestFdResource *file, char *out, size_t cap) {
    if (host_file_owner(file) != opaque) return -LINUX_ENOENT;
    int unnamed = host_file_unnamed_describe(file, out, cap);
    return unnamed ? (unnamed < 0 ? unnamed : 0) : describe_fd(opaque, host_file_fd(file), out, cap);
}

static int fs_node_of(void *opaque, const GuestFdResource *file, KernelFsNode *out) {
    if (host_file_owner(file) != opaque) return -LINUX_ENOTDIR;
    int fd = host_file_fd(file);
    struct stat status;
    if (fstat(fd, &status)) return failure();
    if (!S_ISDIR(status.st_mode)) return -LINUX_ENOTDIR;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return failure();
    *out = (KernelFsNode){.handle = (uintptr_t)copy};
    return 0;
}

static int fs_owns(void *opaque, const GuestFdResource *file) { return host_file_owner(file) == opaque; }

static int fs_adopt(void *opaque, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    (void)kflags; // the descriptor's own status flags say how it reads and writes
    DirFs *fs = opaque;
    int error = open_host(fs, (int)handle, out);
    if (!error) host_file_note_unnamed(out, NULL);
    return error;
}

static void fs_node_release(void *opaque, KernelFsNode node) {
    if ((int)node.handle != ((DirFs *)opaque)->root) close_dir_fd((int)node.handle);
}

// What core/ may keep of this directory's names (core/fs/dcache.h): what the worker set.
static int fs_cache_policy(void *opaque) { return ((const DirFs *)opaque)->cache; }

static int fs_revalidate(void *opaque, KernelFsNode dir, const char *name, const KernelStat *cached) {
    (void)opaque;
    struct stat status;
    if (sys_fstatat((int)dir.handle, name, &status, AT_SYMLINK_NOFOLLOW)) return 0;
    KernelStat now;
    host_stat_to_kernel(&status, &now);
    return now.dev == cached->dev && now.ino == cached->ino && now.ctime.sec == cached->ctime.sec &&
           now.ctime.nsec == cached->ctime.nsec && (now.mode & S_IFMT) == (cached->mode & S_IFMT);
}

// A host directory: the restoring worker binds whichever directory it is given there, so the
// snapshot names this one only to say where it came from.
static int fs_snapshot(void *opaque, KernelFsSnapshot *out) {
    const DirFs *fs = opaque;
    strcpy(out->kind, "dir");
    snprintf(out->identity, sizeof(out->identity), "%s", fs->host_path);
    out->rebind = 1;
    return 0;
}

#if defined(__APPLE__) || defined(__linux__)
static int set_node_attribute(int fd, unsigned attribute, uint32_t value, const char *label) {
    static const char DIRECTORY_FLAGS_ATTR[] = "user.vmia.dirflags";
    static const char STORAGE_LABEL_ATTR[] = "user.vmia.rootless";
    if (fd < 0) return -LINUX_EBADF;
    struct stat status;
    if (fstat(fd, &status)) return failure();
    if (!status.st_nlink) return -LINUX_ENOENT;
    if (attribute == KERNEL_DIR_FILE_FLAGS) {
        if (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode) && !S_ISLNK(status.st_mode))
            return -LINUX_ENOTDIR;
        if (value & ~(KERNEL_FILE_NOUNLINK | KERNEL_FILE_DATAVAULT)) return -LINUX_EINVAL;
        if (value) return fd_setxattr(fd, DIRECTORY_FLAGS_ATTR, &value, sizeof(value)) ? failure() : 0;
        if (fd_getxattr(fd, STORAGE_LABEL_ATTR, NULL, 0) >= 0) return -LINUX_EPERM;
        if (!is_noattr_errno(errno)) return failure();
        return fd_removexattr(fd, DIRECTORY_FLAGS_ATTR) && !is_noattr_errno(errno) ? failure() : 0;
    }
    if (!S_ISDIR(status.st_mode)) return -LINUX_ENOTDIR;
    if (attribute == KERNEL_DIR_STORAGE_LABEL &&
        (value == KERNEL_STORAGE_LABEL_FOLDERS || value == KERNEL_STORAGE_LABEL_DATAVAULT)) {
        const char *text = value == KERNEL_STORAGE_LABEL_FOLDERS
                               ? "folders"
                               : (label && *label ? label : "datavault");
        if (value == KERNEL_STORAGE_LABEL_FOLDERS && label && *label && strcmp(label, "folders"))
            return -LINUX_EINVAL;
        size_t len = strlen(text);
        if (!len || len >= KERNEL_STORAGE_LABEL_MAX || strchr(text, '/')) return -LINUX_EINVAL;
        return fd_setxattr(fd, STORAGE_LABEL_ATTR, text, len) ? failure() : 0;
    }
    return -LINUX_EOPNOTSUPP;
}
#endif

static int fs_set_dir_attribute(void *opaque, KernelFsNode dir, unsigned attribute, uint32_t value,
                                const char *label) {
    (void)opaque;
#if defined(__APPLE__) || defined(__linux__)
    return set_node_attribute((int)dir.handle, attribute, value, label);
#else
    (void)dir;
    (void)attribute;
    (void)value;
    (void)label;
    return -LINUX_EOPNOTSUPP;
#endif
}

static int fs_set_file_flags(void *opaque, KernelFsNode dir, const char *path, uint32_t value, int nofollow) {
#if defined(__APPLE__) || defined(__linux__)
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, !nofollow, &walk);
    if (!error) {
#ifdef __APPLE__
        int open_flags = O_EVTONLY | O_CLOEXEC | (walk.nofollow ? O_SYMLINK : 0);
#else
        int open_flags = O_PATH | O_CLOEXEC | (walk.nofollow ? O_NOFOLLOW : 0);
#endif
        int fd = sys_openat(walk_top(&walk), walk.name, open_flags, 0);
        if (fd < 0) error = failure();
        else {
            error = set_node_attribute(fd, KERNEL_DIR_FILE_FLAGS, value, NULL);
            close(fd);
        }
    }
    walk_close(&walk);
    return error;
#else
    (void)opaque;
    (void)dir;
    (void)path;
    (void)value;
    (void)nofollow;
    return -LINUX_EOPNOTSUPP;
#endif
}

// A guest's attribute call on the file the walk of `path` ends at, made by host_file_xattr_at: by
// this process, or by the broker for a caged worker, which has no attribute calls.
static int64_t walked_xattr(DirFs *fs, KernelFsNode dir, const char *path, int nofollow, KernelXattrOperation op,
                            const char *attr, void *value, size_t size, unsigned flags) {
    Walk walk;
    int error = walk_path(fs, dir, path, !nofollow, &walk);
    if (error) return error;
    // File capabilities are a field of the owner record (core/fd/owner.h), not a host attribute:
    // the host's own security.capability would act on the host's exec.
    int64_t result = !strcmp(attr, KERNEL_FCAPS_XATTR)
                         ? host_owner_fcaps_at(walk_top(&walk), walk.name, walk.nofollow, op, value, size, flags)
                         : host_file_xattr_at(walk_top(&walk), walk.name, walk.nofollow, op, attr, value, size, flags);
    walk_close(&walk);
    return result;
}

static int64_t fs_getxattr(void *opaque, KernelFsNode dir, const char *path, int nofollow,
                           const char *attr, void *out, size_t cap) {
    if (!attr || !*attr) return -LINUX_EINVAL;
    if (host_xattr_is_internal(attr)) return -LINUX_ENODATA;
    return walked_xattr(opaque, dir, path, nofollow, KXATTR_GET, attr, out, cap, 0);
}

static int fs_setxattr(void *opaque, KernelFsNode dir, const char *path, int nofollow,
                       const char *attr, const void *value, size_t size, int flags) {
    if (!attr || !*attr) return -LINUX_EINVAL;
    if (host_xattr_is_internal(attr)) return -LINUX_EPERM;
    if (flags & ~(KXATTR_CREATE | KXATTR_REPLACE)) return -LINUX_EINVAL;
    return (int)walked_xattr(opaque, dir, path, nofollow, KXATTR_SET, attr, (void *)(uintptr_t)value, size,
                             (unsigned)flags);
}

static int64_t fs_listxattr(void *opaque, KernelFsNode dir, const char *path, int nofollow,
                            char *out, size_t cap) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, !nofollow, &walk);
    if (error) return error;
    int top = walk_top(&walk);
    int64_t raw_len = host_file_xattr_at(top, walk.name, walk.nofollow, KXATTR_LIST, NULL, NULL, 0, 0);
    char *raw = NULL;
    int64_t got = raw_len;
    if (raw_len > 65536) got = -LINUX_E2BIG;
    else if (raw_len > 0 && !(raw = malloc((size_t)raw_len))) got = -LINUX_ENOMEM;
    else if (raw_len > 0) got = host_file_xattr_at(top, walk.name, walk.nofollow, KXATTR_LIST, NULL, raw, (size_t)raw_len, 0);
    int fcaps = got >= 0 && host_owner_has_fcaps_at(top, walk.name, walk.nofollow) > 0;
    walk_close(&walk);
    if (got < 0 || (got == 0 && !fcaps)) {
        free(raw);
        return got;
    }
    size_t filtered = 0;
    for (size_t i = 0; i < (size_t)got;) {
        size_t nlen = strnlen(raw + i, (size_t)got - i) + 1;
        if (i + nlen > (size_t)got) break;
        if (!host_xattr_is_internal(raw + i) && strcmp(raw + i, KERNEL_FCAPS_XATTR)) {
            if (cap && filtered + nlen <= cap) memcpy(out + filtered, raw + i, nlen);
            filtered += nlen;
        }
        i += nlen;
    }
    free(raw);
    if (fcaps) {
        if (cap && filtered + sizeof(KERNEL_FCAPS_XATTR) <= cap)
            memcpy(out + filtered, KERNEL_FCAPS_XATTR, sizeof(KERNEL_FCAPS_XATTR));
        filtered += sizeof(KERNEL_FCAPS_XATTR);
    }
    if (cap && filtered > cap) return -LINUX_ERANGE;
    return (int64_t)filtered;
}

static int fs_removexattr(void *opaque, KernelFsNode dir, const char *path, int nofollow,
                          const char *attr) {
    if (!attr || !*attr) return -LINUX_EINVAL;
    if (host_xattr_is_internal(attr)) return -LINUX_ENODATA;
    return (int)walked_xattr(opaque, dir, path, nofollow, KXATTR_REMOVE, attr, NULL, 0, 0);
}

const KernelFsOps dir_fs_ops = {
    .concurrent = 1,
    .open = fs_open,
    .open_exclusive = fs_open,
#ifdef WHOLE_PATHS
    .open_whole = fs_open_whole,
    .stat_whole = fs_stat_whole,
#endif
    .stat = fs_stat,
    .lookup = fs_lookup,
    .lookup_identity = fs_lookup_identity,
    .cache_policy = fs_cache_policy,
    .revalidate = fs_revalidate,
    .statfs = fs_statfs,
    .readlink = fs_readlink,
    .mkdir = fs_mkdir,
    .mknod = fs_mknod,
    .unlink = fs_unlink,
    .rename = fs_rename,
    .link = fs_link,
    .symlink = fs_symlink,
    .tmpfile = fs_tmpfile,
    .link_file = fs_link_file,
    .chmod = fs_chmod,
    .chown = fs_chown,
    .utimens = fs_utimens,
    .getxattr = fs_getxattr,
    .setxattr = fs_setxattr,
    .listxattr = fs_listxattr,
    .removexattr = fs_removexattr,
    .set_dir_attribute = fs_set_dir_attribute,
    .set_file_flags = fs_set_file_flags,
    .describe = fs_describe,
    .describe_file = fs_describe_file,
    .node_of = fs_node_of,
    .node_release = fs_node_release,
    .owns = fs_owns,
    .adopt = fs_adopt,
    .snapshot = fs_snapshot,
};

// ---- What hostfs needs (core/fs/hostfs.h) ------------------------------------------------------

static int record_read(void *opaque, KernelFsNode dir, const char *path, KernelOwner *out) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
    if (!error) error = host_owner_read_at(walk_top(&walk), walk.name, out);
    walk_close(&walk);
    return error;
}

static int record_write(void *opaque, KernelFsNode dir, const char *path, const KernelOwner *record) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
    if (!error) error = host_owner_write_at(walk_top(&walk), walk.name, record);
    walk_close(&walk);
    return error;
}

static int record_may_write(void *opaque, KernelFsNode dir, const char *path) {
    DirFs *fs = opaque;
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
    if (!error) error = host_owner_may_write_at(walk_top(&walk), walk.name);
    walk_close(&walk);
    return error;
}

static uint32_t record_marker(void *opaque, const GuestFdResource *file, KernelStat *status) {
    int fd = host_file_owner(file) == opaque ? host_file_fd(file) : -1;
    struct stat host;
    // A marker is an empty plain file: any other file needs no look at its record.
    if (fd < 0 || fstat(fd, &host) || !S_ISREG(host.st_mode) || host.st_size) return 0;
    host_stat_to_kernel(&host, status);
    host_owner_apply_at(fd, ".", 0, status);
    uint32_t type = status->mode & KERNEL_S_IFMT;
    return type == KERNEL_S_IFIFO || type == KERNEL_S_IFSOCK ? type : 0;
}

// ---- Making a file with its record (KernelHostfsLower.create) ----------------------------------
//
// Linux makes a regular file unnamed (O_TMPFILE), writes its record and links it (linkat through its
// magic link: EEXIST when the name is taken). A directory, and a file where the host has no unnamed
// files, is made under a staging name (".vu~", the codec's reserved prefix) in the mount's staging
// directory, or the target directory, given its record and renamed into place without replacing
// anything (renameat2's RENAME_NOREPLACE, Darwin's RENAME_EXCL).

#define STAGING_DIRECTORY ".vu~staging"

static _Atomic unsigned long staging_serial;

static void staging_name(char *out, size_t cap) {
    snprintf(out, cap, ".vu~%ld.%lu", (long)getpid(), atomic_fetch_add(&staging_serial, 1) + 1);
}

// The mount's staging directory, made at its first use and kept open; -1 with errno.
static int staging_root(DirFs *fs) {
    int fd = atomic_load(&fs->staging);
    if (fd >= 0) return fd;
    if (sys_mkdirat(fs->root, STAGING_DIRECTORY, 0700) && errno != EEXIST) return -1;
    fd = sys_openat(fs->root, STAGING_DIRECTORY, DIRECTORY_FLAGS | O_NOFOLLOW, 0);
    if (fd < 0) return -1;
    int expected = -1;
    if (!atomic_compare_exchange_strong(&fs->staging, &expected, fd)) {
        close(fd);
        fd = expected;
    }
    return fd;
}

static int rename_exclusive(int from, const char *from_name, int to, const char *to_name) {
    if (dir_fs_broker) return dir_fs_broker->renameat2(from, from_name, to, to_name, 1 /* RENAME_NOREPLACE */);
#if defined(__linux__) && defined(SYS_renameat2)
    return (int)syscall(SYS_renameat2, from, from_name, to, to_name, 1 /* RENAME_NOREPLACE */);
#elif defined(__APPLE__)
    return renameatx_np(from, from_name, to, to_name, RENAME_EXCL);
#else
    (void)from, (void)from_name, (void)to, (void)to_name;
    errno = ENOSYS;
    return -1;
#endif
}

// The host flags the made file opens with: the guest's, without making it again.
static int made_flags(uint64_t kflags) {
    return host_open_flags(kflags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL | KOPEN_TRUNC | KOPEN_DIRECTORY));
}

#if defined(__linux__) && defined(O_TMPFILE) && !defined(__ANDROID__)
// A regular file through O_TMPFILE: 0 with *fd open as the guest asked, KERNEL_HOSTFS_STAGES where the
// host file system has no unnamed files, or a negative errno.
static int create_unnamed(int parent, const char *name, uint32_t mode, uint64_t kflags, const KernelOwner *record,
                          int *fd) {
    if (dir_fs_broker) return KERNEL_HOSTFS_STAGES;
    int flags = made_flags(kflags);
    if (flags < 0) return -LINUX_EINVAL;
    int access = flags & O_ACCMODE;
    int made = openat(parent, ".", (flags & ~O_ACCMODE) | O_TMPFILE | (access == O_RDONLY ? O_RDWR : access) | O_CLOEXEC,
                      (mode_t)(mode & HOST_FILE_PERMISSIONS));
    if (made < 0) return errno == EOPNOTSUPP || errno == EISDIR || errno == EINVAL ? KERNEL_HOSTFS_STAGES : failure();
    int error = host_owner_write_fd(made, record);
    char link[48];
    snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", made);
    if (!error && linkat(AT_FDCWD, link, parent, name, AT_SYMLINK_FOLLOW)) error = failure();
    if (!error && access == O_RDONLY) {
        // O_TMPFILE writes; the guest's file reads only.
        int reading = open(link, flags | O_CLOEXEC);
        if (reading >= 0) {
            close(made);
            made = reading;
        }
    }
    if (error) close(made);
    else *fd = made;
    return error;
}
#endif

static int record_create(void *opaque, KernelFsNode dir, const char *path, uint32_t mode, uint64_t kflags,
                         const KernelOwner *record, KernelOpened *out, int stage) {
    DirFs *fs = opaque;
    int directory = (mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
    if (out) *out = (KernelOpened){0};
    Walk walk;
    int error = walk_path(fs, dir, path, 0, &walk);
    int parent = error ? -1 : walk_top(&walk);
    if (!error && !strcmp(walk.name, ".")) error = -LINUX_EEXIST;
    int fd = -1;
#if defined(__linux__) && defined(O_TMPFILE) && !defined(__ANDROID__)
    if (!error && !directory) {
        error = create_unnamed(parent, walk.name, mode, kflags, record, &fd);
        if (!error || error != KERNEL_HOSTFS_STAGES) goto done;
        error = 0;
    }
#endif
    if (!error && stage == KERNEL_HOSTFS_STAGE_NONE) error = KERNEL_HOSTFS_STAGES;
    int staging = -1;
    struct stat here, there;
    if (!error) {
        staging = stage == KERNEL_HOSTFS_STAGE_ROOT ? staging_root(fs) : parent;
        // The root's staging directory serves this host user alone: one another user made first (a
        // run as root before, 0700) cannot take this user's files, and one this user does not own
        // is not to be trusted with them. Then, as for another file system, the directory itself.
        if (staging < 0) error = -LINUX_EXDEV;
        else if (staging != parent && (fstat(staging, &there) || fstat(parent, &here) ||
                                       here.st_dev != there.st_dev || there.st_uid != geteuid()))
            error = -LINUX_EXDEV;
    }
    char name[64];
    for (int tries = 0; !error; ++tries) {
        staging_name(name, sizeof(name));
        if (directory) {
            fd = sys_mkdirat(staging, name, (mode_t)(mode & HOST_FILE_PERMISSIONS)) ? -1 : 0; // nothing to open
        } else {
            int flags = made_flags(kflags);
            fd = flags < 0 ? -1
                           : sys_openat(staging, name, flags | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                                        (mode_t)(mode & HOST_FILE_PERMISSIONS));
        }
        if (fd >= 0) break;
        if (errno != EEXIST || tries == 16) error = failure();
    }
    if (!error) {
        error = directory ? host_owner_write_new(staging, name, record) : host_owner_write_fd(fd, record);
        if (!error && rename_exclusive(staging, name, parent, walk.name)) {
            error = errno == ENOSYS || errno == EINVAL ? -LINUX_EOPNOTSUPP : failure();
        }
        if (error) {
            (void)sys_unlinkat(staging, name, directory ? AT_REMOVEDIR : 0);
            if (!directory) close(fd);
            fd = -1;
        }
        if (directory) fd = -1;
    }
#if defined(__linux__) && defined(O_TMPFILE) && !defined(__ANDROID__)
done:
#endif
    walk_close(&walk);
    if (error || fd < 0) return error;
    if (!out) {
        close(fd);
        return 0;
    }
    return open_host(fs, fd, &out->resource);
}

static void record_attach(void *opaque, KernelHostfs *hostfs) { ((DirFs *)opaque)->hostfs = hostfs; }

const KernelHostfsLower dir_fs_hostfs = {
    .ops = &dir_fs_ops,
    .attach = record_attach,
    .read_record = record_read,
    .write_record = record_write,
    .may_record = record_may_write,
    .marker = record_marker,
    .create = record_create,
    .native_fifo = 1,
#ifdef __linux__
    .native_socket = 1, // fs_mknod makes socket nodes on Linux alone
#endif
};

int dir_fs_init(DirFs *fs, const char *host_path, const KernelBlockHooks *block) {
    memset(fs, 0, sizeof(*fs));
    fs->block = block;
    fs->cache = KERNEL_FS_CACHE_REVALIDATE;
    fs->staging = -1;
    char resolved[PATH_MAX];
    if (!realpath(host_path, resolved)) return failure();
    if (strlen(resolved) >= sizeof(fs->host_path)) return -LINUX_ENAMETOOLONG;
    strcpy(fs->host_path, resolved);
    fs->root = open(resolved, DIRECTORY_FLAGS);
    if (fs->root < 0) return failure();
    struct stat status;
    if (fstat(fs->root, &status)) {
        int error = failure();
        close(fs->root);
        return error;
    }
    fs->root_dev = status.st_dev;
    fs->root_ino = status.st_ino;
    fs->confined = strcmp(resolved, "/") != 0;
    return 0;
}

void dir_fs_destroy(DirFs *fs) {
    int staging = atomic_exchange(&fs->staging, -1);
    if (staging >= 0) close_dir_fd(staging);
    if (fs->root >= 0) close_dir_fd(fs->root);
    fs->root = -1;
}

KernelFsNode dir_fs_root(const DirFs *fs) { return (KernelFsNode){.handle = (uintptr_t)fs->root}; }
