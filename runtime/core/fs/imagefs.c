// imagefs (imagefs.h): a read-only file system image, read in place.
//
// Every file and directory is named by an Entry: a record index and the length of a path. A file,
// a symbolic link or a directory with a record of its own is that record and its whole path; a
// directory without one is the first record below it and the length of its path, a prefix of
// that record's. The root is length 0. A directory node (KernelFsNode) is its Entry's index and
// length, so nodes need no memory of their own.

#include "imagefs.h"
#include "kernfs.h"
#include "../abi_wire.h"
#include "../dcache.h"
#include "../errno_map.h"
#include "../fd_events.h"
#include "../sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    HEADER_SIZE = 24,
    MODE_TYPE = 0170000,
    MODE_LINK = 0120000,
    MODE_REGULAR = 0100000,
    MODE_DIRECTORY = 0040000,
    IMPLICIT_DIRECTORY = MODE_DIRECTORY | 0755,
    ELFROOT1_FILE = MODE_REGULAR | 0755,
    DEVICE_MINOR = 0x31, // st_dev of every imagefs: an anonymous device, major 0
    STATFS_READ_ONLY = 1, // ST_RDONLY
};

typedef struct {
    uint64_t path, offset, length;
    uint32_t mode, reserved;
    uint32_t uid, gid; // root's before ELFROOT3
} Record;

typedef struct {
    size_t index;
    size_t length;
    uint32_t mode;
} Entry;

typedef struct {
    const KernelImageFs *fs;
    Entry entry;
    KernelMutex lock;
    int64_t position; // a byte offset, or for a directory a getdents position (file_getdents)
    unsigned open_flags;
} ImageFile;

static uint64_t le64(const unsigned char *bytes) {
    uint64_t value = 0;
    for (int i = 7; i >= 0; --i) value = value << 8 | bytes[i];
    return value;
}

static Record record_at(const KernelImageFs *fs, size_t index) {
    const unsigned char *bytes = fs->bytes + HEADER_SIZE + index * fs->record_size;
    Record record = {le64(bytes), le64(bytes + 8), le64(bytes + 16), ELFROOT1_FILE, 0, 0, 0};
    if (fs->record_size > 24) {
        uint64_t word = le64(bytes + 24);
        record.mode = (uint32_t)word;
        record.reserved = (uint32_t)(word >> 32);
    }
    if (fs->record_size > 32) {
        uint64_t word = le64(bytes + 32);
        record.uid = (uint32_t)word;
        record.gid = (uint32_t)(word >> 32);
    }
    return record;
}

static const char *path_at(const KernelImageFs *fs, size_t index) {
    return (const char *)fs->bytes + record_at(fs, index).path;
}

// The path of an entry, of which the first entry.length bytes count.
static const char *entry_path(const KernelImageFs *fs, Entry entry) {
    return entry.length ? path_at(fs, entry.index) : "";
}

static int is_type(uint32_t mode, uint32_t type) { return (mode & MODE_TYPE) == type; }

// How a record's path orders against key[0..length], or with `slash` against that followed by
// "/": negative, 0 when the path starts with it, positive.
static int compare(const char *path, const char *key, size_t length, int slash) {
    int order = strncmp(path, key, length);
    return order || !slash ? order : (unsigned char)path[length] - '/';
}

// The first record that orders at or after the key (`after`: after it, so past every record
// that starts with it).
static size_t bound(const KernelImageFs *fs, const char *key, size_t length, int slash, int after) {
    size_t low = 0, high = fs->count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        int order = compare(path_at(fs, middle), key, length, slash);
        if (after ? order <= 0 : order < 0) low = middle + 1;
        else high = middle;
    }
    return low;
}

// The entry at image path key[0..length] ("" for the root).
static int find(const KernelImageFs *fs, const char *key, size_t length, Entry *out) {
    if (!length) {
        *out = (Entry){0, 0, IMPLICIT_DIRECTORY};
        return 0;
    }
    size_t index = bound(fs, key, length, 0, 0);
    if (index < fs->count && !compare(path_at(fs, index), key, length, 0) && !path_at(fs, index)[length]) {
        *out = (Entry){index, length, record_at(fs, index).mode};
        return 0;
    }
    index = bound(fs, key, length, 1, 0);
    if (index < fs->count && !compare(path_at(fs, index), key, length, 1)) {
        *out = (Entry){index, length, IMPLICIT_DIRECTORY};
        return 0;
    }
    return -LINUX_ENOENT;
}

