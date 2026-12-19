// A host directory's listing (listing.h).

#include "listing.h"
#include "../linux_errno.h"

#include <stdlib.h>
#include <string.h>

enum { RECORD_HEADER = 19 }; // linux_dirent64: d_ino, d_off, d_reclen, d_type

static uint16_t record_length(const unsigned char *record) {
    uint16_t length;
    memcpy(&length, record + 16, sizeof(length));
    return length;
}

enum { DT_REG = 8, DT_LNK = 10, DT_SOCK = 12, DT_FIFO = 1 };

// What a host directory's batch shows the guest (core/fs/hostfs.h), only in a directory whose block
// says it may hold entries that are not literal (KERNEL_OWNER_DIR_NONLITERAL): a marker file's type
// (DT_FIFO, DT_SOCK, DT_LNK) for the regular files there, and no staging names (".vu~", which
// core/fs/namecodec.h keeps for the host's use). Elsewhere the batch stands as the host read it, and
// no record is read.
static int staging_name(const char *name) { return !strncmp(name, ".vu~", 4); }

static void host_entries(KernelListing *listing, const KernelListingSource *source, void *object) {
    size_t kept = 0;
    for (size_t offset = 0; offset + RECORD_HEADER < listing->length;) {
        unsigned char *record = listing->batch + offset;
        uint16_t length = record_length(record);
        if (length <= RECORD_HEADER || offset + length > listing->length) break;
        offset += length;
        const char *name = (const char *)record + RECORD_HEADER;
        int staging = staging_name(name);
        if (record[18] == DT_REG || staging) {
            if (!listing->nonliteral) {
                KernelOwner directory;
                listing->nonliteral = source->record(object, "", &directory) > 0 &&
                                              (directory.dir_flags & KERNEL_OWNER_DIR_NONLITERAL) ? 2 : 1;
            }
            if (listing->nonliteral == 2 && staging) continue;
            KernelOwner entry;
            if (listing->nonliteral == 2 && !staging && source->record(object, name, &entry) > 0) {
                if (entry.type == KERNEL_S_IFIFO) record[18] = DT_FIFO;
                else if (entry.type == KERNEL_S_IFSOCK) record[18] = DT_SOCK;
                else if (entry.type == KERNEL_S_IFLNK) record[18] = DT_LNK;
            }
        }
        if (kept != offset - length) memmove(listing->batch + kept, record, length);
        kept += length;
    }
    listing->length = kept;
}

int64_t kernel_listing_read(KernelListing *listing, const KernelListingSource *source, void *object, void *buffer,
                            size_t cap) {
    size_t used = 0;
    for (;;) {
        if (listing->cursor == listing->length) {
            // Records given out already: the guest asks again for more, as Linux's getdents may
            // return fewer than fit.
            if (used) break;
            if (!listing->batch && !(listing->batch = malloc(KERNEL_LISTING_BATCH))) return -LINUX_ENOMEM;
            // A shared position: no record is read ahead of the guest (cap holds no fewer).
            size_t ask = source->tell && cap < KERNEL_LISTING_BATCH ? cap : KERNEL_LISTING_BATCH;
            int64_t read = source->read(object, listing->batch, ask);
            if (read <= 0) return read;
            listing->length = (size_t)read;
            listing->cursor = 0;
            if (source->record) host_entries(listing, source, object);
            if (!listing->length) continue; // all of it staging names: the next batch
        }
        const unsigned char *record = listing->batch + listing->cursor;
        size_t left = listing->length - listing->cursor;
        uint16_t length = left > RECORD_HEADER ? record_length(record) : 0;
        if (length <= RECORD_HEADER || length > left) {
            listing->cursor = listing->length = 0; // not records: the host's answer is dropped
            return used ? (int64_t)used : -LINUX_EIO;
        }
        if (length > cap - used) {
            if (!used) return -LINUX_EINVAL; // the buffer cannot hold one record
            break;
        }
        memcpy((unsigned char *)buffer + used, record, length);
        memcpy(&listing->position, record + 8, sizeof(listing->position));
        used += length;
        listing->cursor += length;
    }
    return (int64_t)used;
}

