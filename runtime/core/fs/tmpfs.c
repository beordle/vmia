// tmpfs (core/kernfs.h): a tree of files, directories and symbolic links in memory. Directory
// nodes are tree nodes; the mount root is node handle 0.

#include "kernfs.h"
#include "../abi_wire.h"
#include "../errno_map.h"
#include "../fd_events.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { TMP_REG, TMP_DIR, TMP_LNK } TmpKind;

// A node is referenced by its parent directory while linked, and by every open file and
// directory node handed out. All fields are guarded by the file system's lock.
struct KernelTmpNode {
    TmpKind kind;
    uint64_t ino;
    uint32_t mode;
    int refcount;
    char *name;
    KernelTmpNode *parent; // NULL for the root and for unlinked nodes
    KernelTmpNode *children;
    KernelTmpNode *next_sibling;
    uint8_t *data; // file contents, or the target of a symbolic link
    size_t size;
    size_t cap;
    KernelTimespec atime, mtime, ctime;
};

typedef struct {
    KernelTmpFs *fs;
    KernelTmpNode *node;
    int64_t offset;
    unsigned open_flags;
} TmpFile;

static KernelTimespec now(void) {
    int64_t ns = kernel_clock_realtime_ns();
    return (KernelTimespec){ns / 1000000000LL, ns % 1000000000LL};
}

static KernelTmpNode *node_new(KernelTmpFs *fs, TmpKind kind, const char *name, uint32_t mode) {
    KernelTmpNode *node = calloc(1, sizeof(*node));
    if (!node) return NULL;
    node->name = strdup(name);
    if (!node->name) {
        free(node);
        return NULL;
    }
    node->kind = kind;
    node->ino = ++fs->next_ino;
    node->mode = mode & 07777u;
    node->refcount = 1;
    node->atime = node->mtime = node->ctime = now();
    return node;
}

static void node_unref(KernelTmpNode *node) {
    if (!node || --node->refcount > 0) return;
    free(node->name);
    free(node->data);
    free(node);
}

int kernel_tmpfs_init(KernelTmpFs *fs) {
    memset(fs, 0, sizeof(*fs));
    kernel_mutex_init(&fs->lock);
    fs->next_ino = 10000;
    fs->root = node_new(fs, TMP_DIR, "", 01777);
    return fs->root ? 0 : -LINUX_ENOMEM;
}

static KernelTmpNode *directory(KernelTmpFs *fs, KernelFsNode node) {
    return node.handle ? (KernelTmpNode *)node.handle : fs->root;
}

// A directory still in the tree; entries cannot be added to one that was removed.
static int attached(const KernelTmpFs *fs, const KernelTmpNode *dir) {
    return dir == fs->root || dir->parent;
}

static KernelTmpNode *find_child(const KernelTmpNode *dir, const char *name, size_t length) {
    for (KernelTmpNode *child = dir->children; child; child = child->next_sibling)
        if (strlen(child->name) == length && !memcmp(child->name, name, length)) return child;
    return NULL;
}

static void link_child(KernelTmpNode *dir, KernelTmpNode *child) {
    child->parent = dir;
    child->next_sibling = dir->children;
    dir->children = child;
    dir->mtime = dir->ctime = now();
}

static void unlink_child(KernelTmpNode *dir, KernelTmpNode *child) {
    for (KernelTmpNode **link = &dir->children; *link; link = &(*link)->next_sibling)
        if (*link == child) {
            *link = child->next_sibling;
            child->next_sibling = NULL;
            child->parent = NULL;
            dir->mtime = dir->ctime = now();
            return;
        }
}

// The directory that holds the last component of `path` (below `start`), and that component.
// `path` is "" for `start` itself, whose leaf is then "".
static int parent_of(KernelTmpNode *start, const char *path, KernelTmpNode **parent, const char **leaf) {
    KernelTmpNode *current = start;
    for (;;) {
        if (current->kind != TMP_DIR) return -LINUX_ENOTDIR;
        const char *slash = strchr(path, '/');
        if (!slash) {
            *parent = current;
            *leaf = path;
            return 0;
        }
        current = find_child(current, path, (size_t)(slash - path));
        if (!current) return -LINUX_ENOENT;
        path = slash + 1;
    }
}

static int lookup(KernelTmpNode *start, const char *path, KernelTmpNode **out) {
    if (!*path) {
        *out = start;
        return 0;
    }
    KernelTmpNode *parent;
    const char *leaf;
    int error = parent_of(start, path, &parent, &leaf);
    if (error) return error;
    *out = find_child(parent, leaf, strlen(leaf));
    return *out ? 0 : -LINUX_ENOENT;
}

