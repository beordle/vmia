#include "rootfs.h"
#include "../core/vfs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <removefile.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int open_directory(int fd, const char *path) {
    return openat(fd, path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

int rootfs_init(Rootfs *fs, const char *root, const char *home, int instance, const char *scratch_directory) {
    const char *rw_root = getenv("ELFRUN_WRITABLE_ROOT");
    *fs = (Rootfs){.mounts = {
        [ROOT_MOUNT] = {.name = "", .fd = -1, .writable = rw_root && strcmp(rw_root, "1") == 0},
        [HOME_MOUNT] = {.name = "root", .fd = -1, .writable = 1},
        [TMP_MOUNT] = {.name = "tmp", .fd = -1, .writable = 1},
    }, .memfd_dir = -1};
    // The user selects the backing roots, which may themselves be host symlinks.
    if (root) {
        fs->mounts[ROOT_MOUNT].fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fs->mounts[ROOT_MOUNT].fd < 0) return -1;
    }
    if (home) {
        fs->mounts[HOME_MOUNT].fd = open(home, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fs->mounts[HOME_MOUNT].fd < 0) goto fail;
    }
    if (instance) {
        char scratch[] = "/private/tmp/elfrun-tmp.XXXXXX";
        if (!scratch_directory) {
            if (!mkdtemp(scratch)) goto fail;
            strcpy(fs->scratch, scratch);
            scratch_directory = scratch;
        }
        fs->mounts[TMP_MOUNT].fd = open_directory(AT_FDCWD, scratch_directory);
        if (fs->mounts[TMP_MOUNT].fd < 0) goto fail;
    }
    char memfd_path[] = "/private/tmp/elfrun-memfd.XXXXXX";
    if (!mkdtemp(memfd_path)) goto fail;
    strcpy(fs->memfd_path, memfd_path);
    fs->memfd_dir = open_directory(AT_FDCWD, memfd_path);
    if (fs->memfd_dir < 0) goto fail;
    return 0;
fail: {
        int error = errno;
        rootfs_destroy(fs);
        errno = error;
        return -1;
    }
}

void rootfs_destroy(Rootfs *fs) {
    for (int mount = 0; mount < ROOTFS_MOUNT_COUNT; ++mount)
        if (fs->mounts[mount].fd >= 0) close(fs->mounts[mount].fd);
    if (fs->scratch[0]) removefile(fs->scratch, NULL, REMOVEFILE_RECURSIVE);
    if (fs->memfd_dir >= 0) close(fs->memfd_dir);
    if (fs->memfd_path[0]) removefile(fs->memfd_path, NULL, REMOVEFILE_RECURSIVE);
}

