// indexfs (indexfs.h): an immutable layer's names, stats and link targets, kept in core.
//
// A directory is an IndexDir: its parent, its own entry, and its contents once filled. The
// contents of a directory are one block, allocated when it is filled and never changed after:
// the entries in the order the source gave them (what getdents lists), an open-addressing table
// of them by name, the IndexDir of each subdirectory, and the names and link targets. The block is
// published with one atomic store (release), and read with one load (acquire): a reader that sees
// it sees all of it, without a lock. A directory node (KernelFsNode) is its IndexDir; handle 0 is
// the root. Nodes need no references: an IndexDir lives as long as the index.
//
// Per entry the index takes sizeof(IndexEntry) (the whole KernelStat, which a stat copies out as
// it is), a table slot or two, and its name and link target with their NULs; per directory one
// IndexDir and the block's header. kernel_indexfs_init's counters say what it holds.

#include "indexfs.h"
#include "kernfs.h"
#include "listing.h"
#include "core/fs/dcache.h"
#include "core/fd/shared_status.h"
#include "../linux_errno.h"
#include "../host_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MODE_TYPE = 0170000,
    MODE_LINK = 0120000,
    MODE_REGULAR = 0100000,
    MODE_DIRECTORY = 0040000,
    STATFS_READ_ONLY = 1, // ST_RDONLY
};

typedef struct {
    KernelStat status;
    uint64_t cookie;
    const char *name;    // NUL-terminated
    const char *target;  // a symbolic link's, NUL-terminated; NULL for anything else
    IndexDir *dir;       // a directory's
    uint32_t name_length, target_length, hash;
} IndexEntry;

typedef struct {
    size_t count;
    uint32_t mask;      // the table has mask + 1 slots
    IndexEntry *entries; // in the order the source listed them
    uint32_t *slots;     // an entry's index + 1, or 0 for a free slot
    size_t bytes;        // the block's size
} IndexContents;

struct IndexDir {
    IndexDir *parent; // NULL for the root
    IndexEntry *self; // its entry in its parent; the root's own
    _Atomic(IndexContents *) contents; // NULL until filled
};

typedef struct {
    IndexDir dir;
    IndexEntry entry;
} IndexRoot;

static int is_type(uint32_t mode, uint32_t type) { return (mode & MODE_TYPE) == type; }
static int is_directory(const IndexEntry *entry) { return is_type(entry->status.mode, MODE_DIRECTORY); }

static uint32_t name_hash(const char *name, size_t length) {
    uint32_t hash = 2166136261u; // FNV-1a
    for (size_t i = 0; i < length; ++i) hash = (hash ^ (unsigned char)name[i]) * 16777619u;
    return hash;
}

// ---- Filling a directory ---------------------------------------------------------------------

typedef struct {
    KernelStat status;
    uint64_t cookie;
    size_t name, target; // offsets in the fill's strings
    uint32_t name_length, target_length;
    int has_target;
} Pending;

struct KernelIndexFill {
    Pending *entries;
    size_t count, capacity;
    char *strings;
    size_t used, room;
    size_t directories;
};

static int keep_string(KernelIndexFill *fill, const char *text, size_t length, size_t *at) {
    if (fill->room - fill->used < length + 1) {
        size_t room = fill->room ? fill->room : 1024;
        while (room - fill->used < length + 1) room *= 2;
        char *strings = realloc(fill->strings, room);
        if (!strings) return -LINUX_ENOMEM;
        fill->strings = strings;
        fill->room = room;
    }
    memcpy(fill->strings + fill->used, text, length);
    fill->strings[fill->used + length] = 0;
    *at = fill->used;
    fill->used += length + 1;
    return 0;
}

int kernel_index_add(KernelIndexFill *fill, const char *name, const KernelStat *status, const char *target,
                     size_t target_length, uint64_t cookie) {
    size_t length = strlen(name);
    if (!length || length > KERNEL_NAME_MAX || memchr(name, '/', length) || !strcmp(name, ".") ||
        !strcmp(name, ".."))
        return -LINUX_EINVAL;
    if (fill->count == fill->capacity) {
        size_t capacity = fill->capacity ? fill->capacity * 2 : 16;
        Pending *entries = realloc(fill->entries, capacity * sizeof(*entries));
        if (!entries) return -LINUX_ENOMEM;
        fill->entries = entries;
        fill->capacity = capacity;
    }
    Pending *entry = &fill->entries[fill->count];
    *entry = (Pending){.status = *status, .cookie = cookie, .name_length = (uint32_t)length};
    int error = keep_string(fill, name, length, &entry->name);
    if (!error && target) {
        entry->has_target = 1;
        entry->target_length = (uint32_t)target_length;
        error = keep_string(fill, target, target_length, &entry->target);
    }
    if (error) return error;
    if (is_type(status->mode, MODE_DIRECTORY)) ++fill->directories;
    ++fill->count;
    return 0;
}

