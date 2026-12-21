// Building blocks shared by the generated file systems of core/kernfs.h: generated files,
// directory listings and path-keyed directory nodes.

#include "kernfs.h"
#include "../abi_wire.h"
#include "../linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/snapshot/snapshot.h"
#include "core/fd/shared_status.h"
#include "core/instance/instance.h"
#include "core/task/task.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"

#include <stdio.h>
#include <stddef.h>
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

// ---- Generated text -----------------------------------------------------------------------------
//
// A generated file is the text made when it was opened (or first read), its offset and its status
// flags. They stay the process's until a second process holds the open description (fork,
// SCM_RIGHTS, an exec's handoff: KernelFileOps.share, .fork_prepare); then the text moves into an
// unnamed file of the instance's tmpfs (kernel_tmpfs_text_create), whose instance description keeps
// the offset and the flags for every holder, and the file reads through it. What the file is (its
// inode number, its file system and that file system's magic, a directory's path) never changes
// and goes with it: the receiver's file system makes the same file again (kernel_generated_adopt).
// Linux makes the text again at each read from the start; the text stays the one made at open,
// which is what the receiver of another process's /proc file can read at all (that process's
// memory is not its own) and what one offset can move through.

static struct Instance *current_instance(void) {
    return kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
}

int kernel_text_shared(const KernelGeneratedText *text) { return text->shared.ops != NULL; }

int64_t kernel_text_pread(KernelGeneratedText *text, void *buffer, size_t length, int64_t offset) {
    if (kernel_text_shared(text)) return text->shared.ops->pread(text->shared.metadata, buffer, length, offset);
    if (offset < 0) return -LINUX_EINVAL;
    if ((size_t)offset >= text->size || !length) return 0;
    size_t available = text->size - (size_t)offset;
    if (length > available) length = available;
    memcpy(buffer, text->data + offset, length);
    return (int64_t)length;
}

int64_t kernel_text_read(KernelGeneratedText *text, void *buffer, size_t length) {
    if (kernel_text_shared(text)) return text->shared.ops->read(text->shared.metadata, buffer, length, 0);
    int64_t count = kernel_text_pread(text, buffer, length, text->offset);
    if (count > 0) text->offset += count;
    return count;
}

int64_t kernel_text_lseek(KernelGeneratedText *text, int64_t offset, int whence) {
    if (kernel_text_shared(text)) return text->shared.ops->lseek(text->shared.metadata, offset, whence);
    int64_t base;
    if (whence == 0) base = 0;
    else if (whence == 1) base = text->offset;
    else if (whence == 2) base = (int64_t)text->size;
    else return -LINUX_EINVAL;
    int64_t next;
    if (__builtin_add_overflow(base, offset, &next) || next < 0) return -LINUX_EINVAL;
    text->offset = next;
    return next;
}

unsigned kernel_text_flags(const KernelGeneratedText *text) {
    return kernel_text_shared(text) ? (unsigned)text->shared.ops->get_flags(text->shared.metadata) : text->flags;
}

// The flags `settable` of `flags`, the rest as they are.
static int text_set_flags(KernelGeneratedText *text, unsigned flags, unsigned settable) {
    unsigned kept = kernel_text_flags(text) & ~settable;
    flags = kept | (flags & settable);
    if (kernel_text_shared(text)) return text->shared.ops->set_flags(text->shared.metadata, flags);
    text->flags = flags;
    return 0;
}

int kernel_text_set_flags(KernelGeneratedText *text, unsigned flags) { return text_set_flags(text, flags, KOPEN_NONBLOCK); }

int kernel_text_share(KernelGeneratedText *text, int create, KernelObjectId *id) {
    if (!kernel_text_shared(text)) {
        if (!create) return 0;
        int made = kernel_tmpfs_text_create(current_instance(), text->data, text->size, text->flags, text->offset,
                                            &text->shared, id);
        if (made <= 0) return made;
        free(text->data);
        text->data = NULL;
        if (text->wrapper && text->shared.ops->description_created)
            text->shared.ops->description_created(text->shared.metadata, text->wrapper);
    }
    return kernel_tmpfs_share_file(&text->shared, NULL, 0, id);
}

void kernel_text_created(KernelGeneratedText *text, GuestFileDescription *wrapper) {
    text->wrapper = wrapper;
    if (kernel_text_shared(text) && text->shared.ops->description_created)
        text->shared.ops->description_created(text->shared.metadata, wrapper);
}

