#include "ir_jit_share.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    IR_JIT_SHARE_MAGIC = 0x564d4a54u, // "VMJT"
    // The directory has a chain of entries for every IR_JIT_SHARE_META_PER_CHAIN bytes of the meta
    // slab (rounded down to a power of two, at least IR_JIT_SHARE_LEAST_CHAINS): a published block
    // takes more than that of metadata, so a chain is seldom longer than an entry or two however
    // full the slab is, and no entry ever leaves the directory (one of sets that replaced an entry
    // when its set was full lost a tenth of an Android boot's blocks, each of which was then
    // translated again: refactor/30-persistent-translations.md, section 14.1).
    IR_JIT_SHARE_META_PER_CHAIN = 1024u,
    IR_JIT_SHARE_LEAST_CHAINS = 64u,
    IR_JIT_SHARE_MIN_CODE_ROOM = 4096u,
    IR_JIT_SHARE_SPIN_LIMIT = 131072u,
    // The room a block's code is generated in before it is published (stage_block), at first and
    // at most: a block that needs more than the most is not published.
    IR_JIT_SHARE_STAGE_CODE = 64u * 1024u,
    IR_JIT_SHARE_STAGE_CODE_MAX = IR_JIT_SHARE_MAX_CODE,
    // How long a save waits for the publishes under way, in spins (about a second).
    IR_JIT_SHARE_SAVE_WAIT = 1u << 26,
    // What a block takes of a file besides its blob: its table entry and at most four index slots.
    IR_JIT_SHARE_FILE_PER_BLOCK = sizeof(IrJitShareFileEntry) + 4u * sizeof(uint32_t),
    IR_JIT_SHARE_SAVE_SAMPLE = 4096u, // the blocks a save over its limit measures to estimate the others
    IR_JIT_SHARE_OUT_BYTES = 1u << 20, // what a save gathers before it writes
};

typedef struct IrJitShareHeader {
    uint32_t magic;
    _Atomic uint32_t writer_lock;
    _Atomic size_t meta_used;
    _Atomic size_t code_used;
    _Atomic uint64_t published;
    _Atomic uint64_t hits;
    _Atomic uint64_t taken; // blocks taken from the attached file (take_blob)
    // Publishes (and takings from the file) under way, and a save under way, which takes no new
    // ones and waits a while for those to end (ir_jit_share_save): a save writes what does not change.
    _Atomic uint32_t filling;
    _Atomic uint32_t saving;
    _Atomic uint32_t link_next; // the link slots given out (ir_jit_share_take_links)
    uint32_t chain_mask; // chains - 1; their heads follow the header
} IrJitShareHeader;

// The record of a block in the meta slab: its entry, whose last member is the block, then the
// block's instruction addresses and operations (a file's packed record unpacks over the three at
// once), the guest code, and the relocations.
//
// A pool is kept in a file only by a 64-bit worker (IR_JIT_SHARE_FILES): a record's pointers are
// words there, and no 32-bit host (WebAssembly) emits code for a pool.
#if UINTPTR_MAX == UINT64_MAX
#define IR_JIT_SHARE_FILES 1
_Static_assert(sizeof(IrBlock) % 8u == 0 && sizeof(IrOp) % 8u == 0 && sizeof(IrJitSharedEntry) % 8u == 0 &&
                   offsetof(IrJitSharedEntry, block) + sizeof(IrBlock) == sizeof(IrJitSharedEntry),
               "a block's record is words, the block last in its entry");
#else
#define IR_JIT_SHARE_FILES 0
#endif

static uint32_t current_host_arch(void) {
#if defined(__aarch64__) || defined(__arm64__)
    return IR_JIT_SHARE_HOST_AARCH64;
#elif defined(__x86_64__)
    return IR_JIT_SHARE_HOST_X86_64;
#else
    return 0;
#endif
}

#if IR_JIT_SHARE_FILES
// What pointers into the worker's own code and data are kept in a file relative to.
static uint64_t exe_anchor(void) { return (uint64_t)(uintptr_t)&ir_jit_share_init; }

