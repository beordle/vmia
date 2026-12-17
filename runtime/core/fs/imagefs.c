// imagefs (imagefs.h): a read-only file system image, read in place.
//
// Every file and directory is named by an Entry: a record index and the length of a path. A file,
// a symbolic link or a directory with a record of its own is that record and its whole path; a
// directory without one is the first record below it and the length of its path, a prefix of
// that record's. The root is length 0.
//
// The file system is an index (core/fs/indexfs.h) whose source is the image: the index asks for a
// directory's entries once, the first time it is looked into (the records below it, found by
// binary search), and answers names, stats, link targets and listings from then on. The image
// gives the bytes of the files the index opens, through its source (KernelImageSource): the
// records and paths are read in memory (KernelImageFs.bytes), what lies after pool_end through
// the source.

#include "imagefs.h"
#include "core/fd/shared_status.h"
#include "core/instance/instance.h"
#include "kernfs.h"
#include "../abi_wire.h"
#include "core/fs/dcache.h"
#include "../linux_errno.h"
#include "core/util/sha256.h"

#include <assert.h>
#include <stdint.h>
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
    uint32_t mode, mtime; // ELFROOT3: Unix seconds; ELFROOT2: reserved (0)
    uint32_t uid, gid;    // root's before ELFROOT3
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
    KernelSharedStatus status;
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
        record.mtime = (uint32_t)(word >> 32);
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

static uint64_t inode(const KernelImageFs *fs, Entry entry) {
    if (!entry.length) return 1;
    if (has_record(fs, entry)) return (uint64_t)entry.index + 2;
    return (uint64_t)fs->count + 2 + (uint64_t)entry.index * KERNEL_PATH_MAX + entry.length;
}

// ---- The image's directories ------------------------------------------------------------------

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
        // The record below it makes the directory: it is found, of a record or implied.
        int missing = find(fs, path, length, &out->entry);
        assert(!missing);
        (void)missing;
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
        if (fs->record_size >= 40 && record.mtime) {
            KernelTimespec t = {.sec = (int64_t)record.mtime, .nsec = 0};
            out->atime = t;
            out->mtime = t;
            out->ctime = t;
        }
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

// An entry as the index knows it (KernelIndexSource's cookie): its record and the length of its
// path, which is below KERNEL_PATH_MAX.
static uint64_t cookie_of(Entry entry) { return (uint64_t)entry.index << 16 | entry.length; }

static Entry entry_of(uint64_t cookie, uint32_t mode) {
    return (Entry){(size_t)(cookie >> 16), (size_t)(cookie & 0xffff), mode};
}

// ---- Open files -------------------------------------------------------------------------------

// `length` bytes of the image's data at `offset` (checked to be in it), through the source.
static int read_data(const KernelImageFs *fs, uint64_t offset, void *out, size_t length) {
    if (!length) return 0;
    return fs->source.read(fs->source.context, offset, out, length);
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    ImageFile *file = object;
    if (offset < 0) return -LINUX_EINVAL;
    Record record = record_at(file->fs, file->entry.index);
    if ((uint64_t)offset >= record.length) return 0;
    if (length > record.length - (uint64_t)offset) length = (size_t)(record.length - (uint64_t)offset);
    int error = read_data(file->fs, record.offset + (uint64_t)offset, buffer, length);
    return error ? error : (int64_t)length;
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    ImageFile *file = object;
    kernel_mutex_lock(&file->lock);
    KernelDescriptionStatus *shared = file->status.status;
    if (!shared) {
        int64_t count = file_pread(object, buffer, length, (int64_t)file->status.position);
        if (count > 0) file->status.position += (uint64_t)count;
        kernel_mutex_unlock(&file->lock);
        return count;
    }
    kernel_mutex_unlock(&file->lock);
    // Only memory-backed packs are promoted. Reserve exactly the available bytes with
    // one atomic operation shared with lseek. No fallible I/O or process lock follows.
    Record record = record_at(file->fs, file->entry.index);
    uint64_t pos = atomic_load(&shared->position);
    size_t n;
    do {
        if (pos >= record.length || !length) return 0;
        n = record.length - pos < length ? (size_t)(record.length - pos) : length;
    } while (!atomic_compare_exchange_weak(&shared->position, &pos, pos + n));
    memcpy(buffer, file->fs->source.bytes + record.offset + pos, n);
    return (int64_t)n;
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    ImageFile *file = object;
    if (whence < 0 || whence > KERNEL_SEEK_HOLE) return -LINUX_EINVAL;
    int64_t size = (int64_t)record_at(file->fs, file->entry.index).length;
    kernel_mutex_lock(&file->lock);
    KernelDescriptionStatus *shared = file->status.status;
    uint64_t pos = kernel_shared_status_position(&file->status);
    int64_t next;
    do {
        if (whence >= KERNEL_SEEK_DATA) next = kernel_seek_data_hole(size, offset, whence);
        else {
            int64_t base = whence == 0 ? 0 : whence == 1 ? (int64_t)pos : size;
            if (__builtin_add_overflow(base, offset, &next) || next < 0) next = -LINUX_EINVAL;
        }
        if (next < 0) break;
        if (!shared) {
            file->status.position = (uint64_t)next;
            break;
        }
    } while (!atomic_compare_exchange_weak(&shared->position, &pos, (uint64_t)next));
    kernel_mutex_unlock(&file->lock);
    return next;
}

