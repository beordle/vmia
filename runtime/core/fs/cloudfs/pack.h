#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_PACK_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_PACK_H

// The blocks of a pack as they are made (refactor/63-cloudfs.md, section 4): frames of up to
// CLOUDFS_FRAME_BLOCKS blocks, each compressed by itself, one after another in a spool, which the caller
// has: a pack may be larger than what is worth keeping in memory.

#include "core/fs/cloudfs/image.h"
#include "core/util/zstd_compress.h"

typedef struct {
    void *context;
    int (*write)(void *context, uint64_t offset, const void *data, size_t size); // all of them
    int (*read)(void *context, uint64_t offset, void *buffer, size_t size);      // all of them
} CloudfsSpool;

// It has about 3 MiB of memory from its first block until cloudfs_writer_free.
typedef struct {
    const CloudfsSpool *spool;
    uint64_t pack;
    uint64_t size;   // of the frames in the spool
    uint32_t blocks; // added
    CloudfsFrame *frames;
    size_t frame_count, frame_capacity;
    unsigned char *open, *packed; // the frame that is being filled, and room to compress one
    uint32_t open_blocks;
    ZstdEncoder *encoder;
} CloudfsWriter;

void cloudfs_writer_begin(CloudfsWriter *writer, const CloudfsSpool *spool, uint64_t pack);
// Adds a block; *place is where it is, for cloudfs_index_block of an index of the same pack.
int cloudfs_writer_add(CloudfsWriter *writer, const unsigned char *block, uint64_t checksum, CloudfsPlace *place);
int cloudfs_writer_end(CloudfsWriter *writer); // before cloudfs_index_end, which takes its frames
void cloudfs_writer_free(CloudfsWriter *writer);

#endif