// The block of directory `dir`'s contents from what `fill` collected.
static int build(IndexDir *dir, const KernelIndexFill *fill, IndexContents **out) {
    size_t slots = 1;
    while (slots < 2 * fill->count + 1) slots *= 2;
    size_t entries_at = sizeof(IndexContents);
    size_t dirs_at = entries_at + fill->count * sizeof(IndexEntry);
    size_t slots_at = dirs_at + fill->directories * sizeof(IndexDir);
    size_t strings_at = slots_at + slots * sizeof(uint32_t);
    size_t bytes = strings_at + fill->used;
    unsigned char *block = calloc(1, bytes);
    if (!block) return -LINUX_ENOMEM;
    IndexContents *contents = (IndexContents *)block;
    IndexDir *dirs = (IndexDir *)(block + dirs_at);
    char *strings = (char *)block + strings_at;
    *contents = (IndexContents){
        .mask = (uint32_t)(slots - 1),
        .entries = (IndexEntry *)(block + entries_at),
        .slots = (uint32_t *)(block + slots_at),
        .bytes = bytes,
    };
    if (fill->used) memcpy(strings, fill->strings, fill->used);
    size_t directories = 0;
    for (size_t index = 0; index < fill->count; ++index) {
        const Pending *from = &fill->entries[index];
        const char *name = strings + from->name;
        uint32_t hash = name_hash(name, from->name_length), slot = hash & contents->mask;
        int duplicate = 0;
        for (; contents->slots[slot]; slot = (slot + 1) & contents->mask) {
            const IndexEntry *other = &contents->entries[contents->slots[slot] - 1];
            if (other->hash == hash && other->name_length == from->name_length &&
                !memcmp(other->name, name, from->name_length))
                duplicate = 1;
        }
        if (duplicate) continue; // a source that lists a name twice: the first one counts
        IndexEntry *entry = &contents->entries[contents->count];
        *entry = (IndexEntry){
            .status = from->status,
            .cookie = from->cookie,
            .name = name,
            .target = from->has_target ? strings + from->target : NULL,
            .name_length = from->name_length,
            .target_length = from->target_length,
            .hash = hash,
        };
        if (is_directory(entry)) {
            entry->dir = &dirs[directories++];
            *entry->dir = (IndexDir){.parent = dir, .self = entry};
        }
        contents->slots[slot] = (uint32_t)++contents->count;
    }
    *out = contents;
    return 0;
}

// `dir`'s path below the layer's root: "" for the root, else "a/b".
static int dir_path(const IndexDir *dir, char *out, size_t cap) {
    size_t length = 0;
    for (const IndexDir *at = dir; at->parent; at = at->parent) length += at->self->name_length + 1;
    if (length) --length;
    if (length >= cap) return -LINUX_ENAMETOOLONG;
    out[length] = 0;
    for (const IndexDir *at = dir; at->parent; at = at->parent) {
        length -= at->self->name_length;
        memcpy(out + length, at->self->name, at->self->name_length);
        if (length) out[--length] = '/';
    }
    return 0;
}

// The path of `entry`, which is in directory `parent` (NULL for the root's own entry).
static int entry_path(const IndexDir *parent, const IndexEntry *entry, char *out, size_t cap) {
    if (entry->dir || !parent) return dir_path(entry->dir, out, cap);
    int error = dir_path(parent, out, cap);
    if (error) return error;
    size_t length = strlen(out), extra = (length ? 1 : 0) + entry->name_length;
    if (length + extra >= cap) return -LINUX_ENAMETOOLONG;
    if (length) out[length++] = '/';
    memcpy(out + length, entry->name, entry->name_length + 1);
    return 0;
}

// The contents of `dir`, filled from the source the first time.
static int contents_of(KernelIndexFs *fs, IndexDir *dir, IndexContents **out) {
    IndexContents *contents = atomic_load_explicit(&dir->contents, memory_order_acquire);
    if (contents) {
        *out = contents;
        return 0;
    }
    // No lock while the source works: it may block, and a host directory's open lets go of the
    // process's locks while it does. A thread that fills the same directory meanwhile wastes its
    // work, nothing more.
    char path[KERNEL_PATH_MAX];
    KernelIndexFill fill = {0};
    int error = dir_path(dir, path, sizeof(path));
    if (!error) error = fs->source->fill(fs->object, path, dir->self->cookie, &fill);
    if (!error) error = build(dir, &fill, &contents);
    free(fill.entries);
    free(fill.strings);
    if (error) return error;
    IndexContents *expected = NULL;
    if (!atomic_compare_exchange_strong_explicit(&dir->contents, &expected, contents, memory_order_acq_rel,
                                                 memory_order_acquire)) {
        free(contents);
        *out = expected;
        return 0;
    }
    atomic_fetch_add_explicit(&fs->directories, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&fs->entries, contents->count, memory_order_relaxed);
    atomic_fetch_add_explicit(&fs->bytes, contents->bytes, memory_order_relaxed);
    *out = contents;
    return 0;
}

