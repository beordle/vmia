#ifndef ELF_RUNTIME_CORE_UTIL_ZSTD_COMPRESS_H
#define ELF_RUNTIME_CORE_UTIL_ZSTD_COMPRESS_H

// Zstandard's encoder (third_party/zstd), at its fast level 1.

#include <stddef.h>

typedef struct ZstdEncoder ZstdEncoder; // what one frame after another is made with

ZstdEncoder *zstd_encoder_new(void); // NULL: no memory
void zstd_encoder_free(ZstdEncoder *encoder);

// The most that `size` bytes become.
size_t zstd_encoder_bound(size_t size);
// Makes one frame of `size` bytes in `out`: its length, or 0 when it fails or does not fit.
size_t zstd_encode(ZstdEncoder *encoder, const void *data, size_t size, void *out, size_t capacity);

#endif