// Whether the entry is a record of its own, rather than a directory implied by the paths below it.
static int has_record(const KernelImageFs *fs, Entry entry) {
    return entry.length && !path_at(fs, entry.index)[entry.length];
}

static Entry node_entry(const KernelImageFs *fs, KernelFsNode node) {
    Entry entry = {node.handle, node.aux, IMPLICIT_DIRECTORY};
    if (has_record(fs, entry)) entry.mode = record_at(fs, entry.index).mode;
    return entry;
}

static uint64_t inode(const KernelImageFs *fs, Entry entry) {
    if (!entry.length) return 1;
    if (has_record(fs, entry)) return (uint64_t)entry.index + 2;
    return (uint64_t)fs->count + 2 + (uint64_t)entry.index * KERNEL_PATH_MAX + entry.length;
}

// ---- Lookup -----------------------------------------------------------------------------------

// Resolves `path` below directory `start`, following symbolic links, the last component's too
// unless `nofollow`. When the last component is what is missing, sets *last_missing.
static int walk(const KernelImageFs *fs, Entry start, const char *path, int nofollow, Entry *out,
                int *last_missing) {
    char current[KERNEL_PATH_MAX]; // the image path walked to, without its NUL
    size_t length = start.length;
    memcpy(current, entry_path(fs, start), length);
    KernelWalk steps;
    int error = kernel_walk_init(&steps, path);
    if (error) return error;
    Entry entry = start;
    for (;;) {
        int step = kernel_walk_next(&steps);
        if (step < 0) return step;
        if (step == KERNEL_WALK_END) {
            // A link's target that ends in "/" must name a directory.
            if (steps.trailing_slash && !is_type(entry.mode, MODE_DIRECTORY)) return -LINUX_ENOTDIR;
            break;
        }
        if (!is_type(entry.mode, MODE_DIRECTORY)) return -LINUX_ENOTDIR;
        if (step == KERNEL_WALK_DOT) continue;
        if (step == KERNEL_WALK_DOTDOT) {
            while (length && current[--length] != '/') {}
            find(fs, current, length, &entry); // a directory the walk went through
            continue;
        }
        size_t parent = length;
        if (length + 1 + steps.length >= sizeof(current)) return -LINUX_ENAMETOOLONG;
        current[length++] = '/';
        memcpy(current + length, steps.name, steps.length);
        length += steps.length;
        error = find(fs, current, length, &entry);
        if (error) {
            if (last_missing) *last_missing = steps.last;
            return error;
        }
        if (!is_type(entry.mode, MODE_LINK) || (steps.last && nofollow)) continue;
        // Walk the target, then what followed the link.
        Record link = record_at(fs, entry.index);
        int absolute = kernel_walk_follow(&steps, (const char *)fs->bytes + link.offset, (size_t)link.length);
        if (absolute < 0) return absolute;
        length = absolute ? 0 : parent;
        find(fs, current, length, &entry);
    }
    *out = entry;
    return 0;
}

static int lookup(const KernelImageFs *fs, KernelFsNode dir, const char *path, int nofollow, Entry *out) {
    return walk(fs, node_entry(fs, dir), path, nofollow, out, NULL);
}

typedef struct {
    Entry entry;
    const char *name;
    size_t name_length;
} Child;

// The next entry of directory `dir` from record *cursor on, moving *cursor past it and everything
// below it. Returns 0 at the end of the directory.
static int next_child(const KernelImageFs *fs, Entry dir, size_t *cursor, Child *out) {
    const char *prefix = entry_path(fs, dir);
    while (*cursor < fs->count) {
        size_t index = (*cursor)++;
        const char *path = path_at(fs, index);
        if (compare(path, prefix, dir.length, 1)) return 0;
        out->name = path + dir.length + 1;
        out->name_length = strcspn(out->name, "/");
        size_t length = dir.length + 1 + out->name_length;
        if (!out->name[out->name_length]) {
            out->entry = (Entry){index, length, record_at(fs, index).mode};
            return 1;
        }
        // The record is inside a subdirectory. One with a record of its own was listed at that
        // record, which sorts before everything below it.
        *cursor = bound(fs, path, length, 1, 1);
        find(fs, path, length, &out->entry);
        if (!has_record(fs, out->entry)) return 1;
    }
    return 0;
}

