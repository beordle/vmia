#include "core/util/zstd_decompress.h"
#include "third_party/zstd/lib/zstd.h"

int kernel_zstd_decompress(const void *src, size_t src_len, void *dst, size_t dst_len) {
    if (!src || !dst || !src_len || !dst_len) return -1;
    size_t got = ZSTD_decompress(dst, dst_len, src, src_len);
    if (ZSTD_isError(got) || got != dst_len) return -1;
    return 0;
}

size_t kernel_zstd_decompress_some(const void *src, size_t src_len, void *dst, size_t capacity) {
    size_t got = ZSTD_decompress(dst, capacity, src, src_len);
    return ZSTD_isError(got) ? 0 : got;
}