int kernel_text_fork_prepare(KernelGeneratedText *text, int32_t child, int undo) {
    KernelObjectId id;
    int shared = undo ? kernel_text_shared(text) : kernel_text_share(text, 1, &id);
    return shared > 0 ? text->shared.ops->fork_prepare(text->shared.metadata, child, undo) : shared;
}

int kernel_text_after_fork(KernelGeneratedText *text, int in_child) {
    return kernel_text_shared(text) && text->shared.ops->after_fork
               ? text->shared.ops->after_fork(text->shared.metadata, in_child) : 0;
}

void kernel_text_close(KernelGeneratedText *text) {
    if (kernel_text_shared(text)) guest_resource_close(text->shared);
    free(text->data);
    *text = (KernelGeneratedText){0};
}

int kernel_text_adopt(KernelGeneratedText *text, struct Instance *instance, KernelObjectId id) {
    GuestFdResource shared;
    int error = kernel_tmpfs_adopt_description(instance, id, NULL, &shared);
    KernelStat status;
    if (!error && (error = shared.ops->stat(shared.metadata, &status))) guest_resource_close(shared);
    if (error) return error;
    *text = (KernelGeneratedText){.size = (size_t)status.size, .shared = shared};
    return 0;
}

// ---- Directories opened again by path ----------------------------------------------------------

// The start of such a directory's text; its path follows, with its terminating zero, in a text of
// DIRECTORY_TEXT bytes whatever the path's length, so that a holder that sends the description on
// writes it again in place (kernel_tmpfs_text_write, from `tag` on) and a reader reads it whole, old
// or new. `rewinds` counts the reads from position 0 (kernel_text_directory_mark): the holders'
// one memory of when the directory was last listed anew.
typedef struct {
    uint64_t rewinds;
    uint32_t tag; // DIRECTORY_TAG
    uint32_t path_length;
    uint64_t dev, ino;
    uint32_t path_only;
    uint32_t reserved;
    KernelStat status;
} DirectoryHeader;

enum { DIRECTORY_TAG = 0x33494456, DIRECTORY_TEXT = sizeof(DirectoryHeader) + KERNEL_PATH_MAX }; // "VDI3"

int kernel_text_share_directory(KernelGeneratedText *text, const char *path, const KernelDirectoryName *name,
                                int create, KernelObjectId *id) {
    int shared = kernel_text_shared(text);
    if (!create || (shared && !path)) return kernel_text_share(text, create, id);
    if (!path) return -LINUX_ESTALE; // nothing to name it by yet
    size_t length = strlen(path);
    if (length >= KERNEL_PATH_MAX) return -LINUX_ENAMETOOLONG;
    char *data = calloc(1, DIRECTORY_TEXT);
    if (!data) return -LINUX_ENOMEM;
    DirectoryHeader header = {.tag = DIRECTORY_TAG, .path_length = (uint32_t)length, .dev = name->dev,
                              .ino = name->ino, .path_only = name->path_only, .status = name->status};
    memcpy(data, &header, sizeof(header));
    memcpy(data + sizeof(header), path, length + 1);
    if (shared) {
        // Where it is now, for the processes that open it again from here on.
        const size_t kept = offsetof(DirectoryHeader, tag); // the count goes on
        int error = kernel_tmpfs_text_write(&text->shared, kept, data + kept, DIRECTORY_TEXT - kept);
        free(data);
        return error ? error : kernel_text_share(text, 1, id);
    }
    free(text->data);
    text->data = data;
    text->size = DIRECTORY_TEXT;
    shared = kernel_text_share(text, 1, id);
    if (shared <= 0) {
        free(text->data);
        text->data = NULL;
        text->size = 0;
    }
    return shared;
}

int kernel_text_adopt_directory(KernelGeneratedText *text, struct Instance *instance, KernelObjectId id, char *path,
                                size_t cap, KernelDirectoryName *name) {
    int error = kernel_text_adopt(text, instance, id);
    if (error) return error;
    char *data = text->size == DIRECTORY_TEXT ? malloc(DIRECTORY_TEXT) : NULL;
    DirectoryHeader header;
    // One read: the text as one holder wrote it last.
    if (!data || kernel_text_pread(text, data, DIRECTORY_TEXT, 0) != (int64_t)DIRECTORY_TEXT ||
        (memcpy(&header, data, sizeof(header)), header.tag != DIRECTORY_TAG) || header.path_length >= cap ||
        header.path_length >= KERNEL_PATH_MAX || data[sizeof(header) + header.path_length]) {
        free(data);
        kernel_text_close(text);
        return -LINUX_ESTALE;
    }
    memcpy(path, data + sizeof(header), header.path_length + 1);
    free(data);
    *name = (KernelDirectoryName){.dev = header.dev, .ino = header.ino, .path_only = header.path_only,
                                  .status = header.status};
    return 0;
}