static void fill_stat(const KernelImageFs *fs, Entry entry, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->dev = DEVICE_MINOR;
    out->dev_minor = DEVICE_MINOR;
    out->ino = inode(fs, entry);
    out->mode = entry.mode;
    if (has_record(fs, entry)) { // a directory the paths imply is root's
        Record record = record_at(fs, entry.index);
        out->uid = record.uid;
        out->gid = record.gid;
    }
    out->nlink = 1;
    if (is_type(entry.mode, MODE_DIRECTORY)) {
        out->nlink = 2;
        size_t cursor = bound(fs, entry_path(fs, entry), entry.length, 1, 0);
        Child child;
        while (next_child(fs, entry, &cursor, &child))
            if (is_type(child.entry.mode, MODE_DIRECTORY)) ++out->nlink;
    } else {
        out->size = (int64_t)record_at(fs, entry.index).length;
    }
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
}

static void fill_statfs(const KernelImageFs *fs, KernelStatfs *out) {
    memset(out, 0, sizeof(*out));
    out->f_type = LINUX_SQUASHFS_MAGIC;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_blocks = (fs->size + 4095) / 4096;
    out->f_files = fs->count + 1;
    out->f_namelen = 255;
    out->f_flags = STATFS_READ_ONLY;
}

// ---- Open files -------------------------------------------------------------------------------

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    ImageFile *file = object;
    if (is_type(file->entry.mode, MODE_DIRECTORY)) return -LINUX_EISDIR;
    if (offset < 0) return -LINUX_EINVAL;
    Record record = record_at(file->fs, file->entry.index);
    if ((uint64_t)offset >= record.length) return 0;
    if (length > record.length - (uint64_t)offset) length = (size_t)(record.length - (uint64_t)offset);
    memcpy(buffer, file->fs->bytes + record.offset + (uint64_t)offset, length);
    return (int64_t)length;
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    ImageFile *file = object;
    kernel_mutex_lock(&file->lock);
    int64_t count = file_pread(object, buffer, length, file->position);
    if (count > 0) file->position += count;
    kernel_mutex_unlock(&file->lock);
    return count;
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    ImageFile *file = object;
    int directory = is_type(file->entry.mode, MODE_DIRECTORY);
    if (whence < 0 || whence > 2 || (directory && whence == 2)) return -LINUX_EINVAL;
    kernel_mutex_lock(&file->lock);
    int64_t base = whence == 0 ? 0 : whence == 1 ? file->position
                                                 : (int64_t)record_at(file->fs, file->entry.index).length;
    int64_t next;
    int valid = !__builtin_add_overflow(base, offset, &next) && next >= 0;
    if (valid) file->position = next;
    kernel_mutex_unlock(&file->lock);
    return valid ? next : -LINUX_EINVAL;
}

// Positions: 0 is ".", 1 is "..", and 2 + i lists the directory from record i on.
static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    ImageFile *file = object;
    const KernelImageFs *fs = file->fs;
    Entry dir = file->entry;
    if (!is_type(dir.mode, MODE_DIRECTORY)) return -LINUX_ENOTDIR;
    const char *path = entry_path(fs, dir);
    size_t first = bound(fs, path, dir.length, 1, 0);
    size_t written = 0, record = 1;
    kernel_mutex_lock(&file->lock);
    while (record) {
        int64_t position = file->position, next;
        Child child;
        char name[KERNEL_PATH_MAX];
        if (position < 2) {
            next = position + 1;
            size_t length = dir.length;
            if (position == 1)
                while (length && path[--length] != '/') {}
            find(fs, path, length, &child.entry);
            strcpy(name, position ? ".." : ".");
        } else {
            uint64_t from = (uint64_t)position - 2;
            if (from > fs->count) break;
            size_t cursor = from > first ? (size_t)from : first;
            if (!next_child(fs, dir, &cursor, &child)) break;
            next = (int64_t)cursor + 2;
            memcpy(name, child.name, child.name_length);
            name[child.name_length] = 0;
        }
        record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, inode(fs, child.entry), next,
                                 kernel_dirent_type(child.entry.mode), name);
        if (record) file->position = next;
        written += record;
    }
    kernel_mutex_unlock(&file->lock);
    // A buffer too small for even one entry is EINVAL; the end of the directory is 0.
    return !record && !written ? -LINUX_EINVAL : (int64_t)written;
}