static int file_stat(void *object, KernelStat *out) {
    ImageFile *file = object;
    fill_stat(file->fs, file->entry, out);
    return 0;
}

// An image's files never change.
static int64_t file_time_granularity(void *object) {
    (void)object;
    return 0;
}

static int file_statfs(void *object, KernelStatfs *out) {
    fill_statfs(((ImageFile *)object)->fs, out);
    return 0;
}

static int file_get_flags(void *object) {
    ImageFile *file = object;
    return (int)kernel_shared_status_flags(&file->status);
}

static int file_set_flags(void *object, unsigned flags) {
    ImageFile *file = object;
    kernel_shared_status_set_flags(&file->status, KOPEN_NONBLOCK, flags);
    return 0;
}

// The image file's bytes from the file's data on (KernelImageFs.host_file).
static int file_backing(void *object, int64_t *host_file, uint64_t *offset, uint64_t *size) {
    const ImageFile *file = object;
    if (file->fs->host_file < 0) return -LINUX_ENODEV;
    *host_file = file->fs->host_file;
    *offset = record_at(file->fs, file->entry.index).offset;
    *size = file->fs->size;
    return 0;
}

// The file's bytes in the image, where the image is in memory (KernelImageSource.bytes): the loader
// of execve reads them there rather than a copy. Nothing to end: the bytes stay while the file is
// open (imagefs.h).
static const unsigned char *file_view(void *object, size_t size) {
    const ImageFile *file = object;
    if (!file->fs->source.bytes) return NULL;
    Record record = record_at(file->fs, file->entry.index);
    return size <= record.length ? file->fs->source.bytes + record.offset : NULL;
}

static void file_unview(const unsigned char *view, size_t size) { (void)view, (void)size; }

static void file_close(void *object) {
    ImageFile *file = object;
    kernel_shared_status_close(&file->status);
    kernel_mutex_destroy(&file->lock);
    free(file);
}

static int file_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    ImageFile *file = object;
    if (!file->fs->source.bytes) return 0;
    *identity = 0;
    kernel_mutex_lock(&file->lock);
    int rc = kernel_shared_status_share(&file->status, file->fs->instance, create, id);
    kernel_mutex_unlock(&file->lock);
    return rc;
}

static void file_created(void *object, GuestFileDescription *wrapper) {
    kernel_shared_status_created(&((ImageFile *)object)->status, wrapper);
}

static int file_prepare(void *object, int32_t child, int undo) {
    ImageFile *file = object;
    if (!file->fs->source.bytes) return 0;
    kernel_mutex_lock(&file->lock);
    int rc = kernel_shared_status_fork_prepare(&file->status, file->fs->instance, child, undo);
    kernel_mutex_unlock(&file->lock);
    return rc;
}

static int file_after_fork(void *object, int child) {
    if (child) kernel_mutex_init(&((ImageFile *)object)->lock);
    return 0;
}

static const KernelFileOps file_ops = {
    .share = file_share,
    .description_created = file_created,
    .fork_prepare = file_prepare,
    .after_fork = file_after_fork,
    .remade_by = KERNEL_REMADE_BY_IMAGE,
    .scope = KSCOPE_PROCESS,
    .read = file_read,
    .pread = file_pread,
    .lseek = file_lseek,
    .get_flags = file_get_flags,
    .set_flags = file_set_flags,
    .stat = file_stat,
    .time_granularity = file_time_granularity,
    .statfs = file_statfs,
    .backing = file_backing,
    .view = file_view,
    .unview = file_unview,
    .close = file_close,
    // The image's bytes never change, the position is under the file's lock, and the flags
    // change only under the tables alone (F_SETFL).
    .concurrent = 1,
};