static int find(KernelIndexFs *fs, IndexDir *dir, const char *name, size_t length, IndexEntry **out) {
    IndexContents *contents;
    int error = contents_of(fs, dir, &contents);
    if (error) return error;
    uint32_t hash = name_hash(name, length);
    for (uint32_t slot = hash & contents->mask;; slot = (slot + 1) & contents->mask) {
        uint32_t at = contents->slots[slot];
        if (!at) return -LINUX_ENOENT;
        IndexEntry *entry = &contents->entries[at - 1];
        if (entry->hash == hash && entry->name_length == length && !memcmp(entry->name, name, length)) {
            *out = entry;
            return 0;
        }
    }
}

// ---- Walking ----------------------------------------------------------------------------------

static IndexDir *node_dir(const KernelIndexFs *fs, KernelFsNode node) {
    return node.handle ? (IndexDir *)node.handle : fs->root;
}

static KernelFsNode dir_node(const KernelIndexFs *fs, IndexDir *dir) {
    return (KernelFsNode){.handle = dir == fs->root ? 0 : (uintptr_t)dir};
}

typedef struct {
    IndexEntry *entry;
    IndexDir *parent;  // the directory that holds it; NULL for the root
    int last_missing;  // the walk failed at its last component, which does not exist
} Found;

// Resolves `path` below `start`, following symbolic links, the last component's too unless
// `nofollow`, as imagefs.h says a file system follows them itself: a relative target from the
// directory that holds the link, an absolute one from the root, ".." stopping at the root.
static int walk(KernelIndexFs *fs, IndexDir *start, const char *path, int nofollow, Found *out) {
    *out = (Found){.entry = start->self, .parent = start->parent};
    KernelWalk steps;
    int error = kernel_walk_init(&steps, path);
    if (error) return error;
    for (;;) {
        int step = kernel_walk_next(&steps);
        if (step < 0) return step;
        if (step == KERNEL_WALK_END) {
            // A link's target that ends in "/" must name a directory.
            if (steps.trailing_slash && !is_directory(out->entry)) return -LINUX_ENOTDIR;
            return 0;
        }
        if (!is_directory(out->entry)) return -LINUX_ENOTDIR;
        IndexDir *here = out->entry->dir;
        if (step == KERNEL_WALK_DOT) continue;
        if (step == KERNEL_WALK_DOTDOT) {
            if (here->parent) here = here->parent;
            *out = (Found){.entry = here->self, .parent = here->parent};
            continue;
        }
        IndexEntry *entry;
        error = find(fs, here, steps.name, steps.length, &entry);
        if (error) {
            out->last_missing = steps.last && error == -LINUX_ENOENT;
            return error;
        }
        if (!is_type(entry->status.mode, MODE_LINK) || (steps.last && nofollow)) {
            *out = (Found){.entry = entry, .parent = here};
            continue;
        }
        char target_buf[KERNEL_PATH_MAX];
        const char *target = entry->target;
        size_t target_length = entry->target_length;
        if (!target && fs->source->readlink) {
            int64_t got = fs->source->readlink(fs->object, entry->cookie, target_buf, sizeof(target_buf));
            if (got < 0) return (int)got;
            target = target_buf;
            target_length = (size_t)got;
        }
        int absolute = kernel_walk_follow(&steps, target, target_length);
        if (absolute < 0) return absolute;
        IndexDir *from = absolute ? fs->root : here;
        *out = (Found){.entry = from->self, .parent = from->parent};
    }
}

// ---- Open directories -------------------------------------------------------------------------

typedef struct {
    KernelIndexFs *fs;
    IndexDir *dir;
    KernelMutex lock;
    // Its position (the text's offset: 0 ".", 1 "..", 2 + i the directory's entry i) and status
    // flags but O_PATH: its process's, until a second process holds the description; then the
    // instance's, with the directory's path (kernel_text_share_directory).
    KernelGeneratedText text;
    unsigned path_only; // KOPEN_PATH or 0
} IndexFile;

static int64_t directory_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)object, (void)buffer, (void)length, (void)open_flags;
    return -LINUX_EISDIR;
}