static uint32_t file_poll_mask(void *object) {
    (void)object;
    return GUEST_EVENT_IN | GUEST_EVENT_OUT;
}

static int file_stat(void *object, KernelStat *out) {
    ImageFile *file = object;
    fill_stat(file->fs, file->entry, out);
    return 0;
}

static int file_statfs(void *object, KernelStatfs *out) {
    fill_statfs(((ImageFile *)object)->fs, out);
    return 0;
}

static int file_get_flags(void *object) { return (int)((ImageFile *)object)->open_flags; }

static int file_set_flags(void *object, unsigned flags) {
    ImageFile *file = object;
    file->open_flags = (file->open_flags & ~(unsigned)KOPEN_NONBLOCK) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static void file_close(void *object) {
    ImageFile *file = object;
    kernel_mutex_destroy(&file->lock);
    free(file);
}

static const KernelFileOps file_ops = {
    .scope = KSCOPE_PROCESS,
    .read = file_read,
    .pread = file_pread,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .poll_mask = file_poll_mask,
    .get_flags = file_get_flags,
    .set_flags = file_set_flags,
    .stat = file_stat,
    .statfs = file_statfs,
    .close = file_close,
};

// ---- KernelFsOps ------------------------------------------------------------------------------

static int imagefs_open(void *instance, KernelFsNode dir, const char *path, uint64_t kflags, uint32_t mode,
                        KernelOpened *out) {
    (void)mode;
    const KernelImageFs *fs = instance;
    int create = (kflags & KOPEN_CREAT) != 0, exclusive = create && (kflags & KOPEN_EXCL);
    int writes = (kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH);
    Entry entry;
    int last_missing = 0;
    int error = walk(fs, node_entry(fs, dir), path, (kflags & KOPEN_NOFOLLOW) || exclusive, &entry, &last_missing);
    // Creating a file is the only thing a missing last component allows, and it needs writing.
    if (error) return error == -LINUX_ENOENT && create && last_missing ? -LINUX_EROFS : error;
    if (exclusive) return -LINUX_EEXIST;
    int directory = is_type(entry.mode, MODE_DIRECTORY);
    if (is_type(entry.mode, MODE_LINK) && !(kflags & KOPEN_PATH)) return -LINUX_ELOOP;
    if ((kflags & KOPEN_DIRECTORY) && !directory) return -LINUX_ENOTDIR;
    if (directory && (writes || create)) return -LINUX_EISDIR;
    int truncates = (kflags & KOPEN_TRUNC) && is_type(entry.mode, MODE_REGULAR) && !(kflags & KOPEN_PATH);
    if (writes || truncates) return -LINUX_EROFS;
    ImageFile *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (ImageFile){
        .fs = fs,
        .entry = entry,
        .open_flags = (unsigned)(kflags & (KOPEN_NONBLOCK | KOPEN_PATH)) | (directory ? KOPEN_DIRECTORY : 0),
    };
    kernel_mutex_init(&file->lock);
    *out = (KernelOpened){.resource = {.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &file_ops}};
    return 0;
}

static int imagefs_stat(void *instance, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    const KernelImageFs *fs = instance;
    Entry entry;
    int error = lookup(fs, dir, path, nofollow, &entry);
    if (!error) fill_stat(fs, entry, out);
    return error;
}

// One step of a walk (KernelFsOps.lookup): the image's entries are found by their whole path,
// so the step is one search, and a directory's node is its entry.
static int imagefs_lookup(void *instance, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    const KernelImageFs *fs = instance;
    Entry parent = node_entry(fs, dir);
    char key[KERNEL_PATH_MAX];
    size_t length = parent.length, name_length = strlen(name);
    if (length + 1 + name_length >= sizeof(key)) return -LINUX_ENAMETOOLONG;
    memcpy(key, entry_path(fs, parent), length);
    key[length++] = '/';
    memcpy(key + length, name, name_length);
    length += name_length;
    Entry entry;
    int error = find(fs, key, length, &entry);
    if (error) return error;
    fill_stat(fs, entry, out);
    if (child && is_type(entry.mode, MODE_DIRECTORY))
        *child = (KernelFsNode){.handle = entry.index, .aux = (uint32_t)entry.length};
    return 0;
}

// Nothing in an image ever changes: what a walk learns of it holds for good.
static int imagefs_cache_policy(void *instance) {
    (void)instance;
    return KERNEL_FS_CACHE_IMMUTABLE;
}

static int imagefs_statfs(void *instance, KernelFsNode dir, const char *path, KernelStatfs *out) {
    const KernelImageFs *fs = instance;
    Entry entry;
    int error = lookup(fs, dir, path, 0, &entry);
    if (!error) fill_statfs(fs, out);
    return error;
}

static int64_t imagefs_readlink(void *instance, KernelFsNode dir, const char *path, char *out, size_t cap) {
    const KernelImageFs *fs = instance;
    Entry entry;
    int error = lookup(fs, dir, path, 1, &entry);
    if (error) return error;
    if (!is_type(entry.mode, MODE_LINK)) return -LINUX_EINVAL;
    Record link = record_at(fs, entry.index);
    size_t length = link.length < cap ? (size_t)link.length : cap;
    memcpy(out, fs->bytes + link.offset, length);
    return (int64_t)length;
}

static int imagefs_describe(void *instance, KernelFsNode node, char *out, size_t cap) {
    const KernelImageFs *fs = instance;
    if (!node.aux) {
        if (cap < 2) return -LINUX_ENAMETOOLONG;
        strcpy(out, "/");
        return 0;
    }
    if (node.aux >= cap) return -LINUX_ENAMETOOLONG;
    memcpy(out, path_at(fs, node.handle), node.aux);
    out[node.aux] = 0;
    return 0;
}

static int imagefs_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    if (resource->ops != &file_ops) return -LINUX_ENOENT;
    const ImageFile *file = resource->metadata;
    if (file->fs != instance) return -LINUX_ENOENT;
    return imagefs_describe(instance, (KernelFsNode){.handle = file->entry.index, .aux = (uint32_t)file->entry.length},
                            out, cap);
}

