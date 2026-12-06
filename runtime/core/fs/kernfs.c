// Building blocks shared by the generated file systems of core/kernfs.h: generated files,
// directory listings and path-keyed directory nodes.

#include "kernfs.h"
#include "../abi_wire.h"
#include "../errno_map.h"
#include "core/fd/fd_events.h"
#include "core/snapshot/snapshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { DIRENT_HEADER = 19 };

size_t kernel_dirent64(void *buffer, size_t cap, uint64_t ino, int64_t next_offset, uint8_t type,
                       const char *name) {
    size_t length = strlen(name);
    size_t record = (DIRENT_HEADER + length + 1 + 7) & ~(size_t)7;
    if (record > cap) return 0;
    uint8_t *p = buffer;
    memset(p, 0, record);
    uint16_t record16 = (uint16_t)record;
    memcpy(p + 0, &ino, 8);
    memcpy(p + 8, &next_offset, 8);
    memcpy(p + 16, &record16, 2);
    p[18] = type;
    memcpy(p + DIRENT_HEADER, name, length);
    return record;
}

uint8_t kernel_dirent_type(uint32_t mode) {
    // Linux's DT_* are the file type bits of st_mode, shifted down.
    return (uint8_t)((mode >> 12) & 017);
}

static uint32_t always_ready(void *object) {
    (void)object;
    return GUEST_EVENT_DEFAULT_POLL;
}

static void generated_statfs(KernelStatfs *out, int64_t fs_magic) {
    memset(out, 0, sizeof(*out));
    out->f_type = fs_magic;
    out->f_bsize = 4096;
    out->f_frsize = 4096;
    out->f_namelen = 255;
}

// ---- Generated files --------------------------------------------------------------------------

typedef struct {
    char *data;
    size_t size;
    int64_t offset;
    uint64_t ino;
    int64_t fs_magic;
    unsigned open_flags;
} Blob;

static int64_t blob_pread(void *object, void *buffer, size_t length, int64_t offset) {
    Blob *blob = object;
    if (offset < 0) return -LINUX_EINVAL;
    if ((size_t)offset >= blob->size || !length) return 0;
    size_t available = blob->size - (size_t)offset;
    if (length > available) length = available;
    memcpy(buffer, blob->data + offset, length);
    return (int64_t)length;
}

static int64_t blob_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    Blob *blob = object;
    int64_t count = blob_pread(object, buffer, length, blob->offset);
    if (count > 0) blob->offset += count;
    return count;
}

static int64_t blob_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)object; (void)buffer; (void)length; (void)open_flags;
    return -LINUX_EACCES;
}

static int64_t blob_lseek(void *object, int64_t offset, int whence) {
    Blob *blob = object;
    int64_t base;
    if (whence == 0) base = 0;
    else if (whence == 1) base = blob->offset;
    else if (whence == 2) base = (int64_t)blob->size;
    else return -LINUX_EINVAL;
    int64_t next;
    if (__builtin_add_overflow(base, offset, &next) || next < 0) return -LINUX_EINVAL;
    blob->offset = next;
    return next;
}

static int blob_get_flags(void *object) { return (int)((Blob *)object)->open_flags; }

static int blob_set_flags(void *object, unsigned flags) {
    Blob *blob = object;
    blob->open_flags = (blob->open_flags & KOPEN_ACCMODE) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static int blob_stat(void *object, KernelStat *out) {
    Blob *blob = object;
    memset(out, 0, sizeof(*out));
    out->ino = blob->ino;
    out->mode = 0100444u;
    out->nlink = 1; // root's, as the kernel's files are
    out->size = (int64_t)blob->size;
    out->blksize = 4096;
    out->blocks = (out->size + 511) / 512;
    return 0;
}

static int blob_statfs(void *object, KernelStatfs *out) {
    generated_statfs(out, ((Blob *)object)->fs_magic);
    return 0;
}

static void blob_close(void *object) {
    Blob *blob = object;
    free(blob->data);
    free(blob);
}

// Snapshot: a generated file is the text it was generated with when it was opened, which a
// restore gives back as it was, read as far as it was (procfs, sysfs, the /etc identity files).
static int blob_snapshot(void *object, SnapshotWriter *out) {
    Blob *blob = object;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_GENERATED);
    snapshot_put_u64(out, blob->ino);
    snapshot_put_u64(out, (uint64_t)blob->fs_magic);
    snapshot_put_u32(out, blob->open_flags);
    snapshot_put_u64(out, (uint64_t)blob->offset);
    snapshot_put_u64(out, blob->size);
    snapshot_put_bytes(out, blob->data, blob->size);
    return 0;
}