static inline void cpu_spin_relax(void) {
#if defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}
#endif

static inline size_t align_up(size_t v, size_t a) {
    return (v + (a - 1u)) & ~(a - 1u);
}

// Chains for a meta slab of meta_cap bytes.
static uint32_t chains_for(size_t meta_cap) {
    size_t want = meta_cap / IR_JIT_SHARE_META_PER_CHAIN;
    uint32_t chains = IR_JIT_SHARE_LEAST_CHAINS;
    while ((size_t)chains * 2u <= want && chains < (UINT32_C(1) << 30)) chains *= 2u;
    return chains;
}

// Bytes before the first entry: the header and the directory of a meta slab of meta_cap bytes.
static size_t header_bytes(size_t meta_cap) {
    return align_up(align_up(sizeof(IrJitShareHeader), 16u) + (size_t)chains_for(meta_cap) * sizeof(uint32_t), 16u);
}

static _Atomic uint32_t *chain_head(IrJitShareHeader *hdr, uint64_t hash) {
    _Atomic uint32_t *heads = (_Atomic uint32_t *)(void *)((uint8_t *)hdr + align_up(sizeof(IrJitShareHeader), 16u));
    return &heads[(uint32_t)hash & hdr->chain_mask];
}

#if IR_JIT_SHARE_FILES // only a save takes the lock
static int try_lock_writer(const IrJitShare *share, IrJitShareHeader *hdr) {
    if (share->exec_ops.lock) {
        share->exec_ops.lock(share->exec_ops.ctx, &hdr->writer_lock);
        return 1;
    }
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

static void unlock_writer(const IrJitShare *share, IrJitShareHeader *hdr) {
    if (share->exec_ops.unlock) share->exec_ops.unlock(share->exec_ops.ctx, &hdr->writer_lock);
    else atomic_store_explicit(&hdr->writer_lock, 0u, memory_order_release);
}
#endif

// Hangs the record `e` at `meta_off` at the head of its chain. Without a lock: publishers insert at
// once, nothing is ever taken out, and a reader sees the record whole (it was written before the
// release that hangs it). Of two entries of one key the later is found first.
static void chain_insert(IrJitShareHeader *hdr, IrJitSharedEntry *e, uint32_t meta_off) {
    _Atomic uint32_t *head = chain_head(hdr, ir_jit_share_key_hash(&e->key));
    uint32_t first = atomic_load_explicit(head, memory_order_relaxed);
    do e->next = first;
    while (!atomic_compare_exchange_weak_explicit(head, &first, meta_off, memory_order_release, memory_order_relaxed));
}

// Takes `size` bytes, 16-aligned, of the slab whose use `used` counts and whose size is `cap`: the
// offset they start at, or SIZE_MAX where the slab has no room.
static size_t reserve(_Atomic size_t *used, size_t cap, size_t size) {
    size_t now = atomic_load_explicit(used, memory_order_relaxed);
    for (;;) {
        size_t at = align_up(now, 16u);
        if (at > cap || size > cap - at) return SIZE_MAX;
        if (atomic_compare_exchange_weak_explicit(used, &now, at + size, memory_order_relaxed,
                                                  memory_order_relaxed))
            return at;
    }
}

// Whether the guest code the entry was made from is at `bias` from where it was made: the same
// bytes, none of them writable.
static int entry_bytes_match_host(const IrJitSharedEntry *e, const IrCacheHost *host, uint64_t bias) {
    if (!e || !host || e->block.guest != host->guest || e->orig_len == 0 ||
        e->block.nranges == 0 || e->block.nranges > IR_BLOCK_RANGES) {
        return 0;
    }
    size_t at = 0;
    uint8_t stack_buf[256];
    for (uint32_t i = 0; i < e->block.nranges; ++i) {
        uint64_t rpc = e->block.ranges[i].pc + bias;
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
    size_t hdr_bytes = header_bytes(meta_cap);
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
    memset(hdr, 0, hdr_bytes);
    hdr->magic = IR_JIT_SHARE_MAGIC;
    hdr->chain_mask = chains_for(meta_cap) - 1u;
    atomic_init(&hdr->writer_lock, 0u);
    atomic_init(&hdr->meta_used, hdr_bytes);
    atomic_init(&hdr->code_used, 0u);
    atomic_init(&hdr->published, 0u);
    atomic_init(&hdr->hits, 0u);
    atomic_init(&hdr->taken, 0u);
    return 0;
}

void ir_jit_share_set_reloc_emitter(IrJitShare *share, IrJitShareEmitRelocFn emit_reloc, int movable) {
    if (!share) return;
    share->emit_reloc = emit_reloc;
    share->movable = (uint8_t)(movable != 0);
}

static const IrJitSharedEntry *take_blob(const IrJitShare *share, IrJitShareHeader *hdr, uint32_t at);

// Whether entry `e` of `probe_key` is the code at `pc` of `host`.
static int entry_serves(const IrJitSharedEntry *e, const IrCacheHost *host, const IrJitShareKey *probe_key,
                        uint64_t pc) {
    // Keyed by file and offset: movable code, made where the file was mapped elsewhere. The
    // offset makes the distance a multiple of the page, and the code needs one of 4 KiB (ADRP).
    uint64_t bias = probe_key->pc == 0 ? pc - e->block.pc : 0;
    if ((bias & 0xfffu) != 0 || (bias != 0 && !e->block.relocatable)) return 0;
    return entry_bytes_match_host(e, host, bias);
}

const IrJitSharedEntry *ir_jit_share_lookup(const IrJitShare *share,
                                            const IrCacheHost *host,
                                            const IrJitShareKey *probe_key, uint64_t pc) {
    if (!share || !share->meta_buf || !host || !probe_key) return NULL;
    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return NULL;

    uint64_t hash = ir_jit_share_key_hash(probe_key);
    size_t meta_cap = share->meta_cap;
    const IrJitSharedEntry *e = NULL;
    int known = 0;
    for (uint32_t off = atomic_load_explicit(chain_head(hdr, hash), memory_order_acquire); off; off = e->next) {
        if ((size_t)off + sizeof(IrJitSharedEntry) > meta_cap) break;
        e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + off);
        if (memcmp(&e->key, probe_key, sizeof(*probe_key)) != 0) continue;
        known = 1;
        if (entry_serves(e, host, probe_key, pc)) goto found;
    }
    // Not in the pool: the attached file's block of this key is taken into it, once (where the
    // pool has an entry of the key that does not serve here, the file's would not either).
    if (known || !share->file.count) return NULL;
    uint32_t at = ir_jit_share_file_find(&share->file, hash, probe_key);
    if (at == UINT32_MAX) return NULL;
    e = take_blob(share, hdr, at);
    if (!e || !entry_serves(e, host, probe_key, pc)) return NULL;
found:
    if (atomic_load_explicit(&e->uses, memory_order_relaxed) < 64u)
        atomic_fetch_add_explicit(&((IrJitSharedEntry *)(uintptr_t)e)->uses, 1u, memory_order_relaxed);
    // Avoid cross-core cache-line bouncing on hdr->hits once past initial warm-up
    // (keep exact counts below 4096 so small unit tests see exact hit totals).
    if (atomic_load_explicit(&hdr->hits, memory_order_relaxed) < 4096u) {
        atomic_fetch_add_explicit(&hdr->hits, 1u, memory_order_relaxed);
    } else {
        static _Thread_local uint32_t tl_hits;
        if (++tl_hits >= 64u) {
            atomic_fetch_add_explicit(&hdr->hits, tl_hits, memory_order_relaxed);
            tl_hits = 0;
        }
    }
    return e;
}

static int patch_meta_relocs(uint8_t *code, uint32_t code_bytes, const IrJitReloc *relocs, uint32_t nrelocs,
                             uint64_t delta, uint64_t expected);

// The record of a block (its entry, ops, instruction addresses and guest code) laid out at
// `base`, its relocations after them: what a publish writes in its stage and then in the slab.
static IrJitSharedEntry *lay_record(uint8_t *base, const IrJitShareKey *key0, const IrBlock *src_block,
                                    const uint8_t *orig_code, size_t orig_len, size_t entry_sz, size_t insns_sz,
                                    size_t ops_sz) {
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
    return e;
}

void ir_jit_share_stage_destroy(IrJitShareStage *stage) {
    if (!stage) return;
    free(stage->buf);
    stage->buf = NULL;
    stage->cap = 0;
}

// Lays out the record and generates the code of a block in `stage`, which grows for it: the
// staged entry, its code (*code, *emitted bytes) and relocations (*relocs, *nrelocs), or NULL.
static IrJitSharedEntry *stage_block(const IrJitShare *share, IrJitShareStage *stage, const IrJitShareKey *key0,
                                     const IrBlock *src_block, const uint8_t *orig_code, size_t orig_len,
                                     size_t entry_sz, size_t insns_sz, size_t ops_sz, size_t base_meta, uint8_t **code,
                                     size_t *emitted, IrJitReloc **relocs, size_t *nrelocs) {
    size_t stage_meta = align_up(base_meta, 16u);
    for (size_t code_cap = IR_JIT_SHARE_STAGE_CODE; code_cap <= IR_JIT_SHARE_STAGE_CODE_MAX; code_cap *= 4u) {
        size_t need = stage_meta + code_cap + IR_JIT_SHARE_MAX_RELOCS * sizeof(IrJitReloc);
        if (stage->cap < need) {
            uint8_t *grown = realloc(stage->buf, need);
            if (!grown) return NULL;
            stage->buf = grown;
            stage->cap = need;
        }
        IrJitSharedEntry *staged =
            lay_record(stage->buf, key0, src_block, orig_code, orig_len, entry_sz, insns_sz, ops_sz);
        *code = stage->buf + stage_meta;
        *relocs = (IrJitReloc *)(void *)(*code + code_cap);
        *emitted = *nrelocs = 0;
        if (share->emit_reloc(&staged->block, *code, code_cap, emitted, *relocs, IR_JIT_SHARE_MAX_RELOCS,
                              nrelocs) == 0 &&
            *emitted != 0 && *emitted <= code_cap && *nrelocs <= IR_JIT_SHARE_MAX_RELOCS)
            return staged;
    }
    return NULL;
}

// Publishes without a lock. The block's record is laid out and its code generated in the
// publisher's own stage; then the record's room and the code's are taken in the slabs (reserve, a
// compare-and-swap of meta_used and code_used), the two copied there, the pointers to the block in
// the code (IR_JIT_RELOC_META_*) moved to its new place, as a loaded cache's are, and the record
// hung in its chain (chain_insert). The code needs nothing of where it lies but what its
// relocations name. Under a lock the instance's processes queued for one another's publishes (on 4
// cores, a tenth of an arm64 Android boot went to that wait and to the pages of the slab first
// touched while it was held).
//
// A record is whole once its code_bytes is set (a release, after every other field): a save
// stops at a record with no size yet and keeps one without code as a hole that a load skips, so
// that a publisher killed half way (Android's Watchdog SIGKILLs system_server) costs at most what
// is after it in that save. Two publishers of one block both publish it; the later hides the
// earlier in its set.
const IrJitSharedEntry *ir_jit_share_publish(IrJitShare *share,
                                             IrJitShareStage *stage,
                                             const IrCacheHost *host,
                                             IrJitShareKeyFn key_fn, void *key_ctx,
                                             const IrJitShareKey *key0,
                                             const IrBlock *src_block,
                                             const uint8_t *orig_code, size_t orig_len) {
    if (!share || !share->meta_buf || !share->code_buf || !share->emit_reloc || !stage || !host || !key_fn ||
        !key0 || !src_block || !orig_code || orig_len == 0 || orig_len > UINT32_MAX ||
        src_block->nranges == 0 || src_block->nranges > IR_BLOCK_RANGES) {
        return NULL;
    }
    // An entry keyed without its pc serves other addresses: its code must be movable.
    if (key0->pc == 0 && !ir_block_movable(src_block)) return NULL;
    uint64_t pc0 = src_block->pc;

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
        if (rpc >= pc0) {
            if (ki.file_offset != key0->file_offset + (rpc - pc0)) return NULL;
        } else {
            uint64_t back = pc0 - rpc;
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
    size_t base_meta = entry_sz + insns_sz + ops_sz + code_copy_sz;
    if (base_meta > share->meta_cap) return NULL;

    uint8_t *code;
    size_t emitted, nrelocs;
    IrJitReloc *relocs;
    IrJitSharedEntry *staged = stage_block(share, stage, key0, src_block, orig_code, orig_len, entry_sz, insns_sz,
                                           ops_sz, base_meta, &code, &emitted, &relocs, &nrelocs);
    if (!staged) return NULL;
    size_t total_meta = align_up(base_meta + align_up(nrelocs * sizeof(IrJitReloc), 8u), 16u);
    if (total_meta > UINT32_MAX || emitted > UINT32_MAX) return NULL;

    // Against a save: it says it is saving and then looks for publishes, a publish says it is
    // filling and then looks for a save (both sequentially consistent), so one of them sees the other.
    atomic_fetch_add(&hdr->filling, 1u);
    const IrJitSharedEntry *published = NULL;
    size_t meta_at = atomic_load(&hdr->saving) ? SIZE_MAX : reserve(&hdr->meta_used, share->meta_cap, total_meta);
    if (meta_at != SIZE_MAX && meta_at <= UINT32_MAX) {
        uint8_t *base = share->meta_buf + meta_at;
        IrJitSharedEntry *e = lay_record(base, key0, src_block, orig_code, orig_len, entry_sz, insns_sz, ops_sz);
        if (nrelocs > 0) memcpy(base + base_meta, relocs, nrelocs * sizeof(IrJitReloc));
        e->nrelocs = (uint32_t)nrelocs;
        e->relocs_off = (uint32_t)base_meta;
        __atomic_store_n(&e->record_bytes, (uint32_t)total_meta, __ATOMIC_RELEASE);
        size_t code_at = reserve(&hdr->code_used, share->code_cap, emitted);
        if (code_at != SIZE_MAX && code_at <= UINT32_MAX) {
            uint8_t *code_dst = share->code_buf + code_at;
            if (share->exec_ops.begin_write) share->exec_ops.begin_write(code_dst, emitted, share->exec_ops.ctx);
            memcpy(code_dst, code, emitted);
            int patched = patch_meta_relocs(code_dst, (uint32_t)emitted, relocs, (uint32_t)nrelocs,
                                            (uint64_t)(uintptr_t)&e->block - (uint64_t)(uintptr_t)&staged->block,
                                            (uint64_t)(uintptr_t)&e->block);
            if (share->exec_ops.end_write)
                share->exec_ops.end_write(code_dst, patched == 0 ? emitted : 0, share->exec_ops.ctx);
            if (patched == 0) {
                e->fn = (IrJitShareBlockFn)(uintptr_t)code_dst;
                e->code_off = (uint32_t)code_at;
                __atomic_store_n(&e->code_bytes, (uint32_t)emitted, __ATOMIC_RELEASE);
                chain_insert(hdr, e, (uint32_t)meta_at);
                atomic_fetch_add_explicit(&hdr->published, 1u, memory_order_relaxed);
                published = e;
            }
        }
    }
    atomic_fetch_sub(&hdr->filling, 1u);
    return published;
}

// ---- Pointers in the code ----------------------------------------------------------------------

// The 64-bit immediate relocation `r` names in `code`: read into *value, or (`write`) set from it.
// 0, or -1 where the code does not hold what this host's emitter writes there.
static int reloc_imm(uint8_t *code, uint32_t code_bytes, const IrJitReloc *r, uint64_t *value, int write) {
    uint32_t off = r->code_off;
    uint32_t arch = current_host_arch();
    if (r->kind == IR_JIT_RELOC_META_A64 || r->kind == IR_JIT_RELOC_EXE_A64) {
        if (arch != IR_JIT_SHARE_HOST_AARCH64 || (off & 3u) != 0 || (size_t)off + 16u > (size_t)code_bytes) return -1;
        uint32_t w[4];
        memcpy(w, code + off, sizeof(w));
        uint32_t rd = w[0] & 31u;
        if ((w[0] & 0xffe00000u) != 0xd2800000u ||
            (w[1] & 0xffe0001fu) != (0xf2a00000u | rd) ||
            (w[2] & 0xffe0001fu) != (0xf2c00000u | rd) ||
            (w[3] & 0xffe0001fu) != (0xf2e00000u | rd)) {
            return -1;
        }
        if (!write) {
            *value = ((uint64_t)((w[0] >> 5) & 0xffffu) << 0) |
                     ((uint64_t)((w[1] >> 5) & 0xffffu) << 16) |
                     ((uint64_t)((w[2] >> 5) & 0xffffu) << 32) |
                     ((uint64_t)((w[3] >> 5) & 0xffffu) << 48);
            return 0;
        }
        uint64_t val = *value;
        w[0] = 0xd2800000u | (((uint32_t)((val >> 0) & 0xffffu)) << 5) | rd;
        w[1] = 0xf2a00000u | (((uint32_t)((val >> 16) & 0xffffu)) << 5) | rd;
        w[2] = 0xf2c00000u | (((uint32_t)((val >> 32) & 0xffffu)) << 5) | rd;
        w[3] = 0xf2e00000u | (((uint32_t)((val >> 48) & 0xffffu)) << 5) | rd;
        memcpy(code + off, w, sizeof(w));
        return 0;
    }
    if (r->kind == IR_JIT_RELOC_META_X64 || r->kind == IR_JIT_RELOC_EXE_X64) {
        if (arch != IR_JIT_SHARE_HOST_X86_64 || off < 2u || (size_t)off + 8u > (size_t)code_bytes) return -1;
        uint8_t rex = code[off - 2u];
        uint8_t opc = code[off - 1u];
        if ((rex & 0xfeu) != 0x48u || (opc & 0xf8u) != 0xb8u) return -1;
        if (write) memcpy(code + off, value, sizeof(*value));
        else memcpy(value, code + off, sizeof(*value));
        return 0;
    }
    return -1;
}

static int reloc_is_meta(const IrJitReloc *r) {
    return r->kind == IR_JIT_RELOC_META_A64 || r->kind == IR_JIT_RELOC_META_X64;
}

// Moves the pointers to a block that code made for `&block - delta` holds (IR_JIT_RELOC_META_*) by
// `delta`: each must then be `expected`. 0, or -1 for a relocation that is not one of this host's.
static int patch_meta_relocs(uint8_t *code, uint32_t code_bytes, const IrJitReloc *relocs, uint32_t nrelocs,
                             uint64_t delta, uint64_t expected) {
    for (uint32_t r = 0; r < nrelocs; ++r) {
        uint64_t value = 0;
        if (reloc_imm(code, code_bytes, &relocs[r], &value, 0) != 0) return -1;
        if (!reloc_is_meta(&relocs[r])) continue;
        value += delta;
        if (value != expected || reloc_imm(code, code_bytes, &relocs[r], &value, 1) != 0) return -1;
    }
    return 0;
}

#if IR_JIT_SHARE_FILES
// ---- A block as a file keeps it ----------------------------------------------------------------
//
// A blob's record is the words of the block, its instruction addresses, its operations and its
// relocations, made small before they are packed (ir_jit_share_pack drops their zero bytes) and
// free of where the worker and the pool are in memory:
//   - the block's guest is its distance from exe_anchor, as is the helper an IR_CALL names; its
//     pointers into the record are zero (they follow from the record's place);
//   - an instruction's address is its distance from the one before it (the first: from the
//     block's pc);
//   - an operation's instruction is its distance from the operation before's, and each of its
//     operands is how far back the value it names is (i - v: IR_NONE too becomes a small number).
// The code's pointers to its block are zero, and those into the worker distances from exe_anchor.

static void block_to_file(IrBlock *b) {
    uint64_t guest = (uint64_t)(uintptr_t)b->guest - exe_anchor();
    memcpy(&b->guest, &guest, sizeof(guest));
    b->insn_pc = NULL;
    b->ops = NULL;
    b->op_cap = b->insn_cap = 0;
    b->term.ic_target = 0;
    b->oom = 0;
}

static void ops_to_file(IrOp *ops, uint32_t nops) {
    uint32_t insn = 0;
    for (uint32_t i = 0; i < nops; ++i) {
        IrOp o = ops[i], w;
        memset(&w, 0, sizeof(w)); // its padding too
        w.op = o.op, w.ty = o.ty, w.sty = o.sty, w.aux = o.aux, w.flags = o.flags;
        w.insn = o.insn - insn;
        insn = o.insn;
        w.a = i - o.a, w.b = i - o.b, w.c = i - o.c;
        w.imm = (o.op == IR_CALL || o.op == IR_CALL_IF) ? o.imm - exe_anchor() : o.imm;
        memcpy(&ops[i], &w, sizeof(w));
    }
}

// The operations of a block of `guest` with `ninsns` instructions, back from a file: 0, or -1 for
// one that names an instruction the block has not or a helper the guest has not.
static int ops_from_file(IrOp *ops, uint32_t nops, uint32_t ninsns, const IrGuest *guest) {
    uint32_t insn = 0;
    for (uint32_t i = 0; i < nops; ++i) {
        IrOp *o = &ops[i];
        insn += o->insn;
        if (insn >= ninsns) return -1;
        o->insn = insn;
        o->a = i - o->a, o->b = i - o->b, o->c = i - o->c;
        if (o->op == IR_CALL || o->op == IR_CALL_IF) {
            uint64_t helper = o->imm + exe_anchor();
            uint32_t id = 0;
            while (id < guest->helper_count && (!guest->helpers || (uint64_t)(uintptr_t)guest->helpers[id] != helper)) ++id;
            if (id == guest->helper_count) return -1;
            o->imm = helper;
        }
    }
    return 0;
}

// Memory a save makes blobs in, grown to the largest.
typedef struct BlobScratch {
    uint8_t *words;
    size_t words_cap;
    uint8_t *blob;
    size_t blob_cap;
} BlobScratch;

static int scratch_room(uint8_t **buf, size_t *cap, size_t need) {
    if (*cap >= need) return 0;
    uint8_t *grown = realloc(*buf, need + need / 2u);
    if (!grown) return -1;
    *buf = grown;
    *cap = need + need / 2u;
    return 0;
}

// Makes the blob of pool entry `e` in `s`: its size, or 0 for an entry no file can hold (a block
// larger than the format's limits) or whose code is not what its relocations say.
static size_t make_blob(const IrJitShare *share, const IrJitSharedEntry *e, size_t code_used, BlobScratch *s) {
    const IrBlock *b = &e->block;
    if (b->ninsns > IR_JIT_SHARE_MAX_INSNS || b->nops > IR_JIT_SHARE_MAX_OPS || e->orig_len == 0 ||
        e->orig_len > IR_JIT_SHARE_MAX_ORIG || e->nrelocs > IR_JIT_SHARE_MAX_RELOCS || e->code_bytes == 0 ||
        e->code_bytes > IR_JIT_SHARE_MAX_CODE || (size_t)e->code_off > code_used ||
        (size_t)e->code_bytes > code_used - (size_t)e->code_off)
        return 0;
    size_t insns_sz = (size_t)b->ninsns * sizeof(uint64_t), ops_sz = (size_t)b->nops * sizeof(IrOp);
    size_t relocs_sz = (size_t)e->nrelocs * sizeof(IrJitReloc);
    size_t first = sizeof(IrBlock) + insns_sz + ops_sz;
    const uint8_t *rec = (const uint8_t *)e + sizeof(IrJitSharedEntry);
    if ((size_t)e->relocs_off != sizeof(IrJitSharedEntry) + insns_sz + ops_sz + align_up(e->orig_len, 8u)) return 0;
    const uint8_t *orig = rec + insns_sz + ops_sz;
    const IrJitReloc *relocs = (const IrJitReloc *)(const void *)((const uint8_t *)e + e->relocs_off);
    size_t most = sizeof(IrJitShareBlobHead) + ir_jit_share_pack_bound((first + relocs_sz) / 8u) + e->orig_len +
                  e->code_bytes + 8u;
    if (scratch_room(&s->words, &s->words_cap, first + 8u) != 0 || scratch_room(&s->blob, &s->blob_cap, most) != 0)
        return 0;

    IrBlock copy = *b;
    block_to_file(&copy);
    memcpy(s->words, &copy, sizeof(copy));
    uint64_t at_pc = b->pc;
    for (uint32_t i = 0; i < b->ninsns; ++i) {
        uint64_t pc;
        memcpy(&pc, rec + (size_t)i * sizeof(pc), sizeof(pc));
        uint64_t step = pc - at_pc;
        memcpy(s->words + sizeof(IrBlock) + (size_t)i * sizeof(step), &step, sizeof(step));
        at_pc = pc;
    }
    IrOp *ops = (IrOp *)(void *)(s->words + sizeof(IrBlock) + insns_sz);
    if (ops_sz) memcpy(ops, rec + insns_sz, ops_sz);
    ops_to_file(ops, b->nops);

    IrJitShareBlobHead head;
    memset(&head, 0, sizeof(head));
    head.key = e->key;
    head.ninsns = b->ninsns, head.nops = b->nops, head.orig_len = e->orig_len, head.nrelocs = e->nrelocs;
    head.code_bytes = e->code_bytes;
    size_t at = sizeof(head);
    size_t packed = ir_jit_share_pack(s->words, first / 8u, s->blob + at, s->blob_cap - at);
    if (packed == SIZE_MAX) return 0;
    at += packed;
    size_t packed_relocs = ir_jit_share_pack(relocs, e->nrelocs, s->blob + at, s->blob_cap - at);
    if (packed_relocs == SIZE_MAX) return 0;
    at += packed_relocs;
    head.packed_bytes = (uint32_t)(packed + packed_relocs);
    memcpy(s->blob + at, orig, e->orig_len);
    at += e->orig_len;
    uint8_t *code = s->blob + at;
    memcpy(code, share->code_buf + e->code_off, e->code_bytes);
    for (uint32_t r = 0; r < e->nrelocs; ++r) {
        uint64_t value = 0;
        if (reloc_imm(code, e->code_bytes, &relocs[r], &value, 0) != 0) return 0;
        if (reloc_is_meta(&relocs[r])) {
            if (value != (uint64_t)(uintptr_t)b) return 0;
            value = 0;
        } else {
            value -= exe_anchor();
        }
        if (reloc_imm(code, e->code_bytes, &relocs[r], &value, 1) != 0) return 0;
    }
    at += e->code_bytes;
    while (at & 7u) s->blob[at++] = 0;
    head.blob_bytes = (uint32_t)at;
    memcpy(s->blob, &head, sizeof(head));
    head.check = ir_jit_share_blob_check((const IrJitShareBlobHead *)(const void *)s->blob);
    memcpy(s->blob, &head, sizeof(head));
    return at;
}

// The blob of pool entry `e` for a save: *blob and its size, or 0 (make_blob). A block taken from
// the attached file has its blob there already, which says the same as one made of it again would.
static size_t entry_blob(const IrJitShare *share, const IrJitSharedEntry *e, size_t code_used, BlobScratch *s,
                         const uint8_t **blob) {
    if (e->from_file) {
        const IrJitShareBlobHead *kept = ir_jit_share_file_blob(&share->file, e->from_file - 1u, 0);
        if (kept && memcmp(&kept->key, &e->key, sizeof(e->key)) == 0) {
            *blob = (const uint8_t *)kept;
            return kept->blob_bytes;
        }
    }
    size_t size = make_blob(share, e, code_used, s);
    *blob = s->blob;
    return size;
}

// Takes the block of the attached file's table entry `at` into the pool, as a publish puts one
// there (ir_jit_share_publish: room taken in the slabs by compare-and-swap, the record whole once
// its code_bytes is set, then hung in its chain), its record unpacked in place and its pointers
// made this process's. NULL for a blob that is not a block of this build (its sizes, its checksum,
// its guest, its helpers, the instructions its relocations name), when the pool is full, or while a
// save is under way: the block is then translated. Two processes may take one block at once; both
// copies are in the pool, as two publishes of one block are.
static const IrJitSharedEntry *take_blob(const IrJitShare *share, IrJitShareHeader *hdr, uint32_t at) {
    const IrJitShareBlobHead *blob = ir_jit_share_file_blob(&share->file, at, 1);
    if (!blob) return NULL;
    size_t insns_sz = (size_t)blob->ninsns * sizeof(uint64_t), ops_sz = (size_t)blob->nops * sizeof(IrOp);
    size_t base_meta = sizeof(IrJitSharedEntry) + insns_sz + ops_sz + align_up(blob->orig_len, 8u);
    size_t total_meta = align_up(base_meta + (size_t)blob->nrelocs * sizeof(IrJitReloc), 16u);
    const uint8_t *packed = (const uint8_t *)(blob + 1), *packed_end = packed + blob->packed_bytes;
    const uint8_t *orig = packed_end, *file_code = orig + blob->orig_len;

    atomic_fetch_add(&hdr->filling, 1u);
    const IrJitSharedEntry *taken = NULL;
    size_t meta_at = atomic_load(&hdr->saving) ? SIZE_MAX : reserve(&hdr->meta_used, share->meta_cap, total_meta);
    if (meta_at != SIZE_MAX && meta_at <= UINT32_MAX) {
        uint8_t *base = share->meta_buf + meta_at;
        IrJitSharedEntry *e = (IrJitSharedEntry *)(void *)base;
        uint64_t *insns = (uint64_t *)(void *)(base + sizeof(IrJitSharedEntry));
        IrOp *ops = (IrOp *)(void *)(base + sizeof(IrJitSharedEntry) + insns_sz);
        uint8_t *dst_orig = base + sizeof(IrJitSharedEntry) + insns_sz + ops_sz;
        IrJitReloc *relocs = (IrJitReloc *)(void *)(base + base_meta);
        memset(e, 0, offsetof(IrJitSharedEntry, block));
        const uint8_t *in = ir_jit_share_unpack(packed, packed_end, &e->block, (sizeof(IrBlock) + insns_sz + ops_sz) / 8u);
        if (in) in = ir_jit_share_unpack(in, packed_end, relocs, blob->nrelocs);
        int ok = in == packed_end;
        IrBlock *b = &e->block;
        const IrGuest *guest = NULL;
        if (ok) {
            uint64_t named;
            memcpy(&named, &b->guest, sizeof(named));
            named += exe_anchor();
            for (uint32_t g = 0; g < share->nguests && !guest; ++g)
                if ((uint64_t)(uintptr_t)share->guests[g] == named) guest = share->guests[g];
            ok = guest && b->ninsns == blob->ninsns && b->nops == blob->nops && b->nranges != 0 &&
                 b->nranges <= IR_BLOCK_RANGES && !b->oom;
        }
        b->guest = guest;
        b->insn_pc = blob->ninsns ? insns : NULL;
        b->ops = blob->nops ? ops : NULL;
        b->insn_cap = blob->ninsns;
        b->op_cap = blob->nops;
        b->term.ic_target = 0;
        if (ok) {
            uint64_t pc = b->pc;
            for (uint32_t i = 0; i < blob->ninsns; ++i) insns[i] = pc += insns[i];
            ok = ops_from_file(ops, blob->nops, blob->ninsns, guest) == 0;
        }
        e->key = blob->key;
        e->orig_len = blob->orig_len;
        e->orig_code = dst_orig;
        memcpy(dst_orig, orig, blob->orig_len);
        e->nrelocs = blob->nrelocs;
        e->relocs_off = (uint32_t)base_meta;
        e->from_file = at + 1u;
        // The record has its size whatever it holds: a save passes over one without code.
        __atomic_store_n(&e->record_bytes, (uint32_t)total_meta, __ATOMIC_RELEASE);
        size_t code_at = ok ? reserve(&hdr->code_used, share->code_cap, blob->code_bytes) : SIZE_MAX;
        if (code_at != SIZE_MAX && code_at <= UINT32_MAX) {
            uint8_t *code = share->code_buf + code_at;
            if (share->exec_ops.begin_write) share->exec_ops.begin_write(code, blob->code_bytes, share->exec_ops.ctx);
            memcpy(code, file_code, blob->code_bytes);
            for (uint32_t r = 0; r < blob->nrelocs && ok; ++r) {
                uint64_t value = 0;
                ok = reloc_imm(code, blob->code_bytes, &relocs[r], &value, 0) == 0;
                value = reloc_is_meta(&relocs[r]) ? (uint64_t)(uintptr_t)b : value + exe_anchor();
                ok = ok && reloc_imm(code, blob->code_bytes, &relocs[r], &value, 1) == 0;
            }
            if (share->exec_ops.end_write)
                share->exec_ops.end_write(code, ok ? blob->code_bytes : 0, share->exec_ops.ctx);
            if (ok) {
                e->fn = (IrJitShareBlockFn)(uintptr_t)code;
                e->code_off = (uint32_t)code_at;
                __atomic_store_n(&e->code_bytes, blob->code_bytes, __ATOMIC_RELEASE);
                chain_insert(hdr, e, (uint32_t)meta_at);
                atomic_fetch_add_explicit(&hdr->taken, 1u, memory_order_relaxed);
                taken = e;
            }
        }
    }
    atomic_fetch_sub(&hdr->filling, 1u);
    return taken;
}

int ir_jit_share_attach(IrJitShare *share,
                        const IrGuest *const *guests, size_t nguests,
                        const IrJitShareBuildId *expected_build,
                        const void *image, size_t bytes) {
    if (!share || !share->meta_buf || !share->code_buf || !guests || nguests == 0 ||
        nguests > IR_JIT_SHARE_GUESTS || !expected_build)
        return -1;
    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    memset(&share->file, 0, sizeof(share->file));
    share->nguests = 0;
    IrJitShareFileShape shape = {.host_arch = current_host_arch(), .entry_bytes = (uint32_t)sizeof(IrJitSharedEntry),
                                 .block_bytes = (uint32_t)sizeof(IrBlock), .op_bytes = (uint32_t)sizeof(IrOp)};
    IrJitShareFile file;
    if (hdr->magic != IR_JIT_SHARE_MAGIC || shape.host_arch == 0 ||
        ir_jit_share_file_open(&file, image, bytes, expected_build, &shape) != 0)
        return -1;
    share->file = file;
    for (size_t g = 0; g < nguests; ++g) share->guests[g] = guests[g];
    share->nguests = (uint32_t)nguests;
    // New blocks take link slots after the file's (ir_jit_share_take_links).
    if (atomic_load_explicit(&hdr->link_next, memory_order_relaxed) < file.links)
        atomic_store_explicit(&hdr->link_next, file.links, memory_order_relaxed);
    return 0;
}

uint64_t ir_jit_share_take_all(IrJitShare *share) {
    if (!share || !share->meta_buf || !share->file.count) return 0;
    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return 0;
    uint64_t took = 0;
    for (uint32_t at = 0; at < share->file.count; ++at) took += take_blob(share, hdr, at) != NULL;
    return took;
}

// ---- Saving -------------------------------------------------------------------------------------

// What a save writes, gathered into pieces of IR_JIT_SHARE_OUT_BYTES.
typedef struct SaveOut {
    IrJitShareWriteFn write_fn;
    void *io_ctx;
    uint8_t *buf;
    size_t used;
    uint64_t total;
    int failed;
} SaveOut;

static void out_flush(SaveOut *out) {
    if (out->used && !out->failed && out->write_fn(out->io_ctx, out->buf, out->used) != 0) out->failed = 1;
    out->used = 0;
}

static void out_bytes(SaveOut *out, const void *data, size_t len) {
    out->total += len;
    if (len >= IR_JIT_SHARE_OUT_BYTES) {
        out_flush(out);
        if (!out->failed && out->write_fn(out->io_ctx, data, len) != 0) out->failed = 1;
        return;
    }
    if (len > IR_JIT_SHARE_OUT_BYTES - out->used) out_flush(out);
    memcpy(out->buf + out->used, data, len);
    out->used += len;
}

static int more_first(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

// The slot of `hash` in an open-addressed set of `mask` + 1 32-bit slots that hold a number plus
// one whose hash `hashes` gives: where it is, or the free slot it goes in.
static uint32_t *seen_slot(uint32_t *slots, uint32_t mask, const uint64_t *hashes, uint64_t hash) {
    uint32_t slot = (uint32_t)hash & mask;
    while (slots[slot] && hashes[slots[slot] - 1u] != hash) slot = (slot + 1u) & mask;
    return &slots[slot];
}

static uint32_t pow2_slots(uint64_t count) {
    uint32_t slots = 16u;
    while ((uint64_t)slots < count * 2u && slots < (UINT32_C(1) << 31)) slots *= 2u;
    return slots;
}

// What the save's steps share: the pool's blocks in the order they came into it, and its memory.
typedef struct SaveWork {
    uint32_t *offs;     // the pool's whole records
    uint64_t *hashes;   // their keys' hashes
    uint8_t *state;     // SAVE_*
    uint32_t *sizes;    // their blobs' sizes, once a limit made the save measure them
    uint64_t *order;    // for the limit: (uses, place) of each
    uint32_t *seen;     // the set of their hashes
    uint8_t *file_taken; // the attached file's entries the pool has
    IrJitShareFileEntry *table;
    uint32_t *index;
    BlobScratch scratch;
    uint8_t *out_buf;
} SaveWork;

enum { SAVE_KEEP = 0, SAVE_AGAIN, SAVE_OVER, SAVE_UNFIT };

static void save_work_free(SaveWork *w) {
    free(w->offs), free(w->hashes), free(w->state), free(w->sizes), free(w->order), free(w->seen);
    free(w->file_taken), free(w->table), free(w->index), free(w->scratch.words), free(w->scratch.blob);
    free(w->out_buf);
}

// The file, written through `out`: 0 with *saved filled, or -1.
static int save_file(IrJitShare *share, IrJitShareHeader *hdr, const IrJitShareBuildId *build, uint64_t limit,
                     SaveOut *out, SaveWork *w, IrJitShareSaved *saved) {
    size_t hdr_bytes = header_bytes(share->meta_cap);
    size_t meta_used = atomic_load_explicit(&hdr->meta_used, memory_order_acquire);
    size_t code_used = atomic_load_explicit(&hdr->code_used, memory_order_acquire);
    if (meta_used > share->meta_cap || code_used > share->code_cap) return -1;
    const IrJitShareFile *old = &share->file;
    const size_t least = align_up(sizeof(IrJitSharedEntry), 16u);

    // The pool's records, one after another from the header: up to the first that has no size yet.
    size_t n = 0, cap = 0;
    for (size_t at = hdr_bytes; meta_used > at && meta_used - at >= least;) {
        const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + at);
        uint32_t bytes = __atomic_load_n(&e->record_bytes, __ATOMIC_ACQUIRE);
        if (bytes < least || (bytes & 15u) != 0 || bytes > meta_used - at) break;
        if (__atomic_load_n(&e->code_bytes, __ATOMIC_ACQUIRE) != 0) { // else a publish that did not end
            if (n == cap) {
                size_t more = cap ? cap * 2u : 4096u;
                uint32_t *grown = realloc(w->offs, more * sizeof(*grown));
                if (!grown) return -1;
                w->offs = grown;
                cap = more;
            }
            w->offs[n++] = (uint32_t)at;
        }
        at += bytes;
    }
    if (n > UINT32_MAX / 2u) return -1;
    uint32_t seen_mask = pow2_slots(n) - 1u;
    w->hashes = malloc((n ? n : 1u) * sizeof(*w->hashes));
    w->state = calloc(n ? n : 1u, 1u);
    w->seen = calloc((size_t)seen_mask + 1u, sizeof(*w->seen));
    w->file_taken = calloc(old->count ? old->count : 1u, 1u);
    w->table = malloc(((size_t)n + old->count + 1u) * sizeof(*w->table));
    w->out_buf = malloc(IR_JIT_SHARE_OUT_BYTES);
    if (!w->hashes || !w->state || !w->seen || !w->file_taken || !w->table || !w->out_buf) return -1;
    out->buf = w->out_buf;

    // Of two entries of one key the later is the one lookups find: the earlier is not kept.
    for (size_t i = n; i-- > 0;) {
        const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + w->offs[i]);
        w->hashes[i] = ir_jit_share_key_hash(&e->key);
        if (e->from_file && e->from_file - 1u < old->count) w->file_taken[e->from_file - 1u] = 1;
        uint32_t *slot = seen_slot(w->seen, seen_mask, w->hashes, w->hashes[i]);
        if (*slot) w->state[i] = SAVE_AGAIN;
        else *slot = (uint32_t)i + 1u;
    }

    // Under a limit that the pool's blocks may pass, their blobs are measured, and the blocks
    // lookups found most often are kept as far as the limit goes.
    const uint64_t fixed = sizeof(IrJitShareFileHead) + sizeof(IrJitShareFileTail) + 16u * sizeof(uint32_t);
    *saved = (IrJitShareSaved){0};
    if (limit) {
        uint64_t most = fixed;
        for (size_t i = 0; i < n; ++i) {
            if (w->state[i] != SAVE_KEEP) continue;
            const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + w->offs[i]);
            most += sizeof(IrJitShareBlobHead) + sizeof(IrJitSharedEntry) +
                    ir_jit_share_pack_bound((size_t)e->record_bytes / 8u) + e->orig_len + e->code_bytes + 8u +
                    IR_JIT_SHARE_FILE_PER_BLOCK;
        }
        if (most > limit) {
            // What a record packs to, measured on some of the blocks (making every blob twice, once
            // to measure it, doubles a save that the instance's end waits for): an eighth more than
            // the sample's, as the others may pack worse. What is written is held to the limit
            // whatever the estimate said.
            w->sizes = malloc((n ? n : 1u) * sizeof(*w->sizes));
            w->order = malloc((n ? n : 1u) * sizeof(*w->order));
            if (!w->sizes || !w->order) return -1;
            const size_t stride = n / IR_JIT_SHARE_SAVE_SAMPLE + 1u;
            uint64_t sample_packed = 0, sample_record = 0;
            for (size_t i = 0; i < n; i += stride) {
                const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + w->offs[i]);
                size_t size = w->state[i] == SAVE_KEEP ? make_blob(share, e, code_used, &w->scratch) : 0;
                size_t rest = sizeof(IrJitShareBlobHead) + e->orig_len + e->code_bytes;
                if (size <= rest) continue;
                sample_packed += size - rest;
                sample_record += e->record_bytes;
            }
            if (sample_record == 0) sample_packed = sample_record = 1u;
            sample_packed += sample_packed / 8u;
            size_t kept = 0;
            for (size_t i = 0; i < n; ++i) {
                if (w->state[i] != SAVE_KEEP) continue;
                const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + w->offs[i]);
                const IrJitShareBlobHead *made = e->from_file ? ir_jit_share_file_blob(old, e->from_file - 1u, 0) : NULL;
                uint64_t size = made ? made->blob_bytes
                                     : sizeof(IrJitShareBlobHead) + e->orig_len + e->code_bytes + 8u +
                                           (uint64_t)e->record_bytes * sample_packed / sample_record;
                w->sizes[i] = size > UINT32_MAX ? UINT32_MAX : (uint32_t)size;
                // First the blocks that came from the file: they served a run other than the one
                // that made them, which a block made in this run has yet to do. Then the most
                // found; of equals, the earlier in the pool.
                uint32_t uses = atomic_load_explicit(&e->uses, memory_order_relaxed);
                if (uses > INT32_MAX) uses = INT32_MAX;
                w->order[kept++] = (uint64_t)(e->from_file != 0) << 63 | (uint64_t)uses << 32 | (UINT32_MAX - (uint32_t)i);
            }
            qsort(w->order, kept, sizeof(*w->order), more_first);
            uint64_t takes = fixed;
            for (size_t k = 0; k < kept; ++k) {
                uint32_t i = UINT32_MAX - (uint32_t)w->order[k];
                uint64_t cost = (uint64_t)w->sizes[i] + IR_JIT_SHARE_FILE_PER_BLOCK;
                if (cost <= limit && takes <= limit - cost) {
                    takes += cost;
                } else {
                    w->state[i] = SAVE_OVER;
                    saved->over++;
                }
            }
        }
    }

    IrJitShareFileHead head = {.magic = IR_JIT_SHARE_DISK_MAGIC, .version = IR_JIT_SHARE_DISK_VERSION,
                               .host_arch = current_host_arch(), .build = *build};
    out_bytes(out, &head, sizeof(head));
    uint32_t count = 0;
    for (size_t i = 0; i < n && !out->failed; ++i) {
        if (w->state[i] != SAVE_KEEP) continue;
        const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + w->offs[i]);
        const uint8_t *blob;
        size_t size = entry_blob(share, e, code_used, &w->scratch, &blob);
        uint64_t at = out->total - sizeof(head);
        if (!size || at / 8u > UINT32_MAX) continue;
        if (limit && out->total + size + ((uint64_t)count + 1u) * IR_JIT_SHARE_FILE_PER_BLOCK +
                         sizeof(IrJitShareFileTail) > limit) {
            saved->over++; // it packed worse than was estimated
            continue;
        }
        out_bytes(out, blob, size);
        w->table[count++] = (IrJitShareFileEntry){.key_hash = w->hashes[i], .blob = (uint32_t)(at / 8u),
                                                  .blob_bytes = (uint32_t)size,
                                                  .uses = atomic_load_explicit(&e->uses, memory_order_relaxed),
                                                  .taken = e->from_file != 0};
    }
    uint64_t hot_bytes = out->total - sizeof(head);
    uint32_t hot_count = count;

    // Then what the attached file has that this instance did not take, the most recently used
    // first, as far as the limit goes; a block no instance used for IR_JIT_SHARE_KEEP_SAVES saves
    // is left behind. Their blobs are copied as they are (a later instance checks one when it
    // takes it).
    for (uint32_t age = 1; age <= IR_JIT_SHARE_KEEP_SAVES && !out->failed; ++age) {
        for (uint32_t f = 0; f < old->count && !out->failed; ++f) {
            const IrJitShareFileEntry *entry = &old->table[f];
            if (w->file_taken[f]) continue;
            if (entry->age >= (entry->taken ? IR_JIT_SHARE_KEEP_SAVES : IR_JIT_SHARE_KEEP_NEW)) {
                saved->old += age == 1;
                continue;
            }
            if ((uint32_t)entry->age + 1u != age) continue;
            const IrJitShareBlobHead *blob = ir_jit_share_file_blob(old, f, 0);
            if (!blob || *seen_slot(w->seen, seen_mask, w->hashes, entry->key_hash)) continue;
            uint64_t at = out->total - sizeof(head);
            if (at / 8u > UINT32_MAX) continue;
            if (limit && out->total + blob->blob_bytes + ((uint64_t)count + 1u) * IR_JIT_SHARE_FILE_PER_BLOCK +
                             sizeof(IrJitShareFileTail) > limit) {
                saved->over++;
                continue;
            }
            out_bytes(out, blob, blob->blob_bytes);
            w->table[count++] = (IrJitShareFileEntry){.key_hash = entry->key_hash, .blob = (uint32_t)(at / 8u),
                                                      .blob_bytes = blob->blob_bytes, .uses = entry->uses,
                                                      .age = (uint16_t)age, .taken = entry->taken != 0};
        }
    }
    if (count == 0 || out->failed) return -1;

    // The index: each entry in the first free slot from its hash's on. One whose key another has
    // (a file's entries may say anything) or that would lie too far is in no slot, so never found.
    uint32_t slots = pow2_slots(count);
    w->index = calloc(slots, sizeof(*w->index));
    if (!w->index) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t slot = (uint32_t)w->table[i].key_hash & (slots - 1u);
        for (unsigned probe = 0; probe < IR_JIT_SHARE_MAX_PROBES; ++probe, slot = (slot + 1u) & (slots - 1u)) {
            if (w->index[slot] && w->table[w->index[slot] - 1u].key_hash == w->table[i].key_hash) break;
            if (!w->index[slot]) {
                w->index[slot] = i + 1u;
                break;
            }
        }
    }
    uint64_t blobs_bytes = out->total - sizeof(head);
    IrJitShareFileTail tail = {.magic = IR_JIT_SHARE_TAIL_MAGIC, .blobs_bytes = blobs_bytes, .hot_bytes = hot_bytes,
                               .table_off = out->total, .count = count, .hot_count = hot_count, .index_slots = slots,
                               .entry_bytes = (uint32_t)sizeof(IrJitSharedEntry),
                               .block_bytes = (uint32_t)sizeof(IrBlock), .op_bytes = (uint32_t)sizeof(IrOp),
                               .links = atomic_load_explicit(&hdr->link_next, memory_order_relaxed)};
    out_bytes(out, w->table, (size_t)count * sizeof(*w->table));
    tail.index_off = out->total;
    out_bytes(out, w->index, (size_t)slots * sizeof(*w->index));
    tail.total_bytes = out->total + sizeof(tail);
    tail.check = ir_jit_share_tail_check(&head, &tail);
    out_bytes(out, &tail, sizeof(tail));
    out_flush(out);
    saved->bytes = out->total;
    saved->blocks = count;
    saved->used = hot_count;
    saved->kept = count - hot_count;
    return out->failed ? -1 : 0;
}

