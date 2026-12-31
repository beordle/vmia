#ifndef ELF_RUNTIME_CORE_SNAPSHOT_CODEC_H
#define ELF_RUNTIME_CORE_SNAPSHOT_CODEC_H

// How a snapshot's bytes are compressed. A worker writes LZ4, which costs a frozen guest little; what is laid
// out afterwards for others to fetch (tools/snapshot_slim.c) is Zstandard. Every reader takes both.

#include <stddef.h>

// Recorded: never renumber them.
enum {
    SNAPSHOT_CODEC_RAW = 0,
    SNAPSHOT_CODEC_ZSTD = 1,
    SNAPSHOT_CODEC_LZ4 = 2,
};

// An LZ4 block. -LINUX_ENOSPC when it does not fit in `capacity`: what is asked for is what is worth keeping.
int snapshot_lz4_compress(const void *src, size_t src_len, void *dst, size_t dst_cap, size_t *out_len);
int snapshot_lz4_decompress(const void *src, size_t src_len, void *dst, size_t dst_len);
// Exactly `raw_size` bytes from what `codec` made of them. -LINUX_EINVAL for damage, -LINUX_ENOTSUP for a codec
// this build does not have.
int snapshot_decode(unsigned codec, const void *stored, size_t size, void *raw, size_t raw_size);

#endif