// ---- The index's source (core/fs/indexfs.h) -----------------------------------------------------

static int source_root(void *instance, KernelStat *out) {
    fill_stat(instance, (Entry){0, 0, IMPLICIT_DIRECTORY}, out);
    return 0;
}

static int source_fill(void *instance, const char *path, uint64_t cookie, KernelIndexFill *fill) {
    (void)path;
    const KernelImageFs *fs = instance;
    Entry dir = entry_of(cookie, IMPLICIT_DIRECTORY);
    size_t cursor = bound(fs, entry_path(fs, dir), dir.length, 1, 0);
    Child child;
    while (next_child(fs, dir, &cursor, &child)) {
        char name[KERNEL_NAME_MAX + 1];
        if (child.name_length > KERNEL_NAME_MAX) return -LINUX_ENAMETOOLONG;
        memcpy(name, child.name, child.name_length);
        name[child.name_length] = 0;
        KernelStat status;
        fill_stat(fs, child.entry, &status);
        const char *target = NULL;
        size_t length = 0;
        char link_target[KERNEL_PATH_MAX];
        if (is_type(child.entry.mode, MODE_LINK) && fs->source.bytes) {
            Record link = record_at(fs, child.entry.index); // shorter than KERNEL_PATH_MAX (valid_record)
            int error = read_data(fs, link.offset, link_target, (size_t)link.length);
            if (error) return error;
            target = link_target;
            length = (size_t)link.length;
        }
        int error = kernel_index_add(fill, name, &status, target, length, cookie_of(child.entry));
        if (error) return error;
    }
    return 0;
}