static int imagefs_node_of(void *instance, const GuestFdResource *resource, KernelFsNode *out) {
    if (resource->ops != &file_ops) return -LINUX_ENOTDIR;
    const ImageFile *file = resource->metadata;
    if (file->fs != instance || !is_type(file->entry.mode, MODE_DIRECTORY)) return -LINUX_ENOTDIR;
    *out = (KernelFsNode){.handle = file->entry.index, .aux = (uint32_t)file->entry.length};
    return 0;
}

static void imagefs_node_release(void *instance, KernelFsNode node) {
    (void)instance;
    (void)node;
}

// An image is read-only: its digest says which one it is, and a restore needs the same one there.
static int imagefs_snapshot(void *instance, KernelFsSnapshot *out) {
    const KernelImageFs *fs = instance;
    unsigned char digest[SHA256_DIGEST_BYTES];
    sha256(fs->bytes, fs->size, digest);
    strcpy(out->kind, "imagefs");
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(out->identity + 2 * i, 3, "%02x", digest[i]);
    return 0;
}

const KernelFsOps kernel_imagefs_ops = {
    .open = imagefs_open,
    .stat = imagefs_stat,
    .lookup = imagefs_lookup,
    .cache_policy = imagefs_cache_policy,
    .statfs = imagefs_statfs,
    .readlink = imagefs_readlink,
    .describe = imagefs_describe,
    .node_of = imagefs_node_of,
    .node_release = imagefs_node_release,
    .describe_file = imagefs_describe_file,
    .snapshot = imagefs_snapshot,
};

