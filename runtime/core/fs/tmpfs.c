// tmpfs (core/kernfs.h): regular files, directories, symbolic links, FIFOs and sockets in
// memory, as Linux's tmpfs keeps them.
//
// A node is an inode: what a file is. An entry is a name in a directory (Linux's dentry), and
// names one node; a node has as many entries as it has hard links, a directory at most one.
// Open files keep the entry they were opened by, so that renames move their path along and an
// unlinked file still has the path it had, " (deleted)", for /proc/self/fd.
//
// References: a node is held by the entries that name it, by the entries in it (as their
// directory, linked or not), by open files and by directory node handles (KernelFsNode). An entry
// is held while linked, by open files, and by the directory it names (its `entry`). A directory
// and its entry hold each other only while the entry is linked: unlinking an entry drops its
// node. All of it is guarded by the file system's lock.

#include "kernfs.h"
#include "../abi_wire.h"
#include "../errno_map.h"
#include "../fd_events.h"
#include "../pipe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MODE_TYPE = 0170000,
    MODE_SOCKET = 0140000,
    MODE_LINK = 0120000,
    MODE_REGULAR = 0100000,
    MODE_DIRECTORY = 0040000,
    MODE_FIFO = 0010000,
    MODE_SETGID = 02000,
    MODE_STICKY = 01000,
    DIRENT_SIZE = 20,     // the size tmpfs gives a directory per entry (BOGO_DIRENT_SIZE)
    TOTAL_BLOCKS = 262144, // what statfs reports: 1 GiB of 4096-byte blocks
    TOTAL_INODES = 65536,
};

typedef struct TmpEntry TmpEntry;

struct KernelTmpNode {
    uint32_t mode; // type and permissions, as st_mode
    uint32_t uid, gid;
    uint64_t ino;
    int refcount;
    uint32_t links; // entries that name it
    KernelTimespec atime, mtime, ctime;
    // A regular file's contents, or a symbolic link's target.
    uint8_t *data;
    size_t size, cap;
    // A directory's entries, in the order of their cookies; the next cookie to give out.
    TmpEntry *first, *last;
    int64_t next_cookie;
    uint32_t subdirectories;
    TmpEntry *entry; // the entry a directory other than the root has, linked or not
    KernelFifo *fifo; // a FIFO's pipe
};

struct TmpEntry {
    char *name;
    KernelTmpNode *node; // what the entry names while it is linked; NULL after
    KernelTmpNode *dir;  // the directory it is in, or was last in
    TmpEntry *next;
    // A directory's getdents positions: 0 is ".", 1 is "..", and an entry is at its cookie, which
    // stays while the entry is in the directory, so that positions do not move under a reader.
    int64_t cookie;
    int refcount;
    int linked;
};

typedef struct {
    KernelTmpFs *fs;
    KernelTmpNode *node;
    TmpEntry *entry; // the name it was opened by; NULL for the root
    int64_t offset;  // a byte offset, or a directory's getdents position
    unsigned open_flags;
} TmpFile;

static uint32_t next_device = 0x40; // st_dev minors of tmpfs instances, after imagefs's

static KernelTimespec now(void) {
    int64_t ns = kernel_clock_realtime_ns();
    return (KernelTimespec){ns / 1000000000LL, ns % 1000000000LL};
}

static int is_type(const KernelTmpNode *node, uint32_t type) { return (node->mode & MODE_TYPE) == type; }
static int is_directory(const KernelTmpNode *node) { return is_type(node, MODE_DIRECTORY); }

static int may(const KernelTmpNode *node, unsigned access) {
    return kernel_fs_permitted(node->mode, node->uid, node->gid, access);
}

// Whether the guest's user owns the node, or is root: who may change its mode.
static int owns(const KernelTmpNode *node) {
    uint32_t self = guest_effective_uid();
    return !self || node->uid == self;
}

// Whether a directory's sticky bit stops the guest's user removing or replacing `node` in it.
static int sticky_denies(const KernelTmpNode *dir, const KernelTmpNode *node) {
    uint32_t self = guest_effective_uid();
    return (dir->mode & MODE_STICKY) && self && node->uid != self && dir->uid != self;
}

// Linux's relatime: a read updates the access time once it is not after the last change, or a
// day old.
static void touch_atime(KernelTmpNode *node) {
    KernelTimespec time = now();
    int stale = node->atime.sec < node->mtime.sec ||
                (node->atime.sec == node->mtime.sec && node->atime.nsec <= node->mtime.nsec) ||
                node->atime.sec < node->ctime.sec ||
                (node->atime.sec == node->ctime.sec && node->atime.nsec <= node->ctime.nsec) ||
                time.sec - node->atime.sec >= 24 * 60 * 60;
    if (stale) node->atime = time;
}

static void changed(KernelTmpNode *node) { node->mtime = node->ctime = now(); }

// A new node, with the caller's reference. Its group is the directory's when that is set-group-ID.
static KernelTmpNode *node_new(KernelTmpFs *fs, uint32_t mode, const KernelTmpNode *dir) {
    KernelTmpNode *node = calloc(1, sizeof(*node));
    if (!node) return NULL;
    node->mode = mode;
    node->uid = guest_effective_uid();
    node->gid = guest_effective_gid();
    if (dir && (dir->mode & MODE_SETGID)) {
        node->gid = dir->gid;
        if ((mode & MODE_TYPE) == MODE_DIRECTORY) node->mode |= MODE_SETGID;
    }
    node->ino = ++fs->next_ino;
    node->refcount = 1;
    node->next_cookie = 2;
    node->atime = node->mtime = node->ctime = now();
    if ((mode & MODE_TYPE) == MODE_FIFO && !(node->fifo = kernel_fifo_new())) {
        free(node);
        return NULL;
    }
    ++fs->inodes;
    return node;
}

