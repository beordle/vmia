// The mount table and path resolution (core/fs.h).

#include "fs.h"
#include "errno_map.h"
#include "mount_space.h"
#include "sys_cred.h"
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

// ---- Path resolution ---------------------------------------------------------------------------
//
// The walk keeps where it is as a directory `sub` below `node` of `mount`, with that directory's
// guest path, by which it finds the mounts it enters. `sub` holds only components it has seen to
// be directories, so dropping its last one is what ".." does there. Only above `node` does ".."
// ask the file system (describe), and only at a mount's root does it leave the mount.

typedef struct {
    KernelFiles *files;
    const KernelMount *mount;
    KernelFsNode node;
    int owned;   // node is released with the walk
    int lexical; // the file system cannot be asked (no stat, or a missing directory on the way)
    char sub[KERNEL_PATH_MAX];      // relative to node, "" for node itself
    char absolute[KERNEL_PATH_MAX]; // the guest path of node and sub
    char scratch[KERNEL_PATH_MAX];  // sub and one more component, to ask the file system about
    char candidate[KERNEL_PATH_MAX]; // the guest path of the component the walk is at
    char target[KERNEL_PATH_MAX];   // a link's target
    KernelWalk walk;                // what is left of the path
} Resolve;

static void leave_node(Resolve *at) {
    if (at->owned) release_node(at->mount, at->node);
    at->owned = 0;
}

// Moves to the root of `mount`, whose guest path is its prefix.
static void enter_mount(Resolve *at, const KernelMount *mount) {
    leave_node(at);
    at->mount = mount;
    at->node = mount->root;
    at->lexical = !mount->ops->stat;
    at->sub[0] = 0;
    strcpy(at->absolute, mount->prefix);
}

static int enter_root(Resolve *at) {
    const char *rest;
    const KernelMount *root = kernel_files_find_mount(at->files, "/", &rest);
    if (!root) return -LINUX_ENOENT;
    enter_mount(at, root);
    return 0;
}

// The mount whose prefix is `path`, or NULL.
static const KernelMount *mount_at(const KernelFiles *files, const char *path) {
    for (unsigned i = 0; i < files->mount_count; ++i)
        if (!strcmp(files->mounts[i].prefix, path)) return &files->mounts[i];
    return NULL;
}

// Whether a mount lies below guest path `path`, which then leads somewhere even where the file
// system that holds it has no such directory.
static int leads_to_mount(const KernelFiles *files, const char *path) {
    for (unsigned i = 0; i < files->mount_count; ++i) {
        const char *below = kernel_path_below(files->mounts[i].prefix, path);
        if (below && *below) return 1;
    }
    return 0;
}

// `base`, "/" unless it is "" or "/", and `name`, into `out` of KERNEL_PATH_MAX bytes.
static int join(char *out, const char *base, const char *name) {
    int length = snprintf(out, KERNEL_PATH_MAX, "%s%s%s", base, *base && strcmp(base, "/") ? "/" : "", name);
    return length < 0 || length >= KERNEL_PATH_MAX ? -LINUX_ENAMETOOLONG : 0;
}

// Drops the last component: "a/b" -> "a", "a" -> "", "/a" -> "/".
static void drop_last(char *path) {
    char *slash = strrchr(path, '/');
    if (!slash) path[0] = 0;
    else if (slash == path) path[1] = 0;
    else *slash = 0;
}

// Goes down into component `name`, whose guest path is at->candidate.
static int push(Resolve *at, const char *name) {
    if (join(at->scratch, at->sub, name)) return -LINUX_ENAMETOOLONG;
    strcpy(at->sub, at->scratch);
    strcpy(at->absolute, at->candidate);
    return 0;
}

static int at_mount_root(const Resolve *at) {
    return !at->sub[0] && at->node.handle == at->mount->root.handle && at->node.aux == at->mount->root.aux;
}

