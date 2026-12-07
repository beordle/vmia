// A host directory's listing (listing.h).

#include "listing.h"
#include "../errno_map.h"

#include <stdlib.h>
#include <string.h>

enum { RECORD_HEADER = 19 }; // linux_dirent64: d_ino, d_off, d_reclen, d_type

static uint16_t record_length(const unsigned char *record) {
    uint16_t length;
    memcpy(&length, record + 16, sizeof(length));
    return length;
}

enum { DT_REG = 8, DT_LNK = 10, DT_SOCK = 12, DT_FIFO = 1 };

// The d_type of a marker file (core/fs/hostfs.h) in a batch the host read: only in a directory whose
// block says it may hold one, and only for the regular files there.
static void marker_types(KernelListing *listing, const KernelListingSource *source, void *object) {
    for (size_t offset = 0; offset + RECORD_HEADER < listing->length;) {
        unsigned char *record = listing->batch + offset;
        uint16_t length = record_length(record);
        if (length <= RECORD_HEADER || offset + length > listing->length) return;
        offset += length;
        if (record[18] != DT_REG) continue;
        if (!listing->nonliteral) {
            KernelOwner directory;
            listing->nonliteral =
                source->record(object, "", &directory) > 0 && (directory.dir_flags & KERNEL_OWNER_DIR_NONLITERAL) ? 2 : 1;
        }
        if (listing->nonliteral != 2) return;
        KernelOwner entry;
        if (source->record(object, (const char *)record + RECORD_HEADER, &entry) <= 0) continue;
        if (entry.type == KERNEL_S_IFIFO) record[18] = DT_FIFO;
        else if (entry.type == KERNEL_S_IFSOCK) record[18] = DT_SOCK;
        else if (entry.type == KERNEL_S_IFLNK) record[18] = DT_LNK;
    }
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
            int64_t read = source->read(object, listing->batch, KERNEL_LISTING_BATCH);
            if (read <= 0) return read;
            listing->length = (size_t)read;
            listing->cursor = 0;
            if (source->record) marker_types(listing, source, object);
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
    if (whence == 0) target = offset;
    else if (whence == 1 && offset == 0) return listing->position;
    else if (whence == 1) target = listing->position + offset;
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
        for (int64_t offset = 0; !error && offset < length;) {
            const unsigned char *record = buffer + offset;
            uint64_t ino;
            uint16_t size = record_length(record);
            memcpy(&ino, record, sizeof(ino));
            const char *name = (const char *)record + RECORD_HEADER;
            offset += size;
            if (size <= RECORD_HEADER || offset > length) error = -LINUX_EIO;
            else if (strcmp(name, ".") && strcmp(name, "..")) error = each(context, name, ino, record[18]);
        }
    }
    free(buffer);
    return error;
}

int kernel_fs_list(const KernelFsOps *ops, void *fs, KernelFsNode dir,
                   int (*each)(void *context, const char *name, uint64_t ino, uint8_t type), void *context) {
    KernelOpened opened = {0};
    int error = ops->open(fs, dir, "", KOPEN_RDONLY | KOPEN_DIRECTORY, 0, &opened);
    if (error) return error;
    error = kernel_fs_list_open(kernel_opened_resource(&opened), each, context);
    kernel_opened_release(&opened);
    return error;
}
