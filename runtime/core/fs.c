// The mount table and path resolution (core/fs.h).

#include "fs.h"
#include "errno_map.h"
#include "mount_space.h"
#include "task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void kernel_files_init(KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                       const KernelBlockHooks *block) {
    memset(files, 0, sizeof(*files));
    files->table = table;
    files->machine = machine;
    files->umask = 022;
    files->block = block;
}

int kernel_path_normalize(const char *cwd, const char *path, char *out, size_t cap, int *dir_required) {
    if (!path || !out || cap < 2) return -LINUX_EINVAL;
    if (!*path) return -LINUX_ENOENT;
    size_t plen = strlen(path);
    if (dir_required) *dir_required = (plen > 0 && path[plen - 1] == '/');

    char combined[KERNEL_PATH_MAX];
    if (path[0] == '/') {
        if (plen >= sizeof(combined)) return -LINUX_ENAMETOOLONG;
        memcpy(combined, path, plen + 1);
    } else {
        const char *base = (cwd && cwd[0] == '/') ? cwd : "/";
        int n = snprintf(combined, sizeof(combined), "%s%s%s",
                         base, strcmp(base, "/") ? "/" : "", path);
        if (n < 0 || (size_t)n >= sizeof(combined)) return -LINUX_ENAMETOOLONG;
    }

    char *dst = out;
    const char *p = combined;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') ++p;
        size_t slen = (size_t)(p - seg);
        if (slen == 1 && seg[0] == '.') continue;
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            while (dst > out && *--dst != '/') {}
            continue;
        }
        if ((size_t)(dst - out) + 1 + slen >= cap) return -LINUX_ENAMETOOLONG;
        *dst++ = '/';
        memcpy(dst, seg, slen);
        dst += slen;
    }
    if (dst == out) *dst++ = '/';
    *dst = '\0';
    return 0;
}

const char *kernel_path_below(const char *path, const char *prefix) {
    if (!strcmp(prefix, "/")) return path + 1;
    size_t length = strlen(prefix);
    if (strncmp(path, prefix, length)) return NULL;
    if (!path[length]) return path + length;
    return path[length] == '/' ? path + length + 1 : NULL;
}

KernelMount *kernel_files_mount(KernelFiles *files, const char *prefix, const KernelFsOps *ops, void *fs,
                                KernelFsNode root, unsigned flags) {
    char normalized[sizeof(files->mounts[0].prefix)];
    if (files->mount_count == KERNEL_MOUNT_MAX || strlen(prefix) >= sizeof(normalized) ||
        kernel_path_normalize("/", prefix, normalized, sizeof(normalized), NULL) || strcmp(normalized, prefix))
        return NULL;
    // Keep the longest prefixes first, so the first match is the deepest mount.
    unsigned index = 0;
    while (index < files->mount_count && strlen(files->mounts[index].prefix) >= strlen(prefix)) ++index;
    // Entries move, so pointers into the table (cwd, fallbacks) are fixed up below.
    const KernelMount *old_cwd = files->cwd.mount;
    memmove(&files->mounts[index + 1], &files->mounts[index], (files->mount_count - index) * sizeof(KernelMount));
    ++files->mount_count;
    for (unsigned i = 0; i < files->mount_count; ++i) {
        KernelMount *mount = &files->mounts[i];
        if (mount->fallback >= &files->mounts[index] && mount->fallback < &files->mounts[files->mount_count - 1])
            ++mount->fallback;
    }
    if (old_cwd >= &files->mounts[index] && old_cwd < &files->mounts[files->mount_count - 1])
        files->cwd.mount = old_cwd + 1;
    KernelMount *mount = &files->mounts[index];
    *mount = (KernelMount){.ops = ops, .fs = fs, .root = root, .flags = flags};
    strcpy(mount->prefix, prefix);
    if (!strcmp(prefix, "/") && !files->cwd.mount) {
        files->cwd = (KernelCwd){.mount = mount, .node = root};
        strcpy(files->cwd.path, "/");
    }
    return mount;
}

