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