static void entry_unref(KernelTmpFs *fs, TmpEntry *entry);

static void node_unref(KernelTmpFs *fs, KernelTmpNode *node) {
    if (!node || --node->refcount > 0) return;
    TmpEntry *own = node->entry;
    fs->bytes -= node->cap;
    --fs->inodes;
    free(node->data);
    kernel_fifo_release(node->fifo);
    free(node);
    if (own) entry_unref(fs, own);
}

static void entry_unref(KernelTmpFs *fs, TmpEntry *entry) {
    if (--entry->refcount > 0) return;
    KernelTmpNode *dir = entry->dir;
    free(entry->name);
    free(entry);
    node_unref(fs, dir);
}

// An entry in `dir` that is not linked yet, with the caller's reference.
static TmpEntry *entry_new(KernelTmpNode *dir, const char *name) {
    TmpEntry *entry = calloc(1, sizeof(*entry));
    if (!entry || !(entry->name = strdup(name))) {
        free(entry);
        return NULL;
    }
    entry->dir = dir;
    ++dir->refcount;
    entry->refcount = 1;
    return entry;
}

// Puts a linked entry at the end of its directory, with the next cookie.
static void entry_append(TmpEntry *entry) {
    KernelTmpNode *dir = entry->dir;
    entry->next = NULL;
    entry->cookie = dir->next_cookie++;
    if (dir->last) dir->last->next = entry;
    else dir->first = entry;
    dir->last = entry;
    if (is_directory(entry->node)) ++dir->subdirectories;
    changed(dir);
}

static void entry_remove(TmpEntry *entry) {
    KernelTmpNode *dir = entry->dir;
    TmpEntry *previous = NULL;
    for (TmpEntry *at = dir->first; at; previous = at, at = at->next) {
        if (at != entry) continue;
        if (previous) previous->next = entry->next;
        else dir->first = entry->next;
        if (dir->last == entry) dir->last = previous;
        break;
    }
    entry->next = NULL;
    if (is_directory(entry->node)) --dir->subdirectories;
    changed(dir);
}

// Links a new name for `node` in `dir`. Returns the entry, which the directory holds, or NULL.
static TmpEntry *link_node(KernelTmpNode *dir, const char *name, KernelTmpNode *node) {
    TmpEntry *entry = entry_new(dir, name);
    if (!entry) return NULL;
    entry->node = node;
    ++node->refcount;
    ++node->links;
    entry->linked = 1;
    if (is_directory(node)) {
        node->entry = entry;
        ++entry->refcount;
    }
    entry_append(entry);
    node->ctime = now();
    return entry;
}

// Removes a linked entry from its directory, which drops the node it named.
static void unlink_entry(KernelTmpFs *fs, TmpEntry *entry) {
    KernelTmpNode *node = entry->node;
    entry_remove(entry);
    entry->linked = 0;
    entry->node = NULL;
    --node->links;
    node->ctime = now();
    entry_unref(fs, entry);
    node_unref(fs, node);
}

// Moves a linked entry to `dir` as `name` (a copy the entry takes).
static void move_entry(KernelTmpFs *fs, TmpEntry *entry, KernelTmpNode *dir, char *name) {
    entry_remove(entry);
    free(entry->name);
    entry->name = name;
    KernelTmpNode *previous = entry->dir;
    entry->dir = dir;
    ++dir->refcount;
    entry_append(entry);
    entry->node->ctime = now();
    node_unref(fs, previous);
}

static TmpEntry *find(const KernelTmpNode *dir, const char *name) {
    for (TmpEntry *entry = dir->first; entry; entry = entry->next)
        if (!strcmp(entry->name, name)) return entry;
    return NULL;
}

// A directory still in the tree: entries can be added to it.
static int attached(const KernelTmpFs *fs, const KernelTmpNode *dir) {
    return dir == fs->root || (dir->entry && dir->entry->linked);
}

static KernelTmpNode *directory(KernelTmpFs *fs, KernelFsNode node) {
    return node.handle ? (KernelTmpNode *)node.handle : fs->root;
}

// The `index`-th component of the mount point, or 0 when it has fewer.
static int mount_component(const KernelTmpFs *fs, size_t index, const char **name, size_t *length) {
    const char *at = fs->mount_point;
    for (;;) {
        at += strspn(at, "/");
        if (!*at) return 0;
        *name = at;
        *length = strcspn(at, "/");
        if (!index--) return 1;
        at += *length;
    }
}

static size_t mount_depth(const KernelTmpFs *fs) {
    size_t depth = 0;
    const char *name;
    size_t length;
    while (mount_component(fs, depth, &name, &length)) ++depth;
    return depth;
}

// ---- Lookup -----------------------------------------------------------------------------------

// Where a path led. `node` is what it names, NULL when its last component is missing; `entry`
// is the entry its last component is, in directory `dir`. A path that does not end in a name ("",
// or a link's target ending in "." or "..") has neither.
typedef struct {
    KernelTmpNode *dir;
    TmpEntry *entry;
    KernelTmpNode *node;
    int trailing_slash; // the last link's target ended in "/": a directory is meant
    KernelWalk walk;    // walk.name is the last component
} TmpLookup;