// The records from `position` on that fit in `capacity` (*next: the position after them): their
// length, or -EINVAL when not even the first fits.
static int64_t fill_records(const IndexFile *file, const IndexContents *contents, int64_t position, void *buffer,
                            size_t capacity, int64_t *next) {
    size_t written = 0, record = 1;
    while (record && position >= 0 && (uint64_t)position < contents->count + 2) {
        const IndexEntry *entry;
        const char *name;
        if (position < 2) {
            const IndexDir *dir = position && file->dir->parent ? file->dir->parent : file->dir;
            entry = dir->self;
            name = position ? ".." : ".";
        } else {
            entry = &contents->entries[position - 2];
            name = entry->name;
        }
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, entry->status.ino, position + 1,
                                 kernel_dirent_type(entry->status.mode), name);
        if (record) ++position;
        written += record;
    }
    *next = position;
    // A buffer too small for even one entry is EINVAL; the end of the directory is 0.
    return !record && !written ? -LINUX_EINVAL : (int64_t)written;
}

static int64_t directory_getdents(void *object, void *buffer, size_t capacity) {
    IndexFile *file = object;
    IndexContents *contents;
    int error = contents_of(file->fs, file->dir, &contents);
    if (error) return error;
    kernel_mutex_lock(&file->lock);
    KernelDirectoryMark mark;
    int64_t written = kernel_text_directory_mark(&file->text, &mark);
    while (!written) {
        int64_t next;
        written = fill_records(file, contents, mark.position, buffer, capacity, &next);
        if (written <= 0 || next == mark.position) break;
        // As under Linux's f_pos_lock, whichever holder of the description reads: from where it is,
        // which another process may have moved since it was read (the entries are the same in each,
        // and never change: a read from the start needs no new listing).
        int moved = kernel_text_move(&file->text, &mark, next);
        if (moved <= 0) written = moved; // 0: another holder moved it, read again from there
    }
    kernel_mutex_unlock(&file->lock);
    return written;
}

static int64_t directory_lseek(void *object, int64_t offset, int whence) {
    IndexFile *file = object;
    if (whence != 0 && whence != 1) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->lock);
    // One step of the description's (an offset that would not be positive is EINVAL).
    int64_t next = kernel_text_lseek(&file->text, offset, whence);
    kernel_mutex_unlock(&file->lock);
    return next;
}

static int directory_stat(void *object, KernelStat *out) {
    *out = ((IndexFile *)object)->dir->self->status;
    return 0;
}

// The source's, read-only (ST_RDONLY) as nothing may change the layer.
static int read_only_statfs(const KernelIndexFs *fs, KernelStatfs *out) {
    int error = fs->source->statfs(fs->object, out);
    if (!error) out->f_flags |= STATFS_READ_ONLY;
    return error;
}

static int directory_statfs(void *object, KernelStatfs *out) {
    return read_only_statfs(((IndexFile *)object)->fs, out);
}

// Under the file's lock, which orders a share against every other reader of its text.
static int directory_get_flags(void *object) {
    IndexFile *file = object;
    kernel_mutex_lock(&file->lock);
    unsigned flags = kernel_text_flags(&file->text) | file->path_only;
    kernel_mutex_unlock(&file->lock);
    return (int)flags;
}

static int directory_set_flags(void *object, unsigned flags) {
    IndexFile *file = object;
    kernel_mutex_lock(&file->lock);
    int error = kernel_text_directory_set_flags(&file->text, flags);
    kernel_mutex_unlock(&file->lock);
    return error;
}

// KernelFileOps.share: the text names the directory by its path, which nothing changes (an index
// is immutable): it is written once, at the first share.
static int directory_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    IndexFile *file = object;
    *identity = KERNEL_SHARED_DIRECTORY;
    kernel_mutex_lock(&file->lock);
    char path[KERNEL_PATH_MAX] = "";
    const KernelStat *status = &file->dir->self->status;
    KernelDirectoryName name = {.dev = status->dev, .ino = status->ino, .path_only = file->path_only,
                                .status = *status};
    int naming = create && !kernel_text_shared(&file->text);
    int shared = naming ? dir_path(file->dir, path, sizeof(path)) : 0;
    if (!shared) shared = kernel_text_share_directory(&file->text, naming ? path : NULL, &name, create, id);
    kernel_mutex_unlock(&file->lock);
    return shared;
}

static void directory_description_created(void *object, GuestFileDescription *wrapper) {
    IndexFile *file = object;
    kernel_mutex_lock(&file->lock);
    kernel_text_created(&file->text, wrapper);
    kernel_mutex_unlock(&file->lock);
}