// The broker owns the name for the lifetime of the instance. A live descriptor
// can be reopened even after the guest that originally created it exits.
int rootfs_memfd(const Rootfs *fs, int source, int flags, int *file) {
    struct stat identity, opened;
    char name[32];
    if (source < 0) {
        char path[sizeof(fs->memfd_path) + sizeof("/new.XXXXXX")];
        snprintf(path, sizeof(path), "%s/new.XXXXXX", fs->memfd_path);
        int fd = mkstemp(path);
        if (fd < 0) return errno;
        int error = 0;
        if (fstat(fd, &identity) || fcntl(fd, F_SETFD, FD_CLOEXEC)) error = errno;
        if (!error) {
            snprintf(name, sizeof(name), "%llu", (unsigned long long)identity.st_ino);
            if (renameat(AT_FDCWD, path, fs->memfd_dir, name)) error = errno;
        }
        if (error) {
            close(fd);
            unlink(path);
            return error;
        }
        *file = fd;
        return 0;
    }
    if (fstat(source, &identity)) return errno;
    if (!S_ISREG(identity.st_mode)) return EINVAL;
    snprintf(name, sizeof(name), "%llu", (unsigned long long)identity.st_ino);
    int fd = openat(fs->memfd_dir, name, flags | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno;
    int error = fstat(fd, &opened) ? errno :
        opened.st_dev == identity.st_dev && opened.st_ino == identity.st_ino ? 0 : ENOENT;
    if (error) close(fd);
    else *file = fd;
    return error;
}

static int mount_root(const Rootfs *fs, int mount) {
    return mount >= 0 && mount < ROOTFS_MOUNT_COUNT ? fs->mounts[mount].fd : -1;
}

static int child_mount(const Rootfs *fs, const char *name) {
    for (int mount = HOME_MOUNT; mount < ROOTFS_MOUNT_COUNT; ++mount)
        if (mount_root(fs, mount) >= 0 && !strcmp(name, fs->mounts[mount].name)) return mount;
    return ROOT_MOUNT;
}

static int write_dirent(FILE *output, uint64_t *position, const char *name, uint64_t inode, uint8_t type) {
    // Linux getdents64 uses a 19-byte header and 8-byte aligned records.
    enum { HEADER_SIZE = 19 };
    unsigned char record[(HEADER_SIZE + NAME_MAX + 1 + 7) & ~7] = {0};
    size_t name_size = strlen(name) + 1;
    if (name_size > NAME_MAX + 1) return ENAMETOOLONG;
    uint16_t size = (uint16_t)((HEADER_SIZE + name_size + 7) & ~7);
    *position += size;
    memcpy(record, &inode, sizeof(inode));
    memcpy(record + 8, position, sizeof(*position));
    memcpy(record + 16, &size, sizeof(size));
    record[18] = type <= DT_SOCK ? type : DT_UNKNOWN;
    memcpy(record + HEADER_SIZE, name, name_size);
    return fwrite(record, 1, size, output) == size ? 0 : errno ? errno : EIO;
}

static int directory_snapshot(const Rootfs *fs, int directory, int mount, int mount_root_directory) {
    DIR *entries = fdopendir(directory);
    if (!entries) {
        int error = errno;
        close(directory);
        errno = error;
        return -1;
    }
    FILE *output = tmpfile();
    if (!output) {
        int error = errno;
        closedir(entries);
        errno = error;
        return -1;
    }
    int at_root = mount_root_directory && mount == ROOT_MOUNT;
    int error = 0;
    uint64_t position = 0;
    struct stat root_info;
    if (mount_root_directory && fstat(fs->mounts[ROOT_MOUNT].fd, &root_info)) error = errno;
    while (!error) {
        errno = 0;
        struct dirent *entry = readdir(entries);
        if (!entry) { error = errno; break; }
        if (at_root && child_mount(fs, entry->d_name)) continue;
        uint64_t inode = mount_root_directory && !strcmp(entry->d_name, "..") ? root_info.st_ino : entry->d_ino;
        error = write_dirent(output, &position, entry->d_name, inode, entry->d_type);
    }
    closedir(entries);
    for (int graft = HOME_MOUNT; at_root && !error && graft < ROOTFS_MOUNT_COUNT; ++graft) {
        int fd = mount_root(fs, graft);
        if (fd < 0) continue;
        struct stat info;
        if (fstat(fd, &info)) error = errno;
        else error = write_dirent(output, &position, fs->mounts[graft].name, info.st_ino, DT_DIR);
    }
    int fd = -1;
    if (!error) {
        if (fseeko(output, 0, SEEK_SET)) error = errno;
        else if ((fd = fcntl(fileno(output), F_DUPFD_CLOEXEC, 0)) < 0) error = errno;
    }
    fclose(output);
    if (error) errno = error;
    return fd;
}

static int describe(const Rootfs *fs, RootfsHandle handle, char path[ROOTFS_PATH_MAX]) {
    char root_path[ROOTFS_PATH_MAX], current[ROOTFS_PATH_MAX];
    int root = mount_root(fs, handle.mount);
    if (root < 0) return EBADF;
    if (fcntl(root, F_GETPATH, root_path) || fcntl(handle.fd, F_GETPATH, current)) return errno;
    size_t prefix = strlen(root_path);
    if (prefix == 1 && root_path[0] == '/') prefix = 0;
    if (strncmp(root_path, current, prefix) || (current[prefix] && current[prefix] != '/')) return EACCES;
    const char *suffix = current + prefix;
    int length = handle.mount == ROOT_MOUNT
        ? snprintf(path, ROOTFS_PATH_MAX, "%s", *suffix ? suffix : "/")
        : snprintf(path, ROOTFS_PATH_MAX, "/%s%s", fs->mounts[handle.mount].name, suffix);
    return length < 0 || length >= ROOTFS_PATH_MAX ? ENAMETOOLONG : 0;
}

typedef struct {
    int parents[ROOTFS_PATH_MAX / 2];
    size_t depth;
    int mount;
    char name[NAME_MAX + 1];
    int trailing_slash;
} Walk;

static int same_inode(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static void walk_pop(Walk *walk) {
    if (!walk->depth) return;
    close(walk->parents[walk->depth--]);
    if (!walk->depth) walk->mount = ROOT_MOUNT;
}

static void walk_close(Walk *walk) {
    while (walk->depth) walk_pop(walk);
}

static RootfsHandle walk_handle(const Walk *walk) {
    return (RootfsHandle){.fd = walk->parents[walk->depth], .mount = walk->mount};
}

// Rebuild ancestry from directory objects so a rename never changes the start FD.
static int walk_start(const Rootfs *fs, Walk *walk, RootfsHandle start) {
    if (start.fd < 0) return 0;
    int root = mount_root(fs, start.mount);
    if (root < 0) return EBADF;
    struct stat boundary;
    if (fstat(root, &boundary)) return errno;
    int fd = fcntl(start.fd, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return errno;
    int upward[ROOTFS_PATH_MAX / 2];
    size_t count = 0;
    int error = 0;
    for (;;) {
        struct stat info;
        if (fstat(fd, &info)) { error = errno; break; }
        if (!S_ISDIR(info.st_mode)) { error = ENOTDIR; break; }
        if (same_inode(&boundary, &info)) {
            if (start.mount != ROOT_MOUNT) {
                walk->parents[++walk->depth] = fd;
                walk->mount = start.mount;
                fd = -1;
            }
            while (count) walk->parents[++walk->depth] = upward[--count];
            break;
        }
        if (count + 2 >= sizeof(upward) / sizeof(upward[0])) { error = ENAMETOOLONG; break; }
        int parent = open_directory(fd, "..");
        if (parent < 0) { error = errno; break; }
        struct stat above;
        if (fstat(parent, &above)) error = errno;
        else if (same_inode(&info, &above)) error = EACCES;
        if (error) { close(parent); break; }
        upward[count++] = fd;
        fd = parent;
    }
    if (fd >= 0) close(fd);
    while (count) close(upward[--count]);
    return error;
}

enum WalkEnd { FOLLOW, NOFOLLOW, PARENT, CREATE, EXCLUSIVE };

static int resolve(const Rootfs *fs, RootfsHandle start, const char *path, enum WalkEnd end, Walk *walk) {
    walk->parents[0] = fs->mounts[ROOT_MOUNT].fd;
    if (!path[0]) return ENOENT;
    int error = *path == '/' ? 0 : walk_start(fs, walk, start);
    if (error) return error;
    char pending[ROOTFS_PATH_MAX];
    strcpy(pending, path);
    unsigned links = 0;
    char *cursor = pending;
    for (;;) {
        while (*cursor == '/') ++cursor;
        if (!*cursor) { walk->name[0] = 0; return 0; }
        size_t count = strcspn(cursor, "/");
        if (count >= sizeof(walk->name)) return ENAMETOOLONG;
        memcpy(walk->name, cursor, count);
        walk->name[count] = 0;
        cursor += count;
        const char *after = cursor + strspn(cursor, "/");
        walk->trailing_slash = !*after && *cursor;
        int final = !*after;
        if (final && end == PARENT) return 0;
        if (!strcmp(walk->name, ".")) continue;
        if (!strcmp(walk->name, "..")) {
            walk_pop(walk);
            continue;
        }
        int mount = walk->depth ? ROOT_MOUNT : child_mount(fs, walk->name);
        if (mount != ROOT_MOUNT) {
            int fd = fcntl(mount_root(fs, mount), F_DUPFD_CLOEXEC, 0);
            if (fd < 0) return errno;
            walk->parents[++walk->depth] = fd;
            walk->mount = mount;
            continue;
        }
        if (final && !walk->trailing_slash && (end == NOFOLLOW || end == EXCLUSIVE)) return 0;

        int parent = walk_handle(walk).fd;
        char target[ROOTFS_PATH_MAX];
        ssize_t size = readlinkat(parent, walk->name, target, sizeof(target) - 1);
        if (size >= 0) {
            if (++links > 40) return ELOOP;
            size_t suffix = strlen(cursor);
            if ((size_t)size + suffix >= sizeof(pending) - 1) return ENAMETOOLONG;
            memcpy(target + size, cursor, suffix + 1);
            if (target[0] == '/') walk_close(walk);
            memcpy(pending, target, (size_t)size + suffix + 1);
            cursor = pending;
            continue;
        }
        if (errno != EINVAL && !(errno == ENOENT && final && !walk->trailing_slash && end == CREATE))
            return errno;
        if (final && !walk->trailing_slash) return 0;
        if (walk->depth + 1 == sizeof(walk->parents) / sizeof(walk->parents[0])) return ENAMETOOLONG;
        int fd = open_directory(parent, walk->name);
        if (fd < 0) return errno;
        walk->parents[++walk->depth] = fd;
    }
}

static int open_link(int parent, const char *name, const struct stat *expected, RootfsReply *reply, int *file) {
    int fd = openat(parent, name, O_RDONLY | O_SYMLINK | O_CLOEXEC);
    if (fd < 0) return errno;
    struct stat opened, current;
    int error = 0;
    if (fstat(fd, &opened)) error = errno;
    else if (!S_ISLNK(opened.st_mode) || !same_inode(expected, &opened)) error = EAGAIN;
    if (!error) {
        // Darwin has no readlinkat(fd, ""). Keep the immutable target with the opened inode.
        ssize_t size = readlinkat(parent, name, reply->path, sizeof(reply->path) - 1);
        if (size < 0) error = errno;
        else if (fstatat(parent, name, &current, AT_SYMLINK_NOFOLLOW)) error = errno;
        else if (!same_inode(&opened, &current)) error = EAGAIN;
        else reply->path[size] = 0;
    }
    if (error) close(fd);
    else *file = fd;
    return error;
}

static int open_entry(const Rootfs *fs, const Walk *walk, int flags, mode_t mode, RootfsReply *reply, int *file) {
    int changes = (flags & (O_ACCMODE | O_CREAT | O_TRUNC)) != 0;
    if (!fs->mounts[walk->mount].writable && changes) return EROFS;
    int parent = walk_handle(walk).fd;
    const char *name = walk->name[0] ? walk->name : ".";
    struct stat info;
    if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW)) {
        if (!(flags & O_CREAT) || errno != ENOENT) return errno;
    } else {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return EEXIST;
        if (S_ISLNK(info.st_mode)) {
            if (!(flags & O_SYMLINK)) return ELOOP;
            if (flags & O_DIRECTORY) return ENOTDIR;
            return open_link(parent, name, &info, reply, file);
        }
        if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode) && !S_ISFIFO(info.st_mode)) return EACCES;
        if (S_ISDIR(info.st_mode) && (flags & (O_ACCMODE | O_CREAT | O_TRUNC))) return EISDIR;
    }
    int fd = openat(parent, name, (flags & ~O_SYMLINK) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, mode & 0777);
    if (fd < 0) return errno;
    int error = 0;
    if (fstat(fd, &info)) error = errno;
    else if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode) && !S_ISFIFO(info.st_mode)) error = EACCES;
    if (error) close(fd);
    else {
        if (S_ISFIFO(info.st_mode) && !(flags & O_NONBLOCK)) {
            int fl = fcntl(fd, F_GETFL);
            if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        }
        *file = fd;
        reply->directory = S_ISDIR(info.st_mode);
    }
    return error;
}