static const KernelFileOps blob_ops;

static int blob_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version; // its only version so far
    (void)restore;
    uint64_t ino = snapshot_get_u64(in);
    int64_t fs_magic = (int64_t)snapshot_get_u64(in);
    unsigned open_flags = snapshot_get_u32(in);
    int64_t offset = (int64_t)snapshot_get_u64(in);
    uint64_t size = snapshot_get_u64(in);
    const void *bytes = size <= in->size - in->position ? snapshot_get_view(in, (size_t)size) : NULL;
    if (in->error || !bytes || offset < 0) return -LINUX_EINVAL;
    Blob *blob = calloc(1, sizeof(*blob));
    char *data = malloc(size ? (size_t)size : 1);
    if (!blob || !data) {
        free(blob);
        free(data);
        return -LINUX_ENOMEM;
    }
    memcpy(data, bytes, (size_t)size);
    *blob = (Blob){.data = data, .size = (size_t)size, .offset = offset, .ino = ino, .fs_magic = fs_magic,
                   .open_flags = open_flags};
    *out = (GuestFdResource){.metadata = blob, .kind = GUEST_FILE_KERNEL, .ops = &blob_ops};
    return 0;
}

const KernelSnapshotFileKind kernel_generated_snapshot_kind = {KERNEL_SNAPSHOT_FILE_GENERATED, 0, blob_restore, NULL};

// A blob's offset and a listing's position are fields of the object, under no lock of their own:
// core/ moves them one call at a time per description (KernelFileOps.atomic_position).
static unsigned position_in_object(void *object) {
    (void)object;
    return KERNEL_POSITION_ATOMIC;
}

static const KernelFileOps blob_ops = {
    .concurrent = 1,
    .atomic_position = position_in_object,
    .scope = KSCOPE_PROCESS,
    .snapshot = blob_snapshot,
    .read = blob_read,
    .write = blob_write,
    .pread = blob_pread,
    .lseek = blob_lseek,
    .poll_mask = always_ready,
    .get_flags = blob_get_flags,
    .set_flags = blob_set_flags,
    .stat = blob_stat,
    .statfs = blob_statfs,
    .close = blob_close,
};

int kernel_blob_open(char *data, size_t size, uint64_t ino, int64_t fs_magic, uint64_t kflags,
                     KernelOpened *out) {
    int error = 0;
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH)) error = -LINUX_EACCES;
    else if (kflags & KOPEN_DIRECTORY) error = -LINUX_ENOTDIR;
    Blob *blob = error ? NULL : calloc(1, sizeof(*blob));
    if (!error && !blob) error = -LINUX_ENOMEM;
    if (error) {
        free(data);
        return error;
    }
    *blob = (Blob){
        .data = data,
        .size = size,
        .ino = ino,
        .fs_magic = fs_magic,
        .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_PATH)),
    };
    *out = (KernelOpened){.resource = {.metadata = blob, .kind = GUEST_FILE_KERNEL, .ops = &blob_ops}};
    return 0;
}

// ---- Directory listings -----------------------------------------------------------------------

typedef struct {
    KernelDirEntry *entries;
    uintptr_t tag;
    uint32_t owner[2];
    size_t count;
    size_t position;
    uint64_t ino;
    int64_t fs_magic;
    unsigned open_flags;
    const void *fs;
    char *path;
} Listing;

static int64_t listing_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)object; (void)buffer; (void)length; (void)open_flags;
    return -LINUX_EISDIR;
}

static int64_t listing_getdents(void *object, void *buffer, size_t capacity) {
    Listing *listing = object;
    size_t written = 0;
    while (listing->position < listing->count) {
        const KernelDirEntry *entry = &listing->entries[listing->position];
        size_t record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, entry->ino,
                                        (int64_t)(listing->position + 1), entry->type, entry->name);
        if (!record) return written ? (int64_t)written : -LINUX_EINVAL;
        written += record;
        ++listing->position;
    }
    return (int64_t)written;
}

static int64_t listing_lseek(void *object, int64_t offset, int whence) {
    Listing *listing = object;
    if (whence == 0 && offset >= 0 && (uint64_t)offset <= listing->count) {
        listing->position = (size_t)offset;
        return offset;
    }
    if (whence == 1 && offset == 0) return (int64_t)listing->position;
    return -LINUX_EINVAL;
}

