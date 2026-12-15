#include "ir_jit_share.h"

#include <stdatomic.h>
#include <string.h>

enum {
    IR_JIT_SHARE_MAGIC = 0x564d4a53u, // "VMJS"
    IR_JIT_SHARE_SETS = 16384u,       // 16K sets * 4 ways = 65,536 shared blocks (256 KiB directory)
    IR_JIT_SHARE_WAYS = 4u,
    IR_JIT_SHARE_MIN_CODE_ROOM = 4096u,
    IR_JIT_SHARE_SPIN_LIMIT = 131072u,
};

typedef struct IrJitShareHeader {
    uint32_t magic;
    _Atomic uint32_t writer_lock;
    _Atomic size_t meta_used;
    _Atomic size_t code_used;
    _Atomic uint64_t published;
    _Atomic uint64_t hits;
    uint32_t replace_clock;
    uint32_t pad_;
    _Atomic uint32_t buckets[IR_JIT_SHARE_SETS][IR_JIT_SHARE_WAYS];
} IrJitShareHeader;

static inline void cpu_spin_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}

static inline size_t align_up(size_t v, size_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

static inline uint32_t key_set_index(const IrJitShareKey *k) {
    uint64_t h = k->ino ^ (k->dev * UINT64_C(0x9e3779b97f4a7c15));
    h ^= k->file_offset * UINT64_C(0xbf58476d1ce4e5b9);
    h ^= k->pc * UINT64_C(0x94d049bb133111eb);
    h ^= k->mtime_ns ^ (k->ctime_ns << 1) ^ k->flavor;
    h ^= h >> 30;
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    return (uint32_t)(h & (IR_JIT_SHARE_SETS - 1u));
}

static int try_lock_writer(IrJitShareHeader *hdr) {
    for (unsigned spin = 0; spin < IR_JIT_SHARE_SPIN_LIMIT; ++spin) {
        uint32_t expected = 0;
        if (atomic_compare_exchange_weak_explicit(&hdr->writer_lock, &expected, 1u,
                                                  memory_order_acquire, memory_order_relaxed)) {
            return 1;
        }
        cpu_spin_relax();
    }
    return 0;
}

static void unlock_writer(IrJitShareHeader *hdr) {
    atomic_store_explicit(&hdr->writer_lock, 0u, memory_order_release);
}

static int entry_bytes_match_host(const IrJitSharedEntry *e, const IrCacheHost *host) {
    if (!e || !host || e->block.guest != host->guest || e->orig_len == 0 ||
        e->block.nranges == 0 || e->block.nranges > IR_BLOCK_RANGES) {
        return 0;
    }
    size_t at = 0;
    uint8_t stack_buf[256];
    for (uint32_t i = 0; i < e->block.nranges; ++i) {
        uint64_t rpc = e->block.ranges[i].pc;
        size_t rlen = e->block.ranges[i].len;
        if (at + rlen > e->orig_len) return 0;
        if (host->writable && host->writable(host->ctx, rpc, rlen)) return 0;
        if (host->same_code) {
            if (!host->same_code(host->ctx, rpc, e->orig_code + at, rlen)) return 0;
        } else {
            size_t off = 0;
            while (off < rlen) {
                size_t chunk = rlen - off;
                if (chunk > sizeof(stack_buf)) chunk = sizeof(stack_buf);
                if (host->read_code(host->ctx, rpc + off, stack_buf, chunk) != chunk) return 0;
                if (memcmp(stack_buf, e->orig_code + at + off, chunk) != 0) return 0;
                off += chunk;
            }
        }
        at += rlen;
    }
    return at == e->orig_len;
}

int ir_jit_share_init(IrJitShare *share,
                      uint8_t *meta_buf, size_t meta_cap,
                      uint8_t *code_buf, size_t code_cap,
                      const IrJitShareExecOps *exec_ops) {
    if (!share) return -1;
    memset(share, 0, sizeof(*share));
    size_t hdr_bytes = align_up(sizeof(IrJitShareHeader), 16u);
    if (!meta_buf || !code_buf ||
        ((uintptr_t)meta_buf & 15u) != 0 || ((uintptr_t)code_buf & 15u) != 0 ||
        meta_cap < hdr_bytes + 65536u || code_cap < 65536u) {
        return -1;
    }
    share->meta_buf = meta_buf;
    share->meta_cap = meta_cap;
    share->code_buf = code_buf;
    share->code_cap = code_cap;
    if (exec_ops) share->exec_ops = *exec_ops;

    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)meta_buf;
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = IR_JIT_SHARE_MAGIC;
    atomic_init(&hdr->writer_lock, 0u);
    atomic_init(&hdr->meta_used, hdr_bytes);
    atomic_init(&hdr->code_used, 0u);
    atomic_init(&hdr->published, 0u);
    atomic_init(&hdr->hits, 0u);
    return 0;
}