int kernel_text_directory_set_flags(KernelGeneratedText *text, unsigned flags) {
    if (flags & KOPEN_DIRECT) return -LINUX_EINVAL;
    return text_set_flags(text, flags, KOPEN_APPEND | KOPEN_NONBLOCK | KOPEN_NOATIME);
}

unsigned kernel_directory_status_flags(uint64_t kflags) {
    if (kflags & KOPEN_PATH) return (unsigned)(kflags & (KOPEN_PATH | KOPEN_DIRECTORY | KOPEN_NOFOLLOW));
    const uint64_t at_open = KOPEN_CREAT | KOPEN_EXCL | KOPEN_NOCTTY | KOPEN_TRUNC | KOPEN_CLOEXEC;
    return (unsigned)(kflags & ~at_open) | KOPEN_LARGEFILE;
}

int kernel_directory_open_error(uint64_t kflags) {
    if (kflags & KOPEN_PATH) return 0;
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY || (kflags & (KOPEN_TRUNC | KOPEN_CREAT))) return -LINUX_EISDIR;
    return kflags & KOPEN_DIRECT ? -LINUX_EINVAL : 0;
}

int kernel_text_directory_mark(KernelGeneratedText *text, KernelDirectoryMark *out) {
    if (kernel_text_shared(text))
        return kernel_tmpfs_text_mark(&text->shared, offsetof(DirectoryHeader, rewinds), &out->position,
                                      &out->rewinds);
    *out = (KernelDirectoryMark){.position = text->offset}; // its process's alone: nobody else lists it
    return 0;
}

int kernel_text_move(KernelGeneratedText *text, KernelDirectoryMark *expected, int64_t next) {
    if (kernel_text_shared(text))
        return kernel_tmpfs_text_move(&text->shared, offsetof(DirectoryHeader, rewinds), &expected->position,
                                      &expected->rewinds, next);
    if (next < 0) return -LINUX_EINVAL;
    if (text->offset != expected->position || expected->rewinds) {
        *expected = (KernelDirectoryMark){.position = text->offset};
        return 0;
    }
    text->offset = next;
    return 1;
}

// ---- Generated files --------------------------------------------------------------------------

typedef struct {
    KernelGeneratedText text;
    uint64_t ino;
    int64_t fs_magic;
    const KernelFsOps *fs_ops; // the file system that made it (KernelFsOps.owns), or NULL
    const void *fs;
    char *path; // where in it, without the leading slash (kernel_blob_name), or NULL
} Blob;

#define BLOB_MODE 0100444u

static int64_t blob_pread(void *object, void *buffer, size_t length, int64_t offset) {
    return kernel_text_pread(&((Blob *)object)->text, buffer, length, offset);
}

static int64_t blob_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    return kernel_text_read(&((Blob *)object)->text, buffer, length);
}

// A file with no write method, as vfs_write finds it: EINVAL.
static int64_t blob_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)object; (void)buffer; (void)length; (void)open_flags;
    return -LINUX_EINVAL;
}

// A /proc file is one of Linux's seq_files, whose seq_lseek takes SEEK_SET and SEEK_CUR only: its
// end is not known before it is read. A /sys attribute (kernfs) has generic_file_llseek's end.
static int64_t blob_lseek(void *object, int64_t offset, int whence) {
    Blob *blob = object;
    if (whence == 2 && blob->fs_magic == LINUX_PROC_SUPER_MAGIC) return -LINUX_EINVAL;
    return kernel_text_lseek(&blob->text, offset, whence);
}

static int blob_get_flags(void *object) { return (int)kernel_text_flags(&((Blob *)object)->text); }

static int blob_set_flags(void *object, unsigned flags) { return kernel_text_set_flags(&((Blob *)object)->text, flags); }