static int listing_stat(void *object, KernelStat *out) {
    Listing *listing = object;
    memset(out, 0, sizeof(*out));
    out->ino = listing->ino;
    out->mode = 0040555u;
    out->nlink = 2;
    out->blksize = 4096;
    return 0;
}

static int listing_statfs(void *object, KernelStatfs *out) {
    generated_statfs(out, ((Listing *)object)->fs_magic);
    return 0;
}

static int listing_get_flags(void *object) { return (int)((Listing *)object)->open_flags; }

static void listing_close(void *object) {
    Listing *listing = object;
    free(listing->entries);
    free(listing->path);
    free(listing);
}

static const KernelFileOps listing_ops = {
    .concurrent = 1,
    .atomic_position = position_in_object,
    .scope = KSCOPE_PROCESS,
    .read = listing_read,
    .getdents = listing_getdents,
    .lseek = listing_lseek,
    .poll_mask = always_ready,
    .get_flags = listing_get_flags,
    .stat = listing_stat,
    .statfs = listing_statfs,
    .close = listing_close,
};

int kernel_listing_open(const void *fs, const char *path, KernelDirEntry *entries, size_t count, uint64_t ino,
                        int64_t fs_magic, uint64_t kflags, KernelOpened *out) {
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH)) {
        free(entries);
        return -LINUX_EISDIR;
    }
    Listing *listing = calloc(1, sizeof(*listing));
    char *copy = listing ? strdup(path) : NULL;
    if (!copy) {
        free(listing);
        free(entries);
        return -LINUX_ENOMEM;
    }
    *listing = (Listing){
        .entries = entries,
        .count = count,
        .ino = ino,
        .fs_magic = fs_magic,
        .open_flags = KOPEN_RDONLY | KOPEN_DIRECTORY | (unsigned)(kflags & (KOPEN_NONBLOCK | KOPEN_PATH)),
        .fs = fs,
        .path = copy,
    };
    *out = (KernelOpened){.resource = {.metadata = listing, .kind = GUEST_FILE_KERNEL, .ops = &listing_ops}};
    return 0;
}

void kernel_listing_tag(KernelOpened *opened, uintptr_t tag, uint32_t uid, uint32_t gid) {
    Listing *listing = opened->resource.metadata;
    listing->tag = tag;
    listing->owner[0] = uid;
    listing->owner[1] = gid;
}

// ---- Path-keyed directory nodes ---------------------------------------------------------------

static const char *node_path(KernelFsNode node) {
    return node.handle ? (const char *)node.handle : "";
}

int kernel_generated_path(KernelFsNode dir, const char *path, char *out, size_t cap) {
    const char *base = node_path(dir);
    int length = snprintf(out, cap, "%s%s%s", base, *base && *path ? "/" : "", path);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

int kernel_generated_describe(void *fs, KernelFsNode node, char *out, size_t cap) {
    (void)fs;
    int length = snprintf(out, cap, "/%s", node_path(node));
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

int kernel_generated_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    if (file->kind != GUEST_FILE_KERNEL || file->ops != &listing_ops) return -LINUX_ENOTDIR;
    const Listing *listing = file->metadata;
    if (listing->fs != fs) return -LINUX_ENOTDIR;
    char *copy = NULL;
    if (*listing->path || listing->tag) {
        size_t length = strlen(listing->path) + 1;
        copy = malloc(length + (listing->tag ? sizeof(listing->tag) + sizeof(listing->owner) : 0));
        if (!copy) return -LINUX_ENOMEM;
        memcpy(copy, listing->path, length);
        if (listing->tag) {
            memcpy(copy + length, &listing->tag, sizeof(listing->tag));
            memcpy(copy + length + sizeof(listing->tag), listing->owner, sizeof(listing->owner));
        }
    }
    *out = (KernelFsNode){.handle = (uintptr_t)copy, .aux = listing->tag != 0};
    return 0;
}

uintptr_t kernel_generated_node_tag(KernelFsNode node) {
    if (!node.aux || !node.handle) return 0;
    const char *path = node_path(node);
    uintptr_t tag;
    memcpy(&tag, path + strlen(path) + 1, sizeof(tag));
    return tag;
}

void kernel_generated_node_owner(KernelFsNode node, uint32_t *uid, uint32_t *gid) {
    if (!node.aux || !node.handle) return;
    const char *path = node_path(node);
    uint32_t owner[2];
    memcpy(owner, path + strlen(path) + 1 + sizeof(uintptr_t), sizeof(owner));
    *uid = owner[0];
    *gid = owner[1];
}

void kernel_generated_node_release(void *fs, KernelFsNode node) {
    (void)fs;
    free((void *)node.handle);
}