static void fill_stat(const KernelTmpNode *node, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = node->ino;
    out->mode = (node->kind == TMP_DIR ? 0040000u : node->kind == TMP_LNK ? 0120000u : 0100000u) | node->mode;
    out->nlink = node->kind == TMP_DIR ? 2 : 1;
    out->uid = guest_effective_uid();
    out->gid = guest_effective_gid();
    out->size = (int64_t)node->size;
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
    out->atime = node->atime;
    out->mtime = node->mtime;
    out->ctime = node->ctime;
}

static void fill_statfs(KernelStatfs *out) {
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_TMPFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = 262144;
    out->f_bfree = 262144;
    out->f_bavail = 262144;
    out->f_files = 65536;
    out->f_ffree = 65536;
    out->f_namelen = 255;
}

static int reserve(KernelTmpNode *node, size_t need) {
    if (need <= node->cap) return 0;
    size_t cap = node->cap ? node->cap : 4096;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) return -LINUX_EFBIG;
        cap *= 2;
    }
    uint8_t *data = realloc(node->data, cap);
    if (!data) return -LINUX_ENOMEM;
    memset(data + node->cap, 0, cap - node->cap);
    node->data = data;
    node->cap = cap;
    return 0;
}

// ---- Open files -------------------------------------------------------------------------------

static int64_t file_pread_locked(TmpFile *file, void *buffer, size_t length, int64_t offset) {
    KernelTmpNode *node = file->node;
    if (node->kind == TMP_DIR) return -LINUX_EISDIR;
    if ((size_t)offset >= node->size || !length) return 0;
    size_t available = node->size - (size_t)offset;
    if (length > available) length = available;
    memcpy(buffer, node->data + offset, length);
    node->atime = now();
    return (int64_t)length;
}