// A regular file, or a symbolic link opened with O_PATH: its bytes are the image's.
static int source_open(void *instance, const char *path, uint64_t cookie, const KernelStat *status, uint64_t kflags,
                       KernelOpened *out) {
    (void)path;
    ImageFile *file = malloc(sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *file = (ImageFile){
        .fs = instance,
        .entry = entry_of(cookie, status->mode),
    };
    kernel_shared_status_init(&file->status, (unsigned)(kflags & (KOPEN_NONBLOCK | KOPEN_PATH)), cookie);
    kernel_mutex_init(&file->lock);
    *out = (KernelOpened){.resource = {.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &file_ops}};
    return 0;
}

static int source_statfs(void *instance, KernelStatfs *out) {
    fill_statfs(instance, out);
    return 0;
}

static int source_describe_file(void *instance, const GuestFdResource *resource, char *out, size_t cap) {
    if (resource->ops != &file_ops) return -LINUX_ENOENT;
    const ImageFile *file = resource->metadata;
    if (file->fs != instance) return -LINUX_ENOENT;
    if (file->entry.length >= cap) return -LINUX_ENAMETOOLONG;
    memcpy(out, path_at(file->fs, file->entry.index), file->entry.length);
    out[file->entry.length] = 0;
    return 0;
}

// An image is read-only: its digest says which one it is, and a restore needs the same one there.
static int source_snapshot(void *instance, KernelFsSnapshot *out) {
    KernelImageFs *fs = instance;
    strcpy(out->kind, "imagefs");
    if (fs->source_url) snprintf(out->source, sizeof(out->source), "%s", fs->source_url);
    int index_only = !fs->source.bytes && fs->size > (16u << 20) && fs->bytes;
    out->pack = index_only ? KERNEL_PACK_INDEX :
                fs->source.bytes && fs->pinned ? KERNEL_PACK_PINNED_SHA256 : KERNEL_PACK_SHA256;
    if (fs->has_snapshot_identity) {
        memcpy(out->identity, fs->snapshot_identity, sizeof(fs->snapshot_identity));
        return 0;
    }
    unsigned char digest[SHA256_DIGEST_BYTES];
    if (fs->source.bytes) {
        if (!fs->hash_pack || fs->hash_pack(fs->source.bytes, fs->size, digest) != 1)
            sha256(fs->source.bytes, fs->size, digest);
    } else if (index_only) {
        // Lazy/streaming large pack (e.g. 1.9 GiB HTTP Range): hash size + in-memory header/index/pool
        // instead of fetching gigabytes of cold payloads.
        uint64_t pool_end = le64(fs->bytes + 16);
        uint64_t sz = fs->size;
        Sha256 hash;
        sha256_init(&hash);
        sha256_update(&hash, &sz, sizeof(sz));
        sha256_update(&hash, fs->bytes, (size_t)(pool_end <= fs->size ? pool_end : fs->size));
        sha256_final(&hash, digest);
    } else {
        Sha256 hash;
        sha256_init(&hash);
        unsigned char chunk[4096];
        for (uint64_t at = 0; at < fs->size;) {
            size_t length = fs->size - at < sizeof(chunk) ? (size_t)(fs->size - at) : sizeof(chunk);
            int error = read_data(fs, at, chunk, length);
            if (error) return error;
            sha256_update(&hash, chunk, length);
            at += length;
        }
        sha256_final(&hash, digest);
    }
    for (size_t i = 0; i < sizeof(digest); ++i) snprintf(fs->snapshot_identity + 2 * i, 3, "%02x", digest[i]);
    fs->has_snapshot_identity = 1;
    memcpy(out->identity, fs->snapshot_identity, sizeof(fs->snapshot_identity));
    return 0;
}

static int64_t source_readlink(void *instance, uint64_t cookie, char *out, size_t cap) {
    const KernelImageFs *fs = instance;
    Entry entry = entry_of(cookie, MODE_LINK);
    if (entry.index >= fs->count) return -LINUX_EINVAL;
    Record link = record_at(fs, entry.index);
    if (!is_type(link.mode, MODE_LINK)) return -LINUX_EINVAL;
    if (!link.length || link.length >= KERNEL_PATH_MAX) return -LINUX_EINVAL;
    size_t len = link.length < cap ? (size_t)link.length : cap;
    int error = len ? read_data(fs, link.offset, out, len) : 0;
    if (error) return error;
    if (len == link.length && memchr(out, 0, len)) return -LINUX_EINVAL;
    return (int64_t)len;
}

static const KernelIndexSource image_source = {
    .root = source_root,
    .fill = source_fill,
    .open = source_open,
    .statfs = source_statfs,
    .describe_file = source_describe_file,
    .snapshot = source_snapshot,
    .readlink = source_readlink,
    .concurrent = 1, // it only reads the image, which never changes
};

KernelImageFs *kernel_imagefs_of(const KernelFsOps *ops, void *fs) {
    if (ops != &kernel_indexfs_ops && ops != &kernel_indexfs_serial_ops) return NULL;
    KernelIndexFs *index = fs;
    return index && index->source == &image_source ? index->object : NULL;
}

int kernel_imagefs_description(const GuestFdResource *resource, uint64_t *record, uint64_t *key) {
    if (resource->ops != &file_ops) return 0;
    ImageFile *file = resource->metadata;
    if (!file->fs->pinned || !is_type(file->entry.mode, MODE_REGULAR)) return 0;
    *record = cookie_of(file->entry);
    KernelObjectId id = file->status.id;
    *key = (uint64_t)id.generation << 32 | id.index;
    return 1;
}

static int reopen(KernelImageFs *fs, uint64_t record, const char *path, unsigned flags, GuestFdResource *out) {
    if (!fs || !fs->source.bytes || (record >> 16) >= fs->count) return -LINUX_ESTALE;
    size_t index = (size_t)(record >> 16);
    const char *name = path_at(fs, index);
    KernelStat stat = {.mode = record_at(fs, index).mode};
    if (!is_type(stat.mode, MODE_REGULAR) || strlen(name) != (record & 0xffff) ||
        (path && strcmp(name, path))) return -LINUX_ESTALE;
    KernelOpened opened;
    int error = source_open(fs, name, record, &stat, flags, &opened);
    if (!error) *out = opened.resource;
    return error;
}

int kernel_imagefs_adopt(Instance *instance, KernelObjectId id, GuestFdResource *out) {
    KernelSharedStatus status;
    int error = kernel_shared_status_adopt(&status, instance, id);
    if (error) return error;
    error = reopen(instance->root_image, kernel_shared_status_identity(&status), NULL, 0, out);
    if (!error) ((ImageFile *)out->metadata)->status = status;
    return error;
}

int kernel_imagefs_restore(Instance *instance, uint64_t record, const char *path, unsigned flags,
                           uint64_t offset, GuestFdResource *out) {
    if (!instance || !instance->root_image || !instance->root_image->pinned || offset > INT64_MAX ||
        flags & ~(unsigned)(KOPEN_NONBLOCK | KOPEN_PATH)) return -LINUX_EINVAL;
    int error = reopen(instance->root_image, record, path, flags, out);
    if (!error) ((ImageFile *)out->metadata)->status.position = offset;
    return error;
}

KernelFsNode kernel_imagefs_root(const KernelImageFs *fs) { return kernel_indexfs_root(&fs->index); }

int kernel_imagefs_contents(const GuestFdResource *resource, const void **bytes, size_t *size) {
    if (resource->ops != &file_ops) return -LINUX_EINVAL;
    const ImageFile *file = resource->metadata;
    if (!is_type(file->entry.mode, MODE_REGULAR) || !file->fs->source.bytes) return -LINUX_EINVAL;
    Record record = record_at(file->fs, file->entry.index);
    *bytes = file->fs->source.bytes + record.offset;
    *size = (size_t)record.length;
    return 0;
}

const unsigned char *kernel_imagefs_resident_file(const KernelImageFs *fs, const char *path, size_t *size) {
    Entry entry;
    if (!fs->source.bytes || find(fs, path, strlen(path), &entry) || !is_type(entry.mode, MODE_REGULAR)) return NULL;
    Record record = record_at(fs, entry.index);
    *size = (size_t)record.length;
    return fs->source.bytes + record.offset;
}

int kernel_imagefs_is_file(const GuestFdResource *resource) {
    if (!resource || resource->ops != &file_ops) return 0;
    const ImageFile *file = resource->metadata;
    return is_type(file->entry.mode, MODE_REGULAR) ? 1 : 0;
}

int kernel_imagefs_read_slice(const GuestFdResource *resource, uint64_t offset, size_t length,
                              unsigned char **out_buf, size_t *out_len) {
    if (!kernel_imagefs_is_file(resource) || !out_buf || !out_len) return -LINUX_EINVAL;
    *out_buf = NULL;
    *out_len = 0;
    const ImageFile *file = resource->metadata;
    Record record = record_at(file->fs, file->entry.index);
    if (offset >= record.length || !length) return 0;
    uint64_t avail = record.length - offset;
    size_t want = (uint64_t)length < avail ? length : (size_t)avail;
    unsigned char *buf = malloc(want);
    if (!buf) return -LINUX_ENOMEM;
    size_t done = 0;
    while (done < want) {
        int64_t got = file_ops.pread(resource->metadata, buf + done, want - done, (int64_t)(offset + done));
        if (got < 0) {
            free(buf);
            return (int)got;
        }
        if (got == 0) break;
        done += (size_t)got;
    }
    *out_buf = buf;
    *out_len = done;
    return 0;
}

// ---- Checking an image ------------------------------------------------------------------------

// The image is not one: what was read of it goes.
static int refuse(KernelImageFs *fs, int error) {
    free(fs->copy);
    fs->copy = NULL;
    return error;
}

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
    char target[KERNEL_PATH_MAX];
    switch (record.mode & MODE_TYPE) {
    case MODE_REGULAR: break;
    case MODE_DIRECTORY: if (record.length) return 0; break;
    case MODE_LINK:
        if (!record.length || record.length >= KERNEL_PATH_MAX) return 0;
        if (fs->source.bytes &&
            (read_data(fs, record.offset, target, (size_t)record.length) || memchr(target, 0, (size_t)record.length)))
            return 0;
        break;
    default: return 0;
    }
    return !(record.mode & ~(uint32_t)(MODE_TYPE | 07777)) && (fs->record_size >= 40 || !record.mtime);
}

