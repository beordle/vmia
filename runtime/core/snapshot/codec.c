#include "core/snapshot/codec.h"

#include "core/linux_errno.h"
#include "core/util/zstd_decompress.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static uint32_t lz4_read32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static size_t lz4_write_len(unsigned char *out, size_t out_pos, size_t out_cap, size_t len) {
    while (len >= 255) {
        if (out_pos >= out_cap) return (size_t)-1;
        out[out_pos++] = 255;
        len -= 255;
    }
    if (out_pos >= out_cap) return (size_t)-1;
    out[out_pos++] = (unsigned char)len;
    return out_pos;
}

int snapshot_lz4_compress(const void *src_ptr, size_t src_len, void *dst_ptr, size_t dst_cap, size_t *out_len) {
    if (!src_ptr || !dst_ptr || !out_len) return -LINUX_EINVAL;
    const unsigned char *src = src_ptr;
    unsigned char *dst = dst_ptr;
    if (!src_len) {
        *out_len = 0;
        return 0;
    }
    enum { HASH_BITS = 12, HASH_SIZE = 1 << HASH_BITS, MIN_MATCH = 4, MFLIMIT = 12, LAST_LITERALS = 5 };
    uint32_t *table = calloc(HASH_SIZE, sizeof(*table));
    if (!table) return -LINUX_ENOMEM;

    size_t ip = 0, anchor = 0, op = 0;
    size_t match_limit = src_len > LAST_LITERALS ? src_len - LAST_LITERALS : 0;
    size_t mf_limit = src_len > MFLIMIT ? src_len - MFLIMIT : 0;

    if (src_len >= MFLIMIT) {
        table[(lz4_read32(src) * 2654435761u) >> (32 - HASH_BITS)] = 0;
        ip = 1;
        while (ip <= mf_limit) {
            uint32_t h = (lz4_read32(src + ip) * 2654435761u) >> (32 - HASH_BITS);
            uint32_t ref = table[h];
            table[h] = (uint32_t)ip;
            if (ip > ref && ip - ref <= 65535u && lz4_read32(src + ref) == lz4_read32(src + ip)) {
                size_t lit_len = ip - anchor;
                if (op >= dst_cap) {
                    free(table);
                    return -LINUX_ENOSPC;
                }
                size_t token_pos = op++;
                if (lit_len >= 15) {
                    dst[token_pos] = 0xf0;
                    op = lz4_write_len(dst, op, dst_cap, lit_len - 15);
                    if (op == (size_t)-1) {
                        free(table);
                        return -LINUX_ENOSPC;
                    }
                } else {
                    dst[token_pos] = (unsigned char)(lit_len << 4);
                }
                if (op + lit_len + 2 > dst_cap) {
                    free(table);
                    return -LINUX_ENOSPC;
                }
                if (lit_len) memcpy(dst + op, src + anchor, lit_len);
                op += lit_len;
                uint16_t offset = (uint16_t)(ip - ref);
                dst[op++] = (unsigned char)(offset & 0xffu);
                dst[op++] = (unsigned char)(offset >> 8);

                size_t mlen = MIN_MATCH;
                while (ip + mlen < match_limit && src[ref + mlen] == src[ip + mlen]) ++mlen;
                size_t extra = mlen - MIN_MATCH;
                if (extra >= 15) {
                    dst[token_pos] |= 0x0f;
                    op = lz4_write_len(dst, op, dst_cap, extra - 15);
                    if (op == (size_t)-1) {
                        free(table);
                        return -LINUX_ENOSPC;
                    }
                } else {
                    dst[token_pos] |= (unsigned char)extra;
                }
                ip += mlen;
                anchor = ip;
                if (ip <= mf_limit) {
                    table[(lz4_read32(src + ip - 2) * 2654435761u) >> (32 - HASH_BITS)] = (uint32_t)(ip - 2);
                }
                continue;
            }
            // After 1 KiB without a match, probe every eighth byte. Skipped
            // bytes remain literals. Any match advances anchor and immediately
            // restores the dense search, including in mixed page runs.
            if (__builtin_expect(ip - anchor >= 1024, 0)) ip += 8;
            else ++ip;
        }
    }

    // Emit final literals.
    size_t last_lit = src_len - anchor;
    if (op >= dst_cap) {
        free(table);
        return -LINUX_ENOSPC;
    }
    if (last_lit >= 15) {
        dst[op++] = 0xf0;
        op = lz4_write_len(dst, op, dst_cap, last_lit - 15);
        if (op == (size_t)-1) {
            free(table);
            return -LINUX_ENOSPC;
        }
    } else {
        dst[op++] = (unsigned char)(last_lit << 4);
    }
    if (op + last_lit > dst_cap) {
        free(table);
        return -LINUX_ENOSPC;
    }
    if (last_lit) memcpy(dst + op, src + anchor, last_lit);
    op += last_lit;

    free(table);
    *out_len = op;
    return 0;
}

int snapshot_lz4_decompress(const void *src_ptr, size_t src_len, void *dst_ptr, size_t dst_len) {
    if (!src_ptr || !dst_ptr) return -LINUX_EINVAL;
    const unsigned char *src = src_ptr;
    unsigned char *dst = dst_ptr;
    size_t ip = 0, op = 0;
    while (ip < src_len) {
        unsigned token = src[ip++];
        size_t lit_len = token >> 4;
        if (lit_len == 15) {
            unsigned b;
            do {
                if (ip >= src_len) return -LINUX_EINVAL;
                b = src[ip++];
                lit_len += b;
            } while (b == 255);
        }
        if (lit_len > src_len - ip || lit_len > dst_len - op) return -LINUX_EINVAL;
        if (lit_len) {
            memcpy(dst + op, src + ip, lit_len);
            ip += lit_len;
            op += lit_len;
        }
        if (ip >= src_len) break; // end of block after last literals
        if (src_len - ip < 2) return -LINUX_EINVAL;
        size_t offset = (size_t)src[ip] | ((size_t)src[ip + 1] << 8);
        ip += 2;
        if (!offset || offset > op) return -LINUX_EINVAL;
        size_t match_len = (token & 0x0f) + 4;
        if ((token & 0x0f) == 15) {
            unsigned b;
            do {
                if (ip >= src_len) return -LINUX_EINVAL;
                b = src[ip++];
                match_len += b;
            } while (b == 255);
        }
        if (match_len > dst_len - op) return -LINUX_EINVAL;
        // Byte-by-byte copy handles overlapping RLE matches (offset < match_len) safely.
        size_t ref = op - offset;
        for (size_t k = 0; k < match_len; ++k) dst[op++] = dst[ref + k];
    }
    return op == dst_len ? 0 : -LINUX_EINVAL;
}

int snapshot_decode(unsigned codec, const void *stored, size_t size, void *raw, size_t raw_size) {
    if (!stored || !raw || !size || !raw_size) return -LINUX_EINVAL;
    switch (codec) {
    case SNAPSHOT_CODEC_RAW:
        if (size != raw_size) return -LINUX_EINVAL;
        memcpy(raw, stored, size);
        return 0;
    case SNAPSHOT_CODEC_LZ4: return snapshot_lz4_decompress(stored, size, raw, raw_size);
    case SNAPSHOT_CODEC_ZSTD: return kernel_zstd_decompress(stored, size, raw, raw_size) ? -LINUX_EINVAL : 0;
    default: return -LINUX_ENOTSUP;
    }
}