// Walks `path` below `start`, following symbolic links but the last component's unless `follow`.
// Needs search permission on every directory it goes through. An absolute link target, and ".."
// above the root, go through the mount point (KernelTmpFs.mount_point): back into this file
// system, or out of it, which is ENOENT, as this file system cannot follow a link there.
static int walk(KernelTmpFs *fs, KernelTmpNode *start, const char *path, int follow, TmpLookup *out) {
    *out = (TmpLookup){.node = start};
    int error = kernel_walk_init(&out->walk, path);
    if (error) return error;
    KernelTmpNode *current = start;
    size_t depth = mount_depth(fs);
    long above = -1; // above the root: how many of the mount point's components the walk is in
    for (;;) {
        int step = kernel_walk_next(&out->walk);
        if (step < 0) return step;
        if (above >= 0) {
            const char *name;
            size_t length;
            if (step == KERNEL_WALK_END) return -LINUX_ENOENT;
            if (step == KERNEL_WALK_DOTDOT && above) --above;
            if (step != KERNEL_WALK_NAME) continue;
            if (!mount_component(fs, (size_t)above, &name, &length) || length != out->walk.length ||
                memcmp(name, out->walk.name, length))
                return -LINUX_ENOENT;
            if ((size_t)++above == depth) {
                above = -1;
                current = out->node = fs->root;
            }
            continue;
        }
        if (step == KERNEL_WALK_END) {
            out->trailing_slash = out->walk.trailing_slash;
            if (out->node && out->trailing_slash && !is_directory(out->node)) return -LINUX_ENOTDIR;
            return 0;
        }
        if (!is_directory(current)) return -LINUX_ENOTDIR;
        if ((error = may(current, KERNEL_ACCESS_EXECUTE))) return error;
        out->dir = NULL;
        out->entry = NULL;
        if (step == KERNEL_WALK_DOT) {
            out->node = current;
            continue;
        }
        if (step == KERNEL_WALK_DOTDOT) {
            if (current == fs->root) {
                if (depth) above = (long)depth - 1;
                continue;
            }
            if (!attached(fs, current)) return -LINUX_ENOENT;
            current = out->node = current->entry->dir;
            continue;
        }
        TmpEntry *entry = find(current, out->walk.name);
        if (!entry) {
            if (!out->walk.last) return -LINUX_ENOENT;
            out->dir = current;
            out->node = NULL;
            continue;
        }
        KernelTmpNode *node = entry->node;
        if (is_type(node, MODE_LINK) && (follow || !out->walk.last)) {
            int absolute = kernel_walk_follow(&out->walk, (const char *)node->data, node->size);
            if (absolute < 0) return absolute;
            if (absolute) {
                if (depth) above = 0;
                else current = fs->root;
            }
            out->node = current;
            continue;
        }
        out->dir = current;
        out->entry = entry;
        out->node = current = node;
    }
}

// A path that must name something.
static int lookup(KernelTmpFs *fs, KernelFsNode dir, const char *path, int follow, TmpLookup *out) {
    int error = walk(fs, directory(fs, dir), path, follow, out);
    return error ? error : out->node ? 0 : -LINUX_ENOENT;
}

// A path whose last component is to be made: where it goes, checked as Linux checks before it
// adds a name to a directory.
static int lookup_new(KernelTmpFs *fs, KernelFsNode dir, const char *path, TmpLookup *out) {
    int error = walk(fs, directory(fs, dir), path, 0, out);
    if (error) return error;
    if (out->node || !out->dir) return -LINUX_EEXIST;
    if (!attached(fs, out->dir)) return -LINUX_ENOENT;
    return may(out->dir, KERNEL_ACCESS_WRITE | KERNEL_ACCESS_EXECUTE);
}

// ---- Describing -------------------------------------------------------------------------------