KernelFsNode kernel_imagefs_root(const KernelImageFs *fs) {
    (void)fs;
    return (KernelFsNode){0};
}

int kernel_imagefs_contents(const GuestFdResource *resource, const void **bytes, size_t *size) {
    if (resource->ops != &file_ops) return -LINUX_EINVAL;
    const ImageFile *file = resource->metadata;
    if (!is_type(file->entry.mode, MODE_REGULAR)) return -LINUX_EINVAL;
    Record record = record_at(file->fs, file->entry.index);
    *bytes = file->fs->bytes + record.offset;
    *size = (size_t)record.length;
    return 0;
}

// ---- Checking an image ------------------------------------------------------------------------

// Whether `path` is normalized: "/" and then components separated by single slashes, none of them
// empty, "." or "..".
static int normalized(const char *path) {
    if (*path != '/') return 0;
    do {
        size_t length = strcspn(++path, "/");
        if (!length || (path[0] == '.' && (length == 1 || (length == 2 && path[1] == '.')))) return 0;
        path += length;
    } while (*path);
    return 1;
}

// Whether a record's own fields are valid; `strings` is where the string pool starts.
static int valid_record(const KernelImageFs *fs, Record record, uint64_t strings, uint64_t pool_end) {
    if (record.path < strings || record.path >= pool_end) return 0;
    const char *path = (const char *)fs->bytes + record.path;
    uint64_t room = pool_end - record.path;
    if (!memchr(path, 0, room < KERNEL_PATH_MAX ? (size_t)room : KERNEL_PATH_MAX) || !normalized(path)) return 0;
    if (record.offset < pool_end || record.offset > fs->size || record.length > fs->size - record.offset) return 0;
    const void *data = fs->bytes + record.offset;
    switch (record.mode & MODE_TYPE) {
    case MODE_REGULAR: break;
    case MODE_DIRECTORY: if (record.length) return 0; break;
    case MODE_LINK:
        if (!record.length || record.length >= KERNEL_PATH_MAX || memchr(data, 0, (size_t)record.length)) return 0;
        break;
    default: return 0;
    }
    return !(record.mode & ~(uint32_t)(MODE_TYPE | 07777)) && !record.reserved;
}

int kernel_imagefs_init(KernelImageFs *fs, const void *bytes, size_t size) {
    *fs = (KernelImageFs){.bytes = bytes, .size = size};
    if (size < HEADER_SIZE) return -LINUX_ENOEXEC;
    if (!memcmp(bytes, "ELFROOT1", 8)) fs->record_size = 24;
    else if (!memcmp(bytes, "ELFROOT2", 8)) fs->record_size = 32;
    else if (!memcmp(bytes, "ELFROOT3", 8)) fs->record_size = 40;
    else return -LINUX_ENOEXEC;
    uint64_t count = le64(fs->bytes + 8), pool_end = le64(fs->bytes + 16);
    if (count > (size - HEADER_SIZE) / fs->record_size) return -LINUX_EINVAL;
    uint64_t strings = HEADER_SIZE + count * fs->record_size;
    if (pool_end < strings || pool_end > size) return -LINUX_EINVAL;
    fs->count = (size_t)count;
    const char *previous = NULL;
    for (size_t index = 0; index < fs->count; ++index) {
        Record record = record_at(fs, index);
        if (!valid_record(fs, record, strings, pool_end)) return -LINUX_EINVAL;
        const char *path = path_at(fs, index);
        if (previous && strcmp(previous, path) >= 0) return -LINUX_EINVAL;
        previous = path;
    }
    // Only a directory has records below it. The search needs every path checked first.
    for (size_t index = 0; index < fs->count; ++index) {
        const char *path = path_at(fs, index);
        size_t length = strlen(path), below = bound(fs, path, length, 1, 0);
        if (!is_type(record_at(fs, index).mode, MODE_DIRECTORY) && below < fs->count &&
            !compare(path_at(fs, below), path, length, 1))
            return -LINUX_EINVAL;
    }
    return 0;
}