static int writable_parent(const Rootfs *fs, const Walk *walk) {
    if (!walk->name[0] || (!walk->depth && child_mount(fs, walk->name))) return EBUSY;
    if (!fs->mounts[walk->mount].writable) return EROFS;
    return 0;
}

static int directory_if_trailing(const Walk *walk, int missing_ok) {
    if (!walk->trailing_slash) return 0;
    struct stat info;
    if (fstatat(walk_handle(walk).fd, walk->name, &info, AT_SYMLINK_NOFOLLOW))
        return errno == ENOENT && missing_ok ? 0 : errno;
    return S_ISDIR(info.st_mode) ? 0 : ENOTDIR;
}

static int link_entry(const Rootfs *fs, const Walk *from, RootfsHandle start, const char *path) {
    int parent = walk_handle(from).fd;
    const char *name = from->name[0] ? from->name : ".";
    struct stat source, target;
    if (fstatat(parent, name, &source, AT_SYMLINK_NOFOLLOW)) return errno;
    Walk to = {0};
    int error = resolve(fs, start, path, PARENT, &to);
    int target_parent = walk_handle(&to).fd;
    if (!error && (!to.name[0] || (!to.depth && child_mount(fs, to.name)))) error = EEXIST;
    if (!error) {
        if (!fstatat(target_parent, to.name, &target, AT_SYMLINK_NOFOLLOW)) error = EEXIST;
        else if (errno != ENOENT) error = errno;
    }
    if (!error && to.trailing_slash) error = ENOENT;
    if (!error && from->mount != to.mount) error = EXDEV;
    if (!error && S_ISDIR(source.st_mode)) error = EPERM;
    if (!error && !fs->mounts[to.mount].writable) error = EROFS;
    // The guest resolver has already decided whether to follow the source leaf.
    if (!error && linkat(parent, name, target_parent, to.name, 0)) error = errno;
    walk_close(&to);
    return error;
}