// The path of `entry` inside the file system ("/" for NULL, the root), with `suffix` after it.
static int entry_path(const KernelTmpFs *fs, const TmpEntry *entry, const char *suffix, char *out, size_t cap) {
    char buffer[KERNEL_PATH_MAX];
    size_t position = sizeof(buffer);
    buffer[--position] = 0;
    for (const TmpEntry *at = entry; at; at = at->dir == fs->root ? NULL : at->dir->entry) {
        size_t length = strlen(at->name);
        if (position < length + 1) return -LINUX_ENAMETOOLONG;
        position -= length;
        memcpy(buffer + position, at->name, length);
        buffer[--position] = '/';
    }
    if (!entry) buffer[--position] = '/';
    int length = snprintf(out, cap, "%s%s", buffer + position, suffix);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// ---- Attributes -------------------------------------------------------------------------------

static void fill_stat(const KernelTmpFs *fs, const KernelTmpNode *node, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->dev = out->dev_minor = fs->device;
    out->ino = node->ino;
    out->mode = node->mode;
    out->uid = node->uid;
    out->gid = node->gid;
    if (is_directory(node)) {
        // "." and the entry in the parent, and each subdirectory's ".."; none once removed.
        out->nlink = attached(fs, node) ? 2 + node->subdirectories : 0;
        int64_t entries = 2;
        for (const TmpEntry *entry = node->first; entry; entry = entry->next) ++entries;
        out->size = entries * DIRENT_SIZE;
    } else {
        out->nlink = node->links;
        out->size = (int64_t)node->size;
    }
    out->blksize = 4096;
    if (is_type(node, MODE_REGULAR)) out->blocks = ((out->size + 4095) / 4096) * 8;
    out->atime = node->atime;
    out->mtime = node->mtime;
    out->ctime = node->ctime;
}

static void fill_statfs(const KernelTmpFs *fs, KernelStatfs *out) {
    memset(out, 0, sizeof(*out));
    uint64_t used = (fs->bytes + 4095) / 4096;
    out->f_type = LINUX_TMPFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = TOTAL_BLOCKS;
    out->f_bfree = out->f_bavail = used < TOTAL_BLOCKS ? TOTAL_BLOCKS - used : 0;
    out->f_files = TOTAL_INODES;
    out->f_ffree = fs->inodes < TOTAL_INODES ? TOTAL_INODES - fs->inodes : 0;
    out->f_fsid[0] = (int32_t)fs->device;
    out->f_namelen = KERNEL_NAME_MAX;
}

// Sets a node's size, keeping its contents up to it and zeroing what it grows by.
static int resize(KernelTmpFs *fs, KernelTmpNode *node, size_t size) {
    if (size > node->cap) {
        size_t cap = node->cap ? node->cap : 4096;
        while (cap < size) {
            if (cap > SIZE_MAX / 2) return -LINUX_EFBIG;
            cap *= 2;
        }
        uint8_t *data = realloc(node->data, cap);
        if (!data) return -LINUX_ENOSPC;
        fs->bytes += cap - node->cap;
        node->data = data;
        node->cap = cap;
    }
    if (size > node->size) memset(node->data + node->size, 0, size - node->size);
    node->size = size;
    return 0;
}

static int set_mode(KernelTmpNode *node, uint32_t mode) {
    if (!owns(node)) return -LINUX_EPERM;
    node->mode = (node->mode & MODE_TYPE) | (mode & 07777);
    node->ctime = now();
    return 0;
}

static void set_times(KernelTmpNode *node, const KernelTimespec times[2]) {
    if (times[0].nsec != KERNEL_UTIME_OMIT) node->atime = times[0];
    if (times[1].nsec != KERNEL_UTIME_OMIT) node->mtime = times[1];
    node->ctime = now();
}

// ---- Open files -------------------------------------------------------------------------------

static const KernelFileOps file_ops;

static int is_path_only(const TmpFile *file) { return (file->open_flags & KOPEN_PATH) != 0; }

static int64_t file_pread_locked(TmpFile *file, void *buffer, size_t length, int64_t offset) {
    KernelTmpNode *node = file->node;
    if (is_directory(node)) return -LINUX_EISDIR;
    if (!is_type(node, MODE_REGULAR)) return -LINUX_EINVAL;
    if (!length) return 0;
    touch_atime(node);
    if ((uint64_t)offset >= node->size) return 0;
    size_t available = node->size - (size_t)offset;
    if (length > available) length = available;
    memcpy(buffer, node->data + offset, length);
    return (int64_t)length;
}

static int64_t file_pwrite_locked(TmpFile *file, const void *buffer, size_t length, int64_t offset) {
    KernelTmpNode *node = file->node;
    if (is_directory(node)) return -LINUX_EISDIR;
    if (!is_type(node, MODE_REGULAR)) return -LINUX_EINVAL;
    if (!length) return 0;
    if ((uint64_t)offset > (uint64_t)INT64_MAX - length) return -LINUX_EFBIG;
    size_t end = (size_t)offset + length;
    if (end > node->size) {
        int error = resize(file->fs, node, end);
        if (error) return error;
    }
    memcpy(node->data + offset, buffer, length);
    changed(node);
    return (int64_t)length;
}

static int readable(const TmpFile *file) {
    return !is_path_only(file) && (file->open_flags & KOPEN_ACCMODE) != KOPEN_WRONLY;
}

static int writable(const TmpFile *file) {
    return !is_path_only(file) && (file->open_flags & KOPEN_ACCMODE) != KOPEN_RDONLY;
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    TmpFile *file = object;
    if (!readable(file)) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->fs->lock);
    int64_t result = file_pread_locked(file, buffer, length, offset);
    kernel_mutex_unlock(&file->fs->lock);
    return result;
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    TmpFile *file = object;
    if (!writable(file)) return -LINUX_EBADF;
    if (offset < 0) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->fs->lock);
    int64_t result = file_pwrite_locked(file, buffer, length, offset);
    kernel_mutex_unlock(&file->fs->lock);
    return result;
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    TmpFile *file = object;
    if (!readable(file)) return -LINUX_EBADF;
    kernel_mutex_lock(&file->fs->lock);
    int64_t count = file_pread_locked(file, buffer, length, file->offset);
    if (count > 0) file->offset += count;
    kernel_mutex_unlock(&file->fs->lock);
    return count;
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    TmpFile *file = object;
    if (!writable(file)) return -LINUX_EBADF;
    // Appending takes the size and writes under one lock, so concurrent appends do not overlap.
    kernel_mutex_lock(&file->fs->lock);
    int64_t position = (file->open_flags & KOPEN_APPEND) ? (int64_t)file->node->size : file->offset;
    int64_t count = file_pwrite_locked(file, buffer, length, position);
    if (count > 0) file->offset = position + count;
    kernel_mutex_unlock(&file->fs->lock);
    return count;
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    enum { SET, CURRENT, END, DATA, HOLE };
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    kernel_mutex_lock(&file->fs->lock);
    KernelTmpNode *node = file->node;
    int64_t size = (int64_t)node->size, next = -1;
    int64_t result = -LINUX_EINVAL;
    if (is_directory(node) && whence != SET && whence != CURRENT) {
        result = -LINUX_EINVAL;
    } else if (whence == DATA || whence == HOLE) {
        // Every byte of a file is data, and a hole is at its end.
        if (offset < 0) result = -LINUX_EINVAL;
        else if (offset >= size) result = -LINUX_ENXIO;
        else result = next = whence == DATA ? offset : size;
    } else if (whence >= SET && whence <= END) {
        int64_t base = whence == SET ? 0 : whence == CURRENT ? file->offset : size;
        if (!__builtin_add_overflow(base, offset, &next) && next >= 0) result = next;
    }
    if (result >= 0) file->offset = result;
    kernel_mutex_unlock(&file->fs->lock);
    return result;
}

