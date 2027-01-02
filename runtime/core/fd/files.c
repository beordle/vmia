// A process's file state, mount view and path resolution (core/fd/files.h).

#include "files.h"
#include "core/fd/file_lock.h"
#include "core/fs/dcache.h"
#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/instance/instance.h"
#include "core/fs/mount_space.h"
#include "core/task/policy.h"
#include "core/task/sys_cred.h"
#include "core/fd/sys_file.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct KernelFdTableShare {
    _Atomic unsigned refs;
    GuestFdTable table;
} KernelFdTableShare;

// kernel_files_may_use, inline where a walk enters a mount: a concurrent file system costs one test.
static inline int may_use(const KernelFsOps *ops) {
    return ops->concurrent || !kernel_lock_files_shared(kernel_current) ? 0 : KERNEL_RESTART_EXCLUSIVE;
}

int kernel_files_may_use(const KernelFsOps *ops) { return may_use(ops); }

void kernel_files_set_machine(KernelFiles *files, GuestMachine machine) { files->machine = machine; }

GuestFdTable *kernel_process_fds(const KernelProcess *process) {
    return process && process->files ? process->files->table : NULL;
}

int kernel_files_init(KernelFiles *files, GuestFdTable *table, GuestMachine machine,
                       const KernelBlockHooks *block) {
    KernelFsContext *fs = calloc(1, sizeof(*fs));
    if (!fs) return -LINUX_ENOMEM;
    fs->refs = 1;
    fs->umask = 022;
    *files = (KernelFiles){.table = table, .machine = machine, .fs = fs, .block = block};
    return 0;
}

int kernel_files_share_table(KernelFiles *files) {
    if (files->table_share) return 0;
    KernelFdTableShare *share = calloc(1, sizeof(*share));
    if (!share) return -LINUX_ENOMEM;
    atomic_store(&share->refs, 1);
    guest_fd_table_init(&share->table);
    guest_fd_table_restore(&share->table, files->table);
    files->table = &share->table;
    files->table_share = share;
    return 0;
}

int kernel_files_unshare_table(KernelFiles *files) {
    KernelFdTableShare *old = files->table_share;
    if (!old || atomic_load(&old->refs) == 1) return 0;
    KernelFdTableShare *copy = calloc(1, sizeof(*copy));
    if (!copy) return -LINUX_ENOMEM;
    atomic_store(&copy->refs, 1);
    guest_fd_table_init(&copy->table);
    if (guest_fd_table_copy(&old->table, &copy->table)) {
        free(copy);
        return -LINUX_ENOMEM;
    }
    copy->table.posix_lock_pid = old->table.posix_lock_pid;
    copy->table.shared_owner_pid = old->table.shared_owner_pid;
    files->table = &copy->table;
    files->table_share = copy;
    atomic_fetch_sub(&old->refs, 1);
    return 0;
}

KernelMount *kernel_files_mount(KernelFiles *files, const char *prefix, const KernelFsOps *ops, void *fs,
                                KernelFsNode root, unsigned flags) {
    KernelFsContext *context = files->fs;
    char normalized[sizeof(context->mounts[0].prefix)];
    if (context->mount_count == KERNEL_MOUNT_MAX || strlen(prefix) >= sizeof(normalized) ||
        kernel_path_normalize("/", prefix, normalized, sizeof(normalized), NULL) || strcmp(normalized, prefix))
        return NULL;
    // Keep the longest prefixes first, so the first match is the deepest mount.
    unsigned index = 0;
    // A later mount at the same path covers the earlier one, as a Linux mount stack does.
    while (index < context->mount_count && strlen(context->mounts[index].prefix) > strlen(prefix)) ++index;
    // Entries move, so pointers into the table (cwd, fallbacks) are fixed up below.
    const KernelMount *old_cwd = context->cwd.mount;
    const KernelMount *old_root = context->root.mount;
    memmove(&context->mounts[index + 1], &context->mounts[index], (context->mount_count - index) * sizeof(KernelMount));
    unsigned count = ++context->mount_count; // at most KERNEL_MOUNT_MAX, checked above
    ++context->layout;
    const KernelMount *last = &context->mounts[count - 1];
    for (unsigned i = 0; i < count; ++i) {
        KernelMount *mount = &context->mounts[i];
        if (mount->fallback >= &context->mounts[index] && mount->fallback < last) ++mount->fallback;
    }
    if (old_cwd >= &context->mounts[index] && old_cwd < last) context->cwd.mount = old_cwd + 1;
    if (old_root >= &context->mounts[index] && old_root < last) context->root.mount = old_root + 1;
    KernelMount *mount = &context->mounts[index];
    *mount = (KernelMount){.ops = ops, .fs = fs, .root = root, .flags = flags, .prefix_length = (uint32_t)strlen(prefix)};
    mount->mountinfo_id = ++context->next_mountinfo_id;
    strcpy(mount->prefix, prefix);
    context->prefix_lengths |= (uint64_t)1 << (mount->prefix_length % 64);
    if (!strcmp(prefix, "/") && !context->cwd.mount) {
        context->cwd = (KernelCwd){.mount = mount, .node = root};
        strcpy(context->cwd.path, "/");
    }
    return mount;
}