// "..": the directory above where the walk is.
static int go_up(Resolve *at) {
    if (at->sub[0]) {
        drop_last(at->sub);
        drop_last(at->absolute);
        return 0;
    }
    if (!at_mount_root(at)) {
        // Above the directory the walk started at: its file system knows where that is.
        char inside[KERNEL_PATH_MAX];
        const KernelMount *mount = at->mount;
        int error = mount->ops->describe ? mount->ops->describe(mount->fs, at->node, inside, sizeof(inside))
                                         : -LINUX_ENOENT;
        if (error) return error;
        if (strcmp(inside, "/")) {
            enter_mount(at, mount);
            drop_last(inside);
            strcpy(at->sub, inside + 1);
            return join(at->absolute, mount->prefix, at->sub);
        }
    }
    if (!strcmp(at->mount->prefix, "/")) {
        enter_mount(at, at->mount); // the root's ".." is the root
        return 0;
    }
    // Out of the mount, into the directory it covers.
    char parent[KERNEL_PATH_MAX];
    strcpy(parent, at->mount->prefix);
    drop_last(parent);
    const char *rest;
    const KernelMount *mount = kernel_files_find_mount(at->files, parent, &rest);
    if (!mount) return -LINUX_ENOENT;
    enter_mount(at, mount);
    strcpy(at->sub, rest);
    strcpy(at->absolute, parent);
    return 0;
}

// What component `name` of the directory the walk is in is.
static int ask_stat(Resolve *at, const char *name, int nofollow, KernelStat *out) {
    if (join(at->scratch, at->sub, name)) return -LINUX_ENAMETOOLONG;
    return at->mount->ops->stat(at->mount->fs, at->node, at->scratch, nofollow, out);
}

// Puts the target of link `name` in front of what is left of the walk.
static int follow_link(Resolve *at, const char *name) {
    const KernelMount *mount = at->mount;
    if (!mount->ops->readlink) return -LINUX_EINVAL;
    if (join(at->scratch, at->sub, name)) return -LINUX_ENAMETOOLONG;
    int64_t length = mount->ops->readlink(mount->fs, at->node, at->scratch, at->target, sizeof(at->target));
    if (length < 0) return (int)length;
    if ((size_t)length >= sizeof(at->target)) return -LINUX_ENAMETOOLONG;
    int absolute = kernel_walk_follow(&at->walk, at->target, (size_t)length);
    return absolute < 0 ? absolute : absolute ? enter_root(at) : 0;
}

// Walks `path` from where `at` is. Returns 0 with `at` at what the path names; sets *trailing
// when its last component is followed by a slash.
static int walk_path(Resolve *at, const char *path, unsigned flags, int *trailing) {
    int error = kernel_walk_init(&at->walk, path);
    if (error) return error;
    for (;;) {
        int step = kernel_walk_next(&at->walk);
        if (step < 0) return step;
        if (step == KERNEL_WALK_END) {
            *trailing |= at->walk.trailing_slash;
            return 0;
        }
        if (step == KERNEL_WALK_DOT) continue;
        if (step == KERNEL_WALK_DOTDOT) {
            if ((error = go_up(at))) return error;
            continue;
        }
        char name[KERNEL_NAME_MAX + 1];
        strcpy(name, at->walk.name);
        int last = at->walk.last, slash = last && *at->walk.cursor == '/';
        if (last) *trailing = slash;
        if (join(at->candidate, at->absolute, name)) return -LINUX_ENAMETOOLONG;
        const KernelMount *mount = mount_at(at->files, at->candidate);
        if (mount) {
            // A mount covers whatever its directory holds, or does not hold.
            enter_mount(at, mount);
            continue;
        }
        int follow = !last || (flags & KERNEL_PATH_FOLLOW) || (slash && !(flags & KERNEL_PATH_ENTRY));
        if (at->lexical || !follow) {
            if ((error = push(at, name))) return error;
            continue;
        }
        KernelStat status;
        error = ask_stat(at, name, 1, &status);
        uint32_t type = error ? 0 : status.mode & 0170000;
        if (!error && type == 0120000) {
            // A magic link opens what it names, which only its file system can do.
            if (last && ask_stat(at, name, 0, &status) == KERNEL_FS_STAT_OPENED) {
                if ((error = push(at, name))) return error;
                continue;
            }
            if ((error = follow_link(at, name))) return error;
            continue;
        }
        if (error && !last) {
            // Only a lower layer or a deeper mount can still make sense of the rest.
            if (!at->mount->fallback && !leads_to_mount(at->files, at->candidate)) return error;
            at->lexical = 1;
        } else if (!error && !last && type != 0040000) {
            return -LINUX_ENOTDIR;
        } else if (!error && !last && (error = kernel_cred_permission(kernel_cred_current(), status.mode, status.uid,
                                                                      status.gid, KERNEL_MAY_EXECUTE))) {
            return error; // search permission in the directory the walk goes on in
        }
        // The last component, missing or not, is the call's to deal with.
        if ((error = push(at, name))) return error;
    }
}

