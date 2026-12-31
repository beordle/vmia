// The blocks of a pack as they are made (pack.h).

#include "core/fs/cloudfs/pack.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

enum { FRAME_BYTES = CLOUDFS_FRAME_BLOCKS * CLOUDFS_BLOCK };

void cloudfs_writer_begin(CloudfsWriter *writer, const CloudfsSpool *spool, uint64_t pack) {
    *writer = (CloudfsWriter){.spool = spool, .pack = pack};
}

void cloudfs_writer_free(CloudfsWriter *writer) {
    free(writer->frames);
    free(writer->open);
    free(writer->packed);
    zstd_encoder_free(writer->encoder);
    *writer = (CloudfsWriter){0};
}

static int flush(CloudfsWriter *writer) {
    if (!writer->open_blocks) return 0;
    if (writer->frame_count == writer->frame_capacity) {
        size_t capacity = writer->frame_capacity ? writer->frame_capacity * 2 : 16;
        CloudfsFrame *frames = realloc(writer->frames, capacity * sizeof(*frames));
        if (!frames) return -LINUX_ENOMEM;
        writer->frames = frames;
        writer->frame_capacity = capacity;
    }
    size_t size = zstd_encode(writer->encoder, writer->open, (size_t)writer->open_blocks * CLOUDFS_BLOCK, writer->packed,
                              zstd_encoder_bound(FRAME_BYTES));
    if (!size) return -LINUX_ENOMEM; // its bound was given: nothing else fails
    int error = writer->spool->write(writer->spool->context, writer->size, writer->packed, size);
    if (error) return error;
    writer->frames[writer->frame_count++] = (CloudfsFrame){writer->pack, writer->size, (uint32_t)size};
    writer->size += size;
    writer->open_blocks = 0;
    return 0;
}

int cloudfs_writer_add(CloudfsWriter *writer, const unsigned char *block, uint64_t checksum, CloudfsPlace *place) {
    if (!writer->open) writer->open = malloc(FRAME_BYTES);
    if (!writer->packed) writer->packed = malloc(zstd_encoder_bound(FRAME_BYTES));
    if (!writer->encoder) writer->encoder = zstd_encoder_new();
    if (!writer->open || !writer->packed || !writer->encoder || writer->blocks == UINT32_MAX) return -LINUX_ENOMEM;
    // Its frame is known by its number until the index is ended: how long it becomes is not known yet.
    *place = (CloudfsPlace){.pack = writer->pack, .offset = writer->frame_count, .checksum = checksum, .slot = writer->open_blocks};
    memcpy(writer->open + (size_t)writer->open_blocks * CLOUDFS_BLOCK, block, CLOUDFS_BLOCK);
    ++writer->blocks;
    return ++writer->open_blocks < CLOUDFS_FRAME_BLOCKS ? 0 : flush(writer);
}

int cloudfs_writer_end(CloudfsWriter *writer) { return flush(writer); }
