// The LZ4 blocks of a snapshot (core/snapshot/codec.c's snapshot_lz4_decompress): a restore, eager or
// lazy, decodes the groups of its memory (SNAPSHOT_POOL) and its packed sections (SNAPSHOT_PACKED)
// into a buffer of the length the snapshot says.
//
// The input: two bytes of the output's length, in 4 KiB pages (1 to 64; a worker's group is 16), then
// the block. Decoded into a buffer of exactly that length; what decodes is compressed again and must
// decode to the same bytes.

#include "fuzz.h"
#include "core/snapshot/codec.h"

#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    size_t length = (size_t)(1 + (data[0] | data[1] << 8) % 64) * 4096;
    data += 2, size -= 2;
    uint8_t *block = malloc(size ? size : 1);
    uint8_t *out = malloc(length);
    if (!block || !out) {
        free(block);
        free(out);
        return 0;
    }
    memcpy(block, data, size);
    if (!snapshot_lz4_decompress(block, size, out, length)) {
        size_t capacity = length + length / 255 + 64, packed = 0;
        uint8_t *again = malloc(capacity), *back = malloc(length);
        if (again && back && !snapshot_lz4_compress(out, length, again, capacity, &packed)) {
            FUZZ_ASSERT(packed <= capacity);
            FUZZ_ASSERT(!snapshot_lz4_decompress(again, packed, back, length));
            FUZZ_ASSERT(!memcmp(out, back, length));
        }
        free(again);
        free(back);
    }
    free(block);
    free(out);
    return 0;
}
