#include "ir_jit_share_file.h"

#include <string.h>

uint64_t ir_jit_share_check(uint64_t seed, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = seed ^ ((uint64_t)len * UINT64_C(0x9e3779b97f4a7c15));
    while (len) {
        uint64_t w = 0;
        size_t n = len < sizeof(w) ? len : sizeof(w);
        memcpy(&w, p, n);
        h = (h ^ w) * UINT64_C(0xbf58476d1ce4e5b9);
        h ^= h >> 32;
        p += n;
        len -= n;
    }
    h ^= h >> 29;
    h *= UINT64_C(0x94d049bb133111eb);
    return h ^ (h >> 32);
}

uint64_t ir_jit_share_key_hash(const IrJitShareKey *key) { return ir_jit_share_check(UINT64_C(0x6b6579), key, sizeof(*key)); }

uint64_t ir_jit_share_tail_check(const IrJitShareFileHead *head, const IrJitShareFileTail *tail) {
    return ir_jit_share_check(ir_jit_share_check(0, head, sizeof(*head)), tail, offsetof(IrJitShareFileTail, check));
}

uint64_t ir_jit_share_blob_check(const IrJitShareBlobHead *head) {
    size_t skip = offsetof(IrJitShareBlobHead, check) + sizeof(head->check);
    return ir_jit_share_check(ir_jit_share_check(0, &head->key, sizeof(head->key)), (const uint8_t *)head + skip,
                              (size_t)head->blob_bytes - skip);
}

int ir_jit_share_file_open(IrJitShareFile *file, const void *image, size_t bytes, const IrJitShareBuildId *build,
                           const IrJitShareFileShape *shape) {
    if (!file || !image || !build || !shape || ((uintptr_t)image & 7u) != 0 ||
        bytes < sizeof(IrJitShareFileHead) + sizeof(IrJitShareFileTail))
        return -1;
    IrJitShareFileHead head;
    IrJitShareFileTail tail;
    memcpy(&head, image, sizeof(head));
    memcpy(&tail, (const uint8_t *)image + bytes - sizeof(tail), sizeof(tail));
    if (head.magic != IR_JIT_SHARE_DISK_MAGIC || head.version != IR_JIT_SHARE_DISK_VERSION ||
        head.host_arch != shape->host_arch || memcmp(&head.build, build, sizeof(*build)) != 0)
        return -1;
    if (tail.magic != IR_JIT_SHARE_TAIL_MAGIC || tail.total_bytes != (uint64_t)bytes ||
        tail.check != ir_jit_share_tail_check(&head, &tail) || tail.entry_bytes != shape->entry_bytes ||
        tail.block_bytes != shape->block_bytes || tail.op_bytes != shape->op_bytes)
        return -1;
    // The parts one after another between the head and the tail, each whole.
    uint64_t end = (uint64_t)bytes - sizeof(tail);
    uint64_t at = sizeof(head);
    if ((tail.blobs_bytes & 7u) != 0 || tail.blobs_bytes > end - at || tail.hot_bytes > tail.blobs_bytes) return -1;
    at += tail.blobs_bytes;
    if (tail.count == 0 || tail.hot_count > tail.count || (tail.table_off & 7u) != 0 || tail.table_off < at ||
        tail.table_off > end || (uint64_t)tail.count * sizeof(IrJitShareFileEntry) > end - tail.table_off)
        return -1;
    at = tail.table_off + (uint64_t)tail.count * sizeof(IrJitShareFileEntry);
    if (tail.index_slots == 0 || (tail.index_slots & (tail.index_slots - 1u)) != 0 || (tail.index_off & 7u) != 0 ||
        tail.index_off < at || tail.index_off > end ||
        (uint64_t)tail.index_slots * sizeof(uint32_t) > end - tail.index_off)
        return -1;
    *file = (IrJitShareFile){
        .image = (const uint8_t *)image,
        .bytes = bytes,
        .blobs = (const uint8_t *)image + sizeof(head),
        .blobs_bytes = tail.blobs_bytes,
        .hot_bytes = tail.hot_bytes,
        .table = (const IrJitShareFileEntry *)(const void *)((const uint8_t *)image + tail.table_off),
        .index = (const uint32_t *)(const void *)((const uint8_t *)image + tail.index_off),
        .count = tail.count,
        .hot_count = tail.hot_count,
        .index_mask = tail.index_slots - 1u,
        .links = tail.links,
    };
    return 0;
}