static int blob_stat(void *object, KernelStat *out) {
    Blob *blob = object;
    memset(out, 0, sizeof(*out));
    out->ino = blob->ino;
    out->mode = BLOB_MODE;
    out->nlink = 1; // root's, as the kernel's files are
    out->size = (int64_t)blob->text.size;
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
    kernel_text_close(&blob->text);
    free(blob->path);
    free(blob);
}

static int blob_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    Blob *blob = object;
    if (!blob->fs_ops) return 0; // no file system makes it again elsewhere
    *identity = blob->ino;
    return kernel_text_share(&blob->text, create, id);
}

static void blob_description_created(void *object, GuestFileDescription *wrapper) {
    kernel_text_created(&((Blob *)object)->text, wrapper);
}

static int blob_fork_prepare(void *object, int32_t child, int undo) {
    Blob *blob = object;
    return blob->fs_ops ? kernel_text_fork_prepare(&blob->text, child, undo) : 0;
}

static int blob_after_fork(void *object, int in_child) { return kernel_text_after_fork(&((Blob *)object)->text, in_child); }

// Snapshot: a generated file is the text it was generated with when it was opened, which a
// restore gives back as it was, read as far as it was (procfs, sysfs, the /etc identity files).
int kernel_text_snapshot(KernelGeneratedText *text, uint64_t ino, int64_t fs_magic, SnapshotWriter *out) {
    char *bytes = malloc(text->size ? text->size : 1);
    if (!bytes) return -LINUX_ENOMEM;
    int64_t read = kernel_text_pread(text, bytes, text->size, 0);
    int64_t offset = kernel_text_lseek(text, 0, 1);
    int error = read < 0 ? (int)read : read != (int64_t)text->size ? -LINUX_EIO : offset < 0 ? (int)offset : 0;
    if (!error) {
        snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_GENERATED);
        snapshot_put_u64(out, ino);
        snapshot_put_u64(out, (uint64_t)fs_magic);
        snapshot_put_u32(out, kernel_text_flags(text));
        snapshot_put_u64(out, (uint64_t)offset);
        snapshot_put_u64(out, text->size);
        snapshot_put_bytes(out, bytes, text->size);
    }
    free(bytes);
    return error;
}

static int blob_snapshot(void *object, SnapshotWriter *out) {
    Blob *blob = object;
    return kernel_text_snapshot(&blob->text, blob->ino, blob->fs_magic, out);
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
    *blob = (Blob){.text = {.data = data, .size = (size_t)size, .offset = offset, .flags = open_flags}, .ino = ino,
                   .fs_magic = fs_magic};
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
    .no_fasync = 1,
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
    .description_created = blob_description_created,
    .fork_prepare = blob_fork_prepare,
    .after_fork = blob_after_fork,
    .share = blob_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .close = blob_close,
};

int kernel_blob_open(const KernelFsOps *fs_ops, const void *fs, char *data, size_t size, uint64_t ino,
                     int64_t fs_magic, uint64_t kflags, KernelOpened *out) {
    int error = 0;
    // Its mode is root's 0444 (blob_stat), which generic_permission lets a writer past only with
    // CAP_DAC_OVERRIDE; such an open succeeds, and its writes fail (blob_write).
    if ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY && !(kflags & KOPEN_PATH) &&
        (!kernel_current || kernel_cred_permission(kernel_cred_current(), BLOB_MODE, 0, 0, KERNEL_MAY_WRITE)))
        error = -LINUX_EACCES;
    else if (kflags & KOPEN_DIRECTORY) error = -LINUX_ENOTDIR;
    Blob *blob = error ? NULL : calloc(1, sizeof(*blob));
    if (!error && !blob) error = -LINUX_ENOMEM;
    if (error) {
        free(data);
        return error;
    }
    *blob = (Blob){
        .text = {.data = data, .size = size,
                 .flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_PATH))},
        .ino = ino,
        .fs_magic = fs_magic,
        .fs_ops = fs_ops,
        .fs = fs,
    };
    *out = (KernelOpened){.resource = {.metadata = blob, .kind = GUEST_FILE_KERNEL, .ops = &blob_ops}};
    return 0;
}