static int mutate(const Rootfs *fs, const Walk *walk, enum RootfsQuery query, RootfsHandle second,
                  const char *other, mode_t mode) {
    if (query == ROOTFS_LINK) return link_entry(fs, walk, second, other);
    int error = writable_parent(fs, walk);
    if (error == EBUSY && query == ROOTFS_MKDIR) return EEXIST;
    if (error && (query != ROOTFS_RENAME || error != EROFS)) return error;
    int parent = walk_handle(walk).fd;
    const char *name = walk->name;
    int dot = !strcmp(name, "."), dotdot = !strcmp(name, "..");
    if (dot || dotdot) {
        if (query == ROOTFS_RENAME) return EBUSY;
        if (query == ROOTFS_UNLINK) return EISDIR;
        if (query == ROOTFS_RMDIR) return dot ? EINVAL : ENOTEMPTY;
    }
    if (query == ROOTFS_MKDIR) return mkdirat(parent, name, mode & 0777) ? errno : 0;
    if (query == ROOTFS_MKFIFO) {
        if (walk->trailing_slash) return ENOENT;
        char dirpath[PATH_MAX], full[PATH_MAX + 256];
        if (fcntl(parent, F_GETPATH, dirpath) < 0) return errno;
        int n = snprintf(full, sizeof(full), "%s/%s", dirpath, name);
        if (n < 0 || (size_t)n >= sizeof(full)) return ENAMETOOLONG;
        return mkfifo(full, mode & 0777) ? errno : 0;
    }
    if (query == ROOTFS_SYMLINK) {
        if (!other[0]) return ENOENT;
        if (walk->trailing_slash) {
            struct stat existing;
            return fstatat(parent, name, &existing, AT_SYMLINK_NOFOLLOW) ? errno : EEXIST;
        }
        return symlinkat(other, parent, name) ? errno : 0;
    }
    int noreplace = query == ROOTFS_RENAME && (mode & KERNEL_RENAME_NOREPLACE);
    int exchange = query == ROOTFS_RENAME && (mode & KERNEL_RENAME_EXCHANGE);
    if (!noreplace && (error = directory_if_trailing(walk, 0))) return error;
    if (query != ROOTFS_RENAME) {
        if (!unlinkat(parent, name, query == ROOTFS_RMDIR ? AT_REMOVEDIR : 0)) return 0;
        error = errno;
        // Darwin can return EPERM when unlinkat is used on a directory.
        // Linux callers use EISDIR to decide when to retry with AT_REMOVEDIR.
        if (error == EPERM && query == ROOTFS_UNLINK) {
            struct stat info;
            if (!fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW) && S_ISDIR(info.st_mode))
                return EISDIR;
        }
        return error;
    }

    Walk to = {0};
    error = resolve(fs, second, other, PARENT, &to);
    if (!error && (!to.name[0] || (!to.depth && child_mount(fs, to.name)))) error = EBUSY;
    if (!error && (!strcmp(to.name, ".") || !strcmp(to.name, ".."))) error = EBUSY;
    if (!error && walk->mount != to.mount) error = EXDEV;
    if (!error && !fs->mounts[walk->mount].writable) error = EROFS;
    if (!error && noreplace) {
        // Darwin can report success when both paths name the same entry.
        struct stat info;
        if (fstatat(parent, name, &info, AT_SYMLINK_NOFOLLOW)) error = errno;
        else if (!fstatat(walk_handle(&to).fd, to.name, &info, AT_SYMLINK_NOFOLLOW)) error = EEXIST;
        else if (errno != ENOENT) error = errno;
        if (!error) error = directory_if_trailing(walk, 0);
    }
    if (!error) error = directory_if_trailing(&to, !exchange);
    if (!error && to.trailing_slash && !exchange) {
        Walk source = *walk;
        source.trailing_slash = 1;
        error = directory_if_trailing(&source, 0);
    }
    if (!error) {
        int target_parent = walk_handle(&to).fd;
        // Keep the final check and move atomic if a target appears after lookup.
        unsigned flags = exchange ? RENAME_SWAP : noreplace ? RENAME_EXCL : 0;
        int result = flags ? renameatx_np(parent, name, target_parent, to.name, flags)
                           : renameat(parent, name, target_parent, to.name);
        if (result) error = errno;
    }
    walk_close(&to);
    return error;
}