int64_t kernel_listing_seek(KernelListing *listing, const KernelListingSource *source, void *object, int64_t offset,
                            int whence) {
    int64_t target;
    if (whence == 1 && source->tell && listing->cursor == listing->length) {
        // Another process may have moved the shared position since.
        int64_t now = source->tell(object);
        if (now < 0) return now;
        listing->position = now;
    }
    if (whence == 0) target = offset;
    else if (whence == 1 && offset == 0) return listing->position;
    else if (whence == 1 && !__builtin_add_overflow(listing->position, offset, &target)) {}
    else return -LINUX_EINVAL;
    if (target < 0) return -LINUX_EINVAL;
    // What was read ahead belongs to the old position; a rewind also shows names made since.
    listing->cursor = listing->length = 0;
    int error = source->seek(object, target);
    if (error) return error;
    listing->position = target;
    return target;
}

void kernel_listing_release(KernelListing *listing) {
    free(listing->batch);
    *listing = (KernelListing){0};
}

static int list_records(const unsigned char *buffer, size_t length,
                        int (*each)(void *, const char *, uint64_t, uint8_t), void *context) {
    for (size_t offset = 0; offset < length;) {
        const unsigned char *record = buffer + offset;
        if (length - offset <= RECORD_HEADER) return -LINUX_EIO;
        uint16_t size = record_length(record);
        if (size <= RECORD_HEADER || size > length - offset) return -LINUX_EIO;
        const char *name = (const char *)record + RECORD_HEADER;
        if (!memchr(name, 0, size - RECORD_HEADER)) return -LINUX_EIO;
        if (strcmp(name, ".") && strcmp(name, "..")) {
            uint64_t ino;
            memcpy(&ino, record, sizeof(ino));
            int error = each(context, name, ino, record[18]);
            if (error) return error;
        }
        offset += size;
    }
    return 0;
}

int kernel_fs_list_open(const GuestFdResource *directory,
                        int (*each)(void *context, const char *name, uint64_t ino, uint8_t type), void *context) {
    if (!directory->ops || !directory->ops->getdents) return -LINUX_ENOTDIR;
    unsigned char *buffer = malloc(KERNEL_LISTING_BATCH);
    if (!buffer) return -LINUX_ENOMEM;
    int error = 0;
    while (!error) {
        int64_t length = directory->ops->getdents(directory->metadata, buffer, KERNEL_LISTING_BATCH);
        if (length <= 0) {
            error = (int)length;
            break;
        }
        error = list_records(buffer, (size_t)length, each, context);
    }
    free(buffer);
    return error;
}

int kernel_fs_list(const KernelFsOps *ops, void *fs, KernelFsNode dir,
                   int (*each)(void *context, const char *name, uint64_t ino, uint8_t type), void *context) {
    if (ops->list_small) {
        unsigned char *records = malloc(KERNEL_LISTING_ONESHOT);
        if (records) {
            int64_t length = ops->list_small(fs, dir, records, KERNEL_LISTING_ONESHOT);
            int result = length > KERNEL_LISTING_ONESHOT ? -LINUX_EIO :
                         length < 0 ? (int)length : list_records(records, (size_t)length, each, context);
            free(records);
            // A callback can itself return EOVERFLOW. Never replay entries it has seen.
            if (length != -LINUX_EOVERFLOW) return result;
        }
    }
    KernelOpened opened = {0};
    int error = ops->open(fs, dir, "", KOPEN_RDONLY | KOPEN_DIRECTORY, 0, NULL, &opened);
    if (error) return error;
    error = kernel_fs_list_open(kernel_opened_resource(&opened), each, context);
    kernel_opened_release(&opened);
    return error;
}