// fork copies a directory of its process's own; one whose description is the instance's already,
// the child holds too.
static int directory_fork_prepare(void *object, int32_t child, int undo) {
    IndexFile *file = object;
    kernel_mutex_lock(&file->lock);
    int shared = kernel_text_shared(&file->text) ? kernel_text_fork_prepare(&file->text, child, undo) : 0;
    kernel_mutex_unlock(&file->lock);
    return shared;
}

// The child's copy of the lock is as the host's fork found it: another thread's at that moment.
static int directory_after_fork(void *object, int in_child) {
    IndexFile *file = object;
    if (in_child) kernel_mutex_init(&file->lock);
    return kernel_text_after_fork(&file->text, in_child);
}

static void directory_close(void *object) {
    IndexFile *file = object;
    kernel_text_close(&file->text);
    kernel_mutex_destroy(&file->lock);
    free(file);
}

// An open directory's position and flags are its own, under its lock (the flags change only under
// the tables alone: F_SETFL); what it lists is the index's. Its getdents may fill the directory
// from the source: an index whose source does not allow threads at once has the serial ones.
static const KernelFileOps directory_ops = {
    .no_fasync = 1,
    .scope = KSCOPE_PROCESS,
    .read = directory_read,
    .lseek = directory_lseek,
    .getdents = directory_getdents,
    .get_flags = directory_get_flags,
    .set_flags = directory_set_flags,
    .stat = directory_stat,
    .statfs = directory_statfs,
    .description_created = directory_description_created,
    .fork_prepare = directory_fork_prepare,
    .after_fork = directory_after_fork,
    .share = directory_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .close = directory_close,
    .concurrent = 1,
};

static const KernelFileOps serial_directory_ops = {
    .no_fasync = 1,
    .scope = KSCOPE_PROCESS,
    .read = directory_read,
    .lseek = directory_lseek,
    .getdents = directory_getdents,
    .get_flags = directory_get_flags,
    .set_flags = directory_set_flags,
    .stat = directory_stat,
    .statfs = directory_statfs,
    .description_created = directory_description_created,
    .fork_prepare = directory_fork_prepare,
    .after_fork = directory_after_fork,
    .share = directory_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .close = directory_close,
};

static const IndexFile *own_directory(const KernelIndexFs *fs, const GuestFdResource *resource) {
    if (resource->ops != &directory_ops && resource->ops != &serial_directory_ops) return NULL;
    const IndexFile *file = resource->metadata;
    return file->fs == fs ? file : NULL;
}

// ---- KernelFsOps ------------------------------------------------------------------------------

static int indexfs_open(void *instance, KernelFsNode node, const char *path, uint64_t kflags, uint32_t mode,
                        const KernelNewOwner *owner, KernelOpened *out) {
    (void)owner; // a file system that keeps no owners of its own
    (void)mode;
    KernelIndexFs *fs = instance;
    *out = (KernelOpened){0};
    int create = (kflags & KOPEN_CREAT) != 0, exclusive = create && (kflags & KOPEN_EXCL);
    int writes = (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH);
    Found found;
    int error = walk(fs, node_dir(fs, node), path, (kflags & KOPEN_NOFOLLOW) || exclusive, &found);
    // Creating a file is the only thing a missing last component allows, and it needs writing.
    if (error) return error == -LINUX_ENOENT && create && found.last_missing ? -LINUX_EROFS : error;
    if (exclusive) return -LINUX_EEXIST;
    const IndexEntry *entry = found.entry;
    int directory = is_directory(entry), link = is_type(entry->status.mode, MODE_LINK);
    if (link && !(kflags & KOPEN_PATH)) return -LINUX_ELOOP;
    if ((kflags & KOPEN_DIRECTORY) && !directory) return -LINUX_ENOTDIR;
    if (directory && (error = kernel_directory_open_error(kflags))) return error;
    int regular = is_type(entry->status.mode, MODE_REGULAR);
    if (regular && (writes || ((kflags & KOPEN_TRUNC) && !(kflags & KOPEN_PATH)))) return -LINUX_EROFS;
    if (!directory) {
        // Its data: the source's. Devices and FIFOs open there for writing too, as on a read-only
        // mount of Linux.
        char at[KERNEL_PATH_MAX];
        if ((error = entry_path(found.parent, entry, at, sizeof(at)))) return error;
        error = fs->source->open(fs->object, at, entry->cookie, &entry->status, kflags | KOPEN_NOFOLLOW, out);
        if (!error && regular) out->resource.immutable_data = 1;
        return error;
    }
    IndexFile *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (IndexFile){
        .fs = fs,
        .dir = entry->dir,
        .text.flags = kernel_directory_status_flags(kflags) & ~(unsigned)KOPEN_PATH,
        .path_only = (unsigned)(kflags & KOPEN_PATH),
    };
    kernel_mutex_init(&file->lock);
    out->resource = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL,
                                      .ops = fs->concurrent ? &directory_ops : &serial_directory_ops};
    return 0;
}