const IrJitSharedEntry *ir_jit_share_lookup(const IrJitShare *share,
                                            const IrCacheHost *host,
                                            const IrJitShareKey *probe_key) {
    if (!share || !share->meta_buf || !host || !probe_key) return NULL;
    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return NULL;

    uint32_t set = key_set_index(probe_key);
    size_t meta_cap = share->meta_cap;
    for (unsigned way = 0; way < IR_JIT_SHARE_WAYS; ++way) {
        uint32_t off = atomic_load_explicit(&hdr->buckets[set][way], memory_order_acquire);
        if (off == 0 || (size_t)off + sizeof(IrJitSharedEntry) > meta_cap) continue;
        const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + off);
        if (memcmp(&e->key, probe_key, sizeof(*probe_key)) != 0) continue;
        if (!entry_bytes_match_host(e, host)) continue;
        atomic_fetch_add_explicit(&hdr->hits, 1u, memory_order_relaxed);
        return e;
    }
    return NULL;
}

const IrJitSharedEntry *ir_jit_share_publish(IrJitShare *share,
                                             const IrCacheHost *host,
                                             IrJitShareKeyFn key_fn, void *key_ctx,
                                             const IrJitShareKey *key0,
                                             const IrBlock *src_block,
                                             const uint8_t *orig_code, size_t orig_len,
                                             IrJitShareEmitFn emit_fn) {
    if (!share || !share->meta_buf || !share->code_buf || !host || !key_fn || !key0 ||
        !src_block || !orig_code || orig_len == 0 || orig_len > UINT32_MAX || !emit_fn ||
        src_block->nranges == 0 || src_block->nranges > IR_BLOCK_RANGES) {
        return NULL;
    }

    // Every range of the lifted block (including superblock tail ranges) must map
    // the exact same read-only file at a consistent file-to-VA bias.
    for (uint32_t i = 0; i < src_block->nranges; ++i) {
        uint64_t rpc = src_block->ranges[i].pc;
        uint32_t rlen = src_block->ranges[i].len;
        if (rlen == 0) return NULL;
        IrJitShareKey ki;
        if (!key_fn(key_ctx, rpc, rlen, &ki)) return NULL;
        if (ki.dev != key0->dev || ki.ino != key0->ino || ki.file_size != key0->file_size ||
            ki.mtime_ns != key0->mtime_ns || ki.ctime_ns != key0->ctime_ns ||
            ki.flavor != key0->flavor) {
            return NULL;
        }
        if (rpc >= key0->pc) {
            if (ki.file_offset != key0->file_offset + (rpc - key0->pc)) return NULL;
        } else {
            uint64_t back = key0->pc - rpc;
            if (key0->file_offset < back || ki.file_offset != key0->file_offset - back) return NULL;
        }
    }

    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return NULL;

    size_t entry_sz = align_up(sizeof(IrJitSharedEntry), 8u);
    size_t insns_sz = align_up((size_t)src_block->ninsns * sizeof(uint64_t), 8u);
    size_t ops_sz = align_up((size_t)src_block->nops * sizeof(IrOp), 8u);
    size_t code_copy_sz = align_up(orig_len, 8u);
    if (insns_sz > share->meta_cap || ops_sz > share->meta_cap || code_copy_sz > share->meta_cap) {
        return NULL;
    }
    size_t total_meta = align_up(entry_sz + insns_sz + ops_sz + code_copy_sz, 16u);

    if (!try_lock_writer(hdr)) return NULL;

    uint32_t set = key_set_index(key0);
    for (unsigned way = 0; way < IR_JIT_SHARE_WAYS; ++way) {
        uint32_t off = atomic_load_explicit(&hdr->buckets[set][way], memory_order_relaxed);
        if (off == 0 || (size_t)off + sizeof(IrJitSharedEntry) > share->meta_cap) continue;
        const IrJitSharedEntry *existing = (const IrJitSharedEntry *)(const void *)(share->meta_buf + off);
        if (memcmp(&existing->key, key0, sizeof(*key0)) == 0 && entry_bytes_match_host(existing, host)) {
            unlock_writer(hdr);
            atomic_fetch_add_explicit(&hdr->hits, 1u, memory_order_relaxed);
            return existing;
        }
    }

    size_t meta_at = align_up(atomic_load_explicit(&hdr->meta_used, memory_order_relaxed), 16u);
    size_t code_at = align_up(atomic_load_explicit(&hdr->code_used, memory_order_relaxed), 16u);
    if (meta_at > UINT32_MAX || meta_at > share->meta_cap || total_meta > share->meta_cap - meta_at ||
        code_at > share->code_cap || share->code_cap - code_at < IR_JIT_SHARE_MIN_CODE_ROOM) {
        unlock_writer(hdr);
        return NULL;
    }

    uint8_t *base = share->meta_buf + meta_at;
    IrJitSharedEntry *e = (IrJitSharedEntry *)(void *)base;
    uint64_t *dst_insns = (uint64_t *)(void *)(base + entry_sz);
    IrOp *dst_ops = (IrOp *)(void *)(base + entry_sz + insns_sz);
    uint8_t *dst_orig = base + entry_sz + insns_sz + ops_sz;

    memset(e, 0, sizeof(*e));
    e->key = *key0;
    e->orig_len = (uint32_t)orig_len;
    e->orig_code = dst_orig;
    e->block = *src_block;
    e->block.insn_pc = src_block->ninsns ? dst_insns : NULL;
    e->block.ops = src_block->nops ? dst_ops : NULL;
    e->block.insn_cap = src_block->ninsns;
    e->block.op_cap = src_block->nops;
    if (src_block->ninsns) memcpy(dst_insns, src_block->insn_pc, (size_t)src_block->ninsns * sizeof(uint64_t));
    if (src_block->nops) memcpy(dst_ops, src_block->ops, (size_t)src_block->nops * sizeof(IrOp));
    memcpy(dst_orig, orig_code, orig_len);

    uint8_t *code_dst = share->code_buf + code_at;
    size_t code_rem = share->code_cap - code_at;
    size_t emitted = 0;
    if (share->exec_ops.begin_write) share->exec_ops.begin_write(code_dst, code_rem, share->exec_ops.ctx);
    int erc = emit_fn(&e->block, code_dst, code_rem, &emitted);
    if (share->exec_ops.end_write) {
        share->exec_ops.end_write(code_dst, erc == 0 ? emitted : 0, share->exec_ops.ctx);
    }
    if (erc != 0 || emitted == 0 || emitted > code_rem || emitted > UINT32_MAX) {
        unlock_writer(hdr);
        return NULL;
    }

    e->fn = (IrJitShareBlockFn)(uintptr_t)code_dst;
    e->code_bytes = (uint32_t)emitted;

    atomic_store_explicit(&hdr->meta_used, meta_at + total_meta, memory_order_relaxed);
    atomic_store_explicit(&hdr->code_used, code_at + emitted, memory_order_relaxed);
    atomic_fetch_add_explicit(&hdr->published, 1u, memory_order_relaxed);

    unsigned target_way = IR_JIT_SHARE_WAYS;
    for (unsigned way = 0; way < IR_JIT_SHARE_WAYS; ++way) {
        if (atomic_load_explicit(&hdr->buckets[set][way], memory_order_relaxed) == 0) {
            target_way = way;
            break;
        }
    }
    if (target_way == IR_JIT_SHARE_WAYS) {
        target_way = (hdr->replace_clock++) & (IR_JIT_SHARE_WAYS - 1u);
    }
    atomic_store_explicit(&hdr->buckets[set][target_way], (uint32_t)meta_at, memory_order_release);
    unlock_writer(hdr);
    return e;
}

void ir_jit_share_stats(const IrJitShare *share,
                        uint64_t *out_published, uint64_t *out_hits,
                        size_t *out_meta_used, size_t *out_code_used) {
    if (!share || !share->meta_buf) {
        if (out_published) *out_published = 0;
        if (out_hits) *out_hits = 0;
        if (out_meta_used) *out_meta_used = 0;
        if (out_code_used) *out_code_used = 0;
        return;
    }
    const IrJitShareHeader *hdr = (const IrJitShareHeader *)(const void *)share->meta_buf;
    if (out_published) *out_published = atomic_load_explicit(&hdr->published, memory_order_relaxed);
    if (out_hits) *out_hits = atomic_load_explicit(&hdr->hits, memory_order_relaxed);
    if (out_meta_used) *out_meta_used = atomic_load_explicit(&hdr->meta_used, memory_order_relaxed);
    if (out_code_used) *out_code_used = atomic_load_explicit(&hdr->code_used, memory_order_relaxed);
}