// The deepest mount that holds `path`. The worker's mounts are kept longest prefix first, but the
// run-time ones are appended (core/mount_space.h), so every entry is looked at.
const KernelMount *kernel_files_find_mount(const KernelFiles *files, const char *path, const char **rest) {
    const KernelMount *found = NULL;
    size_t found_length = 0;
    for (unsigned i = 0; i < files->mount_count; ++i) {
        const KernelMount *mount = &files->mounts[i];
        const char *remainder = mount->detached ? NULL : kernel_path_below(path, mount->prefix);
        size_t length = strlen(mount->prefix);
        if (remainder && (!found || length >= found_length)) { // a later mount covers an earlier one
            *rest = remainder;
            found = mount;
            found_length = length;
        }
    }
    return found;
}

// The mount whose file system owns the open file, with the directory node it is.
static int directory_of(KernelFiles *files, int fd, const KernelMount **mount, KernelFsNode *node) {
    const GuestFdResource *file = guest_fd_get(files->table, fd);
    if (!file) return -LINUX_EBADF;
    for (unsigned i = 0; i < files->mount_count; ++i) {
        const KernelMount *candidate = &files->mounts[i];
        if (candidate->ops->node_of && !candidate->ops->node_of(candidate->fs, file, node)) {
            *mount = candidate;
            return 0;
        }
    }
    return -LINUX_ENOTDIR;
}

static void release_node(const KernelMount *mount, KernelFsNode node) {
    if (mount->ops->node_release) mount->ops->node_release(mount->fs, node);
}

// The absolute guest path of a directory: the mount's prefix joined with the file system's path.
static int absolute_path(const KernelMount *mount, KernelFsNode node, char *out, size_t cap) {
    char inside[KERNEL_PATH_MAX];
    if (!mount->ops->describe) return -LINUX_ENOENT;
    int error = mount->ops->describe(mount->fs, node, inside, sizeof(inside));
    if (error) return error;
    const char *tail = strcmp(inside, "/") ? inside : "";
    const char *head = strcmp(mount->prefix, "/") ? mount->prefix : "";
    if (strlen(head) + strlen(tail) + 2 > cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, head);
    strcat(out, tail);
    if (!*out) strcpy(out, "/");
    return 0;
}