static int indexfs_stat(void *instance, KernelFsNode node, const char *path, int nofollow, KernelStat *out) {
    KernelIndexFs *fs = instance;
    Found found;
    int error = walk(fs, node_dir(fs, node), path, nofollow, &found);
    if (!error) *out = found.entry->status;
    return error;
}

// One step of a walk (KernelFsOps.lookup): one search of a filled directory.
static int indexfs_lookup(void *instance, KernelFsNode node, const char *name, KernelStat *out, KernelFsNode *child) {
    KernelIndexFs *fs = instance;
    IndexEntry *entry;
    int error = find(fs, node_dir(fs, node), name, strlen(name), &entry);
    if (error) return error;
    *out = entry->status;
    if (child && entry->dir) *child = dir_node(fs, entry->dir);
    return 0;
}

// Nothing changes an immutable layer: what a walk learns of it holds for good.
static int indexfs_cache_policy(void *instance) {
    (void)instance;
    return KERNEL_FS_CACHE_IMMUTABLE;
}

static int indexfs_statfs(void *instance, KernelFsNode node, const char *path, KernelStatfs *out) {
    KernelIndexFs *fs = instance;
    Found found;
    int error = walk(fs, node_dir(fs, node), path, 0, &found);
    return error ? error : read_only_statfs(fs, out);
}

static int64_t indexfs_readlink(void *instance, KernelFsNode node, const char *path, char *out, size_t cap) {
    KernelIndexFs *fs = instance;
    Found found;
    int error = walk(fs, node_dir(fs, node), path, 1, &found);
    if (error) return error;
    const IndexEntry *entry = found.entry;
    if (!entry->target) {
        if (is_type(entry->status.mode, MODE_LINK) && fs->source->readlink)
            return fs->source->readlink(fs->object, entry->cookie, out, cap);
        return -LINUX_EINVAL;
    }
    size_t length = entry->target_length < cap ? entry->target_length : cap;
    memcpy(out, entry->target, length);
    return (int64_t)length;
}

static int describe_dir(const IndexDir *dir, char *out, size_t cap) {
    if (cap < 2) return -LINUX_ENAMETOOLONG;
    out[0] = '/';
    return dir_path(dir, out + 1, cap - 1);
}

static int indexfs_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    return describe_dir(node_dir(instance, node), out, cap);
}

static int indexfs_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    const KernelIndexFs *fs = instance;
    const IndexFile *file = own_directory(fs, resource);
    if (file) return describe_dir(file->dir, out, cap);
    return fs->source->describe_file ? fs->source->describe_file(fs->object, resource, out, cap) : -LINUX_ENOENT;
}

static int indexfs_owns(void *instance, const GuestFdResource *file) { return own_directory(instance, file) != NULL; }

// The open directory of shared description `id` (directory_share), which this process holds.
static int indexfs_adopt_description(void *instance, struct Instance *owner, KernelObjectId id, uint64_t identity,
                                     GuestFdResource *out) {
    KernelIndexFs *fs = instance;
    if (identity != KERNEL_SHARED_DIRECTORY) return -LINUX_ESTALE;
    KernelGeneratedText text;
    KernelDirectoryName name;
    char path[KERNEL_PATH_MAX];
    int error = kernel_text_adopt_directory(&text, owner, id, path, sizeof(path), &name);
    if (error) return error;
    KernelOpened opened = {0};
    uint64_t kflags = KOPEN_RDONLY | KOPEN_DIRECTORY | (name.path_only ? KOPEN_PATH : 0);
    error = indexfs_open(fs, dir_node(fs, fs->root), path, kflags, 0, NULL, &opened);
    IndexFile *file = error ? NULL : (IndexFile *)own_directory(fs, kernel_opened_resource(&opened));
    if (!error && (!file || file->dir->self->status.dev != name.dev || file->dir->self->status.ino != name.ino)) {
        kernel_opened_release(&opened);
        error = -LINUX_ESTALE;
    }
    if (error) {
        kernel_text_close(&text);
        return error;
    }
    kernel_text_close(&file->text);
    file->text = text;
    *out = *kernel_opened_resource(&opened);
    return 0;
}

static int indexfs_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    const KernelIndexFs *fs = instance;
    const IndexFile *file = own_directory(fs, resource);
    if (!file) return -LINUX_ENOTDIR;
    *out = dir_node(fs, file->dir);
    return 0;
}