// The image's first part, its header to pool_end, in memory: the source's own bytes, or a copy read
// through it. 0, or a negative Linux errno.
static int read_first_part(KernelImageFs *fs, uint64_t *count, uint64_t *pool_end) {
    unsigned char header[HEADER_SIZE];
    size_t size = fs->size;
    if (size < HEADER_SIZE) return -LINUX_ENOEXEC;
    int error = read_data(fs, 0, header, sizeof(header));
    if (error) return error;
    if (!memcmp(header, "ELFROOT1", 8)) fs->record_size = 24;
    else if (!memcmp(header, "ELFROOT2", 8)) fs->record_size = 32;
    else if (!memcmp(header, "ELFROOT3", 8)) fs->record_size = 40;
    else return -LINUX_ENOEXEC;
    *count = le64(header + 8);
    *pool_end = le64(header + 16);
    if (*count > (size - HEADER_SIZE) / fs->record_size) return -LINUX_EINVAL;
    uint64_t strings = HEADER_SIZE + *count * fs->record_size;
    if (*pool_end < strings || *pool_end > size) return -LINUX_EINVAL;
    if (fs->source.bytes) {
        fs->bytes = fs->source.bytes;
        return 0;
    }
    if (*pool_end > SIZE_MAX || !(fs->copy = malloc((size_t)*pool_end ? (size_t)*pool_end : 1))) return -LINUX_ENOMEM;
    error = read_data(fs, 0, fs->copy, (size_t)*pool_end);
    fs->bytes = fs->copy;
    return error;
}