static int64_t file_pwrite_locked(TmpFile *file, const void *buffer, size_t length, int64_t offset) {
    KernelTmpNode *node = file->node;
    if (node->kind == TMP_DIR) return -LINUX_EISDIR;
    if (!length) return 0;
    size_t end = (size_t)offset + length;
    if (end < length) return -LINUX_EFBIG;
    int error = reserve(node, end);
    if (error) return error;
    if ((size_t)offset > node->size) memset(node->data + node->size, 0, (size_t)offset - node->size);
    memcpy(node->data + offset, buffer, length);
    if (end > node->size) node->size = end;
    node->mtime = node->ctime = now();
    return (int64_t)length;
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    TmpFile *file = object;
    if ((file->open_flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->fs->lock);
    int64_t result = file_pread_locked(file, buffer, length, offset);
    kernel_mutex_unlock(&file->fs->lock);
    return result;
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    TmpFile *file = object;
    if ((file->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->fs->lock);
    int64_t result = file_pwrite_locked(file, buffer, length, offset);
    kernel_mutex_unlock(&file->fs->lock);
    return result;
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    TmpFile *file = object;
    int64_t count = file_pread(object, buffer, length, file->offset);
    if (count > 0) file->offset += count;
    return count;
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    TmpFile *file = object;
    if ((file->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    // Appending takes the size and writes under one lock, so concurrent appends do not overlap.
    kernel_mutex_lock(&file->fs->lock);
    int64_t position = (file->open_flags & KOPEN_APPEND) ? (int64_t)file->node->size : file->offset;
    int64_t count = file_pwrite_locked(file, buffer, length, position);
    if (count > 0) file->offset = position + count;
    kernel_mutex_unlock(&file->fs->lock);
    return count;
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    TmpFile *file = object;
    kernel_mutex_lock(&file->fs->lock);
    int64_t base = whence == 0 ? 0 : whence == 1 ? file->offset : (int64_t)file->node->size, next = -1;
    int valid = whence >= 0 && whence <= 2 && !__builtin_add_overflow(base, offset, &next) && next >= 0;
    if (valid) file->offset = next;
    kernel_mutex_unlock(&file->fs->lock);
    return valid ? next : -LINUX_EINVAL;
}

static uint8_t dirent_type(const KernelTmpNode *node) {
    return node->kind == TMP_DIR ? KERNEL_DT_DIR : node->kind == TMP_LNK ? KERNEL_DT_LNK : KERNEL_DT_REG;
}

// Offsets: 0 is ".", 1 is "..", 2 + i is the i-th child.
static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    TmpFile *file = object;
    kernel_mutex_lock(&file->fs->lock);
    KernelTmpNode *dir = file->node;
    if (dir->kind != TMP_DIR) {
        kernel_mutex_unlock(&file->fs->lock);
        return -LINUX_ENOTDIR;
    }
    size_t written = 0;
    int full = 0;
    KernelTmpNode *child = dir->children;
    for (int64_t index = 0; !full; ++index) {
        const char *name;
        uint64_t ino;
        uint8_t type = KERNEL_DT_DIR;
        if (index == 0) name = ".", ino = dir->ino;
        else if (index == 1) name = "..", ino = dir->parent ? dir->parent->ino : dir->ino;
        else if (child) {
            name = child->name, ino = child->ino, type = dirent_type(child);
            child = child->next_sibling;
        } else break;
        if (index < file->offset) continue;
        size_t record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, ino, index + 1, type, name);
        if (record) {
            written += record;
            file->offset = index + 1;
        }
        full = !record;
    }
    kernel_mutex_unlock(&file->fs->lock);
    // A buffer too small for even one entry is EINVAL; the end of the directory is 0.
    return full && !written ? -LINUX_EINVAL : (int64_t)written;
}

static int file_ftruncate(void *object, int64_t length) {
    TmpFile *file = object;
    if (length < 0 || (file->open_flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->fs->lock);
    KernelTmpNode *node = file->node;
    int error = node->kind == TMP_DIR ? -LINUX_EISDIR : reserve(node, (size_t)length);
    if (!error) {
        if ((size_t)length > node->size) memset(node->data + node->size, 0, (size_t)length - node->size);
        node->size = (size_t)length;
        node->mtime = node->ctime = now();
    }
    kernel_mutex_unlock(&file->fs->lock);
    return error;
}

static uint32_t file_poll_mask(void *object) {
    (void)object;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT;
}

static int file_stat(void *object, KernelStat *out) {
    TmpFile *file = object;
    kernel_mutex_lock(&file->fs->lock);
    fill_stat(file->node, out);
    kernel_mutex_unlock(&file->fs->lock);
    return 0;
}

static int file_statfs(void *object, KernelStatfs *out) {
    (void)object;
    fill_statfs(out);
    return 0;
}

static int file_get_flags(void *object) { return (int)((TmpFile *)object)->open_flags; }

static int file_set_flags(void *object, unsigned flags) {
    TmpFile *file = object;
    file->open_flags = (file->open_flags & (KOPEN_ACCMODE | KOPEN_DIRECTORY | KOPEN_PATH)) |
                       (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    return 0;
}

static void file_close(void *object) {
    TmpFile *file = object;
    kernel_mutex_lock(&file->fs->lock);
    node_unref(file->node);
    kernel_mutex_unlock(&file->fs->lock);
    free(file);
}

static const KernelFileOps file_ops = {
    .read = file_read,
    .write = file_write,
    .pread = file_pread,
    .pwrite = file_pwrite,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .ftruncate = file_ftruncate,
    .poll_mask = file_poll_mask,
    .get_flags = file_get_flags,
    .set_flags = file_set_flags,
    .stat = file_stat,
    .statfs = file_statfs,
    .close = file_close,
};

// ---- KernelFsOps ------------------------------------------------------------------------------

static int tmpfs_open_locked(KernelTmpFs *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                             KernelTmpNode **out) {
    KernelTmpNode *node;
    int error = lookup(directory(fs, dir), path, &node);
    if (error == -LINUX_ENOENT && (kflags & KOPEN_CREAT) && !(kflags & KOPEN_DIRECTORY)) {
        KernelTmpNode *parent;
        const char *leaf;
        error = parent_of(directory(fs, dir), path, &parent, &leaf);
        if (error) return error;
        if (!*leaf || !attached(fs, parent)) return -LINUX_ENOENT;
        if (!(node = node_new(fs, TMP_REG, leaf, mode))) return -LINUX_ENOMEM;
        link_child(parent, node);
    } else if (error) {
        return error;
    } else if ((kflags & (KOPEN_CREAT | KOPEN_EXCL)) == (KOPEN_CREAT | KOPEN_EXCL)) {
        return -LINUX_EEXIST;
    }
    // tmpfs does not follow symbolic links yet: only O_PATH opens one.
    if (node->kind == TMP_LNK && !(kflags & KOPEN_PATH)) return -LINUX_ELOOP;
    if ((kflags & KOPEN_DIRECTORY) && node->kind != TMP_DIR) return -LINUX_ENOTDIR;
    int writes = (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH);
    if (node->kind == TMP_DIR && writes) return -LINUX_EISDIR;
    if (node->kind == TMP_REG && (kflags & KOPEN_TRUNC) && writes && node->size) {
        node->size = 0;
        node->mtime = node->ctime = now();
    }
    ++node->refcount;
    *out = node;
    return 0;
}

static int tmpfs_open(void *instance, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      KernelOpened *out) {
    KernelTmpFs *fs = instance;
    TmpFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node = NULL;
    int error = tmpfs_open_locked(fs, dir, path, kflags, mode, &node);
    kernel_mutex_unlock(&fs->lock);
    if (error) {
        free(file);
        return error;
    }
    *file = (TmpFile){
        .fs = fs,
        .node = node,
        .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND | KOPEN_PATH)) |
                      (node->kind == TMP_DIR ? KOPEN_DIRECTORY : 0),
    };
    *out = (KernelOpened){.resource = {.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &file_ops}};
    return 0;
}

static int tmpfs_stat(void *instance, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)nofollow; // symbolic links are not followed inside tmpfs
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node;
    int error = lookup(directory(fs, dir), path, &node);
    if (!error) fill_stat(node, out);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_statfs(void *instance, KernelFsNode dir, const char *path, KernelStatfs *out) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node;
    int error = lookup(directory(fs, dir), path, &node);
    kernel_mutex_unlock(&fs->lock);
    if (!error) fill_statfs(out);
    return error;
}

static int64_t tmpfs_readlink(void *instance, KernelFsNode dir, const char *path, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node;
    int64_t result = lookup(directory(fs, dir), path, &node);
    if (!result && node->kind != TMP_LNK) result = -LINUX_EINVAL;
    if (!result) {
        size_t length = node->size < cap ? node->size : cap;
        memcpy(out, node->data, length);
        result = (int64_t)length;
    }
    kernel_mutex_unlock(&fs->lock);
    return result;
}

// Adds a new node named by the last component of `path`; takes `node` in every case.
static int add_locked(KernelTmpFs *fs, KernelFsNode dir, const char *path, KernelTmpNode *node) {
    KernelTmpNode *parent;
    const char *leaf;
    int error = parent_of(directory(fs, dir), path, &parent, &leaf);
    if (!error && (!*leaf || find_child(parent, leaf, strlen(leaf)))) error = -LINUX_EEXIST;
    if (!error && !attached(fs, parent)) error = -LINUX_ENOENT;
    if (!error) {
        char *name = strdup(leaf);
        if (!name) error = -LINUX_ENOMEM;
        else {
            free(node->name);
            node->name = name;
            link_child(parent, node);
            return 0;
        }
    }
    node_unref(node);
    return error;
}

static int tmpfs_mkdir(void *instance, KernelFsNode dir, const char *path, uint32_t mode) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node = node_new(fs, TMP_DIR, "", mode);
    int error = node ? add_locked(fs, dir, path, node) : -LINUX_ENOMEM;
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_symlink(void *instance, const char *target, KernelFsNode dir, const char *path) {
    KernelTmpFs *fs = instance;
    size_t length = strlen(target);
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node = node_new(fs, TMP_LNK, "", 0777);
    int error = !node ? -LINUX_ENOMEM : reserve(node, length + 1);
    if (!error) {
        memcpy(node->data, target, length + 1);
        node->size = length;
        error = add_locked(fs, dir, path, node);
    } else {
        node_unref(node);
    }
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_unlink(void *instance, KernelFsNode dir, const char *path, int remove_directory) {
    KernelTmpFs *fs = instance;
    if (!*path) return -LINUX_EBUSY;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *parent, *child = NULL;
    const char *leaf;
    int error = parent_of(directory(fs, dir), path, &parent, &leaf);
    if (!error && !(child = find_child(parent, leaf, strlen(leaf)))) error = -LINUX_ENOENT;
    if (!error) {
        if (remove_directory && child->kind != TMP_DIR) error = -LINUX_ENOTDIR;
        else if (!remove_directory && child->kind == TMP_DIR) error = -LINUX_EISDIR;
        else if (child->children) error = -LINUX_ENOTEMPTY;
    }
    if (!error) {
        unlink_child(parent, child);
        node_unref(child);
    }
    kernel_mutex_unlock(&fs->lock);
    return error;
}


static int rename_locked(KernelTmpFs *fs, KernelFsNode from, const char *from_path, KernelFsNode to,
                         const char *to_path, unsigned flags) {
    if (flags & ~(unsigned)KERNEL_RENAME_NOREPLACE) return -LINUX_EINVAL;
    if (!*from_path || !*to_path) return -LINUX_EBUSY;
    KernelTmpNode *source_parent, *target_parent;
    const char *source_leaf, *target_leaf;
    int error = parent_of(directory(fs, from), from_path, &source_parent, &source_leaf);
    if (!error) error = parent_of(directory(fs, to), to_path, &target_parent, &target_leaf);
    if (error) return error;
    KernelTmpNode *source = find_child(source_parent, source_leaf, strlen(source_leaf));
    if (!source) return -LINUX_ENOENT;
    if (!attached(fs, target_parent)) return -LINUX_ENOENT;
    // A directory cannot move below itself.
    for (KernelTmpNode *up = target_parent; up; up = up->parent)
        if (up == source) return -LINUX_EINVAL;
    KernelTmpNode *target = find_child(target_parent, target_leaf, strlen(target_leaf));
    if (target == source) return 0;
    if (target) {
        if (flags & KERNEL_RENAME_NOREPLACE) return -LINUX_EEXIST;
        if (source->kind == TMP_DIR && target->kind != TMP_DIR) return -LINUX_ENOTDIR;
        if (source->kind != TMP_DIR && target->kind == TMP_DIR) return -LINUX_EISDIR;
        if (target->children) return -LINUX_ENOTEMPTY;
    }
    char *name = strdup(target_leaf);
    if (!name) return -LINUX_ENOMEM;
    if (target) {
        unlink_child(target_parent, target);
        node_unref(target);
    }
    unlink_child(source_parent, source);
    free(source->name);
    source->name = name;
    link_child(target_parent, source);
    source->ctime = now();
    return 0;
}

static int tmpfs_rename(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to,
                        const char *to_path, unsigned flags) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    int error = rename_locked(fs, from, from_path, to, to_path, flags);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_chmod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    (void)nofollow;
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node;
    int error = lookup(directory(fs, dir), path, &node);
    if (!error && node->kind == TMP_LNK) error = -LINUX_EOPNOTSUPP;
    if (!error) {
        node->mode = mode & 07777u;
        node->ctime = now();
    }
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_utimens(void *instance, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                         int nofollow) {
    (void)nofollow;
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *node;
    int error = lookup(directory(fs, dir), path, &node);
    if (!error) {
        if (times[0].nsec != KERNEL_UTIME_OMIT) node->atime = times[0];
        if (times[1].nsec != KERNEL_UTIME_OMIT) node->mtime = times[1];
        node->ctime = now();
    }
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *dir = directory(fs, node);
    int error = attached(fs, dir) ? 0 : -LINUX_ENOENT;
    // Fill from the end, one component at a time towards the root.
    size_t position = cap;
    if (!error && cap) out[--position] = 0;
    for (KernelTmpNode *current = dir; !error && current != fs->root; current = current->parent) {
        size_t length = strlen(current->name);
        if (position < length + 1) error = -LINUX_ENAMETOOLONG;
        else {
            position -= length;
            memcpy(out + position, current->name, length);
            out[--position] = '/';
        }
    }
    kernel_mutex_unlock(&fs->lock);
    if (error || !cap) return error ? error : -LINUX_ENAMETOOLONG;
    if (dir == fs->root) {
        if (cap < 2) return -LINUX_ENAMETOOLONG;
        strcpy(out, "/");
    } else {
        memmove(out, out + position, cap - position);
    }
    return 0;
}

static int tmpfs_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    KernelTmpFs *fs = instance;
    if (resource->kind != GUEST_FILE_KERNEL || resource->ops != &file_ops) return -LINUX_ENOTDIR;
    TmpFile *file = resource->metadata;
    if (file->fs != fs || file->node->kind != TMP_DIR) return -LINUX_ENOTDIR;
    kernel_mutex_lock(&fs->lock);
    ++file->node->refcount;
    kernel_mutex_unlock(&fs->lock);
    *out = (KernelFsNode){.handle = (uintptr_t)file->node};
    return 0;
}

static void tmpfs_node_release(void *instance, KernelFsNode node) {
    KernelTmpFs *fs = instance;
    if (!node.handle) return;
    kernel_mutex_lock(&fs->lock);
    node_unref((KernelTmpNode *)node.handle);
    kernel_mutex_unlock(&fs->lock);
}

const KernelFsOps kernel_tmpfs_ops = {
    .open = tmpfs_open,
    .stat = tmpfs_stat,
    .statfs = tmpfs_statfs,
    .readlink = tmpfs_readlink,
    .mkdir = tmpfs_mkdir,
    .unlink = tmpfs_unlink,
    .rename = tmpfs_rename,
    .symlink = tmpfs_symlink,
    .chmod = tmpfs_chmod,
    .utimens = tmpfs_utimens,
    .describe = tmpfs_describe,
    .node_of = tmpfs_node_of,
    .node_release = tmpfs_node_release,
};