static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    KernelTmpFs *fs = file->fs;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *dir = file->node;
    if (!is_directory(dir)) {
        kernel_mutex_unlock(&fs->lock);
        return -LINUX_ENOTDIR;
    }
    if (!attached(fs, dir)) {
        // A removed directory lists nothing, as Linux's IS_DEADDIR.
        kernel_mutex_unlock(&fs->lock);
        return -LINUX_ENOENT;
    }
    size_t written = 0, record = 1;
    if (file->offset == 0) {
        record = kernel_dirent64(buffer, capacity, dir->ino, 1, KERNEL_DT_DIR, ".");
        if (record) written += record, file->offset = 1;
    }
    if (record && file->offset == 1) {
        const KernelTmpNode *parent = dir == fs->root ? dir : dir->entry->dir;
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, parent->ino, 2, KERNEL_DT_DIR, "..");
        if (record) written += record, file->offset = 2;
    }
    for (TmpEntry *entry = dir->first; record && entry; entry = entry->next) {
        if (entry->cookie < file->offset) continue;
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, entry->node->ino, entry->cookie + 1,
                                 kernel_dirent_type(entry->node->mode), entry->name);
        if (record) written += record, file->offset = entry->cookie + 1;
    }
    touch_atime(dir);
    kernel_mutex_unlock(&fs->lock);
    // A buffer too small for even one entry is EINVAL; the end of the directory is 0.
    return !record && !written ? -LINUX_EINVAL : (int64_t)written;
}

static int file_ftruncate(void *object, int64_t length) {
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    if (length < 0 || !writable(file)) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->fs->lock);
    KernelTmpNode *node = file->node;
    int error = is_directory(node) ? -LINUX_EISDIR
                : !is_type(node, MODE_REGULAR) ? -LINUX_EINVAL
                                                : resize(file->fs, node, (size_t)length);
    if (!error) changed(node);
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
    fill_stat(file->fs, file->node, out);
    kernel_mutex_unlock(&file->fs->lock);
    return 0;
}

static int file_statfs(void *object, KernelStatfs *out) {
    TmpFile *file = object;
    kernel_mutex_lock(&file->fs->lock);
    fill_statfs(file->fs, out);
    kernel_mutex_unlock(&file->fs->lock);
    return 0;
}

static int file_fsync(void *object, int data_only) {
    (void)object, (void)data_only;
    return 0;
}

static int file_chmod(void *object, uint32_t mode) {
    TmpFile *file = object;
    if (is_path_only(file)) return -LINUX_EBADF;
    kernel_mutex_lock(&file->fs->lock);
    int error = set_mode(file->node, mode);
    kernel_mutex_unlock(&file->fs->lock);
    return error;
}

static int file_utimens(void *object, const KernelTimespec times[2]) {
    TmpFile *file = object;
    kernel_mutex_lock(&file->fs->lock);
    set_times(file->node, times);
    kernel_mutex_unlock(&file->fs->lock);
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
    KernelTmpFs *fs = file->fs;
    kernel_mutex_lock(&fs->lock);
    if (file->entry) entry_unref(fs, file->entry);
    node_unref(fs, file->node);
    kernel_mutex_unlock(&fs->lock);
    free(file);
}

static const KernelFileOps file_ops = {
    .scope = KSCOPE_PROCESS,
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
    .fsync = file_fsync,
    .chmod = file_chmod,
    .utimens = file_utimens,
    .close = file_close,
};

// An open file of `node` by `entry`, taking a reference to each.
static int file_new(KernelTmpFs *fs, KernelTmpNode *node, TmpEntry *entry, uint64_t kflags, KernelOpened *out) {
    TmpFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (TmpFile){
        .fs = fs,
        .node = node,
        .entry = entry,
        .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND | KOPEN_PATH)) |
                      (is_directory(node) ? KOPEN_DIRECTORY : 0),
    };
    ++node->refcount;
    if (entry) ++entry->refcount;
    *out = (KernelOpened){.resource = {.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &file_ops}};
    return 0;
}

static TmpFile *own_file(const KernelTmpFs *fs, const GuestFdResource *resource) {
    if (resource->kind != GUEST_FILE_KERNEL || resource->ops != &file_ops) return NULL;
    TmpFile *file = resource->metadata;
    return file->fs == fs ? file : NULL;
}