int rootfs_query(const Rootfs *fs, enum RootfsQuery query, RootfsHandle start, const char *path,
                            RootfsHandle second, const char *other, int flags, mode_t mode,
                            RootfsReply *reply, int *file) {
    if (query == ROOTFS_DESCRIBE) {
        if (start.fd >= 0) return describe(fs, start, reply->path);
        strcpy(reply->path, "/");
        return 0;
    }
    if (query == ROOTFS_CHMOD_FD) {
        if (start.fd < 0) return EBADF;
        int error = describe(fs, start, reply->path);
        if (error) return error;
        if (!fs->mounts[start.mount].writable) return EROFS;
        return fchmod(start.fd, mode & 0777) ? errno : 0;
    }
    enum WalkEnd end = FOLLOW;
    if (query == ROOTFS_LSTAT || query == ROOTFS_READLINK) end = NOFOLLOW;
    if (query >= ROOTFS_MKDIR && query <= ROOTFS_SYMLINK) end = PARENT;
    if (query == ROOTFS_LINK && ((mode & KERNEL_AT_SYMLINK_FOLLOW) ||
        (path[0] && path[strlen(path) - 1] == '/'))) end = FOLLOW;
    if (query == ROOTFS_OPEN) {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) end = EXCLUSIVE;
        else if (flags & O_NOFOLLOW) end = NOFOLLOW;
        else if (flags & O_CREAT) end = CREATE;
    }
    Walk walk = {0};
    int error = resolve(fs, start, path, end, &walk);
    if (error) goto done;
    reply->mount = walk.mount;
    reply->writable = fs->mounts[walk.mount].writable;
    int parent = walk_handle(&walk).fd;
    const char *name = walk.name[0] ? walk.name : ".";
    if (query == ROOTFS_OPEN) error = open_entry(fs, &walk, flags, mode, reply, file);
    else if (query >= ROOTFS_MKDIR && query <= ROOTFS_SYMLINK)
        error = mutate(fs, &walk, query, second, other, mode);
    else if (query == ROOTFS_STAT || query == ROOTFS_LSTAT) {
        if (fstatat(parent, name, &reply->info, AT_SYMLINK_NOFOLLOW)) error = errno;
        else if (query == ROOTFS_STAT && S_ISLNK(reply->info.st_mode)) error = ELOOP;
    } else if (query == ROOTFS_CHMOD) {
        if (!reply->writable) error = EROFS;
        else if (fchmodat(parent, name, mode & 0777, AT_SYMLINK_NOFOLLOW)) error = errno;
    } else if (query == ROOTFS_READLINK) {
        ssize_t size = readlinkat(parent, name, reply->path, sizeof(reply->path) - 1);
        if (size < 0) error = errno;
        else reply->path[size] = 0;
    } else {
        int dir = open_directory(parent, name);
        if (dir < 0) error = errno;
        else if (query == ROOTFS_CWD) *file = dir;
        else {
            int top = !walk.name[0] && walk.depth == (size_t)(walk.mount != ROOT_MOUNT);
            *file = directory_snapshot(fs, dir, walk.mount, top);
            if (*file < 0) error = errno;
        }
    }