static void indexfs_node_release(void *instance, KernelFsNode node) {
    (void)instance;
    (void)node;
}

static int indexfs_snapshot(void *instance, KernelFsSnapshot *out) {
    const KernelIndexFs *fs = instance;
    return fs->source->snapshot ? fs->source->snapshot(fs->object, out) : -LINUX_ENOTSUP;
}

const KernelFsOps kernel_indexfs_ops = {
    .open = indexfs_open,
    .owns = indexfs_owns,
    .adopt_description = indexfs_adopt_description,
    .stat = indexfs_stat,
    .lookup = indexfs_lookup,
    .cache_policy = indexfs_cache_policy,
    .statfs = indexfs_statfs,
    .readlink = indexfs_readlink,
    .describe = indexfs_describe,
    .describe_file = indexfs_describe_file,
    .node_of = indexfs_node_of,
    .node_release = indexfs_node_release,
    .snapshot = indexfs_snapshot,
    .concurrent = 1,
};

const KernelFsOps kernel_indexfs_serial_ops = {
    .open = indexfs_open,
    .owns = indexfs_owns,
    .adopt_description = indexfs_adopt_description,
    .stat = indexfs_stat,
    .lookup = indexfs_lookup,
    .cache_policy = indexfs_cache_policy,
    .statfs = indexfs_statfs,
    .readlink = indexfs_readlink,
    .describe = indexfs_describe,
    .describe_file = indexfs_describe_file,
    .node_of = indexfs_node_of,
    .node_release = indexfs_node_release,
    .snapshot = indexfs_snapshot,
};

const KernelFsOps *kernel_indexfs_ops_of(const KernelIndexFs *fs) {
    return fs->concurrent ? &kernel_indexfs_ops : &kernel_indexfs_serial_ops;
}

// The root, with the stat the source gives it: `fs` has its source.
static int start(KernelIndexFs *fs) {
    IndexRoot *root = calloc(1, sizeof(*root));
    if (!root) return -LINUX_ENOMEM;
    root->entry.name = "";
    root->entry.dir = &root->dir;
    root->dir.self = &root->entry;
    int error = fs->source->root(fs->object, &root->entry.status);
    if (!error && !is_type(root->entry.status.mode, MODE_DIRECTORY)) error = -LINUX_ENOTDIR;
    if (error) {
        free(root);
        return error;
    }
    fs->root = &root->dir;
    return 0;
}

int kernel_indexfs_init(KernelIndexFs *fs, const KernelIndexSource *source, void *object) {
    *fs = (KernelIndexFs){.source = source, .object = object, .concurrent = source->concurrent};
    return start(fs);
}

static void destroy_dir(IndexDir *dir) {
    IndexContents *contents = atomic_load_explicit(&dir->contents, memory_order_acquire);
    if (!contents) return;
    for (size_t index = 0; index < contents->count; ++index)
        if (contents->entries[index].dir) destroy_dir(contents->entries[index].dir);
    free(contents);
}

void kernel_indexfs_destroy(KernelIndexFs *fs) {
    if (!fs->root) return;
    destroy_dir(fs->root);
    free(fs->root); // the IndexRoot it starts
    fs->root = NULL;
}

KernelFsNode kernel_indexfs_root(const KernelIndexFs *fs) {
    (void)fs;
    return (KernelFsNode){0};
}

// ---- A file system as the source --------------------------------------------------------------

static int layer_root(void *object, KernelStat *out) {
    const KernelFsLayer *layer = &((KernelIndexFs *)object)->layer;
    return layer->ops->stat(layer->fs, layer->root, "", 1, out);
}

typedef struct {
    const KernelFsLayer *layer;
    KernelIndexFill *fill;
    const char *path;  // the directory's
    KernelFsNode node; // the directory's, when has_node
    int has_node;
} LayerFill;

