#include "core/util/zstd_compress.h"
#include "third_party/zstd/lib/zstd.h"

enum { LEVEL = 1 };

ZstdEncoder *zstd_encoder_new(void) { return (ZstdEncoder *)ZSTD_createCCtx(); }

void zstd_encoder_free(ZstdEncoder *encoder) { ZSTD_freeCCtx((ZSTD_CCtx *)encoder); }

size_t zstd_encoder_bound(size_t size) { return ZSTD_compressBound(size); }

size_t zstd_encode(ZstdEncoder *encoder, const void *data, size_t size, void *out, size_t capacity) {
    size_t made = ZSTD_compressCCtx((ZSTD_CCtx *)encoder, out, capacity, data, size, LEVEL);
    return ZSTD_isError(made) ? 0 : made;
}