// A source of bytes in memory (kernel_imagefs_init).
static int memory_read(void *context, uint64_t offset, void *out, size_t length) {
    memcpy(out, (const unsigned char *)context + offset, length);
    return 0;
}

int kernel_imagefs_init(KernelImageFs *fs, const void *bytes, size_t size) {
    const KernelImageSource source = {.read = memory_read, .context = (void *)bytes, .bytes = bytes, .size = size};
    return kernel_imagefs_open(fs, &source);
}

int kernel_imagefs_open(KernelImageFs *fs, const KernelImageSource *source) {
    *fs = (KernelImageFs){.source = *source, .host_file = -1};
    if (source->size > SIZE_MAX) return -LINUX_EINVAL;
    fs->size = (size_t)source->size;
    uint64_t count, pool_end;
    int error = read_first_part(fs, &count, &pool_end);
    if (error) {
        free(fs->copy);
        fs->copy = NULL;
        return error;
    }
    uint64_t strings = HEADER_SIZE + count * fs->record_size;
    fs->count = (size_t)count;
    const char *previous = NULL;
    for (size_t index = 0; index < fs->count; ++index) {
        Record record = record_at(fs, index);
        if (!valid_record(fs, record, strings, pool_end)) return refuse(fs, -LINUX_EINVAL);
        const char *path = path_at(fs, index);
        if (previous && strcmp(previous, path) >= 0) return refuse(fs, -LINUX_EINVAL);
        previous = path;
    }
    // Only a directory has records below it. The search needs every path checked first.
    for (size_t index = 0; index < fs->count; ++index) {
        const char *path = path_at(fs, index);
        size_t length = strlen(path), below = bound(fs, path, length, 1, 0);
        if (!is_type(record_at(fs, index).mode, MODE_DIRECTORY) && below < fs->count &&
            !compare(path_at(fs, below), path, length, 1))
            return refuse(fs, -LINUX_EINVAL);
    }
    error = kernel_indexfs_init(&fs->index, &image_source, fs);
    return error ? refuse(fs, error) : 0;
}

// A bounded accelerator, never an identity check. Sample across each page for the
// first probe and compare every byte before emitting a reference. Collisions,
// allocation failure and unindexed pages simply take the normal snapshot path.
enum { IMAGE_PAGE = 4096, PAGE_PROBES = 8, MAX_PAGE_SLOTS = 1 << 20 };

static size_t page_hash(const unsigned char *data) {
    uint64_t h = 0;
    for (size_t i = 0; i < IMAGE_PAGE; i += 256) {
        uint64_t word;
        memcpy(&word, data + i, sizeof(word));
        h = (h ^ word) * UINT64_C(0x9e3779b97f4a7c15);
    }
    return (size_t)(h ^ (h >> 32));
}