static int join(char *out, size_t cap, const char *path, const char *name) {
    int length = snprintf(out, cap, "%s%s%s", path, *path ? "/" : "", name);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// One listed name: its stat and a link's target, asked by the directory's node where the layer
// has lookup and gave the node, else by path.
static int layer_entry(void *context, const char *name, uint64_t ino, uint8_t type) {
    (void)ino, (void)type;
    const LayerFill *at = context;
    const KernelFsLayer *layer = at->layer;
    char path[KERNEL_PATH_MAX];
    int error = join(path, sizeof(path), at->path, name);
    if (error) return error;
    int by_node = at->has_node && layer->ops->lookup;
    KernelFsNode dir = by_node ? at->node : layer->root;
    const char *which = by_node ? name : path;
    KernelStat status;
    error = by_node ? layer->ops->lookup(layer->fs, dir, name, &status, NULL)
                    : layer->ops->stat(layer->fs, dir, which, 1, &status);
    // Gone since it was listed: someone changes the layer, which breaks the contract. Leave it out.
    if (error == -LINUX_ENOENT) return 0;
    if (error) return error;
    char target[KERNEL_PATH_MAX];
    int64_t length = 0;
    if (is_type(status.mode, MODE_LINK)) {
        length = layer->ops->readlink ? layer->ops->readlink(layer->fs, dir, which, target, sizeof(target))
                                      : -LINUX_EINVAL;
        if (length < 0) return (int)length;
        if ((size_t)length >= sizeof(target)) return -LINUX_ENAMETOOLONG;
    }
    return kernel_index_add(at->fill, name, &status, is_type(status.mode, MODE_LINK) ? target : NULL, (size_t)length,
                            0);
}

static int layer_fill(void *object, const char *path, uint64_t cookie, KernelIndexFill *fill) {
    (void)cookie;
    const KernelFsLayer *layer = &((KernelIndexFs *)object)->layer;
    KernelOpened opened = {0};
    int error = layer->ops->open(layer->fs, layer->root, path, KOPEN_RDONLY | KOPEN_DIRECTORY | KOPEN_NOFOLLOW, 0,
                                 NULL, &opened);
    if (error) return error;
    const GuestFdResource *directory = kernel_opened_resource(&opened);
    LayerFill context = {.layer = layer, .fill = fill, .path = path};
    context.has_node = layer->ops->node_of && !layer->ops->node_of(layer->fs, directory, &context.node);
    error = kernel_fs_list_open(directory, layer_entry, &context);
    if (context.has_node && layer->ops->node_release) layer->ops->node_release(layer->fs, context.node);
    kernel_opened_release(&opened);
    return error;
}

// The same file, unchanged: what the contract promises of a file the index describes.
static int unchanged(const KernelStat *then, const KernelStat *now) {
    return then->dev == now->dev && then->ino == now->ino && then->size == now->size &&
           (then->mode & MODE_TYPE) == (now->mode & MODE_TYPE) && then->mtime.sec == now->mtime.sec &&
           then->mtime.nsec == now->mtime.nsec && then->ctime.sec == now->ctime.sec &&
           then->ctime.nsec == now->ctime.nsec;
}

static int layer_open(void *object, const char *path, uint64_t cookie, const KernelStat *status, uint64_t kflags,
                      KernelOpened *out) {
    (void)cookie;
    const KernelFsLayer *layer = &((KernelIndexFs *)object)->layer;
    int error = layer->ops->open(layer->fs, layer->root, path, kflags, 0, NULL, out);
    if (error) return error;
    const GuestFdResource *file = kernel_opened_resource(out);
    KernelStat now;
    if (file->ops && file->ops->stat && !file->ops->stat(file->metadata, &now) && !unchanged(status, &now)) {
        static _Atomic int reported;
        if (!atomic_exchange(&reported, 1))
            fprintf(stderr, "vmia: /%s changed in a layer declared immutable; refusing it (ESTALE)\n", path);
        kernel_opened_release(out);
        return -LINUX_ESTALE;
    }
    return 0;
}

static int layer_statfs(void *object, KernelStatfs *out) {
    const KernelFsLayer *layer = &((KernelIndexFs *)object)->layer;
    return layer->ops->statfs ? layer->ops->statfs(layer->fs, layer->root, "", out) : -LINUX_ENOSYS;
}

static int layer_describe_file(void *object, const GuestFdResource *file, char *out, size_t cap) {
    const KernelFsLayer *layer = &((KernelIndexFs *)object)->layer;
    return layer->ops->describe_file ? layer->ops->describe_file(layer->fs, file, out, cap) : -LINUX_ENOENT;
}

// The layer is what a restore needs there: the index is only what this process learned of it.
static int layer_snapshot(void *object, KernelFsSnapshot *out) {
    const KernelFsLayer *layer = &((KernelIndexFs *)object)->layer;
    return layer->ops->snapshot ? layer->ops->snapshot(layer->fs, out) : -LINUX_ENOTSUP;
}

// Whether threads may ask it at once is the layer's (KernelIndexFs.concurrent).
static const KernelIndexSource layer_source = {
    .root = layer_root,
    .fill = layer_fill,
    .open = layer_open,
    .statfs = layer_statfs,
    .describe_file = layer_describe_file,
    .snapshot = layer_snapshot,
};

int kernel_indexfs_init_layer(KernelIndexFs *fs, KernelFsLayer layer) {
    *fs = (KernelIndexFs){.source = &layer_source, .object = fs, .layer = layer, .concurrent = layer.ops->concurrent};
    return start(fs);
}