// A generated directory: its entries and how far a reader is, the process's until a second process
// holds the open description; then its entries, after a header that says what the directory is,
// are the text of the instance's (as a generated file's, "Generated text"), and the position is
// the text's offset: a record's start.
typedef struct {
    KernelDirEntry *entries; // until shared
    size_t count;
    size_t position; // until shared
    uintptr_t tag;
    uint32_t owner[2];
    uint64_t subject; // what it stands for, which its path does not say (kernel_listing_subject)
    uint64_t ino;
    int64_t fs_magic;
    const KernelFsOps *fs_ops; // the file system that made it (KernelFsOps.owns), or NULL
    const void *fs;            // what kernel_generated_node_of answers for
    char *path;
    KernelGeneratedText text; // flags; once shared, everything that moves
    size_t base;              // where the entries start in the text
} Listing;

// The shared text: this header, the path (NUL-terminated, padded to 8 bytes), the entries.
typedef struct {
    uint64_t tag;
    uint64_t subject;
    uint32_t owner[2];
    uint32_t count, path_length;
} ListingHeader;

static size_t listing_base(size_t path_length) {
    return sizeof(ListingHeader) + ((path_length + 1 + 7) & ~(size_t)7);
}

static int64_t listing_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)object; (void)buffer; (void)length; (void)open_flags;
    return -LINUX_EISDIR;
}

// The entry at `index`, from wherever the entries are: 1, 0 past the last, or a negative errno.
static int listing_entry(Listing *listing, size_t index, KernelDirEntry *out) {
    if (index >= listing->count) return 0;
    if (!kernel_text_shared(&listing->text)) {
        *out = listing->entries[index];
        return 1;
    }
    int64_t read = kernel_text_pread(&listing->text, out, sizeof(*out), (int64_t)(listing->base + index * sizeof(*out)));
    return read == (int64_t)sizeof(*out) ? 1 : read < 0 ? (int)read : -LINUX_EIO;
}

static int64_t listing_tell(Listing *listing) {
    if (!kernel_text_shared(&listing->text)) return (int64_t)listing->position;
    int64_t offset = kernel_text_lseek(&listing->text, 0, 1);
    return offset < 0 ? offset : (offset - (int64_t)listing->base) / (int64_t)sizeof(KernelDirEntry);
}

static int64_t listing_move(Listing *listing, size_t position) {
    if (!kernel_text_shared(&listing->text)) {
        listing->position = position;
        return (int64_t)position;
    }
    int64_t offset = kernel_text_lseek(&listing->text, (int64_t)(listing->base + position * sizeof(KernelDirEntry)), 0);
    return offset < 0 ? offset : (int64_t)position;
}

static int64_t listing_getdents(void *object, void *buffer, size_t capacity) {
    Listing *listing = object;
    int64_t at = listing_tell(listing);
    if (at < 0) return at;
    size_t position = (size_t)at, written = 0;
    KernelDirEntry entry;
    int found;
    while ((found = listing_entry(listing, position, &entry)) > 0) {
        size_t record = kernel_dirent64((uint8_t *)buffer + written, capacity - written, entry.ino,
                                        (int64_t)(position + 1), entry.type, entry.name);
        if (!record) {
            if (!written) return -LINUX_EINVAL;
            break;
        }
        written += record;
        ++position;
    }
    if (found < 0 && !written) return found;
    int64_t moved = listing_move(listing, position);
    return moved < 0 ? moved : (int64_t)written;
}

// A generated directory's size is 0 (listing_stat), so SEEK_END is SEEK_SET, as Linux's
// generic_file_llseek has it for /proc and /sys directories.
static int64_t listing_lseek(void *object, int64_t offset, int whence) {
    Listing *listing = object;
    if (whence == 2) whence = 0;
    if (whence == 0 && offset >= 0 && (uint64_t)offset <= listing->count) return listing_move(listing, (size_t)offset);
    if (whence == 1 && offset == 0) return listing_tell(listing);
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

static int listing_get_flags(void *object) { return (int)kernel_text_flags(&((Listing *)object)->text); }

static int listing_set_flags(void *object, unsigned flags) {
    return kernel_text_set_flags(&((Listing *)object)->text, flags);
}

static void listing_close(void *object) {
    Listing *listing = object;
    kernel_text_close(&listing->text);
    free(listing->entries);
    free(listing->path);
    free(listing);
}

enum { GENERATED_DIRECTORY = 1ull << 63 }; // the identity of a generated directory: its inode number and this

// The entries move into the text (see above).
static int listing_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    Listing *listing = object;
    if (!listing->fs_ops) return 0;
    *identity = listing->ino | GENERATED_DIRECTORY;
    if (!kernel_text_shared(&listing->text) && create) {
        size_t path_length = strlen(listing->path), base = listing_base(path_length);
        size_t size = base + listing->count * sizeof(KernelDirEntry);
        unsigned char *text = calloc(1, size);
        if (!text) return -LINUX_ENOMEM;
        ListingHeader header = {.tag = listing->tag, .subject = listing->subject,
                                .owner = {listing->owner[0], listing->owner[1]},
                                .count = (uint32_t)listing->count, .path_length = (uint32_t)path_length};
        memcpy(text, &header, sizeof(header));
        memcpy(text + sizeof(header), listing->path, path_length);
        memcpy(text + base, listing->entries, listing->count * sizeof(KernelDirEntry));
        listing->text.data = (char *)text;
        listing->text.size = size;
        listing->text.offset = (int64_t)(base + listing->position * sizeof(KernelDirEntry));
        listing->base = base;
        int shared = kernel_text_share(&listing->text, 1, id);
        if (shared <= 0) {
            free(listing->text.data);
            listing->text.data = NULL;
            listing->text.size = 0;
            return shared;
        }
        free(listing->entries);
        listing->entries = NULL;
        return shared;
    }
    return kernel_text_share(&listing->text, create, id);
}