int kernel_path_resolve(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out) {
    memset(out, 0, sizeof(*out));
    // Every path is resolved in the instance's mount namespace as it is now (core/mount_space.h).
    KernelTask *task = kernel_current;
    if (task && task->process) kernel_files_sync(files, task->process->instance);
    if (!*path && !(flags & KERNEL_PATH_EMPTY_OK)) return -LINUX_ENOENT;
    if (strlen(path) >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;

    // Where a relative path starts, and that directory's absolute path.
    const KernelMount *start_mount = NULL;
    KernelFsNode start_node = {0};
    int start_owned = 0;
    char start_path[KERNEL_PATH_MAX] = "/";
    if (path[0] != '/') {
        if (dirfd == KERNEL_AT_FDCWD) {
            if (!files->cwd.mount) return -LINUX_ENOENT;
            start_mount = files->cwd.mount;
            start_node = files->cwd.node;
            strcpy(start_path, files->cwd.path);
        } else {
            int error = directory_of(files, dirfd, &start_mount, &start_node);
            if (error) return error;
            start_owned = 1;
            error = absolute_path(start_mount, start_node, start_path, sizeof(start_path));
            if (error) {
                release_node(start_mount, start_node);
                return error;
            }
        }
    }

    char normalized[KERNEL_PATH_MAX];
    int error = *path ? kernel_path_normalize(start_path, path, normalized, sizeof(normalized), &out->trailing_slash)
                      : (strcpy(normalized, start_path), 0);
    const char *rest = NULL;
    const KernelMount *mount = error ? NULL : kernel_files_find_mount(files, normalized, &rest);
    if (!error && !mount) error = -LINUX_ENOENT;
    if (error) {
        if (start_owned) release_node(start_mount, start_node);
        return error;
    }

    // A relative path that stays below its start directory, in the same mount, is resolved from
    // that directory: the result does not depend on the directory's recorded path, which a
    // rename can make stale. Anything else goes from the root of the mount it lands in.
    const char *from_start = start_mount == mount ? kernel_path_below(normalized, start_path) : NULL;
    if (from_start) {
        out->node = start_node;
        out->node_owned = start_owned;
        rest = from_start;
    } else {
        if (start_owned) release_node(start_mount, start_node);
        out->node = mount->root;
    }
    out->mount = mount;
    memmove(out->buffer, rest, strlen(rest) + 1);
    out->rest = out->buffer;
    return 0;
}

void kernel_path_release(KernelPath *path) {
    if (path->node_owned) release_node(path->mount, path->node);
    path->node_owned = 0;
}

int kernel_files_directory_path(KernelFiles *files, int fd, char *out, size_t cap) {
    const KernelMount *mount;
    KernelFsNode node;
    int error = directory_of(files, fd, &mount, &node);
    if (error) return error;
    error = absolute_path(mount, node, out, cap);
    release_node(mount, node);
    return error;
}

int kernel_files_set_cwd(KernelFiles *files, const KernelMount *mount, KernelFsNode node, int owned) {
    char path[KERNEL_PATH_MAX];
    int error = absolute_path(mount, node, path, sizeof(path));
    if (error) {
        if (owned) release_node(mount, node);
        return error;
    }
    if (files->cwd.node_owned) release_node(files->cwd.mount, files->cwd.node);
    files->cwd = (KernelCwd){.mount = mount, .node = node, .node_owned = owned};
    strcpy(files->cwd.path, path);
    return 0;
}

int kernel_files_fchdir(KernelFiles *files, int fd) {
    const KernelMount *mount;
    KernelFsNode node;
    int error = directory_of(files, fd, &mount, &node);
    return error ? error : kernel_files_set_cwd(files, mount, node, 1);
}

int kernel_files_install(GuestFdTable *table, KernelOpened *opened, uint64_t kflags) {
    unsigned flags = (kflags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
    return opened->existing ? guest_fd_add_file(table, opened->existing, flags)
                            : guest_fd_add(table, opened->resource, flags);
}

static int by_address(const void *left, const void *right) {
    uintptr_t a = (uintptr_t)*(GuestFileDescription *const *)left, b = (uintptr_t)*(GuestFileDescription *const *)right;
    return (a > b) - (a < b);
}

// Closes every descriptor of `table` that refers to `file`.
static void close_file(GuestFdTable *table, const GuestFileDescription *file) {
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd)
        if (guest_fd_file(table, fd) == file) guest_fd_close(table, fd);
}

void kernel_files_after_fork(KernelFiles *files, int in_child) {
    GuestFdTable *table = files->table;
    // The descriptions that ask, each once: sorted by address, a repeat is next to its first.
    GuestFileDescription **found = malloc(GUEST_FD_LIMIT * sizeof(*found));
    if (!found) return;
    size_t count = 0;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) {
        GuestFileDescription *file = guest_fd_file(table, fd);
        const GuestFdResource *resource = guest_file_resource(file);
        if (resource && resource->ops && resource->ops->after_fork) found[count++] = file;
    }
    qsort(found, count, sizeof(*found), by_address);
    for (size_t index = 0; index < count; ++index) {
        GuestFileDescription *file = found[index];
        if (index && found[index - 1] == file) continue;
        const GuestFdResource *resource = guest_file_resource(file);
        if (resource->ops->after_fork(resource->metadata, in_child) < 0 && in_child) close_file(table, file);
    }
    free(found);
}

const GuestFdResource *kernel_opened_resource(const KernelOpened *opened) {
    return opened->existing ? guest_file_resource(opened->existing) : &opened->resource;
}

void kernel_opened_release(KernelOpened *opened) {
    if (opened->existing) guest_file_release(opened->existing);
    else guest_resource_close(opened->resource);
    *opened = (KernelOpened){0};
}