int ir_jit_share_save(IrJitShare *share,
                      const IrJitShareBuildId *build, uint64_t limit,
                      IrJitShareWriteFn write_fn, void *io_ctx, IrJitShareSaved *saved) {
    if (!share || !share->meta_buf || !share->code_buf || !build || !write_fn) return -1;
    if (current_host_arch() == 0) return -1;

    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return -1;
    if (!try_lock_writer(share, hdr)) return -1;
    // No publish starts from now on, and those under way end, but for one whose process was killed
    // half way: its record is a hole or ends what is saved (ir_jit_share_publish).
    atomic_store(&hdr->saving, 1u);
    for (unsigned spin = 0; atomic_load(&hdr->filling) != 0 && spin < IR_JIT_SHARE_SAVE_WAIT; ++spin)
        cpu_spin_relax();

    SaveOut out = {.write_fn = write_fn, .io_ctx = io_ctx};
    SaveWork work = {0};
    IrJitShareSaved wrote;
    int rc = save_file(share, hdr, build, limit, &out, &work, &wrote);
    save_work_free(&work);
    if (rc == 0 && saved) *saved = wrote;
    atomic_store(&hdr->saving, 0u);
    unlock_writer(share, hdr);
    return rc;
}

#else // !IR_JIT_SHARE_FILES: nothing is kept, and no file is attached