static void listing_description_created(void *object, GuestFileDescription *wrapper) {
    kernel_text_created(&((Listing *)object)->text, wrapper);
}

static int listing_fork_prepare(void *object, int32_t child, int undo) {
    Listing *listing = object;
    if (!listing->fs_ops) return 0;
    KernelObjectId id;
    uint64_t identity;
    int shared = undo ? kernel_text_shared(&listing->text) : listing_share(listing, 1, &id, &identity);
    return shared > 0 ? kernel_text_fork_prepare(&listing->text, child, undo) : shared;
}

static int listing_after_fork(void *object, int in_child) {
    return kernel_text_after_fork(&((Listing *)object)->text, in_child);
}

static const KernelFileOps listing_ops = {
    .no_fasync = 1,
    .concurrent = 1,
    .atomic_position = position_in_object,
    .scope = KSCOPE_PROCESS,
    .read = listing_read,
    .getdents = listing_getdents,
    .lseek = listing_lseek,
    .poll_mask = always_ready,
    .get_flags = listing_get_flags,
    .set_flags = listing_set_flags,
    .stat = listing_stat,
    .statfs = listing_statfs,
    .description_created = listing_description_created,
    .fork_prepare = listing_fork_prepare,
    .after_fork = listing_after_fork,
    .share = listing_share,
    .remade_by = KERNEL_REMADE_BY_MOUNT,
    .close = listing_close,
};

int kernel_listing_open(const KernelFsOps *fs_ops, const void *fs, const char *path, KernelDirEntry *entries,
                        size_t count, uint64_t ino, int64_t fs_magic, uint64_t kflags, KernelOpened *out) {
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
        .fs_ops = fs_ops,
        .fs = fs,
        .path = copy,
        .text.flags = KOPEN_RDONLY | KOPEN_DIRECTORY | (unsigned)(kflags & (KOPEN_NONBLOCK | KOPEN_PATH)),
    };
    *out = (KernelOpened){.resource = {.metadata = listing, .kind = GUEST_FILE_KERNEL, .ops = &listing_ops}};
    return 0;
}

// A shared directory another process sent: what its text's header says it is.
static int listing_adopt(const KernelFsOps *fs_ops, const void *fs, struct Instance *instance, KernelObjectId id,
                         uint64_t ino, int64_t fs_magic, GuestFdResource *out) {
    Listing *listing = calloc(1, sizeof(*listing));
    if (!listing) return -LINUX_ENOMEM;
    int error = kernel_text_adopt(&listing->text, instance, id);
    ListingHeader header;
    if (!error && kernel_text_pread(&listing->text, &header, sizeof(header), 0) != (int64_t)sizeof(header))
        error = -LINUX_ESTALE;
    size_t base = error ? 0 : listing_base(header.path_length);
    if (!error && (header.path_length >= KERNEL_PATH_MAX ||
                   base + (size_t)header.count * sizeof(KernelDirEntry) != listing->text.size))
        error = -LINUX_ESTALE;
    char *path = error ? NULL : malloc(header.path_length + 1);
    if (!error && !path) error = -LINUX_ENOMEM;
    if (!error && kernel_text_pread(&listing->text, path, header.path_length + 1, sizeof(header)) !=
                      (int64_t)header.path_length + 1)
        error = -LINUX_ESTALE;
    if (error) {
        free(path);
        kernel_text_close(&listing->text);
        free(listing);
        return error;
    }
    path[header.path_length] = 0;
    listing->count = header.count;
    listing->tag = (uintptr_t)header.tag;
    listing->subject = header.subject;
    listing->owner[0] = header.owner[0];
    listing->owner[1] = header.owner[1];
    listing->ino = ino;
    listing->fs_magic = fs_magic;
    listing->fs_ops = fs_ops;
    listing->fs = fs;
    listing->path = path;
    listing->base = base;
    *out = (GuestFdResource){.metadata = listing, .kind = GUEST_FILE_KERNEL, .ops = &listing_ops};
    return 0;
}