// The absolute guest path of `file` when `mount`'s file system describes it: the mount's prefix,
// which is the path of its root, joined with the path inside.
static int describe_in(const KernelMount *mount, const GuestFdResource *file, char *out, size_t cap) {
    char inside[KERNEL_PATH_MAX];
    if (!mount->ops->describe_file || mount->ops->describe_file(mount->fs, file, inside, sizeof(inside)))
        return -LINUX_ENOENT;
    const char *head = strcmp(mount->prefix, "/") ? mount->prefix : "";
    const char *tail = *head && !strcmp(inside, "/") ? "" : inside;
    int length = snprintf(out, cap, "%s%s", head, tail);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

int kernel_files_describe_file(const KernelFiles *files, const GuestFdResource *file, char *out, size_t cap) {
    for (unsigned i = 0; i < files->mount_count; ++i) {
        const KernelMount *mount = &files->mounts[i];
        int error = describe_in(mount, file, out, cap);
        // A file the lower layer opened (KernelMount.fallback) is its file system's.
        if (error == -LINUX_ENOENT && mount->fallback) error = describe_in(mount->fallback, file, out, cap);
        if (error != -LINUX_ENOENT) return error;
    }
    return -LINUX_ENOENT;
}

// ---- Helpers for file systems -----------------------------------------------------------------

int kernel_fs_permitted(uint32_t mode, uint32_t uid, uint32_t gid, unsigned access) {
    uint32_t self = guest_effective_uid();
    if (!self) {
        // root: everything but executing a file that no one may execute
        int executable = (mode & 0170000) == 0040000 || (mode & 0111);
        return (access & KERNEL_ACCESS_EXECUTE) && !executable ? -LINUX_EACCES : 0;
    }
    uint32_t granted = uid == self ? mode >> 6 : gid == guest_effective_gid() ? mode >> 3 : mode;
    return (granted & access) == access ? 0 : -LINUX_EACCES;
}

int kernel_walk_init(KernelWalk *walk, const char *path) {
    size_t length = strlen(path);
    if (length >= sizeof(walk->pending)) return -LINUX_ENAMETOOLONG;
    memcpy(walk->pending, path, length + 1);
    walk->cursor = walk->pending;
    walk->links = 0;
    walk->name[0] = 0;
    walk->length = 0;
    walk->last = 0;
    walk->trailing_slash = 0;
    return 0;
}

int kernel_walk_next(KernelWalk *walk) {
    const char *start = walk->cursor;
    while (*walk->cursor == '/') ++walk->cursor;
    if (!*walk->cursor) {
        // Slashes after a component, not the slash an absolute target starts with.
        walk->trailing_slash = walk->cursor != start && start != walk->pending;
        walk->last = 1;
        return KERNEL_WALK_END;
    }
    const char *name = walk->cursor;
    size_t length = strcspn(name, "/");
    if (length > KERNEL_NAME_MAX) return -LINUX_ENAMETOOLONG;
    memcpy(walk->name, name, length);
    walk->name[length] = 0;
    walk->length = length;
    walk->cursor = name + length;
    walk->last = !walk->cursor[strspn(walk->cursor, "/")];
    walk->trailing_slash = 0;
    if (length == 1 && name[0] == '.') return KERNEL_WALK_DOT;
    if (length == 2 && name[0] == '.' && name[1] == '.') return KERNEL_WALK_DOTDOT;
    return KERNEL_WALK_NAME;
}

int kernel_walk_follow(KernelWalk *walk, const char *target, size_t length) {
    if (++walk->links > KERNEL_LINKS_MAX) return -LINUX_ELOOP;
    if (!length) return -LINUX_ENOENT;
    size_t rest = strlen(walk->cursor);
    if (length + rest >= sizeof(walk->pending)) return -LINUX_ENAMETOOLONG;
    // What is left can overlap where the target goes: move it first.
    memmove(walk->pending + length, walk->cursor, rest + 1);
    memcpy(walk->pending, target, length);
    walk->cursor = walk->pending;
    return target[0] == '/';
}