void kernel_imagefs_index_pages(KernelImageFs *fs) {
    if (!fs->pinned || !fs->source.bytes || fs->page_offsets) return;
    // A fresh run has no standby preflight. Bind the immutable root while
    // mounting it, so the first freeze never hashes the entire pack.
    if (!fs->has_snapshot_identity) {
        KernelFsSnapshot identity = {0};
        if (source_snapshot(fs, &identity)) return;
    }
    if (fs->size < IMAGE_PAGE) return;
    size_t slots = 16;
    while (slots < fs->size / IMAGE_PAGE * 2 && slots < MAX_PAGE_SLOTS) slots *= 2;
    fs->page_offsets = calloc(slots, sizeof(size_t));
    if (!fs->page_offsets) return;
    // Bound indexing work even for images with overlapping file records.
    size_t budget = slots / 2;
    for (size_t i = 0; i < fs->count && budget; ++i) {
        Record file = record_at(fs, i);
        if (!is_type(file.mode, MODE_REGULAR)) continue;
        for (size_t j = 0; j < file.length / IMAGE_PAGE && budget; ++j, --budget) {
            size_t at = (size_t)file.offset + j * IMAGE_PAGE;
            const unsigned char *page = fs->source.bytes + at;
            size_t h = page_hash(page);
            for (size_t k = 0; k < PAGE_PROBES; ++k) {
                size_t *slot = &fs->page_offsets[(h + k) & (slots - 1)];
                if (!*slot) { *slot = at; break; }
                if (!memcmp(fs->source.bytes + *slot, page, IMAGE_PAGE)) break;
            }
        }
    }
    atomic_store_explicit(&fs->page_slots, slots, memory_order_release);
}

size_t kernel_imagefs_match_page(const KernelImageFs *fs, const void *data, size_t size) {
    if (!fs || !fs->pinned || size != IMAGE_PAGE) return 0;
    size_t slots = atomic_load_explicit(&fs->page_slots, memory_order_acquire);
    if (!slots) return 0;
    size_t h = page_hash(data);
    for (size_t k = 0; k < PAGE_PROBES; ++k) {
        size_t at = fs->page_offsets[(h + k) & (slots - 1)];
        if (!at || !memcmp(fs->source.bytes + at, data, size)) return at;
    }
    return 0;
}

void kernel_imagefs_destroy(KernelImageFs *fs) {
    free(fs->page_offsets);
    fs->page_offsets = NULL;
    fs->page_slots = 0;
    kernel_indexfs_destroy(&fs->index);
    free(fs->copy);
    fs->copy = NULL;
}

// ---- Block-cached KernelImageSource (43-lazy-snapshot-cos.md) -----------------------------------

static KernelImageBlockEntry *block_cache_find(KernelImageBlockCache *cache, uint64_t block_index) {
    size_t lo = 0, hi = cache->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cache->entries[mid].block_index < block_index) lo = mid + 1;
        else hi = mid;
    }
    if (lo < cache->count && cache->entries[lo].block_index == block_index) return &cache->entries[lo];
    return NULL;
}

static void block_cache_evict_lru(KernelImageBlockCache *cache, size_t incoming) {
    if (!cache->max_bytes) return;
    while (cache->count > 0 && cache->cached_bytes + incoming > cache->max_bytes) {
        size_t victim = 0;
        uint64_t oldest = cache->entries[0].stamp;
        for (size_t i = 1; i < cache->count; ++i) {
            if (cache->entries[i].stamp < oldest) {
                oldest = cache->entries[i].stamp;
                victim = i;
            }
        }
        cache->cached_bytes -= cache->entries[victim].valid_bytes;
        free(cache->entries[victim].data);
        if (victim + 1 < cache->count) {
            memmove(&cache->entries[victim], &cache->entries[victim + 1],
                    (cache->count - victim - 1) * sizeof(KernelImageBlockEntry));
        }
        cache->count--;
        cache->evictions++;
    }
}

static int block_cache_insert(KernelImageBlockCache *cache, uint64_t block_index, unsigned char *data, size_t valid) {
    block_cache_evict_lru(cache, valid);
    size_t lo = 0, hi = cache->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cache->entries[mid].block_index < block_index) lo = mid + 1;
        else hi = mid;
    }
    if (lo < cache->count && cache->entries[lo].block_index == block_index) {
        cache->entries[lo].stamp = ++cache->clock;
        free(data);
        return 0;
    }
    if (cache->count == cache->capacity) {
        size_t cap = cache->capacity ? cache->capacity * 2 : 32;
        KernelImageBlockEntry *grown = realloc(cache->entries, cap * sizeof(*grown));
        if (!grown) {
            free(data);
            return -LINUX_ENOMEM;
        }
        cache->entries = grown;
        cache->capacity = cap;
    }
    if (lo < cache->count) {
        memmove(&cache->entries[lo + 1], &cache->entries[lo],
                (cache->count - lo) * sizeof(KernelImageBlockEntry));
    }
    cache->entries[lo] = (KernelImageBlockEntry){
        .block_index = block_index,
        .data = data,
        .valid_bytes = valid,
        .stamp = ++cache->clock,
    };
    cache->count++;
    cache->cached_bytes += valid;
    return 0;
}

