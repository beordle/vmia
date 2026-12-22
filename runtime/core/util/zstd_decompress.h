#ifndef ELF_RUNTIME_CORE_UTIL_ZSTD_DECOMPRESS_H
#define ELF_RUNTIME_CORE_UTIL_ZSTD_DECOMPRESS_H

#include <stddef.h>

// Decompresses a single Zstd frame of `src_len` bytes into `dst` of exact expected size `dst_len`.
// Returns 0 on success, -LINUX_EINVAL on bad arguments, or -LINUX_EIO on decode/size mismatch.
int kernel_zstd_decompress(const void *src, size_t src_len, void *dst, size_t dst_len);

#endif