int kernel_path_resolve(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out) {
    memset(out, 0, sizeof(*out));
    // Every path is resolved in the instance's mount namespace as it is now (core/mount_space.h).
    KernelTask *task = kernel_current;
    if (task && task->process) kernel_files_sync(files, task->process->instance);
    if (!*path && !(flags & KERNEL_PATH_EMPTY_OK)) return -LINUX_ENOENT;
    if (strlen(path) >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;
    Resolve *at = calloc(1, sizeof(*at));
    if (!at) return -LINUX_ENOMEM;
    at->files = files;
    int error = 0;
    if (path[0] == '/') {
        error = enter_root(at);
    } else if (dirfd == KERNEL_AT_FDCWD) {
        if (!files->cwd.mount) error = -LINUX_ENOENT;
        else {
            at->mount = files->cwd.mount;
            at->node = files->cwd.node;
            strcpy(at->absolute, files->cwd.path);
        }
    } else if (!(error = directory_of(files, dirfd, &at->mount, &at->node))) {
        at->owned = 1;
        error = absolute_path(at->mount, at->node, at->absolute, sizeof(at->absolute));
    }
    if (!error) {
        at->lexical = !at->mount->ops->stat;
        size_t length = strlen(path);
        out->trailing_slash = length && path[length - 1] == '/';
        error = walk_path(at, path, flags, &out->trailing_slash);
    }
    if (!error) {
        out->mount = at->mount;
        out->node = at->node;
        out->node_owned = at->owned;
        strcpy(out->buffer, at->sub);
        out->rest = out->buffer;
    } else if (at->mount) {
        leave_node(at);
    }
    free(at);
    return error;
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
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1))
        if (guest_fd_file(table, fd) == file) guest_fd_close(table, fd);
}

// The open file descriptions of `table` whose ops have fork_prepare (`prepare`) or after_fork, each
// once: sorted by address, a repeat is skipped. NULL without memory. Every fork pays for it twice,
// so it looks at the descriptors in use only.
static GuestFileDescription **descriptions_with(GuestFdTable *table, int prepare, size_t *count) {
    size_t used = 0;
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) ++used;
    GuestFileDescription **found = malloc((used ? used : 1) * sizeof(*found));
    if (!found) return NULL;
    size_t total = 0;
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) {
        GuestFileDescription *file = guest_fd_file(table, fd);
        const GuestFdResource *resource = guest_file_resource(file);
        const KernelFileOps *ops = resource ? resource->ops : NULL;
        if (ops && (prepare ? ops->fork_prepare != NULL : ops->after_fork != NULL)) found[total++] = file;
    }
    qsort(found, total, sizeof(*found), by_address);
    size_t unique = 0;
    for (size_t index = 0; index < total; ++index)
        if (!unique || found[unique - 1] != found[index]) found[unique++] = found[index];
    *count = unique;
    return found;
}

int kernel_files_fork_prepare(KernelFiles *files, int32_t child, int undo) {
    size_t count;
    GuestFileDescription **found = descriptions_with(files->table, 1, &count);
    if (!found) return -LINUX_ENOMEM;
    int error = 0;
    size_t index = 0;
    for (; index < count; ++index) {
        const GuestFdResource *resource = guest_file_resource(found[index]);
        int result = resource->ops->fork_prepare(resource->metadata, child, undo);
        if (result < 0 && !undo) {
            error = result;
            break;
        }
    }
    // A failure lets go of what the ones before it took.
    while (error && index--) {
        const GuestFdResource *resource = guest_file_resource(found[index]);
        resource->ops->fork_prepare(resource->metadata, child, 1);
    }
    free(found);
    return error;
}

void kernel_files_after_fork(KernelFiles *files, int in_child) {
    GuestFdTable *table = files->table;
    size_t count;
    GuestFileDescription **found = descriptions_with(table, 0, &count);
    if (!found) return;
    for (size_t index = 0; index < count; ++index) {
        GuestFileDescription *file = found[index];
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
    return kernel_cred_permission(kernel_cred_current(), mode, uid, gid, access);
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