// ---- KernelFsOps ------------------------------------------------------------------------------

// Opens what `path` names, or creates it, as open(2). A FIFO is left for the caller to open
// outside the lock (*fifo set, with a reference to its node).
static int open_locked(KernelTmpFs *fs, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                       KernelOpened *out, KernelTmpNode **fifo) {
    int create = (kflags & KOPEN_CREAT) != 0, exclusive = create && (kflags & KOPEN_EXCL);
    TmpLookup found;
    int error = walk(fs, directory(fs, dir), path, !(kflags & KOPEN_NOFOLLOW) && !exclusive, &found);
    if (error) return error;
    KernelTmpNode *node = found.node;
    TmpEntry *entry = found.entry;
    if (!node) {
        if (!create) return -LINUX_ENOENT;
        if (found.trailing_slash) return -LINUX_EISDIR;
        if (kflags & KOPEN_DIRECTORY) return -LINUX_EINVAL;
        if (!attached(fs, found.dir)) return -LINUX_ENOENT;
        if ((error = may(found.dir, KERNEL_ACCESS_WRITE | KERNEL_ACCESS_EXECUTE))) return error;
        if (!(node = node_new(fs, MODE_REGULAR | (mode & 07777), found.dir))) return -LINUX_ENOMEM;
        entry = link_node(found.dir, found.walk.name, node);
        node_unref(fs, node);
        if (!entry) return -LINUX_ENOMEM;
        // A file this open made can be written whatever its mode, as Linux.
        return file_new(fs, node, entry, kflags, out);
    }
    if (exclusive) return -LINUX_EEXIST;
    if (is_type(node, MODE_LINK) && !(kflags & KOPEN_PATH)) return -LINUX_ELOOP;
    if ((kflags & KOPEN_DIRECTORY) && !is_directory(node)) return -LINUX_ENOTDIR;
    if (!entry) entry = node->entry;
    if (!(kflags & KOPEN_PATH)) {
        unsigned access = kflags & KOPEN_ACCMODE;
        int truncates = (kflags & KOPEN_TRUNC) && is_type(node, MODE_REGULAR);
        if (is_directory(node) && (access != KOPEN_RDONLY || create)) return -LINUX_EISDIR;
        if (is_type(node, MODE_SOCKET)) return -LINUX_ENXIO;
        unsigned wanted = (access != KOPEN_WRONLY ? KERNEL_ACCESS_READ : 0) |
                          (access != KOPEN_RDONLY || truncates ? KERNEL_ACCESS_WRITE : 0);
        if ((error = may(node, wanted))) return error;
        if (is_type(node, MODE_FIFO)) {
            ++node->refcount;
            *fifo = node;
            return 0;
        }
        if (truncates) {
            resize(fs, node, 0);
            changed(node);
        }
    }
    return file_new(fs, node, entry, kflags, out);
}

static int tmpfs_open(void *instance, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                      KernelOpened *out) {
    KernelTmpFs *fs = instance;
    KernelTmpNode *fifo = NULL;
    *out = (KernelOpened){0};
    kernel_mutex_lock(&fs->lock);
    int error = open_locked(fs, dir, path, kflags, mode, out, &fifo);
    kernel_mutex_unlock(&fs->lock);
    if (fifo) {
        // Opening a FIFO waits for its other end, so without the lock.
        error = kernel_fifo_open(fifo->fifo, (unsigned)kflags, fs->block, &out->resource);
        kernel_mutex_lock(&fs->lock);
        node_unref(fs, fifo);
        kernel_mutex_unlock(&fs->lock);
    }
    return error;
}