static const IrJitSharedEntry *take_blob(const IrJitShare *share, IrJitShareHeader *hdr, uint32_t at) {
    (void)share, (void)hdr, (void)at;
    return NULL;
}

int ir_jit_share_attach(IrJitShare *share, const IrGuest *const *guests, size_t nguests,
                        const IrJitShareBuildId *expected_build, const void *image, size_t bytes) {
    (void)share, (void)guests, (void)nguests, (void)expected_build, (void)image, (void)bytes;
    return -1;
}

uint64_t ir_jit_share_take_all(IrJitShare *share) {
    (void)share;
    return 0;
}

int ir_jit_share_save(IrJitShare *share, const IrJitShareBuildId *build, uint64_t limit, IrJitShareWriteFn write_fn,
                      void *io_ctx, IrJitShareSaved *saved) {
    (void)share, (void)build, (void)limit, (void)write_fn, (void)io_ctx, (void)saved;
    return -1;
}

#endif

uint32_t ir_jit_share_take_links(IrJitShare *share, uint32_t count) {
    if (!share || !share->meta_buf) return 0;
    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return 0;
    return atomic_fetch_add_explicit(&hdr->link_next, count, memory_order_relaxed);
}

uint64_t ir_jit_share_loaded_count(const IrJitShare *share) {
    if (!share || !share->meta_buf) return 0;
    const IrJitShareHeader *hdr = (const IrJitShareHeader *)(const void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return 0;
    return atomic_load_explicit(&hdr->taken, memory_order_relaxed);
}

uint64_t ir_jit_share_file_blocks(const IrJitShare *share) { return share ? share->file.count : 0; }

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