done:
    walk_close(&walk);
    return error;
}

int rootfs_apply_times(const Rootfs *fs, RootfsHandle start, const char *path, int flags,
                       const struct timespec times[2]) {
    if (flags & ~AT_SYMLINK_NOFOLLOW) return EINVAL;
    if (!path[0]) {
        if (start.fd < 0 || flags) return EINVAL;
        char resolved[ROOTFS_PATH_MAX];
        int error = describe(fs, start, resolved);
        if (error) return error;
        if (!fs->mounts[start.mount].writable) return EROFS;
        return futimens(start.fd, times) ? errno : 0;
    }

    Walk walk = {0};
    int error = resolve(fs, start, path, flags & AT_SYMLINK_NOFOLLOW ? NOFOLLOW : FOLLOW, &walk);
    if (!error && !fs->mounts[walk.mount].writable) error = EROFS;
    const char *name = walk.name[0] ? walk.name : ".";
    if (!error && utimensat(walk_handle(&walk).fd, name, times, AT_SYMLINK_NOFOLLOW)) error = errno;
    walk_close(&walk);
    return error;
}

int rootfs_open(const Rootfs *fs, const char *path, int *mount) {
    RootfsReply reply;
    int file = -1;
    int error = rootfs_query(fs, ROOTFS_OPEN, ROOTFS_ROOT, path, ROOTFS_ROOT, "", O_RDONLY, 0, &reply, &file);
    if (!error && reply.directory) { close(file); error = EISDIR; }
    if (error) errno = error;
    else *mount = reply.mount;
    return error ? -1 : file;
}

int rootfs_lstat(const Rootfs *fs, const char *path, struct stat *status) {
    RootfsReply reply;
    int file = -1;
    int error = rootfs_query(fs, ROOTFS_LSTAT, ROOTFS_ROOT, path, ROOTFS_ROOT, "", 0, 0, &reply, &file);
    if (!error) *status = reply.info;
    return error;
}

int rootfs_socket_key(const Rootfs *fs, const char *path, char key[ROOTFS_PATH_MAX]) {
    Walk walk = {0};
    int error = resolve(fs, ROOTFS_ROOT, path, PARENT, &walk);
    if (!error && (path[0] != '/' || walk.trailing_slash || !walk.name[0] ||
                   !strcmp(walk.name, ".") || !strcmp(walk.name, ".."))) error = EINVAL;
    char parent[ROOTFS_PATH_MAX];
    if (!error) error = describe(fs, walk_handle(&walk), parent);
    if (!error) {
        int length = snprintf(key, ROOTFS_PATH_MAX, "%s/%s", strcmp(parent, "/") ? parent : "", walk.name);
        if (length < 0 || length >= ROOTFS_PATH_MAX) error = ENAMETOOLONG;
    }
    walk_close(&walk);
    return error;
}