static int tmpfs_tmpfile(void *instance, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                         KernelOpened *out) {
    KernelTmpFs *fs = instance;
    if ((kflags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EINVAL;
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int error = lookup(fs, dir, path, 1, &found);
    KernelTmpNode *parent = found.node;
    if (!error && !is_directory(parent)) error = -LINUX_ENOTDIR;
    if (!error && !attached(fs, parent)) error = -LINUX_ENOENT;
    if (!error) error = may(parent, KERNEL_ACCESS_WRITE | KERNEL_ACCESS_EXECUTE);
    KernelTmpNode *node = error ? NULL : node_new(fs, MODE_REGULAR | (mode & 07777), parent);
    if (!error && !node) error = -LINUX_ENOMEM;
    if (!error) {
        // Never linked: its name is what /proc/self/fd shows, as Linux's "#inode".
        char name[32];
        snprintf(name, sizeof(name), "#%llu", (unsigned long long)node->ino);
        TmpEntry *entry = entry_new(parent, name);
        error = entry ? file_new(fs, node, entry, kflags & ~(uint64_t)KOPEN_DIRECTORY, out) : -LINUX_ENOMEM;
        if (entry) entry_unref(fs, entry);
    }
    node_unref(fs, node);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_stat(void *instance, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    if (!error) fill_stat(fs, found.node, out);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_statfs(void *instance, KernelFsNode dir, const char *path, KernelStatfs *out) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int error = lookup(fs, dir, path, 1, &found);
    if (!error) fill_statfs(fs, out);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int64_t tmpfs_readlink(void *instance, KernelFsNode dir, const char *path, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int64_t result = lookup(fs, dir, path, 0, &found);
    if (!result && !is_type(found.node, MODE_LINK)) result = -LINUX_EINVAL;
    if (!result) {
        KernelTmpNode *node = found.node;
        size_t length = node->size < cap ? node->size : cap;
        memcpy(out, node->data, length);
        touch_atime(node);
        result = (int64_t)length;
    }
    kernel_mutex_unlock(&fs->lock);
    return result;
}

// Makes a node of `mode` (type and permissions) named by the last component of `path`, a
// symbolic link to `target` when it is one.
static int make(KernelTmpFs *fs, KernelFsNode dir, const char *path, uint32_t mode, const char *target) {
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int error = lookup_new(fs, dir, path, &found);
    KernelTmpNode *node = error ? NULL : node_new(fs, mode, found.dir);
    if (!error && !node) error = -LINUX_ENOMEM;
    if (!error && target) {
        size_t length = strlen(target);
        error = resize(fs, node, length);
        if (!error) memcpy(node->data, target, length);
    }
    if (!error && !link_node(found.dir, found.walk.name, node)) error = -LINUX_ENOMEM;
    node_unref(fs, node);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_mkdir(void *instance, KernelFsNode dir, const char *path, uint32_t mode) {
    return make(instance, dir, path, MODE_DIRECTORY | (mode & 01777), NULL);
}

static int tmpfs_mknod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device) {
    (void)device;
    uint32_t type = mode & MODE_TYPE;
    if (type != MODE_FIFO && type != MODE_SOCKET && type != MODE_REGULAR) return -LINUX_EPERM;
    return make(instance, dir, path, type | (mode & 07777), NULL);
}

static int tmpfs_symlink(void *instance, const char *target, KernelFsNode dir, const char *path) {
    return make(instance, dir, path, MODE_LINK | 0777, target);
}

static int tmpfs_unlink(void *instance, KernelFsNode dir, const char *path, int remove_directory) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int error = lookup(fs, dir, path, 0, &found);
    KernelTmpNode *node = found.node;
    if (!error && !found.entry) error = remove_directory ? -LINUX_EBUSY : -LINUX_EISDIR;
    if (!error) {
        if (remove_directory && !is_directory(node)) error = -LINUX_ENOTDIR;
        else if (!remove_directory && is_directory(node)) error = -LINUX_EISDIR;
        else if (node->first) error = -LINUX_ENOTEMPTY;
        else if (!(error = may(found.dir, KERNEL_ACCESS_WRITE | KERNEL_ACCESS_EXECUTE)) &&
                 sticky_denies(found.dir, node))
            error = -LINUX_EPERM;
    }
    if (!error) unlink_entry(fs, found.entry);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

// Whether `node` is `dir` or a directory above it.
static int contains(const KernelTmpFs *fs, const KernelTmpNode *node, const KernelTmpNode *dir) {
    for (const KernelTmpNode *up = dir; up; up = up == fs->root ? NULL : up->entry->dir)
        if (up == node) return 1;
    return 0;
}

// What moving `node` out of directory `from` into directory `to` needs.
static int may_move(const KernelTmpFs *fs, const KernelTmpNode *from, const KernelTmpNode *node,
                    const KernelTmpNode *to) {
    int error = may(from, KERNEL_ACCESS_WRITE | KERNEL_ACCESS_EXECUTE);
    if (error) return error;
    if (sticky_denies(from, node)) return -LINUX_EPERM;
    if (!is_directory(node) || from == to) return 0;
    // A directory that moves changes its "..": it must not go below itself, and needs writing.
    if (contains(fs, node, to)) return -LINUX_EINVAL;
    return may(node, KERNEL_ACCESS_WRITE);
}

static int rename_locked(KernelTmpFs *fs, KernelFsNode from, const char *from_path, KernelFsNode to,
                         const char *to_path, unsigned flags, TmpLookup *source, TmpLookup *target) {
    if (flags & ~(unsigned)(KERNEL_RENAME_NOREPLACE | KERNEL_RENAME_EXCHANGE)) return -LINUX_EINVAL;
    int error = lookup(fs, from, from_path, 0, source);
    if (error) return error;
    if ((error = walk(fs, directory(fs, to), to_path, 0, target))) return error;
    if (!source->entry || !target->dir) return -LINUX_EBUSY;
    if (!attached(fs, target->dir)) return -LINUX_ENOENT;
    KernelTmpNode *moved = source->node, *replaced = target->node;
    if ((flags & KERNEL_RENAME_EXCHANGE) && !replaced) return -LINUX_ENOENT;
    if (replaced && (flags & KERNEL_RENAME_NOREPLACE)) return -LINUX_EEXIST;
    // Two names of one file: nothing to do, as POSIX says.
    if (replaced == moved) return 0;
    if ((error = may_move(fs, source->dir, moved, target->dir))) return error;
    if ((error = may(target->dir, KERNEL_ACCESS_WRITE | KERNEL_ACCESS_EXECUTE))) return error;
    if (replaced && sticky_denies(target->dir, replaced)) return -LINUX_EPERM;
    if (flags & KERNEL_RENAME_EXCHANGE) {
        // The other file moves the other way.
        if ((error = may_move(fs, target->dir, replaced, source->dir))) return error;
        char *source_name = strdup(target->walk.name), *target_name = strdup(source->walk.name);
        if (!source_name || !target_name) {
            free(source_name);
            free(target_name);
            return -LINUX_ENOMEM;
        }
        KernelTmpNode *source_dir = source->dir;
        move_entry(fs, source->entry, target->dir, source_name);
        move_entry(fs, target->entry, source_dir, target_name);
        return 0;
    }
    if (replaced) {
        if (is_directory(moved) && !is_directory(replaced)) return -LINUX_ENOTDIR;
        if (!is_directory(moved) && is_directory(replaced)) return -LINUX_EISDIR;
        if (replaced->first) return -LINUX_ENOTEMPTY;
    }
    char *name = strdup(target->walk.name);
    if (!name) return -LINUX_ENOMEM;
    if (replaced) unlink_entry(fs, target->entry);
    move_entry(fs, source->entry, target->dir, name);
    return 0;
}

static int tmpfs_rename(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to,
                        const char *to_path, unsigned flags) {
    KernelTmpFs *fs = instance;
    TmpLookup *found = malloc(2 * sizeof(*found));
    if (!found) return -LINUX_ENOMEM;
    kernel_mutex_lock(&fs->lock);
    int error = rename_locked(fs, from, from_path, to, to_path, flags, &found[0], &found[1]);
    kernel_mutex_unlock(&fs->lock);
    free(found);
    return error;
}

static int tmpfs_link(void *instance, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                      int follow) {
    KernelTmpFs *fs = instance;
    TmpLookup *found = malloc(2 * sizeof(*found));
    if (!found) return -LINUX_ENOMEM;
    kernel_mutex_lock(&fs->lock);
    int error = lookup(fs, from, from_path, follow, &found[0]);
    KernelTmpNode *node = found[0].node;
    if (!error && is_directory(node)) error = -LINUX_EPERM;
    if (!error) error = lookup_new(fs, to, to_path, &found[1]);
    if (!error && !node->links) error = -LINUX_ENOENT;
    if (!error && !link_node(found[1].dir, found[1].walk.name, node)) error = -LINUX_ENOMEM;
    kernel_mutex_unlock(&fs->lock);
    free(found);
    return error;
}

static int tmpfs_chmod(void *instance, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    // Linux has no mode for a symbolic link to change.
    if (!error && is_type(found.node, MODE_LINK)) error = -LINUX_EOPNOTSUPP;
    if (!error) error = set_mode(found.node, mode);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_utimens(void *instance, KernelFsNode dir, const char *path, const KernelTimespec times[2],
                         int nofollow) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    TmpLookup found;
    int error = lookup(fs, dir, path, !nofollow, &found);
    if (!error) set_times(found.node, times);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    kernel_mutex_lock(&fs->lock);
    KernelTmpNode *dir = directory(fs, node);
    int error = attached(fs, dir) ? entry_path(fs, dir->entry, "", out, cap) : -LINUX_ENOENT;
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    KernelTmpFs *fs = instance;
    TmpFile *file = own_file(fs, resource);
    if (!file) return -LINUX_ENOENT;
    kernel_mutex_lock(&fs->lock);
    const TmpEntry *entry = file->entry;
    int deleted = entry ? !entry->linked : file->node != fs->root;
    int error = entry_path(fs, entry, deleted ? " (deleted)" : "", out, cap);
    kernel_mutex_unlock(&fs->lock);
    return error;
}

static int tmpfs_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    KernelTmpFs *fs = instance;
    TmpFile *file = own_file(fs, resource);
    if (!file || !is_directory(file->node)) return -LINUX_ENOTDIR;
    // The root is handle 0, as the mount table has it.
    if (file->node == fs->root) {
        *out = (KernelFsNode){0};
        return 0;
    }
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
    node_unref(fs, (KernelTmpNode *)node.handle);
    kernel_mutex_unlock(&fs->lock);
}

const KernelFsOps kernel_tmpfs_ops = {
    .open = tmpfs_open,
    .stat = tmpfs_stat,
    .statfs = tmpfs_statfs,
    .readlink = tmpfs_readlink,
    .mkdir = tmpfs_mkdir,
    .mknod = tmpfs_mknod,
    .unlink = tmpfs_unlink,
    .rename = tmpfs_rename,
    .link = tmpfs_link,
    .symlink = tmpfs_symlink,
    .chmod = tmpfs_chmod,
    .utimens = tmpfs_utimens,
    .describe = tmpfs_describe,
    .node_of = tmpfs_node_of,
    .node_release = tmpfs_node_release,
    .describe_file = tmpfs_describe_file,
    .tmpfile = tmpfs_tmpfile,
};

int kernel_tmpfs_init(KernelTmpFs *fs) {
    memset(fs, 0, sizeof(*fs));
    kernel_mutex_init(&fs->lock);
    fs->next_ino = 0; // the root is inode 1
    fs->device = next_device++;
    strcpy(fs->mount_point, "/");
    // The root belongs to root and anyone may add to it, as Linux's /tmp: mode 01777.
    fs->root = node_new(fs, MODE_DIRECTORY | 01777, NULL);
    if (!fs->root) return -LINUX_ENOMEM;
    fs->root->uid = fs->root->gid = 0;
    return 0;
}

int kernel_tmpfs_set_mount_point(KernelTmpFs *fs, const char *prefix) {
    if (prefix[0] != '/' || strlen(prefix) >= sizeof(fs->mount_point)) return -LINUX_EINVAL;
    kernel_mutex_lock(&fs->lock);
    strcpy(fs->mount_point, prefix);
    kernel_mutex_unlock(&fs->lock);
    return 0;
}