void kernel_listing_tag(KernelOpened *opened, uintptr_t tag, uint32_t uid, uint32_t gid) {
    Listing *listing = opened->resource.metadata;
    listing->tag = tag;
    listing->owner[0] = uid;
    listing->owner[1] = gid;
}

void kernel_listing_subject(KernelOpened *opened, uint64_t subject) {
    ((Listing *)opened->resource.metadata)->subject = subject;
}

uint64_t kernel_listing_subject_of(const GuestFdResource *file) {
    return file->ops == &listing_ops ? ((const Listing *)file->metadata)->subject : 0;
}

int kernel_generated_owns(const KernelFsOps *fs_ops, const void *fs, const GuestFdResource *file) {
    // A file system of no state (fs NULL: sysfs, tracefs) makes the same files in each of its mounts.
    if (file->ops == &blob_ops) {
        const Blob *blob = file->metadata;
        return blob->fs_ops == fs_ops && (!fs || blob->fs == fs);
    }
    if (file->ops == &listing_ops) {
        const Listing *listing = file->metadata;
        return listing->fs_ops == fs_ops && (!fs || listing->fs == fs);
    }
    return 0;
}

void kernel_blob_name(KernelOpened *opened, const char *path) {
    GuestFdResource *file = &opened->resource;
    if (file->ops != &blob_ops) return;
    Blob *blob = file->metadata;
    free(blob->path);
    blob->path = strdup(path);
}

int kernel_blob_describe(const KernelFsOps *fs_ops, const void *fs, const GuestFdResource *file, char *out,
                         size_t cap) {
    if (file->ops != &blob_ops || !kernel_generated_owns(fs_ops, fs, file)) return -LINUX_ENOENT;
    const Blob *blob = file->metadata;
    if (!blob->path) return -LINUX_ENOENT;
    int length = snprintf(out, cap, "/%s", blob->path);
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

int kernel_blob_claim(GuestFdResource *file, const KernelFsOps *fs_ops, const void *fs, int64_t *fs_magic) {
    if (file->ops != &blob_ops) return 0;
    Blob *blob = file->metadata;
    if (blob->fs_ops) return 0;
    blob->fs_ops = fs_ops;
    blob->fs = fs;
    if (fs_magic) *fs_magic = blob->fs_magic;
    return 1;
}

int kernel_generated_adopt(const KernelFsOps *fs_ops, const void *fs, struct Instance *instance, KernelObjectId id,
                           uint64_t identity, int64_t fs_magic, GuestFdResource *out) {
    if (identity & GENERATED_DIRECTORY)
        return listing_adopt(fs_ops, fs, instance, id, identity & ~GENERATED_DIRECTORY, fs_magic, out);
    uint64_t ino = identity;
    Blob *blob = calloc(1, sizeof(*blob));
    if (!blob) return -LINUX_ENOMEM;
    int error = kernel_text_adopt(&blob->text, instance, id);
    if (error) {
        free(blob);
        return error;
    }
    blob->ino = ino;
    blob->fs_magic = fs_magic;
    blob->fs_ops = fs_ops;
    blob->fs = fs;
    *out = (GuestFdResource){.metadata = blob, .kind = GUEST_FILE_KERNEL, .ops = &blob_ops};
    return 0;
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

int kernel_generated_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    if (file->kind != GUEST_FILE_KERNEL || file->ops != &listing_ops) return -LINUX_ENOENT;
    const Listing *listing = file->metadata;
    if (listing->fs != fs) return -LINUX_ENOENT;
    int length = snprintf(out, cap, "/%s", listing->path);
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