// The deepest mount that holds `path`. The worker's mounts are kept longest prefix first, but the
// run-time ones are appended (core/fs/mount_space.h), so every entry is looked at.
static const KernelMount *find_mount(const KernelFsContext *context, const char *path, const char **rest) {
    const KernelMount *found = NULL;
    size_t found_length = 0;
    for (unsigned i = 0; i < context->mount_count; ++i) {
        const KernelMount *mount = &context->mounts[i];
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

const KernelMount *kernel_files_find_mount(const KernelFiles *files, const char *path, const char **rest) {
    const char *unused;
    return find_mount(files->fs, path, rest ? rest : &unused);
}

int kernel_files_has_mount_fd(const KernelFiles *files, uint32_t id) {
    for (int fd = guest_fd_next(files->table, 0); fd >= 0; fd = guest_fd_next(files->table, fd + 1)) {
        GuestFileDescription *file = guest_fd_acquire(files->table, fd);
        if (!file) continue;
        int same = guest_file_resource(file)->mount_id == id;
        guest_file_release(file);
        if (same) return 1;
    }
    return 0;
}

const KernelMount *kernel_files_file_mount(const KernelFiles *files, const GuestFdResource *file) {
    const KernelFsContext *context = files ? files->fs : NULL;
    if (!context || !file) return NULL;
    const KernelMount *found = NULL;
    for (unsigned i = 0; i < context->mount_count; ++i) {
        const KernelMount *mount = &context->mounts[i];
        if (file->mount_id) {
            // A mount detached and one attached since may share an identity: the attached one is it.
            if (mount->mountinfo_id == file->mount_id && (!found || found->detached)) found = mount;
        } else if (!mount->detached && mount->ops->owns && mount->ops->owns(mount->fs, file)) {
            return mount;
        }
    }
    return found;
}

// The directory node an open directory is, of the file system of its mount or of that mount's
// lower layer (KernelMount.fallback), which opened it where the mount's own lacked it; the node is
// the file system's own, which outlives the file (a close beside this call may let the file go,
// core/fd/fd_table.h). A file system the call may not use runs the call again holding the tables
// alone (KERNEL_RESTART_EXCLUSIVE).
static int directory_of(KernelFiles *files, int fd, const KernelMount **mount, KernelFsNode *node) {
    GuestFileDescription *file = guest_fd_acquire(files->table, fd);
    if (!file) return -LINUX_EBADF;
    const KernelMount *of = kernel_files_file_mount(files, guest_file_resource(file));
    int error = -LINUX_ENOTDIR;
    for (const KernelMount *candidate = of; candidate && error; candidate = candidate == of ? of->fallback : NULL) {
        if (!candidate->ops->node_of) continue;
        if (may_use(candidate->ops)) {
            error = KERNEL_RESTART_EXCLUSIVE;
            continue;
        }
        // A file system that claims the file but has no directory for it any more (one another
        // process removed before sending it, core/fs/overlayfs.c) says why, as Linux's ENOENT.
        int found = candidate->ops->node_of(candidate->fs, guest_file_resource(file), node);
        if (!found) *mount = candidate;
        if (found != -LINUX_ENOTDIR) {
            error = found;
            break;
        }
    }
    guest_file_release(file);
    return error;
}

static void release_node(const KernelMount *mount, KernelFsNode node) {
    if (mount->ops->node_release) mount->ops->node_release(mount->fs, node);
}

// Backend paths are relative to their own filesystem root. Rebase a bind's
// paths at its mounted directory before joining with a guest path.
static int rebase_bind(const KernelMount *mount, char *inside) {
    if (!mount->bind_origin) return 0;
    char current[KERNEL_PATH_MAX];
    const char *root = mount->bind_root;
    if (mount->type && mount->type->root_reference &&
        !mount->ops->describe(mount->fs, mount->root, current, sizeof(current))) root = current;
    const char *tail = kernel_path_below(inside, root);
    if (!tail) return -LINUX_ENOENT;
    memmove(inside + 1, tail, strlen(tail) + 1);
    inside[0] = '/';
    return 0;
}

// The absolute guest path of a directory: the mount's prefix joined with the file system's path.
static int absolute_path(const KernelMount *mount, KernelFsNode node, char *out, size_t cap) {
    char inside[KERNEL_PATH_MAX];
    if (!mount->ops->describe) return -LINUX_ENOENT;
    int error = mount->ops->describe(mount->fs, node, inside, sizeof(inside));
    if (!error) error = rebase_bind(mount, inside);
    if (error) return error;
    const char *tail = strcmp(inside, "/") ? inside : "";
    const char *head = strcmp(mount->prefix, "/") ? mount->prefix : "";
    if (strlen(head) + strlen(tail) + 2 > cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, head);
    strcat(out, tail);
    if (!*out) strcpy(out, "/");
    return 0;
}

const char *kernel_mount_relative_path(const KernelMount *mount, const char *path) {
    const char *below = kernel_path_below(path, mount->prefix);
    return below && *below ? below - 1 : below ? "/" : NULL;
}

int kernel_path_guest_name(const KernelPath *path, char *out, size_t size) {
    const KernelMount *mount = path->mount;
    if (path->node.handle == mount->root.handle && path->node.aux == mount->root.aux) {
        size_t length = strlen(mount->prefix);
        if (length >= size) return -LINUX_ENAMETOOLONG;
        memcpy(out, mount->prefix, length + 1);
    } else {
        int error = absolute_path(mount, path->node, out, size);
        if (error) return error;
    }
    if (!*path->rest) return 0;
    size_t length = strlen(out), rest = strlen(path->rest);
    if (length > 1 && out[length - 1] != '/') {
        if (length + 1 >= size) return -LINUX_ENAMETOOLONG;
        out[length++] = '/';
    }
    if (rest >= size - length) return -LINUX_ENAMETOOLONG;
    memcpy(out + length, path->rest, rest + 1);
    return 0;
}

int kernel_files_set_dir_attribute(KernelFiles *files, int fd, unsigned attribute, uint32_t value, const char *label,
                                  KernelDirectoryAttributeCheck check, void *context) {
    const KernelMount *mount;
    KernelFsNode node;
    int error = directory_of(files, fd, &mount, &node);
    if (error) return error;
    if (mount->flags & KERNEL_MOUNT_READ_ONLY) error = -LINUX_EROFS;
    else if (!mount->ops->set_dir_attribute) error = -LINUX_EOPNOTSUPP;
    KernelStat status;
    if (!error) error = mount->ops->stat(mount->fs, node, "", 1, &status);
    if (!error && check) {
        char name[KERNEL_PATH_MAX];
        error = absolute_path(mount, node, name, sizeof(name));
        if (!error) error = check(context, name, kernel_mount_relative_path(mount, name), &status);
    }
    if (!error) {
        KernelChange change;
        kernel_files_file_changing(&status, &change);
        error = mount->ops->set_dir_attribute(mount->fs, node, attribute, value, label);
        if (!error) kernel_files_file_changed(&status);
        kernel_change_end(&change);
    }
    release_node(mount, node);
    return error;
}

int kernel_files_set_file_flags(KernelFiles *files, int fd, const char *path, uint32_t value, int nofollow,
                                KernelDirectoryAttributeCheck check, void *context) {
    char described[KERNEL_PATH_MAX];
    if (!path) {
        int error = kernel_files_set_dir_attribute(files, fd, KERNEL_DIR_FILE_FLAGS, value, NULL, check, context);
        if (error != -LINUX_ENOTDIR) return error;
        GuestFileDescription *file = guest_fd_acquire(files->table, fd);
        if (!file) return -LINUX_EBADF;
        error = kernel_files_describe_file(files, guest_file_resource(file), described, sizeof(described));
        guest_file_release(file);
        if (error) return error;
        path = described;
        fd = KERNEL_AT_FDCWD;
        nofollow = 1;
    }
    KernelPath resolved;
    int error = kernel_path_resolve(files, fd, path, nofollow ? 0 : KERNEL_PATH_FOLLOW, &resolved);
    if (error) return error;
    const KernelMount *mount = resolved.mount;
    KernelStat status;
    if (mount->flags & KERNEL_MOUNT_READ_ONLY) error = -LINUX_EROFS;
    else if (!mount->ops->set_file_flags) error = -LINUX_EOPNOTSUPP;
    if (!error) error = mount->ops->stat(mount->fs, resolved.node, resolved.rest, nofollow, &status);
    if (!error && check) {
        char name[KERNEL_PATH_MAX];
        error = kernel_path_guest_name(&resolved, name, sizeof(name));
        if (!error) error = check(context, name, kernel_mount_relative_path(mount, name), &status);
    }
    if (!error) {
        KernelChange change;
        kernel_files_file_changing(&status, &change);
        error = mount->ops->set_file_flags(mount->fs, resolved.node, resolved.rest, value, nofollow);
        if (!error) kernel_files_file_changed(&status);
        kernel_change_end(&change);
    }
    kernel_path_release(&resolved);
    return error;
}

// ---- Path resolution ---------------------------------------------------------------------------
//
// The walk keeps where it is as a directory `sub` below `node` of `mount`, with that directory's
// guest path, by which it finds the mounts it enters. `sub` holds only components it has seen to
// be directories, so dropping its last one is what ".." does there. Only above `node` does ".."
// ask the file system (describe), and only at a mount's root does it leave the mount.
//
// A file system with lookup (KernelFsOps.lookup) is walked node by node instead: each directory
// the walk enters becomes `node` (sub stays ""), and the nodes it came through wait in `levels`,
// so ".." goes back to one of them without asking anyone. Every component costs at most one
// lookup, none when the directory entry cache knows it (core/fs/dcache.h), and the call that follows
// gets the last component's name in its directory.

enum { RESOLVE_LEVELS = 64 };

// A directory the walk is in or came through: its node, which the walk owns (owned), borrows from
// the directory entry cache (dentry), or borrows from the mount table or working directory.
typedef struct {
    KernelFsNode node;
    int owned;
    KernelDentry *dentry;
    KernelNodeId id;
    int has_id, has_status;
    KernelStat status;
} ResolveLevel;

typedef struct {
    KernelFsContext *files;
    const KernelMount *mount;
    ResolveLevel here;
    int lexical; // the file system cannot be asked (no stat, or a missing directory on the way)
    KernelFsCachePolicy policy;   // the directory entry cache's, for `mount`
    KernelDcacheJournal *journal; // the instance's, or NULL
    // The directories the walk went down through, by lookup: levels[depth - 1] is here's parent.
    // Past RESOLVE_LEVELS the oldest are let go of; ".." above what is left asks describe.
    unsigned depth;
    ResolveLevel levels[RESOLVE_LEVELS];
    char sub[KERNEL_PATH_MAX]; // relative to node, "" for node itself
    // The guest path of node and sub, `absolute_length` bytes. While the walk looks at a
    // component, the component is appended (extend): absolute is then that component's path,
    // `candidate_length` bytes, until the walk goes into it (commit) or not (retract).
    char absolute[KERNEL_PATH_MAX];
    size_t absolute_length, candidate_length;
    char scratch[KERNEL_PATH_MAX]; // sub and one more component, to ask the file system about
    char target[KERNEL_PATH_MAX];  // a link's target
    KernelWalk walk;                // what is left of the path
    int tree_miss;                  // report after the resolved path access check
    int whole;                      // sub is the rest of the path, for open_whole (take_whole)
    // Where "/" leads and ".." stops: the process's root (KernelFsContext.root, chroot's), or the
    // walk's own scope (openat2's KERNEL_PATH_SCOPED: the directory it started in, which `scope`
    // then holds for the whole walk). `resolve` is the call's KERNEL_PATH_RESOLVE flags.
    const KernelCwd *root;
    KernelCwd scope;
    unsigned resolve;
    int magic; // the path ends in a magic link (KernelPath.magic)
} Resolve;

static void release_level(const KernelMount *mount, ResolveLevel *level) {
    if (level->dentry) kernel_dcache_put(level->dentry);
    else if (level->owned) release_node(mount, level->node);
    level->dentry = NULL;
    level->owned = 0;
}

static void leave_node(Resolve *at) {
    release_level(at->mount, &at->here);
    while (at->depth) release_level(at->mount, &at->levels[--at->depth]);
}

static void drop_last(char *path);

static int walks_nodes(const Resolve *at) { return at->mount->ops->lookup != NULL; }

// ---- The guest path the walk is at (Resolve.absolute) --------------------------------------------

static void set_absolute(Resolve *at, const char *path) {
    size_t length = strlen(path);
    memmove(at->absolute, path, length + 1);
    at->absolute_length = length;
}

// Appends component `name` (`length` bytes) to the path: the component's own guest path.
static int extend(Resolve *at, const char *name, size_t length) {
    size_t base = at->absolute_length, slash = base && !(base == 1 && at->absolute[0] == '/');
    if (base + slash + length >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;
    if (slash) at->absolute[base] = '/';
    memcpy(at->absolute + base + slash, name, length + 1);
    at->candidate_length = base + slash + length;
    return 0;
}

// The walk went into the component extend appended, or did not.
static void commit(Resolve *at) { at->absolute_length = at->candidate_length; }
static void retract(Resolve *at) { at->absolute[at->absolute_length] = 0; }

static void absolute_up(Resolve *at) {
    drop_last(at->absolute);
    at->absolute_length = strlen(at->absolute);
}

// Goes down into directory `child`, the entry of where the walk is that extend appended; the walk
// takes what `child` holds.
static void descend(Resolve *at, const ResolveLevel *child) {
    if (at->depth == RESOLVE_LEVELS) {
        release_level(at->mount, &at->levels[0]);
        memmove(&at->levels[0], &at->levels[1], (RESOLVE_LEVELS - 1) * sizeof(at->levels[0]));
        --at->depth;
    }
    at->levels[at->depth++] = at->here;
    at->here = *child;
    commit(at);
}

// Back up to the directory the walk came down from (at->depth > 0).
static void ascend(Resolve *at) {
    release_level(at->mount, &at->here);
    at->here = at->levels[--at->depth];
    absolute_up(at);
}

// Where the walk starts in `mount`: `node`, owned or borrowed, not yet known by identity.
static void start_at(Resolve *at, const KernelMount *mount, KernelFsNode node, int owned) {
    at->mount = mount;
    at->here = (ResolveLevel){.node = node, .owned = owned};
    at->lexical = !mount->ops->stat;
    at->policy = kernel_dcache_policy(mount, at->journal);
}

// KernelMount.has_root_id and KernelCwd.has_id, which walks that hold the tables only for reading
// (KSYS_LOCK_PATH) fill in beside each other: the first to claim it (0 to 2) writes the identity,
// then publishes it (1); the others leave it to that one. Whoever reads 1 reads the identity too.
static int known(const int *has) { return __atomic_load_n(has, __ATOMIC_ACQUIRE) == 1; }

static void learn(int *has, KernelNodeId *id, KernelNodeId value) {
    int empty = 0;
    if (!__atomic_compare_exchange_n(has, &empty, 2, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    *id = value;
    __atomic_store_n(has, 1, __ATOMIC_RELEASE);
}

// Whether the walk sees paths as the whole instance does, from its root: no chroot, no openat2
// scope or rule (Resolve.resolve). Only then may it leave paths to a file system whole, or to a
// tree's probes, which walk from that root and cross mounts without asking.
static int unconfined(const Resolve *at) { return !at->root->mount && !at->resolve; }

// Whether the walk may go into `mount` from the mount it is in: not into another under openat2's
// RESOLVE_NO_XDEV (Linux compares the mounts, so a bind mount of the same file system is another).
static int may_cross(const Resolve *at, const KernelMount *mount) {
    return (at->resolve & KERNEL_PATH_NO_XDEV) && at->mount && at->mount != mount ? -LINUX_EXDEV : 0;
}

// Moves to the root of `mount`, whose guest path is its prefix: KERNEL_RESTART_EXCLUSIVE, the walk
// where it was, when the call may not use its file system (kernel_files_may_use).
static int enter_mount(Resolve *at, const KernelMount *mount) {
    int error = may_cross(at, mount);
    if (!error) error = may_use(mount->ops);
    if (error) return error;
    leave_node(at);
    start_at(at, mount, mount->root, 0);
    if (known(&mount->has_root_id)) {
        at->here.id = mount->root_id;
        at->here.has_id = 1;
    }
    at->sub[0] = 0;
    memcpy(at->absolute, mount->prefix, mount->prefix_length + 1);
    at->absolute_length = mount->prefix_length;
    return 0;
}

// The root mount, as kernel_files_find_mount(files, "/") finds it: the last attached "/".
static const KernelMount *root_mount(const KernelFsContext *files) {
    const KernelMount *found = NULL;
    for (unsigned i = 0; i < files->mount_count; ++i) {
        const KernelMount *mount = &files->mounts[i];
        if (mount->prefix_length == 1 && !mount->detached) found = mount;
    }
    return found;
}

// "/", at the start of a path or of a link's target: under RESOLVE_BENEATH it leaves the scope.
static int enter_root(Resolve *at) {
    if (at->resolve & KERNEL_PATH_BENEATH) return -LINUX_EXDEV;
    const KernelCwd *root_dir = at->root;
    if (root_dir->mount) {
        int error = may_cross(at, root_dir->mount);
        if (!error) error = may_use(root_dir->mount->ops);
        if (error) return error;
        leave_node(at);
        start_at(at, root_dir->mount, root_dir->node, 0);
        at->here.id = root_dir->id;
        at->here.has_id = root_dir->has_id;
        at->sub[0] = 0;
        error = absolute_path(root_dir->mount, root_dir->node, at->absolute, sizeof(at->absolute));
        if (!error) at->absolute_length = strlen(at->absolute);
        return error;
    }
    const KernelMount *root = root_mount(at->files);
    return root ? enter_mount(at, root) : -LINUX_ENOENT;
}

// The mount whose prefix is `path` (`length` bytes), or NULL. Only a path as long as some prefix
// is compared (KernelFsContext.prefix_lengths): most components cost one bit test.
static const KernelMount *mount_at(const KernelFsContext *files, const char *path, size_t length) {
    if (!(files->prefix_lengths >> (length % 64) & 1)) return NULL;
    for (unsigned i = files->mount_count; i-- > 0;) {
        const KernelMount *mount = &files->mounts[i];
        if (!mount->detached && mount->prefix_length == length && !memcmp(mount->prefix, path, length)) return mount;
    }
    return NULL;
}

// Whether a mount lies below guest path `path`, which then leads somewhere even where the file
// system that holds it has no such directory.
static int leads_to_mount(const KernelFsContext *files, const char *path) {
    for (unsigned i = 0; i < files->mount_count; ++i) {
        const KernelMount *mount = &files->mounts[i];
        const char *below = mount->detached ? NULL : kernel_path_below(mount->prefix, path);
        if (below && *below) return 1;
    }
    return 0;
}

// Whether the fallback of `mount` (KernelMount.fallback) may make sense of `path`, a directory
// the mount's own file system lacks: one at or below the fallback's prefix, or on the way to it.
// Anywhere else the directory is missing, and a walk through it fails as Linux's does (a ".."
// after it does not make it there).
static int fallback_may_hold(const KernelMount *mount, const char *path) {
    const KernelMount *fallback = mount->fallback;
    return fallback && (kernel_path_below(path, fallback->prefix) || kernel_path_below(fallback->prefix, path));
}

// `base`, "/" unless it is "" or "/", and `name`, into `out` of KERNEL_PATH_MAX bytes.
static int join(char *out, const char *base, const char *name) {
    size_t base_length = strlen(base), name_length = strlen(name);
    size_t slash = base_length && !(base_length == 1 && base[0] == '/');
    if (base_length + slash + name_length >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;
    memmove(out, base, base_length); // `out` may be `base`
    if (slash) out[base_length] = '/';
    memcpy(out + base_length + slash, name, name_length + 1);
    return 0;
}

// Drops the last component: "a/b" -> "a", "a" -> "", "/a" -> "/".
static void drop_last(char *path) {
    char *slash = strrchr(path, '/');
    if (!slash) path[0] = 0;
    else if (slash == path) path[1] = 0;
    else *slash = 0;
}

// Goes down into component `name`, the one extend appended.
static int push(Resolve *at, const char *name) {
    if (join(at->sub, at->sub, name)) return -LINUX_ENAMETOOLONG;
    commit(at);
    return 0;
}

static int at_mount_root(const Resolve *at) {
    return !at->sub[0] && at->here.node.handle == at->mount->root.handle && at->here.node.aux == at->mount->root.aux;
}

static int is_cwd(const Resolve *at) {
    const KernelCwd *cwd = &at->files->cwd;
    return at->mount == cwd->mount && at->here.node.handle == cwd->node.handle && at->here.node.aux == cwd->node.aux;
}

// Who the directory the walk is in is, for the directory entry cache: asked of its file system
// once, then known (a mount's root and the working directory keep it). 0 when it cannot be told.
static int identify(Resolve *at) {
    if (at->here.has_id) return 1;
    if (at->policy == KERNEL_FS_CACHE_NONE || at->sub[0]) return 0;
    KernelStat status;
    if (at->mount->ops->stat(at->mount->fs, at->here.node, "", 1, &status)) return 0;
    at->here.id = kernel_node_id(&status);
    at->here.has_id = 1;
    at->here.status = status;
    at->here.has_status = 1;
    if (at_mount_root(at)) {
        KernelMount *mount = (KernelMount *)at->mount; // this process's own table entry
        learn(&mount->has_root_id, &mount->root_id, at->here.id);
    } else if (is_cwd(at)) {
        learn(&at->files->cwd.has_id, &at->files->cwd.id, at->here.id);
    }
    return 1;
}

static int is_dir(const KernelStat *status) { return (status->mode & 0170000) == 0040000; }

// What entry `name` of the directory the walk is in (by node: sub is "") is, from the directory
// entry cache or else by lookup. With `child`, a directory's node comes too (*child, which the
// caller takes).
static int lookup_entry(Resolve *at, const char *name, KernelStat *out, ResolveLevel *child, int *fresh) {
    if (fresh) *fresh = 0;
    const KernelMount *mount = at->mount;
    int cached = identify(at);
    KernelDentry *entry = cached ? kernel_dcache_find(mount, at->policy, at->here.id, at->here.node, name) : NULL;
    if (entry && kernel_dentry_negative(entry)) {
        kernel_dcache_put(entry);
        return -LINUX_ENOENT;
    }
    if (entry) {
        *out = *kernel_dentry_stat(entry);
        if (!child || !is_dir(out)) {
            kernel_dcache_put(entry);
            return 0;
        }
        KernelFsNode node;
        if (!kernel_dentry_node(entry, &node)) {
            // The cache let the node go: the directory is looked up again for it.
            KernelStat again;
            int error = mount->ops->lookup(mount->fs, at->here.node, name, &again, &node);
            if (!error && (again.dev != out->dev || again.ino != out->ino || !is_dir(&again))) {
                if (is_dir(&again)) release_node(mount, node);
                error = -LINUX_ESTALE;
            }
            if (error) {
                // Not what the cache says any more: forget it, and ask again.
                kernel_dcache_put(entry);
                kernel_dcache_changed(NULL, mount, at->here.id, name);
                return error == -LINUX_ESTALE ? lookup_entry(at, name, out, child, fresh) : error;
            }
            if (kernel_dcache_set_node(entry, node)) {
                // Another walk gave it one, which serves this walk too; or the entry left the cache
                // meanwhile (a change, or another walk's newer answer): the node is this walk's then.
                KernelFsNode theirs;
                if (kernel_dentry_node(entry, &theirs)) {
                    release_node(mount, node);
                    node = theirs;
                } else {
                    kernel_dcache_put(entry);
                    entry = NULL;
                }
            }
        }
        *child = (ResolveLevel){.node = node, .owned = !entry, .dentry = entry, .id = kernel_node_id(out), .has_id = 1,
                                .has_status = 1, .status = *out};
        return 0;
    }
    KernelFsNode node = {0};
    uint64_t changes = cached ? kernel_dcache_changes(at->here.id, name) : 0;
    int error = mount->ops->lookup(mount->fs, at->here.node, name, out, child ? &node : NULL);
    if (fresh) *fresh = 1;
    int has_node = child && !error && is_dir(out);
    entry = cached ? kernel_dcache_add(mount, at->policy, at->here.id, name, changes, error, out, node, has_node)
                   : NULL;
    if (error || !has_node) {
        kernel_dcache_put(entry);
        // A directory found with a child asked for always fills *child (has_node).
        assert(error || !child || !is_dir(out));
        return error;
    }
    *child = (ResolveLevel){.node = node, .owned = !entry, .dentry = entry, .id = kernel_node_id(out),
                            .has_id = 1, .has_status = 1, .status = *out};
    return 0;
}

// Goes down the directories of `path` (components without "." or ".."), from where the walk is,
// by lookup: where ".." above the start leads in a file system walked node by node.
static int descend_path(Resolve *at, const char *path) {
    char name[KERNEL_NAME_MAX + 1];
    while (*path) {
        size_t length = strcspn(path, "/");
        if (length > KERNEL_NAME_MAX) return -LINUX_ENAMETOOLONG;
        memcpy(name, path, length);
        name[length] = 0;
        path += length + (path[length] == '/');
        KernelStat status;
        ResolveLevel child;
        int error = extend(at, name, length);
        if (!error) error = lookup_entry(at, name, &status, &child, NULL);
        if (!error && !is_dir(&status)) error = -LINUX_ENOTDIR; // no child then
        if (error) {
            retract(at);
            return error;
        }
        descend(at, &child);
    }
    return 0;
}

// Whether the walk is at its root (Resolve.root), where ".." stays.
static int at_root(Resolve *at) {
    const KernelCwd *root = at->root;
    if (root->mount != at->mount) return 0;
    if (!at->sub[0] && at->here.node.handle == root->node.handle && at->here.node.aux == root->node.aux) return 1;
    KernelStat status;
    if (!root->has_id || !at->mount->ops->stat || at->mount->ops->stat(at->mount->fs, at->here.node, at->sub, 1, &status))
        return 0;
    KernelNodeId here = kernel_node_id(&status);
    return here.dev == root->id.dev && here.ino == root->id.ino;
}

// "..": the directory above where the walk is. At the root it stays, but RESOLVE_BENEATH's scope
// is left there (Linux's follow_dotdot).
static int go_up(Resolve *at) {
    if (at_root(at)) return at->resolve & KERNEL_PATH_BENEATH ? -LINUX_EXDEV : 0;
    if (at->sub[0]) {
        drop_last(at->sub);
        absolute_up(at);
        return 0;
    }
    if (at->depth) {
        ascend(at);
        return 0;
    }
    if (!at_mount_root(at)) {
        // Above the directory the walk started at: its file system knows where that is.
        char inside[KERNEL_PATH_MAX];
        const KernelMount *mount = at->mount;
        int error = mount->ops->describe ? mount->ops->describe(mount->fs, at->here.node, inside, sizeof(inside))
                                         : -LINUX_ENOENT;
        if (!error) error = rebase_bind(mount, inside);
        if (error) return error;
        if (strcmp(inside, "/")) {
            enter_mount(at, mount); // the mount the walk is in: one it may use
            drop_last(inside);
            if (!walks_nodes(at)) {
                strcpy(at->sub, inside + 1);
                int error = join(at->absolute, mount->prefix, at->sub);
                at->absolute_length = strlen(at->absolute);
                return error;
            }
            return descend_path(at, inside + 1);
        }
    }
    if (at->mount->detached || !strcmp(at->mount->prefix, "/")) return enter_mount(at, at->mount);
    // Out of the mount, into the directory it covers.
    char parent[KERNEL_PATH_MAX];
    strcpy(parent, at->mount->prefix);
    drop_last(parent);
    const char *rest;
    const KernelMount *mount = find_mount(at->files, parent, &rest);
    if (!mount) return -LINUX_ENOENT;
    int error = enter_mount(at, mount);
    if (error) return error;
    if (walks_nodes(at)) {
        // The directory may be missing (a mount covers a name its file system lacks): then the
        // rest goes on lexically, as below.
        if (!descend_path(at, rest)) return 0;
        enter_mount(at, mount);
    }
    strcpy(at->sub, rest);
    set_absolute(at, parent);
    return 0;
}

// What component `name` of the directory the walk is in is.
// Search permission in directory `name` of the walk's directory, whose stat is `status`: the file
// system's own rule where it has one (KernelFsOps.access, Linux's inode_operations.permission),
// otherwise its mode, its access ACL included (kernel_fs_permission).
static int search_permission(Resolve *at, const char *name, const KernelStat *status) {
    if (at->mount->ops->access) {
        if (join(at->scratch, at->sub, name)) return -LINUX_ENAMETOOLONG;
        int decided = at->mount->ops->access(at->mount->fs, at->here.node, at->scratch, 0,
                                             KERNEL_ACCESS_EXECUTE | KERNEL_ACCESS_LOOKUP);
        if (decided != KERNEL_FS_ACCESS_BY_MODE) return decided;
    }
    if (!(status->file_flags & KERNEL_FILE_ACL))
        return kernel_cred_permission(kernel_cred_current(), status->mode, status->uid, status->gid, KERNEL_MAY_EXECUTE);
    if (join(at->scratch, at->sub, name)) return -LINUX_ENAMETOOLONG;
    return kernel_fs_permission(kernel_cred_current(), at->mount->ops, at->mount->fs, at->here.node, at->scratch, 0,
                                status, KERNEL_MAY_EXECUTE);
}

static int ask_stat(Resolve *at, const char *name, int nofollow, KernelStat *out) {
    if (join(at->scratch, at->sub, name)) return -LINUX_ENAMETOOLONG;
    return at->mount->ops->stat(at->mount->fs, at->here.node, at->scratch, nofollow, out);
}

// Puts the target of link `name` in front of what is left of the walk. The directory entry cache
// keeps a link's target (`by_node`: the walk is in a directory it knows).
static int follow_link(Resolve *at, const char *name, int by_node) {
    const KernelMount *mount = at->mount;
    if (!mount->ops->readlink) return -LINUX_EINVAL;
    KernelDentry *entry = by_node && at->here.has_id
                              ? kernel_dcache_find(mount, at->policy, at->here.id, at->here.node, name)
                              : NULL;
    int64_t length = entry ? kernel_dentry_link(entry, at->target, sizeof(at->target)) : -1;
    if (length < 0) {
        if (join(at->scratch, at->sub, name)) {
            kernel_dcache_put(entry);
            return -LINUX_ENAMETOOLONG;
        }
        // For a single link at the root the tree server can select the
        // visible layer and read the raw target in one trip. The pending
        // suffix, mount crossings and link limit stay with this walk.
        KernelStat ignored;
        if (by_node && mount->stat_tree && at_mount_root(at) && at->absolute_length == 1 &&
            unconfined(at) && at->policy <= KERNEL_FS_CACHE_REVALIDATE &&
            mount->stat_tree(mount->fs, name, KERNEL_TREE_READLINK, &ignored, at->target) == KERNEL_FS_RAW_LINK)
            length = (int64_t)strlen(at->target);
        else
            length = mount->ops->readlink(mount->fs, at->here.node, at->scratch, at->target, sizeof(at->target));
        if (entry && length >= 0 && (size_t)length < sizeof(at->target))
            kernel_dentry_set_link(entry, at->target, (size_t)length);
    }
    kernel_dcache_put(entry);
    if (length < 0) return (int)length;
    if ((size_t)length >= sizeof(at->target)) return -LINUX_ENAMETOOLONG;
    int absolute = kernel_walk_follow(&at->walk, at->target, (size_t)length);
    return absolute < 0 ? absolute : absolute ? enter_root(at) : 0;
}

// ---- Whole paths --------------------------------------------------------------------------------
//
// A walk node by node costs a host file system a call for each component it does not know, and on
// a mount that revalidates (KERNEL_FS_CACHE_REVALIDATE) one for each it does: an open of a path ten
// directories deep is ten calls or more, where Linux makes none. So where the caller opens a file
// or stats it (KERNEL_PATH_WHOLE) and the file system can walk a path itself without following
// links (KernelFsOps.open_whole, stat_whole), the walk leaves the rest of the path to it, one host
// call; when the host
// meets a link on the way, the caller walks again component by component (KERNEL_FS_WALK). What
// core/ would have checked on the way it must not need:
//   - search permission in each directory: only for a caller whose capabilities grant every search
//     (kernel_cred_overrides; the instance's default user);
//   - the mounts on the way: the rest crosses none (mount_at of each prefix), and does not lead into
//     the mount's fallback (KernelMount.fallback), where a missing name would send the walk;
//   - "." and "..": the rest has none (Linux paths rarely do; their walk stays by component).
//   - a cache that keeps its entries without asking (KERNEL_FS_CACHE_TRUST, IMMUTABLE): there a walk
//     the cache knows asks the host nothing, which is cheaper still, so the walk stays by component
//     and keeps the cache filled. Whole paths are for the mounts that ask the host anyway (NONE,
//     REVALIDATE: a host directory others change).
// The directory entry cache does not learn the directories between: the host's answer is the check
// that they still lead there, which on a revalidating mount is what the cache would have asked.

// A whole-path stat can combine the check before a mount with the
// lookup below it. Retain the usual exclusions on both sides. Only
// canonical suffixes are worth combining; leave all others to the walker.
static int stat_crossing(Resolve *at, const KernelMount *mount, const char *suffix, KernelStat *leaf) {
    if (!leaf || !at->mount->stat_crossing || mount->fallback || mount->bind_origin ||
        mount->runtime_id || !mount->ops->stat_whole || !mount->ops->open_whole ||
        may_use(mount->ops) || kernel_dcache_policy(mount, at->journal) > KERNEL_FS_CACHE_REVALIDATE ||
        !kernel_cred_overrides(kernel_cred_current()) || *suffix != '/' || !suffix[1]) return 0;
    size_t n = mount->prefix_length;
    size_t len = strlen(suffix);
    if (n + len >= sizeof(at->scratch)) return 0;
    memcpy(at->scratch, mount->prefix, n);
    memcpy(at->scratch + n, suffix, len + 1);
    for (const char *p = suffix; *p;) {
        ++p;
        size_t step = strcspn(p, "/");
        if (!step || step > KERNEL_NAME_MAX || (p[0] == '.' && (step == 1 || (step == 2 && p[1] == '.'))))
            return 0;
        p += step;
        if (mount_at(at->files, at->scratch, n + (size_t)(p - suffix))) return 0;
    }
    KernelStat status;
    int result = at->mount->stat_crossing(at->mount->fs, at->sub, mount, suffix + 1, &status);
    if (result == -LINUX_ENOENT) at->tree_miss = 1;
    else if (result) return 0;
    else *leaf = status;
    return 1;
}

// The rest of the path, from component `name` (`length` bytes, where the walk is now: extend has
// appended it) on, into at->sub for open_whole. 1 when it can be, 0 when the walk goes on by
// component (sub "" and absolute as extend left it again).
// For a root tree probe, crossing may instead receive the next mount:
// only its parent is probed, and the caller enters the mount itself.
static int take_whole(Resolve *at, const char *name, size_t length, int *trailing,
                      const KernelMount **crossing, KernelStat *leaf) {
    size_t used = length, end = at->candidate_length;
    memcpy(at->sub, name, length);
    const char *cursor = at->walk.cursor;
    for (;;) {
        const char *slashes = cursor;
        while (*cursor == '/') ++cursor;
        if (!*cursor) {
            const KernelMount *fallback = at->mount->fallback;
            at->absolute[end] = 0;
            if (fallback && kernel_path_below(at->absolute, fallback->prefix)) break;
            at->sub[used] = 0;
            *trailing |= cursor != slashes;
            return 1;
        }
        size_t step = strcspn(cursor, "/");
        int dots = cursor[0] == '.' && (step == 1 || (step == 2 && cursor[1] == '.'));
        if (dots || step > KERNEL_NAME_MAX || used + 1 + step >= KERNEL_PATH_MAX || end + 1 + step >= KERNEL_PATH_MAX)
            break;
        at->sub[used++] = '/';
        memcpy(at->sub + used, cursor, step);
        used += step;
        at->absolute[end++] = '/';
        memcpy(at->absolute + end, cursor, step);
        end += step;
        const KernelMount *mount = mount_at(at->files, at->absolute, end);
        if (mount) {
            // A mount covers its own name. Validate only the prefix leading
            // to it, with no link redirects and no saved result across walks.
            size_t parent = used - step - 1;
            const KernelMount *fallback = at->mount->fallback;
            if (crossing && parent > length && !at->mount->detached &&
                (!fallback || !kernel_path_below(mount->prefix, fallback->prefix))) {
                at->sub[parent] = 0;
                KernelStat dir;
                if (stat_crossing(at, mount, cursor + step, leaf) ||
                    (!at->mount->stat_tree(at->mount->fs, at->sub, 0, &dir, NULL) && is_dir(&dir) &&
                     !kernel_cred_permission(kernel_cred_current(), dir.mode, dir.uid, dir.gid, KERNEL_MAY_EXECUTE))) {
                    *crossing = mount;
                    at->walk.cursor = cursor + step;
                }
            }
            break;
        }
        cursor += step;
    }
    at->sub[0] = 0;
    at->absolute[at->candidate_length] = 0;
    return 0;
}

// Whether the walk, at a component of the directory it holds as `node` (nothing in sub), may leave
// the rest of the path to the file system ("Whole paths" above). Its guest path must be known, from
// the root the whole instance sees (no chroot), for a link at the end to be followed from it
// (kernel_path_relink).
static unsigned whole_operation(const Resolve *at, unsigned flags) {
    if (!(flags & (KERNEL_PATH_WHOLE | KERNEL_PATH_OPEN_READ)) || at->lexical || at->sub[0] ||
        at->absolute[0] != '/' || !unconfined(at) ||
        (at->policy != KERNEL_FS_CACHE_NONE && at->policy != KERNEL_FS_CACHE_REVALIDATE))
        return 0;
    unsigned op;
    if ((flags & KERNEL_PATH_WHOLE) && at->mount->ops->open_whole && at->mount->ops->stat_whole)
        op = KERNEL_PATH_WHOLE;
    else if ((flags & KERNEL_PATH_OPEN_READ) && at->mount->open_tree && at->mount->stat_tree &&
             at_mount_root(at) && at->absolute_length == 1 && !at->walk.last)
        op = KERNEL_PATH_OPEN_READ;
    else return 0;
    return kernel_cred_overrides(kernel_cred_current()) ? op : 0;
}

int kernel_path_relink(const KernelPath *path, const KernelFsLink *link, char *out) {
    const char *target = link->target;
    size_t length = link->length, keep = 0; // what is kept of the whole path: the directory's
    if (!length) return -LINUX_ENOENT;
    if (target[0] != '/') {
        // The directory that holds the link, then the target's leading "." and ".." on it.
        const char *whole = path->buffer;
        const char *last = strrchr(whole, '/');
        assert(last); // a resolved path is absolute
        keep = (size_t)(last - whole);
        for (;;) {
            size_t step = strcspn(target, "/");
            assert(step <= length); // the target is `length` bytes and a NUL (KernelFsLink)
            if (step == 2 && target[0] == '.' && target[1] == '.')
                while (keep && whole[--keep] != '/') {}
            else if (!(step == 1 && target[0] == '.'))
                break;
            target += step, length -= step;
            while (length && target[0] == '/') ++target, --length;
        }
    }
    size_t slash = target[0] != '/', trailing = path->trailing_slash != 0;
    if (keep + slash + length + trailing >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;
    memmove(out, path->buffer, keep); // `out` is not the path's buffer, but may be what it was resolved from
    if (slash) out[keep] = '/';
    memcpy(out + keep + slash, target, length);
    size_t used = keep + slash + length;
    assert(used + trailing < KERNEL_PATH_MAX); // checked above
    if (trailing) out[used++] = '/';
    out[used] = 0;
    return 0;
}

// Whether openat2 lets the walk follow a magic link: not under RESOLVE_NO_MAGICLINKS, nor in a scope,
// which what it names may be outside of (Linux's nd_jump_link). RESOLVE_NO_XDEV asks of the file
// it opens, which only the open knows (KernelPath.magic).
static int magic_permitted(const Resolve *at) {
    if (at->resolve & KERNEL_PATH_NO_MAGICLINKS) return -LINUX_ELOOP;
    return at->resolve & KERNEL_PATH_SCOPED ? -LINUX_EXDEV : 0;
}

// Walks `path` from where `at` is. Returns 0 with `at` at what the path names; sets *trailing
// when its last component is followed by a slash.
static int walk_path(Resolve *at, const char *path, unsigned flags, int *trailing,
                     KernelStat *leaf, unsigned links, char *target) {
    int error = kernel_walk_init(&at->walk, path);
    if (error) return error;
    at->walk.links = links;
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
        memcpy(name, at->walk.name, at->walk.length + 1);
        int last = at->walk.last, slash = last && *at->walk.cursor == '/';
        if (last) *trailing = slash;
        if (extend(at, name, at->walk.length)) return -LINUX_ENAMETOOLONG;
        const KernelMount *mount = at->mount->detached ? NULL : mount_at(at->files, at->absolute, at->candidate_length);
        if (mount) {
            // A mount covers whatever its directory holds, or does not hold.
            if ((error = enter_mount(at, mount))) return error;
            continue;
        }
        // A server holding both layers can do a metadata walk locally.
        // Keep take_whole's mount, fallback and dot-component exclusions.
        // On an inconclusive probe restore the candidate and walk normally.
        // Even one root entry can require upper, whiteout and lower queries.
        if ((leaf || (target && !last)) && !at->lexical && at->mount->stat_tree && unconfined(at) &&
            (!(flags & KERNEL_PATH_ACCESS) || !at->mount->ops->access) &&
            at_mount_root(at) && at->absolute_length == 1 && at->policy <= KERNEL_FS_CACHE_REVALIDATE) {
            int ends_in_slash = *trailing;
            const KernelMount *crossing = NULL;
            KernelStat *combine = (flags & KERNEL_PATH_WHOLE) && (flags & KERNEL_PATH_FOLLOW) ? leaf : NULL;
            if (take_whole(at, name, at->walk.length, &ends_in_slash, &crossing, combine)) {
                KernelStat status;
                unsigned query = 0;
                if (!ends_in_slash && !(flags & (KERNEL_PATH_FOLLOW | KERNEL_PATH_ACCESS | KERNEL_PATH_NO_SYMLINKS)))
                    query = target ? KERNEL_TREE_READLINK : KERNEL_TREE_NOFOLLOW;
                char *redirect = (query || (flags & KERNEL_PATH_FOLLOW)) && !(flags & KERNEL_PATH_NO_SYMLINKS)
                                     ? at->target : NULL;
                int result = at->mount->stat_tree(at->mount->fs, at->sub, query, &status, redirect);
                if (result == KERNEL_FS_RAW_LINK && query == KERNEL_TREE_READLINK) {
                    strcpy(target, redirect);
                    return 0;
                }
                if (result == KERNEL_FS_LINK && redirect) {
                    // The new name includes the entire suffix. Preserve a caller's
                    // trailing slash and count the link just as follow_link does.
                    at->walk.cursor = ends_in_slash ? "/" : "";
                    error = kernel_walk_follow(&at->walk, redirect, strlen(redirect));
                    if (error < 0) return error;
                    if ((error = enter_root(at))) return error;
                    continue;
                }
                if ((!result && leaf) || result == -LINUX_ENOENT) {
                    if (!result) *leaf = status;
                    else at->tree_miss = 1;
                    *trailing = ends_in_slash;
                    return 0;
                }
                at->sub[0] = 0;
                at->absolute[at->candidate_length] = 0;
            } else if (crossing) {
                if ((error = enter_mount(at, crossing))) return error;
                if (at->tree_miss || (combine && combine->mode)) {
                    strcpy(at->absolute, at->scratch);
                    strcpy(at->sub, at->walk.cursor + 1);
                    at->whole = KERNEL_PATH_WHOLE;
                    return 0;
                }
                continue;
            }
        }
        unsigned op = whole_operation(at, flags);
        if (op && take_whole(at, name, at->walk.length, trailing, NULL, NULL)) {
            at->whole = op;
            return 0;
        }
        int follow = !last || (flags & KERNEL_PATH_FOLLOW) || (slash && !(flags & KERNEL_PATH_ENTRY));
        if (at->lexical || !follow) {
            // For lstat/access on TRUST/IMMUTABLE mounts, check the dcache on the final
            // component: a fresh miss (or a cached negative hit on IMMUTABLE) avoids a
            // second host stat, and a fresh lookup (or an immutable entry) already holds
            // the authoritative stat. Never short-circuit a cached negative entry on a
            // writable TRUST mount: the last component is always the host's to answer.
            if (leaf && last && !at->lexical && walks_nodes(at) && !at->sub[0] &&
                at->policy >= KERNEL_FS_CACHE_TRUST) {
                KernelStat status;
                int fresh = 0;
                error = lookup_entry(at, name, &status, NULL, &fresh);
                if (error == -LINUX_ENOENT && (fresh || at->policy == KERNEL_FS_CACHE_IMMUTABLE) &&
                    !fallback_may_hold(at->mount, at->absolute) &&
                    !leads_to_mount(at->files, at->absolute)) {
                    at->tree_miss = 1;
                    return 0;
                }
                if (!error && (fresh || at->policy == KERNEL_FS_CACHE_IMMUTABLE) &&
                    (!(flags & KERNEL_PATH_ACCESS) || (status.mode & 0170000) != 0120000))
                    *leaf = status;
            }
            if ((error = push(at, name))) return error;
            continue;
        }
        KernelStat status;
        ResolveLevel child;
        int by_node = walks_nodes(at) && !at->sub[0];
        // For stat, a fresh probe for a final symlink also answers the
        // caller's question for regular files and directories. Never hand
        // out a cached stat on a writable mount: revalidation may not check access time,
        // and writes do not invalidate dcache size/mtime. A fresh host lookup (cache miss)
        // or an immutable mount's cached entry is authoritative and avoids a second stat.
        int probe = leaf && last && by_node && at->policy <= KERNEL_FS_CACHE_REVALIDATE;
        int fresh = 0;
        error = by_node && !probe ? lookup_entry(at, name, &status, last ? NULL : &child, &fresh)
                                  : ask_stat(at, name, 1, &status);
        uint32_t type = error ? 0 : status.mode & 0170000;
        if (leaf && last && by_node && (probe || fresh || at->policy == KERNEL_FS_CACHE_IMMUTABLE) &&
            (type == KERNEL_S_IFDIR || type == KERNEL_S_IFREG))
            *leaf = status;
        if (by_node && !error && !last && type == 0040000) {
            // Search permission in the directory the walk goes on in.
            if ((error = search_permission(at, name, &status))) {
                release_level(at->mount, &child);
                return error;
            }
            descend(at, &child);
            continue;
        }
        if (!error && type == 0120000) {
            if (flags & KERNEL_PATH_NO_SYMLINKS) return -LINUX_ELOOP;
            // A magic link opens what it names, which only its file system can do. Before the last
            // component only openat2's rules ask: there its target is walked as a link's.
            if (!by_node && (last || at->resolve) && ask_stat(at, name, 0, &status) == KERNEL_FS_STAT_OPENED) {
                if ((error = magic_permitted(at))) return error;
                if (last) {
                    at->magic = 1;
                    if ((error = push(at, name))) return error;
                    continue;
                }
            }
            retract(at); // the target goes on from the directory that holds the link
            if ((error = follow_link(at, name, by_node))) return error;
            continue;
        }
        if (error && !last) {
            // Only a lower layer or a deeper mount can still make sense of the rest.
            if (!fallback_may_hold(at->mount, at->absolute) && !leads_to_mount(at->files, at->absolute)) return error;
            at->lexical = 1;
        } else if (error == -LINUX_ENOENT && last && by_node &&
                   (fresh || at->policy == KERNEL_FS_CACHE_IMMUTABLE) &&
                   (leaf || (flags & (KERNEL_PATH_WHOLE | KERNEL_PATH_ACCESS))) &&
                   !fallback_may_hold(at->mount, at->absolute) && !leads_to_mount(at->files, at->absolute)) {
            // Authoritative negative lookup (fresh miss or immutable mount) on a non-creating
            // stat/open/access: skip the redundant host fs_stat/fs_open call.
            at->tree_miss = 1;
            return 0;
        } else if (!error && !last && type != 0040000) {
            return -LINUX_ENOTDIR;
        } else if (!error && !last && (error = search_permission(at, name, &status))) {
            return error; // search permission in the directory the walk goes on in
        }
        // The last component, missing or not, is the call's to deal with.
        if ((error = push(at, name))) return error;
    }
}

// A walk's state is large (tens of KiB: a stack of levels, several paths), too large for the
// stacks it runs on, and resolving a path is frequent: a few are kept for reuse, in slots any
// thread takes one from with an exchange, instead of a malloc and free per resolution. Each slot
// is a cache line of its own, and each thread starts at a slot of its own, so that the threads of
// a process that resolve paths beside each other (KSYS_LOCK_PATH) do not pass one line around.
enum { RESOLVE_SPARES = 8 };
static struct {
    _Atomic(Resolve *) spare;
} __attribute__((aligned(64))) resolve_spares[RESOLVE_SPARES];

static unsigned resolve_first(void) {
    static _Atomic unsigned threads;
    static _Thread_local unsigned first; // 1 + the slot, 0 until the thread's first walk
    if (!first) first = 1 + atomic_fetch_add_explicit(&threads, 1, memory_order_relaxed) % RESOLVE_SPARES;
    return first - 1;
}

static Resolve *resolve_take(void) {
    unsigned first = resolve_first();
    for (unsigned n = 0; n < RESOLVE_SPARES; ++n) {
        _Atomic(Resolve *) *slot = &resolve_spares[(first + n) % RESOLVE_SPARES].spare;
        if (!atomic_load_explicit(slot, memory_order_relaxed)) continue;
        Resolve *spare = atomic_exchange_explicit(slot, NULL, memory_order_acquire);
        if (spare) return spare;
    }
    return malloc(sizeof(Resolve));
}

static void resolve_give(Resolve *at) {
    unsigned first = resolve_first();
    for (unsigned n = 0; n < RESOLVE_SPARES; ++n) {
        Resolve *empty = NULL;
        if (atomic_compare_exchange_strong_explicit(&resolve_spares[(first + n) % RESOLVE_SPARES].spare, &empty, at,
                                                    memory_order_release, memory_order_relaxed))
            return;
    }
    free(at);
}

// Optional results of a path walk. The link budget is also an input on a retry.
typedef struct {
    char *absolute;
    size_t capacity;
    KernelStat *leaf;
    unsigned *links;
    char *target;
} ResolveResults;

// Where a relative path starts: the working directory, or the directory dirfd is open on.
static int start_relative(KernelFiles *files, Resolve *at, int dirfd) {
    KernelFsContext *context = files->fs;
    if (dirfd == KERNEL_AT_FDCWD) {
        if (!context->cwd.mount) return -LINUX_ENOENT;
        int error = may_use(context->cwd.mount->ops);
        if (error) return error;
        start_at(at, context->cwd.mount, context->cwd.node, 0);
        at->here.has_id = known(&context->cwd.has_id);
        if (at->here.has_id) at->here.id = context->cwd.id;
        set_absolute(at, context->cwd.path);
        return 0;
    }
    const KernelMount *mount;
    KernelFsNode node;
    int error = directory_of(files, dirfd, &mount, &node); // a mount the call may use
    if (error) return error;
    start_at(at, mount, node, 1);
    error = absolute_path(at->mount, node, at->absolute, sizeof(at->absolute));
    at->absolute_length = error ? 0 : strlen(at->absolute);
    return error;
}

// openat2's scope (KERNEL_PATH_SCOPED): the directory the walk starts in becomes its root, which
// holds the node the walk held (owned or borrowed) until leave_scope. Who it is (by stat) is what
// ".." compares, where the walk comes back to it by another node.
static void enter_scope(Resolve *at) {
    KernelCwd *scope = &at->scope;
    scope->mount = at->mount;
    scope->node = at->here.node;
    scope->node_owned = at->here.owned;
    scope->dentry = NULL;
    at->here.owned = 0;
    KernelStat status;
    scope->has_id = at->here.has_id;
    scope->id = at->here.id;
    if (!scope->has_id && at->mount->ops->stat && !at->mount->ops->stat(at->mount->fs, at->here.node, "", 1, &status)) {
        scope->id = kernel_node_id(&status);
        scope->has_id = 1;
    }
    at->root = scope;
}

// Lets go of the scope's node, or gives it to where the walk ended when that borrows it (the
// path named the scope itself).
static void leave_scope(Resolve *at) {
    KernelCwd *scope = &at->scope;
    if (at->root != scope || !scope->node_owned) return;
    scope->node_owned = 0;
    if (at->mount == scope->mount && !at->here.owned && !at->here.dentry &&
        at->here.node.handle == scope->node.handle && at->here.node.aux == scope->node.aux)
        at->here.owned = 1;
    else
        release_node(scope->mount, scope->node);
}

static int resolve_path(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out,
                        ResolveResults results) {
    if (results.leaf) results.leaf->mode = 0;
    if (results.target) results.target[0] = 0;
    out->mount = NULL;
    out->node = (KernelFsNode){0};
    out->node_owned = out->trailing_slash = out->has_id = out->has_status = out->whole = out->magic = 0;
    out->mount_root = 0;
    out->dentry = NULL;
    out->buffer[0] = 0;
    out->rest = out->buffer;
    // Every path is resolved in the instance's mount namespace as it is now (core/fs/mount_space.h),
    // and with what its other processes changed (core/fs/dcache.h).
    KernelTask *task = kernel_current;
    KernelFsContext *context = files->fs;
    if (context->root_unavailable) return -LINUX_ENOENT;
    if (task && task->process) kernel_files_sync(files, task->process->instance);
    KernelDcacheJournal *journal = kernel_dcache_current_journal();
    kernel_dcache_sync(journal);
    if (!*path && !(flags & KERNEL_PATH_EMPTY_OK)) return -LINUX_ENOENT;
    if (strlen(path) >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;
    // Not zeroed: it is large, and every field is set before it is read.
    Resolve *at = resolve_take();
    if (!at) return -LINUX_ENOMEM;
    at->files = context;
    at->journal = journal;
    at->mount = NULL;
    at->here = (ResolveLevel){0};
    at->depth = 0;
    at->whole = 0;
    at->tree_miss = 0;
    at->sub[0] = at->absolute[0] = 0;
    at->absolute_length = 0;
    at->root = &context->root;
    at->scope.node_owned = 0; // leave_scope's: no scope node until enter_scope takes one
    at->resolve = flags & KERNEL_PATH_RESOLVE;
    at->magic = 0;
    int error = 0;
    // An absolute path starts at the root, but IN_ROOT's, which is where dirfd is.
    if (path[0] == '/' && !(flags & KERNEL_PATH_IN_ROOT)) {
        error = enter_root(at);
    } else {
        error = start_relative(files, at, dirfd);
        if (!error && (flags & KERNEL_PATH_SCOPED)) enter_scope(at);
        if (!error && path[0] == '/') error = enter_root(at);
    }
    if (!error) {
        size_t length = strlen(path);
        out->trailing_slash = length && path[length - 1] == '/';
        error = walk_path(at, path, flags, &out->trailing_slash, results.leaf,
                          results.links ? *results.links : 0, results.target);
        if (!error && results.links) *results.links = at->walk.links;
    }
    // All components, including symlinks and dirfd-relative names, now have a guest path.
    const KernelPolicy *policy = task ? kernel_policy_of(task->process) : NULL;
    if (!error && policy) error = policy->walk(task->process, kernel_task_cred(task)->euid, at->absolute);
    if (!error && at->tree_miss) error = -LINUX_ENOENT;
    if (!error && results.absolute) {
        if (at->absolute_length >= results.capacity) error = -LINUX_ENAMETOOLONG;
        else memcpy(results.absolute, at->absolute, at->absolute_length + 1);
    }
    leave_scope(at);
    if (!error) {
        out->mount = at->mount;
        out->node = at->here.node;
        out->node_owned = at->here.owned || at->here.dentry;
        out->dentry = at->here.dentry;
        out->id = at->here.id;
        out->has_id = at->here.has_id;
        // node's stat, whatever of the path is left below it (rest): stat_parent looks at that.
        out->has_status = at->here.has_status;
        out->whole = at->whole;
        out->magic = at->magic;
        out->mount_root = at_mount_root(at);
        out->node_ops = at->mount->ops;
        out->node_fs = at->mount->fs;
        out->context = context;
        out->layout = context->layout;
        out->mountinfo_id = at->mount->mountinfo_id;
        if (out->has_status) out->status = at->here.status;
        at->here.owned = 0; // the result has it
        at->here.dentry = NULL;
        leave_node(at); // the directories the walk came down through
        if (at->whole) {
            // The whole guest path, of which the rest is the end (take_whole).
            strcpy(out->buffer, at->absolute);
            out->rest = out->buffer + strlen(at->absolute) - strlen(at->sub);
        } else {
            strcpy(out->buffer, at->sub);
            out->rest = out->buffer;
        }
    } else if (at->mount) {
        leave_node(at);
    }
    resolve_give(at);
    return error;
}

int kernel_path_resolve(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out) {
    return resolve_path(files, dirfd, path, flags, out, (ResolveResults){0});
}

int kernel_path_resolve_whole(KernelFiles *files, int dirfd, const char *path, unsigned flags, KernelPath *out,
                              KernelStat *leaf, unsigned *links) {
    return resolve_path(files, dirfd, path, flags, out, (ResolveResults){.leaf = leaf, .links = links});
}

int kernel_path_resolve_stat(KernelFiles *files, int dirfd, const char *path, unsigned flags,
                             KernelPath *out, KernelStat *leaf) {
    return resolve_path(files, dirfd, path, flags, out, (ResolveResults){.leaf = leaf});
}

int kernel_path_resolve_absolute(KernelFiles *files, const char *path, unsigned flags, KernelPath *out,
                                  char *absolute, size_t cap) {
    return resolve_path(files, KERNEL_AT_FDCWD, path, flags, out,
                        (ResolveResults){.absolute = absolute, .capacity = cap});
}

int kernel_path_resolve_readlink(KernelFiles *files, int dirfd, const char *path, KernelPath *out,
                                 char target[KERNEL_PATH_MAX]) {
    return resolve_path(files, dirfd, path, 0, out, (ResolveResults){.target = target});
}

void kernel_path_release(KernelPath *path) {
    if (path->node_owned) {
        if (path->dentry) kernel_dcache_put(path->dentry);
        else if (path->node_ops->node_release) path->node_ops->node_release(path->node_fs, path->node);
    }
    path->node_owned = 0;
    path->dentry = NULL;
}

const KernelMount *kernel_path_mount(const KernelPath *path) {
    const KernelFsContext *context = path->context;
    if (!context || context->layout == path->layout) return path->mount;
    // A mount detached and one attached since may share an identity: the attached one is it.
    const KernelMount *found = NULL;
    for (unsigned i = 0; i < context->mount_count; ++i) {
        const KernelMount *mount = &context->mounts[i];
        if (mount->mountinfo_id == path->mountinfo_id && (!found || found->detached)) found = mount;
    }
    return found;
}

void kernel_path_stamp(const KernelPath *path, GuestFdResource *file) {
    if (path->magic) return;
    file->mount_id = path->mountinfo_id;
    file->mount_root = path->mount_root && !*path->rest;
}

void kernel_path_changed(const KernelPath *path) {
    const KernelMount *mount = kernel_path_mount(path);
    if (!mount || !mount->ops->lookup || !mount->ops->cache_policy) return;
    KernelDcacheJournal *journal = kernel_dcache_current_journal();
    if (path->has_id && !*path->rest) kernel_dcache_changed_inode(journal, path->id); // the directory itself
    else if (!path->has_id || strchr(path->rest, '/')) kernel_dcache_flush(journal);
    else kernel_dcache_changed(journal, mount, path->id, path->rest);
}

void kernel_path_changing(KernelPath *path, KernelChange *change) {
    *change = (KernelChange){0};
    const KernelMount *mount = kernel_path_mount(path);
    KernelDcacheJournal *journal = kernel_dcache_current_journal();
    // A walk of one name from a descriptor or the working directory need not know who the directory
    // is, but the announcement and the report do: without it they are about everything.
    KernelStat status;
    if (!path->has_id && mount && mount->ops->lookup && mount->ops->stat && !strchr(path->rest, '/') &&
        !mount->ops->stat(mount->fs, path->node, "", 1, &status)) {
        path->id = kernel_node_id(&status);
        path->has_id = 1;
    }
    if (!mount || kernel_dcache_policy(mount, journal) != KERNEL_FS_CACHE_TRUST) return; // no other is used unasked
    if (path->has_id && !*path->rest) kernel_dcache_changing(journal, KERNEL_CHANGE_FILE, path->id, NULL, change);
    else if (!path->has_id || strchr(path->rest, '/'))
        kernel_dcache_changing(journal, KERNEL_CHANGE_ANY, (KernelNodeId){0}, NULL, change);
    else kernel_dcache_changing(journal, KERNEL_CHANGE_NAME, path->id, path->rest, change);
}

void kernel_path_change_end(const KernelPath *path, KernelChange *change) {
    kernel_path_changed(path);
    kernel_change_end(change);
}

int kernel_files_directory_info(KernelFiles *files, int fd, char *out, size_t cap, KernelStat *status) {
    const KernelMount *mount;
    KernelFsNode node;
    int error = directory_of(files, fd, &mount, &node);
    if (error) return error;
    error = absolute_path(mount, node, out, cap);
    if (!error && status) error = mount->ops->stat(mount->fs, node, "", 1, status);
    release_node(mount, node);
    return error;
}

int kernel_files_directory_path(KernelFiles *files, int fd, char *out, size_t cap) {
    return kernel_files_directory_info(files, fd, out, cap, NULL);
}

static void drop_cwd(KernelFsContext *files) {
    if (files->cwd.dentry) kernel_dcache_put(files->cwd.dentry);
    else if (files->cwd.node_owned) release_node(files->cwd.mount, files->cwd.node);
    if (files->cwd_file) guest_file_release(files->cwd_file);
    files->cwd_file = NULL;
    files->cwd.dentry = NULL;
    files->cwd.node_owned = 0;
}

int kernel_files_set_cwd(KernelFiles *files, const KernelMount *mount, KernelFsNode node, int owned) {
    KernelFsContext *context = files->fs;
    char path[KERNEL_PATH_MAX];
    int error = absolute_path(mount, node, path, sizeof(path));
    if (error) {
        if (owned) release_node(mount, node);
        return error;
    }
    GuestFileDescription *pin = NULL;
    if (mount->type && mount->type->busy) {
        // A directory on a runtime superblock must survive lazy unmount even with no user FD.
        KernelOpened opened;
        error = mount->ops->open(mount->fs, node, "", KOPEN_PATH | KOPEN_DIRECTORY, 0, NULL, &opened);
        if (!error) {
            pin = opened.existing ? opened.existing : guest_file_create(files->table, opened.resource);
            if (!pin) error = -LINUX_ENOMEM;
        }
        if (error) {
            if (owned) release_node(mount, node);
            return error;
        }
    }
    drop_cwd(context);
    context->cwd_file = pin;
    context->cwd = (KernelCwd){.mount = mount, .node = node, .node_owned = owned};
    strcpy(context->cwd.path, path);
    return 0;
}

int kernel_files_cwd_name(const KernelFiles *files, char *out, size_t size) {
    const KernelFsContext *context = files->fs;
    if (!context->cwd.mount || context->root_unavailable) return -LINUX_ENOENT;
    const char *name = context->cwd.path;
    const char *prefix = context->cwd.mount->detached ? "(unreachable)" : "";
    if (context->root.mount && !context->cwd.mount->detached) {
        char root[KERNEL_PATH_MAX];
        int error = may_use(context->root.mount->ops);
        if (!error) error = absolute_path(context->root.mount, context->root.node, root, sizeof(root));
        if (error) return error;
        const char *below = kernel_path_below(name, root);
        if (!below) prefix = "(unreachable)";
        else {
            name = below;
            prefix = "/";
        }
    }
    int length = snprintf(out, size, "%s%s", prefix, name);
    return length < 0 || (size_t)length >= size ? -LINUX_ERANGE : length + 1;
}

int kernel_files_root_name(const KernelFiles *files, char *out, size_t size) {
    const KernelFsContext *context = files->fs;
    if (context->root_unavailable) return -LINUX_ENOENT;
    char root[KERNEL_PATH_MAX] = "/";
    if (context->root.mount) {
        int error = may_use(context->root.mount->ops);
        if (!error) error = absolute_path(context->root.mount, context->root.node, root, sizeof(root));
        if (error) return error;
    }
    int length = snprintf(out, size, "%s", root);
    return length < 0 || (size_t)length >= size ? -LINUX_ERANGE : length + 1;
}

static void drop_root(KernelFsContext *files) {
    if (files->root.node_owned) release_node(files->root.mount, files->root.node);
    if (files->root_file) guest_file_release(files->root_file);
    files->root = (KernelCwd){0};
    files->root_file = NULL;
}

int kernel_files_set_root(KernelFiles *files, const KernelMount *mount, KernelOpened *opened) {
    const GuestFdResource *resource = kernel_opened_resource(opened);
    KernelFsNode node;
    int error = mount->ops->node_of ? mount->ops->node_of(mount->fs, resource, &node) : -LINUX_ENOTDIR;
    if (error) { kernel_opened_release(opened); return error; }
    KernelCwd root = {.mount = mount, .node = node, .node_owned = 1};
    KernelStat status;
    error = mount->ops->stat ? mount->ops->stat(mount->fs, node, "", 1, &status) : -LINUX_ENOTSUP;
    if (error || (status.mode & 0170000) != 0040000) {
        release_node(mount, node);
        kernel_opened_release(opened);
        return error ? error : -LINUX_ENOTDIR;
    }
    root.id = kernel_node_id(&status);
    root.has_id = 1;
    GuestFileDescription *file = opened->existing ? opened->existing : guest_file_create(files->table, opened->resource);
    *opened = (KernelOpened){0};
    if (!file) { release_node(mount, node); return -LINUX_ENOMEM; }
    KernelFsContext *context = files->fs;
    drop_root(context);
    context->root = root;
    context->root_file = file;
    return 0;
}

int kernel_files_set_cwd_path(KernelFiles *files, KernelPath *path) {
    KernelFsContext *context = files->fs;
    if (!path->node_owned && path->mount == context->root.mount && path->node.handle == context->root.node.handle &&
        path->node.aux == context->root.node.aux) {
        KernelFsNode node;
        int error = path->mount->ops->node_of(path->mount->fs, guest_file_resource(context->root_file), &node);
        return error ? error : kernel_files_set_cwd(files, path->mount, node, 1);
    }
    KernelDentry *dentry = path->dentry;
    int owned = path->node_owned && !dentry;
    // The working directory itself (chdir(".")): the path borrows the node the working directory
    // holds, which replacing the working directory would give back.
    if (!path->node_owned && path->mount == context->cwd.mount && path->node.handle == context->cwd.node.handle &&
        path->node.aux == context->cwd.node.aux)
        return 0;
    path->node_owned = 0;
    path->dentry = NULL;
    int error = kernel_files_set_cwd(files, path->mount, path->node, owned);
    if (error) {
        kernel_dcache_put(dentry);
        return error;
    }
    context->cwd.dentry = dentry;
    context->cwd.node_owned = owned || dentry;
    context->cwd.id = path->id;
    context->cwd.has_id = path->has_id ? 1 : 0; // under the tables' lock for writing (chdir)
    return 0;
}

enum { STARTUP_MOUNT_KEY = 0x80000000u };

// A start-up mount's key is its mountinfo id, which every worker of the instance gives it as it
// builds the same start-up table in the same order (kernel_files_mount), not its place in the
// table: a run-time mount goes in before the shorter prefixes, so the places move with the mounts
// a process made, and a worker that took them from another (a fork's or an exec's) has them later.
static uint32_t mount_key(const KernelMount *mount) {
    return mount->runtime_id ? mount->runtime_id : STARTUP_MOUNT_KEY | mount->mountinfo_id;
}

uint32_t kernel_files_mount_key(const KernelFiles *files, const GuestFdResource *file) {
    const KernelMount *mount = kernel_files_file_mount(files, file);
    return mount && !mount->detached ? mount_key(mount) : 0;
}

uint32_t kernel_files_mount_flags(const KernelFiles *files, const GuestFdResource *file) {
    const KernelMount *mount = kernel_files_file_mount(files, file);
    return mount ? mount->flags : 0;
}

int kernel_files_read_only(const KernelFiles *files, const GuestFdResource *file) {
    return file->read_only || (kernel_files_mount_flags(files, file) & KERNEL_MOUNT_READ_ONLY) != 0;
}

// A file another process sent, opened again here through the same mount: the mount it is of.
static int adopted(const KernelMount *mount, int error, GuestFdResource *out) {
    if (!error) out->mount_id = mount->mountinfo_id;
    return error;
}

int kernel_files_adopt(const KernelFiles *files, uint32_t key, int64_t handle, uint64_t kflags, GuestFdResource *out) {
    const KernelFsContext *context = files->fs;
    for (unsigned i = 0; key && context && i < context->mount_count; ++i) {
        const KernelMount *mount = &context->mounts[i];
        if (mount_key(mount) == key && !mount->detached && mount->ops->adopt)
            return adopted(mount, mount->ops->adopt(mount->fs, handle, kflags, out), out);
    }
    return -LINUX_ENOENT;
}

int kernel_files_adopt_description(const KernelFiles *files, uint32_t key, Instance *instance, KernelObjectId id,
                                   uint64_t identity, GuestFdResource *out) {
    const KernelFsContext *context = files->fs;
    for (unsigned i = 0; key && context && i < context->mount_count; ++i) {
        const KernelMount *mount = &context->mounts[i];
        if (mount_key(mount) == key && !mount->detached && mount->ops->adopt_description)
            return adopted(mount, mount->ops->adopt_description(mount->fs, instance, id, identity, out), out);
    }
    return -LINUX_ESTALE;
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

// The open file descriptions of a host process's files whose ops have fork_prepare (`prepare`) or
// after_fork, each once: sorted by address, a repeat is skipped. `also`, when not NULL, is another
// set of the same host process's files (a thread's own table and context, kernel_task_files),
// whose descriptions join `files`': the instance counts a description's holders by host process,
// not by table. NULL without memory. Every fork pays for it twice, so it looks at the descriptors
// in use only.
static GuestFileDescription **descriptions_with(const KernelFiles *files, const KernelFiles *also, int prepare,
                                                size_t *count) {
    const KernelFiles *sets[2] = {files, also != files ? also : NULL};
    size_t cap = 0;
    for (int set = 0; set < 2 && sets[set]; ++set) {
        GuestFdTable *table = sets[set]->table;
        cap += sets[set]->fs->cwd_file != NULL;
        for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) ++cap;
    }
    if (!cap) cap = 1;
    GuestFileDescription **found = malloc(cap * sizeof(*found));
    if (!found) return NULL;
    size_t total = 0;
    for (int set = 0; set < 2 && sets[set]; ++set) {
        GuestFdTable *table = sets[set]->table;
        GuestFileDescription *cwd = sets[set]->fs->cwd_file;
        for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) {
            GuestFileDescription *file = guest_fd_acquire(table, fd);
            if (!file) continue;
            const GuestFdResource *resource = guest_file_resource(file);
            const KernelFileOps *ops = resource ? resource->ops : NULL;
            if (!ops || !(prepare ? ops->fork_prepare != NULL : ops->after_fork != NULL) || total == cap) {
                // The room counted may have gone to descriptors opened since they were counted;
                // those were opened after the fork began, and are not the child's.
                guest_file_release(file);
                continue;
            }
            found[total++] = file;
        }
        if (cwd) {
            const KernelFileOps *ops = guest_file_resource(cwd)->ops;
            if (ops && (prepare ? ops->fork_prepare != NULL : ops->after_fork != NULL)) {
                if (total == cap) {
                    GuestFileDescription **grown = realloc(found, (cap + 1) * sizeof(*found));
                    if (!grown) {
                        for (size_t i = 0; i < total; ++i) guest_file_release(found[i]);
                        free(found);
                        return NULL;
                    }
                    found = grown;
                    ++cap;
                }
                guest_file_retain(cwd); // released with the rest, as a descriptor's
                found[total++] = cwd;
            }
        }
    }
    qsort(found, total, sizeof(*found), by_address);
    size_t unique = 0;
    for (size_t index = 0; index < total; ++index) {
        if (!unique || found[unique - 1] != found[index]) found[unique++] = found[index];
        else guest_file_release(found[index]);
    }
    *count = unique;
    return found;
}

// Rollback must work under memory pressure too: each description of `files` by its first fd.
static void undo_one_by_one(KernelFiles *files, int32_t child) {
    GuestFdTable *table = files->table;
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) {
        GuestFileDescription *file = guest_fd_acquire(table, fd);
        if (!file) continue;
        const GuestFdResource *resource = guest_file_resource(file);
        if (resource && resource->ops && resource->ops->fork_prepare) {
            int first = guest_fd_next(table, 0);
            while (first >= 0 && first < fd && guest_fd_file(table, first) != file)
                first = guest_fd_next(table, first + 1);
            if (first == fd) resource->ops->fork_prepare(resource->metadata, child, 1);
        }
        guest_file_release(file);
    }
    if (files->fs->cwd_file) {
        const GuestFdResource *cwd = guest_file_resource(files->fs->cwd_file);
        if (cwd->ops && cwd->ops->fork_prepare) cwd->ops->fork_prepare(cwd->metadata, child, 1);
    }
}

int kernel_files_fork_prepare(KernelFiles *files, int32_t child, int undo) {
    return kernel_files_fork_prepare_with(files, NULL, child, undo);
}

int kernel_files_fork_prepare_with(KernelFiles *files, KernelFiles *also, int32_t child, int undo) {
    size_t count;
    GuestFileDescription **found = descriptions_with(files, also, 1, &count);
    if (!found) {
        if (!undo) return -LINUX_ENOMEM;
        // A description in both sets is told twice here, which an undo allows.
        undo_one_by_one(files, child);
        if (also && also != files) undo_one_by_one(also, child);
        return 0;
    }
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
    for (size_t i = 0; i < count; ++i) guest_file_release(found[i]);
    free(found);
    return error;
}

void kernel_files_after_fork(KernelFiles *files, int in_child) { kernel_files_after_fork_with(files, NULL, in_child); }

// A description that failed after_fork in a child goes from `files`: its descriptors, or its cwd.
static void forget_in_child(KernelFiles *files, GuestFileDescription *file) {
    if (file == files->fs->cwd_file) {
        drop_cwd(files->fs);
        const KernelMount *mount = root_mount(files->fs);
        if (mount) kernel_files_set_cwd(files, mount, mount->root, 0);
    } else {
        close_file(files->table, file);
    }
}

// A forked child's copy of a context of its parent's (cwd, root, mounts) is the parent's memory, and
// what that holds of the instance's shared state, the mount namespace and the roots of the tmpfs
// binds it attached, the parent holds. The child takes its own holds, so that what it lets go of
// later (kernel_task_files_become_process, an unmount, the context's end) is its own.
static void hold_inherited(KernelFsContext *context) {
    if (!context) return;
    kernel_mount_space_retain(context);
    for (unsigned i = 0; i < context->mount_count; ++i) {
        KernelMount *mount = &context->mounts[i];
        if (mount->runtime_id && mount->type && mount->type->root_reference)
            mount->type->root_reference(mount->fs, mount->root, 1);
    }
}

void kernel_files_after_fork_with(KernelFiles *files, KernelFiles *also, int in_child) {
    assert(files); // the forking task's own; only `also` may be absent
    if (also == files) also = NULL;
    KernelFiles *sets[2] = {files, also};
    if (in_child) {
        for (int set = 0; set < 2 && sets[set]; ++set) {
            guest_fd_table_forked(sets[set]->table); // position locks another thread of the parent held
        }
        kernel_file_locks_forked(); // table.lock & stack waiters from parent threads
        hold_inherited(files->fs);
        if (also && also->fs != files->fs) hold_inherited(also->fs);
    }
    // The child is told of every description the parent prepared (kernel_files_fork_prepare_with),
    // once each: those of the forking thread's own files, which become the process's
    // (kernel_task_files_become_process), and those of the process's, which the child lets go of.
    size_t count;
    GuestFileDescription **found = descriptions_with(files, also, 0, &count);
    if (found) {
        for (size_t index = 0; index < count; ++index) {
            GuestFileDescription *file = found[index];
            const GuestFdResource *resource = guest_file_resource(file);
            if (resource->ops->after_fork(resource->metadata, in_child) < 0 && in_child)
                for (int set = 0; set < 2 && sets[set]; ++set) forget_in_child(sets[set], file);
        }
        for (size_t i = 0; i < count; ++i) guest_file_release(found[i]);
        free(found);
    }
    if (in_child)
        for (int set = 0; set < 2 && sets[set]; ++set) guest_fd_close_on_fork(sets[set]->table);
}

// The absolute guest path of `file` when `mount`'s file system describes it: the mount's prefix,
// which is the path of its root, joined with the path inside. A file system the call may not use is
// not asked (KERNEL_RESTART_EXCLUSIVE), which ends the search: the mounts are asked in order.
static int describe_in(const KernelMount *mount, const GuestFdResource *file, char *out, size_t cap) {
    char inside[KERNEL_PATH_MAX];
    if (!mount->ops->describe_file) return -LINUX_ENOENT;
    int error = may_use(mount->ops);
    if (error) return error;
    if (mount->ops->describe_file(mount->fs, file, inside, sizeof(inside))) return -LINUX_ENOENT;
    error = rebase_bind(mount, inside);
    if (error) return error;
    const char *head = strcmp(mount->prefix, "/") ? mount->prefix : "";
    const char *tail = *head && !strcmp(inside, "/") ? "" : inside;
    int length = snprintf(out, cap, "%s%s", head, tail);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

int kernel_files_describe_file_mount(const KernelFiles *files, const GuestFdResource *file, char *out, size_t cap,
                                     const KernelMount **owner) {
    const KernelMount *mount = kernel_files_file_mount(files, file);
    if (!mount) return -LINUX_ENOENT;
    int error = describe_in(mount, file, out, cap);
    // A file the lower layer opened (KernelMount.fallback) is its file system's.
    if (error == -LINUX_ENOENT && mount->fallback) error = describe_in(mount->fallback, file, out, cap);
    if (!error && owner) *owner = mount;
    return error;
}

int kernel_files_describe_file(const KernelFiles *files, const GuestFdResource *file, char *out, size_t cap) {
    return kernel_files_describe_file_mount(files, file, out, cap, NULL);
}

// ---- A process's own copy: a vfork child's (core/task/vfork.h) ---------------------------------------

// `entry`, a pointer into `from`'s mount table, as the same entry of `to`'s; NULL for one that
// `to` does not have. A pointer elsewhere (a lower layer outside the table) stays as it is.
static const KernelMount *same_entry(const KernelFsContext *from, KernelFsContext *to, const KernelMount *entry) {
    uintptr_t at = (uintptr_t)entry, first = (uintptr_t)from->mounts;
    if (!entry || at < first || at >= (uintptr_t)(from->mounts + KERNEL_MOUNT_MAX)) return entry;
    const KernelMount *own = &from->mounts[(at - first) / sizeof(KernelMount)];
    for (unsigned i = 0; i < to->mount_count; ++i)
        if (!strcmp(to->mounts[i].prefix, own->prefix) && to->mounts[i].fs == own->fs) return &to->mounts[i];
    return NULL;
}

// Lets go of what the working directory holds.

int kernel_files_inherit(const KernelFiles *files, KernelFiles *child, GuestFdTable *table, int share) {
    const KernelFsContext *source = files->fs;
    if (share) {
        ++files->fs->refs;
        *child = (KernelFiles){.table = table, .machine = files->machine, .fs = files->fs,
                               .shm_objects = files->shm_objects, .block = files->block};
        if (table == files->table && files->table_share) {
            child->table_share = files->table_share;
            atomic_fetch_add(&child->table_share->refs, 1);
        }
        return 0;
    }

    int error = kernel_files_init(child, table, files->machine, files->block);
    if (error) return error;
    if (table == files->table && files->table_share) {
        child->table_share = files->table_share;
        atomic_fetch_add(&child->table_share->refs, 1);
    }
    child->shm_objects = files->shm_objects;
    KernelFsContext *copy = child->fs;
    copy->umask = source->umask;
    copy->mount_instance = source->mount_instance;
    copy->mount_space = source->mount_space;
    kernel_mount_space_retain(copy);
    copy->cwd = source->cwd;
    copy->root_unavailable = source->root_unavailable;
    copy->prefix_lengths = source->prefix_lengths;
    copy->next_mountinfo_id = source->next_mountinfo_id;
    // The startup entries have process-local pointers. Attach this context's instance mounts
    // before copying its cwd and root.
    for (unsigned i = 0; i < source->mount_count; ++i)
        if (!source->mounts[i].runtime_id) copy->mounts[copy->mount_count++] = source->mounts[i];
    for (unsigned i = 0; i < copy->mount_count; ++i)
        copy->mounts[i].fallback = same_entry(source, copy, copy->mounts[i].fallback);
    if (kernel_current && kernel_current->process)
        kernel_files_sync(child, kernel_current->process->instance);
    // A detached instance mount the working directory, the root or an open file still holds
    // (GuestFdResource.mount_id) goes with the copy; the startup entries were copied above.
    for (unsigned i = 0; i < source->mount_count; ++i) {
        const KernelMount *old = &source->mounts[i];
        if (!old->detached || !old->runtime_id) continue;
        if (source->cwd.mount != old && source->root.mount != old && !kernel_files_has_mount_fd(files, old->mountinfo_id))
            continue;
        KernelMount *mount = kernel_files_mount(child, old->prefix, old->ops, old->fs, old->root, old->flags);
        if (mount) {
            *mount = *old;
            if (mount->type && mount->type->root_reference) mount->type->root_reference(mount->fs, mount->root, 1);
        }
    }
    copy->cwd.mount = same_entry(source, copy, source->cwd.mount);
    if (!copy->cwd.mount && source->cwd_file && source->cwd.mount->detached) {
        const KernelMount *old = source->cwd.mount;
        KernelMount *mount = kernel_files_mount(child, old->prefix, old->ops, old->fs, old->root, old->flags);
        if (mount) {
            mount->runtime_id = old->runtime_id;
            mount->type = old->type;
            mount->detached = 1;
            copy->cwd.mount = mount;
        }
    }
    if (copy->cwd.mount && source->cwd_file) {
        copy->cwd_file = guest_file_retain(source->cwd_file);
        if (source->cwd.dentry) kernel_dcache_hold(source->cwd.dentry);
    } else if (copy->cwd.mount && source->cwd.dentry) {
        kernel_dcache_hold(source->cwd.dentry);
    } else if (!copy->cwd.mount || source->cwd.node_owned) {
        // A node only its file system can copy, or a mount the copy attaches anew: the same
        // directory found again by its path, from the root (where the copy stays if it is gone).
        const char *rest;
        const KernelMount *root = kernel_files_find_mount(child, "/", &rest);
        copy->cwd = (KernelCwd){.mount = root, .node = root ? root->root : (KernelFsNode){0}};
        strcpy(copy->cwd.path, "/");
        if (root && strcmp(source->cwd.path, "/")) kernel_files_chdir(child, source->cwd.path);
    }
    if (source->root.mount) {
        const KernelMount *mount = same_entry(source, copy, source->root.mount);
        KernelOpened opened = {.existing = guest_file_retain(source->root_file)};
        if (mount) copy->root_unavailable = !!kernel_files_set_root(child, mount, &opened);
        else {
            kernel_opened_release(&opened);
            copy->root_unavailable = 1;
        }
    }
    return 0;
}

void kernel_files_release(KernelFiles *files) {
    KernelFdTableShare *share = files->table_share;
    files->table_share = NULL;
    if (share && atomic_fetch_sub(&share->refs, 1) == 1) {
        guest_fd_table_close_all(&share->table);
        free(share);
    }
    KernelFsContext *context = files->fs;
    files->fs = NULL;
    if (!context || --context->refs) return;
    drop_cwd(context);
    drop_root(context);
    for (unsigned i = 0; i < context->mount_count; ++i) {
        KernelMount *mount = &context->mounts[i];
        if (!mount->runtime_id || !mount->type) continue;
        if (mount->type->root_reference) mount->type->root_reference(mount->fs, mount->root, 0);
        if (mount->type->detach) mount->type->detach(mount->fs);
    }
    kernel_mount_space_release(context);
    free(context);
}

void kernel_files_move(KernelFiles *to, KernelFiles *from, GuestFdTable *own_table) {
    kernel_files_release(to);
    *to = *from;
    // A vfork child may have copied a CLONE_FILES table into its private
    // storage before exec. Its inherited share reference then belongs to the
    // old table, not to the table being moved into this process.
    if (to->table_share && to->table != &to->table_share->table) {
        KernelFdTableShare *old = to->table_share;
        to->table_share = NULL;
        if (atomic_fetch_sub(&old->refs, 1) == 1) {
            guest_fd_table_close_all(&old->table);
            free(old);
        }
    }
    if (!to->table_share) to->table = own_table;
    from->fs = NULL;
    from->table_share = NULL;
}