static int block_cache_read(void *context, uint64_t offset, void *out, size_t length) {
    KernelImageBlockCache *cache = context;
    if (!cache || !cache->read_range) return -LINUX_EIO;
    if (offset > cache->size || length > cache->size - offset) return -LINUX_EINVAL;
    unsigned char *dst = out;
    size_t done = 0;
    const size_t max_coalesce = 4u * 1024u * 1024u; // coalesce up to 4 MiB into 1 HTTP Range RTT
    while (done < length) {
        uint64_t pos = offset + done;
        uint64_t blk = pos / cache->block_size;
        size_t blk_off = (size_t)(pos % cache->block_size);
        size_t want = cache->block_size - blk_off;
        if (want > length - done) want = length - done;

        kernel_mutex_lock(&cache->lock);
        KernelImageBlockEntry *e = block_cache_find(cache, blk);
        if (e) {
            e->stamp = ++cache->clock;
            memcpy(dst + done, e->data + blk_off, want);
            kernel_mutex_unlock(&cache->lock);
            done += want;
            continue;
        }
        // Coalesce all contiguous missing blocks needed by [pos, offset + length) into ONE Range request.
        uint64_t end_blk = (offset + length - 1) / cache->block_size;
        uint64_t run_end = blk;
        while (run_end < end_blk && (run_end - blk + 1) * cache->block_size < max_coalesce) {
            if (block_cache_find(cache, run_end + 1)) break;
            ++run_end;
        }
        kernel_mutex_unlock(&cache->lock);

        uint64_t fetch_start = blk * cache->block_size;
        uint64_t fetch_end = (run_end + 1) * cache->block_size;
        if (fetch_end > cache->size) fetch_end = cache->size;
        size_t fetch_len = (size_t)(fetch_end - fetch_start);
        unsigned char *big = malloc(fetch_len);
        if (!big) return -LINUX_ENOMEM;
        int err = cache->read_range(cache->context, fetch_start, fetch_len, big);
        if (err < 0) {
            free(big);
            return err;
        }
        // Copy requested slice and populate each 64 KiB block into the cache.
        size_t run_want = (size_t)(fetch_end - pos);
        if (run_want > length - done) run_want = length - done;
        memcpy(dst + done, big + blk_off, run_want);
        for (uint64_t b = blk; b <= run_end; ++b) {
            size_t boff = (size_t)((b - blk) * cache->block_size);
            size_t blen = cache->block_size;
            if (boff + blen > fetch_len) blen = fetch_len - boff;
            unsigned char *piece = malloc(blen);
            if (!piece) {
                free(big);
                return -LINUX_ENOMEM;
            }
            memcpy(piece, big + boff, blen);
            kernel_mutex_lock(&cache->lock);
            err = block_cache_insert(cache, b, piece, blen);
            kernel_mutex_unlock(&cache->lock);
            if (err < 0) {
                free(big);
                return err;
            }
        }
        free(big);
        done += run_want;
    }
    return 0;
}

void kernel_image_block_cache_init(KernelImageBlockCache *cache, uint64_t total_size, size_t block_size,
                                   int (*read_range)(void *context, uint64_t offset, size_t length, void *out),
                                   void *context, KernelImageSource *out_source) {
    memset(cache, 0, sizeof(*cache));
    cache->read_range = read_range;
    cache->context = context;
    cache->size = total_size;
    cache->block_size = block_size ? block_size : 65536u;
    cache->max_bytes = KERNEL_IMAGE_CACHE_DEFAULT_MAX_BYTES;
    kernel_mutex_init(&cache->lock);
    *out_source = (KernelImageSource){
        .read = block_cache_read,
        .context = cache,
        .bytes = NULL,
        .size = total_size,
    };
}

void kernel_image_block_cache_set_limit(KernelImageBlockCache *cache, size_t max_bytes) {
    if (!cache) return;
    kernel_mutex_lock(&cache->lock);
    cache->max_bytes = max_bytes;
    block_cache_evict_lru(cache, 0);
    kernel_mutex_unlock(&cache->lock);
}

void kernel_image_block_cache_destroy(KernelImageBlockCache *cache) {
    if (!cache) return;
    for (size_t i = 0; i < cache->count; ++i) free(cache->entries[i].data);
    free(cache->entries);
    kernel_mutex_destroy(&cache->lock);
    memset(cache, 0, sizeof(*cache));
}