const IrJitShareBlobHead *ir_jit_share_file_blob(const IrJitShareFile *file, uint32_t at, int checked) {
    if (!file || at >= file->count) return NULL;
    uint64_t off = (uint64_t)file->table[at].blob * 8u;
    uint64_t bytes = file->table[at].blob_bytes;
    if (bytes < sizeof(IrJitShareBlobHead) || (bytes & 7u) != 0 || off > file->blobs_bytes ||
        bytes > file->blobs_bytes - off)
        return NULL;
    const IrJitShareBlobHead *head = (const IrJitShareBlobHead *)(const void *)(file->blobs + off);
    if (head->blob_bytes != bytes || head->ninsns > IR_JIT_SHARE_MAX_INSNS || head->nops > IR_JIT_SHARE_MAX_OPS ||
        head->orig_len == 0 || head->orig_len > IR_JIT_SHARE_MAX_ORIG || head->nrelocs > IR_JIT_SHARE_MAX_RELOCS ||
        head->code_bytes == 0 || head->code_bytes > IR_JIT_SHARE_MAX_CODE ||
        (uint64_t)sizeof(*head) + head->packed_bytes + head->orig_len + head->code_bytes > bytes)
        return NULL;
    if (checked && ir_jit_share_blob_check(head) != head->check) return NULL;
    return head;
}

uint32_t ir_jit_share_file_find(const IrJitShareFile *file, uint64_t hash, const IrJitShareKey *key) {
    if (!file || !file->count || !key) return UINT32_MAX;
    uint32_t slot = (uint32_t)hash & file->index_mask;
    for (unsigned probe = 0; probe < IR_JIT_SHARE_MAX_PROBES; ++probe) {
        uint32_t at = file->index[slot];
        if (at == 0) break;
        at -= 1u;
        if (at < file->count && file->table[at].key_hash == hash) {
            const IrJitShareBlobHead *head = ir_jit_share_file_blob(file, at, 0);
            if (head && memcmp(&head->key, key, sizeof(*key)) == 0) return at;
        }
        slot = (slot + 1u) & file->index_mask;
    }
    return UINT32_MAX;
}

// The bytes of a word that are not zero, one bit for each (bit k: byte k in memory order).
static inline uint8_t word_mask(const uint8_t bytes[8]) {
    uint8_t mask = 0;
    for (unsigned k = 0; k < 8u; ++k) mask |= (uint8_t)((bytes[k] != 0) << k);
    return mask;
}

size_t ir_jit_share_pack(const void *words, size_t nwords, uint8_t *out, size_t cap) {
    const uint8_t *in = (const uint8_t *)words;
    size_t at = 0;
    for (size_t i = 0; i < nwords;) {
        uint64_t word;
        memcpy(&word, in + i * 8u, sizeof(word));
        ++i;
        if (word == 0) {
            // A zero word and how many more follow it.
            size_t more = 0;
            while (i < nwords && more < 255u) {
                memcpy(&word, in + i * 8u, sizeof(word));
                if (word != 0) break;
                ++more, ++i;
            }
            if (cap - at < 2u) return SIZE_MAX;
            out[at++] = 0;
            out[at++] = (uint8_t)more;
            continue;
        }
        if (cap - at < 9u) return SIZE_MAX;
        // Most words of a record have one or two bytes that are not zero: only those are visited.
        const uint8_t *bytes = in + (i - 1u) * 8u;
        unsigned mask = word_mask(bytes);
        out[at++] = (uint8_t)mask;
        for (unsigned left = mask; left; left &= left - 1u) out[at++] = bytes[__builtin_ctz(left)];
    }
    return at;
}

const uint8_t *ir_jit_share_unpack(const uint8_t *in, const uint8_t *end, void *out, size_t nwords) {
    uint8_t *to = (uint8_t *)out;
    if (!in || !end || in > end) return NULL;
    for (size_t i = 0; i < nwords;) {
        if (in == end) return NULL;
        uint8_t mask = *in++;
        if (mask == 0) {
            if (in == end) return NULL;
            size_t run = (size_t)*in++ + 1u;
            if (run > nwords - i) return NULL;
            memset(to + i * 8u, 0, run * 8u);
            i += run;
            continue;
        }
        if ((size_t)(end - in) < (size_t)__builtin_popcount(mask)) return NULL;
        uint8_t bytes[8];
        for (unsigned k = 0; k < 8u; ++k) {
            unsigned named = (mask >> k) & 1u;
            bytes[k] = named ? *in : 0;
            in += named;
        }
        // The writer names a byte only when it is not zero: one packing of each record.
        if (word_mask(bytes) != mask) return NULL;
        memcpy(to + i * 8u, bytes, sizeof(bytes));
        ++i;
    }
    return in;
}
