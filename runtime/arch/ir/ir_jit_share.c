#include "ir_jit_share.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

enum {
    IR_JIT_SHARE_MAGIC = 0x564d4a53u, // "VMJS"
    // The directory has a set of IR_JIT_SHARE_WAYS slots for every IR_JIT_SHARE_META_PER_SET bytes
    // of the meta slab (rounded down to a power of two, at least IR_JIT_SHARE_LEAST_SETS): a
    // published block takes about 2 KiB of metadata, so the slab fills about when the directory
    // does, whatever size the worker gives it.
    IR_JIT_SHARE_WAYS = 4u,
    IR_JIT_SHARE_META_PER_SET = 8192u,
    IR_JIT_SHARE_LEAST_SETS = 16u,
    IR_JIT_SHARE_MIN_CODE_ROOM = 4096u,
    IR_JIT_SHARE_SPIN_LIMIT = 131072u,
    IR_JIT_SHARE_MAX_RELOCS = 512u,
    // The room a block's code is generated in before it is published (stage_block), at first and
    // at most: a block that needs more than the most is not published.
    IR_JIT_SHARE_STAGE_CODE = 64u * 1024u,
    IR_JIT_SHARE_STAGE_CODE_MAX = 1024u * 1024u,
    // How long a save waits for the publishes under way, in spins (about a second).
    IR_JIT_SHARE_SAVE_WAIT = 1u << 26,
    IR_JIT_SHARE_HOST_AARCH64 = 1u,
    IR_JIT_SHARE_HOST_X86_64 = 2u,
};

typedef struct IrJitShareHeader {
    uint32_t magic;
    _Atomic uint32_t writer_lock;
    _Atomic size_t meta_used;
    _Atomic size_t code_used;
    _Atomic uint64_t published;
    _Atomic uint64_t hits;
    _Atomic uint64_t loaded_published;
    _Atomic uint32_t replace_clock;
    _Atomic uint32_t reloc_all;
    // Publishes under way (ir_jit_share_publish), and a save under way, which takes no new ones
    // and waits a while for those to end (ir_jit_share_save): a save writes what does not change.
    _Atomic uint32_t filling;
    _Atomic uint32_t saving;
    _Atomic uint32_t link_next; // the link slots given out (ir_jit_share_take_links)
    uint32_t set_mask; // sets - 1; the sets follow the header
} IrJitShareHeader;

typedef _Atomic uint32_t IrJitShareSet[IR_JIT_SHARE_WAYS];

typedef struct IrJitShareDiskHeader {
    uint64_t magic;            // offset 0: IR_JIT_SHARE_DISK_MAGIC ("vmiaIJC1")
    uint64_t total_bytes;      // offset 8: sizeof(IrJitShareDiskHeader) + meta_payload + code_used
    uint32_t version;          // IR_JIT_SHARE_DISK_VERSION
    uint32_t host_arch;        // IR_JIT_SHARE_HOST_*
    uint32_t hdr_struct_bytes; // header_bytes(): the header and its directory
    uint32_t entry_bytes;      // sizeof(IrJitSharedEntry)
    uint32_t block_bytes;      // sizeof(IrBlock)
    uint32_t op_bytes;         // sizeof(IrOp)
    uint64_t meta_payload;     // meta_used - hdr_bytes
    uint64_t code_used;        // code_buf[0..code_used)
    uint64_t saved_meta_base;  // (uint64_t)(uintptr_t)share->meta_buf at save time
    uint64_t saved_code_base;  // (uint64_t)(uintptr_t)share->code_buf at save time
    uint64_t saved_exe_anchor; // (uint64_t)(uintptr_t)&ir_jit_share_init at save time
    uint64_t payload_fnv1a;    // 64-bit FNV-1a over meta_payload + code_used
    IrJitShareBuildId build;   // 40-byte worker binary identity
} IrJitShareDiskHeader;

_Static_assert(sizeof(IrJitShareDiskHeader) == 128, "IrJitShareDiskHeader must be 128 bytes");

static uint32_t current_host_arch(void) {
#if defined(__aarch64__) || defined(__arm64__)
    return IR_JIT_SHARE_HOST_AARCH64;
#elif defined(__x86_64__)
    return IR_JIT_SHARE_HOST_X86_64;
#else
    return 0;
#endif
}

static uint64_t fnv1a_update(uint64_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)data[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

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

// Sets for a meta slab of meta_cap bytes.
static uint32_t sets_for(size_t meta_cap) {
    size_t want = meta_cap / IR_JIT_SHARE_META_PER_SET;
    uint32_t sets = IR_JIT_SHARE_LEAST_SETS;
    while ((size_t)sets * 2u <= want && sets < (UINT32_C(1) << 30)) sets *= 2u;
    return sets;
}

// Bytes before the first entry: the header and the directory of a meta slab of meta_cap bytes.
static size_t header_bytes(size_t meta_cap) {
    return align_up(align_up(sizeof(IrJitShareHeader), 16u) + (size_t)sets_for(meta_cap) * sizeof(IrJitShareSet), 16u);
}

static _Atomic uint32_t *set_slots(IrJitShareHeader *hdr, uint32_t set) {
    IrJitShareSet *sets = (IrJitShareSet *)(void *)((uint8_t *)hdr + align_up(sizeof(IrJitShareHeader), 16u));
    return sets[set];
}

static inline uint32_t key_set_index(const IrJitShareHeader *hdr, const IrJitShareKey *k) {
    uint64_t h = k->ino ^ (k->dev * UINT64_C(0x9e3779b97f4a7c15));
    h ^= k->file_offset * UINT64_C(0xbf58476d1ce4e5b9);
    h ^= k->pc * UINT64_C(0x94d049bb133111eb);
    h ^= k->mtime_ns ^ (k->ctime_ns << 1) ^ k->flavor;
    h ^= h >> 30;
    h *= UINT64_C(0xbf58476d1ce4e5b9);
    h ^= h >> 27;
    return (uint32_t)(h & hdr->set_mask);
}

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

// Hangs the record at `meta_off` in its set: in an empty way, else over the way the clock names.
// Without a lock: publishers insert at once, and a reader sees the record whole (it was written
// before the release that hangs it).
static void bucket_insert(IrJitShareHeader *hdr, uint32_t set, uint32_t meta_off) {
    _Atomic uint32_t *slots = set_slots(hdr, set);
    for (unsigned way = 0; way < IR_JIT_SHARE_WAYS; ++way) {
        uint32_t expected = 0;
        if (atomic_compare_exchange_strong_explicit(&slots[way], &expected, meta_off, memory_order_release,
                                                    memory_order_relaxed))
            return;
    }
    uint32_t way = atomic_fetch_add_explicit(&hdr->replace_clock, 1u, memory_order_relaxed) & (IR_JIT_SHARE_WAYS - 1u);
    atomic_store_explicit(&slots[way], meta_off, memory_order_release);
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
    hdr->set_mask = sets_for(meta_cap) - 1u;
    atomic_init(&hdr->writer_lock, 0u);
    atomic_init(&hdr->meta_used, hdr_bytes);
    atomic_init(&hdr->code_used, 0u);
    atomic_init(&hdr->published, 0u);
    atomic_init(&hdr->hits, 0u);
    atomic_init(&hdr->loaded_published, 0u);
    atomic_init(&hdr->reloc_all, 1u);
    return 0;
}

void ir_jit_share_set_reloc_emitter(IrJitShare *share, IrJitShareEmitRelocFn emit_reloc, int movable) {
    if (!share) return;
    share->emit_reloc = emit_reloc;
    share->movable = (uint8_t)(movable != 0);
}

const IrJitSharedEntry *ir_jit_share_lookup(const IrJitShare *share,
                                            const IrCacheHost *host,
                                            const IrJitShareKey *probe_key, uint64_t pc) {
    if (!share || !share->meta_buf || !host || !probe_key) return NULL;
    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return NULL;

    uint32_t set = key_set_index(hdr, probe_key);
    size_t meta_cap = share->meta_cap;
    for (unsigned way = 0; way < IR_JIT_SHARE_WAYS; ++way) {
        uint32_t off = atomic_load_explicit(&set_slots(hdr, set)[way], memory_order_acquire);
        if (off == 0 || (size_t)off + sizeof(IrJitSharedEntry) > meta_cap) continue;
        const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + off);
        if (memcmp(&e->key, probe_key, sizeof(*probe_key)) != 0) continue;
        // Keyed by file and offset: movable code, made where the file was mapped elsewhere. The
        // offset makes the distance a multiple of the page, and the code needs one of 4 KiB (ADRP).
        uint64_t bias = probe_key->pc == 0 ? pc - e->block.pc : 0;
        if ((bias & 0xfffu) != 0 || (bias != 0 && !e->block.relocatable)) continue;
        if (!entry_bytes_match_host(e, host, bias)) continue;
        atomic_fetch_add_explicit(&hdr->hits, 1u, memory_order_relaxed);
        return e;
    }
    return NULL;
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
// hung in its set (bucket_insert). The code needs nothing of where it lies but what its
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
                bucket_insert(hdr, key_set_index(hdr, key0), (uint32_t)meta_at);
                atomic_fetch_add_explicit(&hdr->published, 1u, memory_order_relaxed);
                published = e;
            }
        }
    }
    atomic_fetch_sub(&hdr->filling, 1u);
    return published;
}

static int patch_a64_mov64(uint8_t *code, uint32_t code_bytes, uint32_t off,
                           uint64_t delta, int check_exact, uint64_t expected) {
    if ((off & 3u) != 0 || (size_t)off + 16u > (size_t)code_bytes) return -1;
    uint32_t w[4];
    memcpy(w, code + off, sizeof(w));
    uint32_t rd = w[0] & 31u;
    if ((w[0] & 0xffe00000u) != 0xd2800000u ||
        (w[1] & 0xffe0001fu) != (0xf2a00000u | rd) ||
        (w[2] & 0xffe0001fu) != (0xf2c00000u | rd) ||
        (w[3] & 0xffe0001fu) != (0xf2e00000u | rd)) {
        return -1;
    }
    uint64_t val = ((uint64_t)((w[0] >> 5) & 0xffffu) << 0) |
                   ((uint64_t)((w[1] >> 5) & 0xffffu) << 16) |
                   ((uint64_t)((w[2] >> 5) & 0xffffu) << 32) |
                   ((uint64_t)((w[3] >> 5) & 0xffffu) << 48);
    val += delta;
    if (check_exact && val != expected) return -1;
    w[0] = 0xd2800000u | (((uint32_t)((val >> 0) & 0xffffu)) << 5) | rd;
    w[1] = 0xf2a00000u | (((uint32_t)((val >> 16) & 0xffffu)) << 5) | rd;
    w[2] = 0xf2c00000u | (((uint32_t)((val >> 32) & 0xffffu)) << 5) | rd;
    w[3] = 0xf2e00000u | (((uint32_t)((val >> 48) & 0xffffu)) << 5) | rd;
    memcpy(code + off, w, sizeof(w));
    return 0;
}

static int patch_x64_imm64(uint8_t *code, uint32_t code_bytes, uint32_t off,
                           uint64_t delta, int check_exact, uint64_t expected) {
    if (off < 2u || (size_t)off + 8u > (size_t)code_bytes) return -1;
    uint8_t rex = code[off - 2u];
    uint8_t opc = code[off - 1u];
    if ((rex & 0xfeu) != 0x48u || (opc & 0xf8u) != 0xb8u) return -1;
    uint64_t val = 0;
    memcpy(&val, code + off, sizeof(val));
    val += delta;
    if (check_exact && val != expected) return -1;
    memcpy(code + off, &val, sizeof(val));
    return 0;
}

// Moves the pointers to a block that code made for `&block - delta` holds (IR_JIT_RELOC_META_*) by
// `delta`: each must then be `expected`. 0, or -1 for a relocation that is not one of this host's.
static int patch_meta_relocs(uint8_t *code, uint32_t code_bytes, const IrJitReloc *relocs, uint32_t nrelocs,
                             uint64_t delta, uint64_t expected) {
    uint32_t arch = current_host_arch();
    for (uint32_t r = 0; r < nrelocs; ++r) {
        int rc = 0;
        switch (relocs[r].kind) {
        case IR_JIT_RELOC_META_A64:
            rc = arch != IR_JIT_SHARE_HOST_AARCH64
                     ? -1
                     : patch_a64_mov64(code, code_bytes, relocs[r].code_off, delta, 1, expected);
            break;
        case IR_JIT_RELOC_META_X64:
            rc = arch != IR_JIT_SHARE_HOST_X86_64
                     ? -1
                     : patch_x64_imm64(code, code_bytes, relocs[r].code_off, delta, 1, expected);
            break;
        case IR_JIT_RELOC_EXE_A64:
        case IR_JIT_RELOC_EXE_X64:
            break;
        default:
            rc = -1;
        }
        if (rc != 0) return -1;
    }
    return 0;
}

int ir_jit_share_save(IrJitShare *share,
                      const IrJitShareBuildId *build,
                      IrJitShareWriteFn write_fn, void *io_ctx) {
    if (!share || !share->meta_buf || !share->code_buf || !build || !write_fn) return -1;
    uint32_t arch = current_host_arch();
    if (arch == 0) return -1;

    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)share->meta_buf;
    if (hdr->magic != IR_JIT_SHARE_MAGIC) return -1;
    if (!try_lock_writer(share, hdr)) return -1;
    // No publish starts from now on, and those under way end, but for one whose process was killed
    // half way: its record is a hole or ends what is saved (ir_jit_share_publish).
    atomic_store(&hdr->saving, 1u);
    for (unsigned spin = 0; atomic_load(&hdr->filling) != 0 && spin < IR_JIT_SHARE_SAVE_WAIT; ++spin)
        cpu_spin_relax();

    size_t hdr_bytes = header_bytes(share->meta_cap);
    size_t meta_used = atomic_load_explicit(&hdr->meta_used, memory_order_acquire);
    size_t code_used = atomic_load_explicit(&hdr->code_used, memory_order_acquire);
    uint32_t reloc_all = atomic_load_explicit(&hdr->reloc_all, memory_order_relaxed);
    // The records, one after another from the header: up to the first that has no size yet.
    size_t meta_end = hdr_bytes;
    while (meta_used > meta_end && meta_used - meta_end >= align_up(sizeof(IrJitSharedEntry), 16u)) {
        const IrJitSharedEntry *e = (const IrJitSharedEntry *)(const void *)(share->meta_buf + meta_end);
        uint32_t bytes = __atomic_load_n(&e->record_bytes, __ATOMIC_ACQUIRE);
        if (bytes < align_up(sizeof(IrJitSharedEntry), 16u) || (bytes & 15u) != 0 || bytes > meta_used - meta_end)
            break;
        meta_end += bytes;
    }
    if (!reloc_all || meta_end <= hdr_bytes || meta_used > share->meta_cap || code_used == 0 ||
        code_used > share->code_cap) {
        atomic_store(&hdr->saving, 0u);
        unlock_writer(share, hdr);
        return -1;
    }

    size_t meta_payload = meta_end - hdr_bytes;
    uint64_t csum = UINT64_C(0xcbf29ce484222325);
    csum = fnv1a_update(csum, share->meta_buf + hdr_bytes, meta_payload);
    csum = fnv1a_update(csum, share->code_buf, code_used);

    IrJitShareDiskHeader dh;
    memset(&dh, 0, sizeof(dh));
    dh.magic = IR_JIT_SHARE_DISK_MAGIC;
    dh.total_bytes = (uint64_t)sizeof(dh) + (uint64_t)meta_payload + (uint64_t)code_used;
    dh.version = IR_JIT_SHARE_DISK_VERSION;
    dh.host_arch = arch;
    dh.hdr_struct_bytes = (uint32_t)hdr_bytes;
    dh.entry_bytes = (uint32_t)sizeof(IrJitSharedEntry);
    dh.block_bytes = (uint32_t)sizeof(IrBlock);
    dh.op_bytes = (uint32_t)sizeof(IrOp);
    dh.meta_payload = (uint64_t)meta_payload;
    dh.code_used = (uint64_t)code_used;
    dh.saved_meta_base = (uint64_t)(uintptr_t)share->meta_buf;
    dh.saved_code_base = (uint64_t)(uintptr_t)share->code_buf;
    dh.saved_exe_anchor = (uint64_t)(uintptr_t)&ir_jit_share_init;
    dh.payload_fnv1a = csum;
    dh.build = *build;

    int rc = write_fn(io_ctx, &dh, sizeof(dh));
    if (rc == 0) rc = write_fn(io_ctx, share->meta_buf + hdr_bytes, meta_payload);
    if (rc == 0) {
        uint8_t staging[16384];
        size_t off = 0;
        while (off < code_used) {
            size_t chunk = code_used - off;
            if (chunk > sizeof(staging)) chunk = sizeof(staging);
            memcpy(staging, share->code_buf + off, chunk);
            if (write_fn(io_ctx, staging, chunk) != 0) {
                rc = -1;
                break;
            }
            off += chunk;
        }
    }
    atomic_store(&hdr->saving, 0u);
    unlock_writer(share, hdr);
    return rc == 0 ? 0 : -1;
}

int ir_jit_share_load(IrJitShare *share,
                      const IrGuest *const *guests, size_t nguests,
                      const IrJitShareBuildId *expected_build,
                      IrJitShareReadFn read_fn, void *io_ctx) {
    if (!share || !share->meta_buf || !share->code_buf ||
        !guests || nguests == 0 || !expected_build || !read_fn) {
        return -1;
    }
    uint32_t arch = current_host_arch();
    if (arch == 0) return -1;

    uint8_t *meta_buf = share->meta_buf;
    size_t meta_cap = share->meta_cap;
    uint8_t *code_buf = share->code_buf;
    size_t code_cap = share->code_cap;
    IrJitShareExecOps saved_ops = share->exec_ops;
    IrJitShareEmitRelocFn saved_emit = share->emit_reloc;
    uint8_t saved_movable = share->movable;
    if (ir_jit_share_init(share, meta_buf, meta_cap, code_buf, code_cap, &saved_ops) != 0) return -1;
    share->emit_reloc = saved_emit;
    share->movable = saved_movable;

    // The entries go back where they were in the slab: the file is of a slab of the same size.
    size_t hdr_bytes = header_bytes(meta_cap);
    IrJitShareDiskHeader dh;
    if (read_fn(io_ctx, &dh, sizeof(dh)) != 0) return -1;

    if (dh.magic != IR_JIT_SHARE_DISK_MAGIC ||
        dh.version != IR_JIT_SHARE_DISK_VERSION ||
        dh.host_arch != arch ||
        dh.hdr_struct_bytes != (uint32_t)hdr_bytes ||
        dh.entry_bytes != (uint32_t)sizeof(IrJitSharedEntry) ||
        dh.block_bytes != (uint32_t)sizeof(IrBlock) ||
        dh.op_bytes != (uint32_t)sizeof(IrOp) ||
        memcmp(&dh.build, expected_build, sizeof(*expected_build)) != 0 ||
        dh.meta_payload == 0 || (dh.meta_payload & 15u) != 0 ||
        dh.meta_payload > (uint64_t)(meta_cap - hdr_bytes) ||
        dh.code_used == 0 || dh.code_used > (uint64_t)code_cap ||
        dh.total_bytes != (uint64_t)sizeof(dh) + dh.meta_payload + dh.code_used) {
        return -1;
    }

    size_t meta_payload = (size_t)dh.meta_payload;
    size_t code_used = (size_t)dh.code_used;
    if (read_fn(io_ctx, meta_buf + hdr_bytes, meta_payload) != 0) goto fail_reset;

    int code_unlocked = 0;
    if (share->exec_ops.begin_write) {
        share->exec_ops.begin_write(code_buf, code_used, share->exec_ops.ctx);
        code_unlocked = 1;
    }

    {
        uint8_t staging[16384];
        size_t off = 0;
        while (off < code_used) {
            size_t chunk = code_used - off;
            if (chunk > sizeof(staging)) chunk = sizeof(staging);
            if (read_fn(io_ctx, staging, chunk) != 0) goto fail_unlock;
            memcpy(code_buf + off, staging, chunk);
            off += chunk;
        }
    }

    {
        uint64_t csum = UINT64_C(0xcbf29ce484222325);
        csum = fnv1a_update(csum, meta_buf + hdr_bytes, meta_payload);
        csum = fnv1a_update(csum, code_buf, code_used);
        if (csum != dh.payload_fnv1a) goto fail_unlock;
    }

    uint64_t meta_delta = (uint64_t)(uintptr_t)meta_buf - dh.saved_meta_base;
    uint64_t exe_delta = (uint64_t)(uintptr_t)&ir_jit_share_init - dh.saved_exe_anchor;
    size_t entry_sz = align_up(sizeof(IrJitSharedEntry), 8u);
    size_t meta_end = hdr_bytes + meta_payload;
    size_t off = hdr_bytes;
    uint64_t loaded_blocks = 0;
    uint32_t link_next = 0;
    IrJitShareHeader *hdr = (IrJitShareHeader *)(void *)meta_buf;

    while (off < meta_end) {
        if (meta_end - off < align_up(sizeof(IrJitSharedEntry), 16u)) goto fail_unlock;
        IrJitSharedEntry *e = (IrJitSharedEntry *)(void *)(meta_buf + off);
        if (e->record_bytes < align_up(sizeof(IrJitSharedEntry), 16u) ||
            (e->record_bytes & 15u) != 0 ||
            (size_t)e->record_bytes > meta_end - off) {
            goto fail_unlock;
        }
        if (e->code_bytes == 0) { // a publish that did not end: a hole
            off += (size_t)e->record_bytes;
            continue;
        }
        if (e->block.nranges == 0 || e->block.nranges > IR_BLOCK_RANGES ||
            e->block.ninsns > 4096u || e->block.nops > 65536u ||
            e->orig_len == 0 || e->orig_len > 65536u ||
            e->nrelocs > IR_JIT_SHARE_MAX_RELOCS) {
            goto fail_unlock;
        }
        size_t insns_sz = align_up((size_t)e->block.ninsns * sizeof(uint64_t), 8u);
        size_t ops_sz = align_up((size_t)e->block.nops * sizeof(IrOp), 8u);
        size_t code_copy_sz = align_up((size_t)e->orig_len, 8u);
        size_t relocs_sz = align_up((size_t)e->nrelocs * sizeof(IrJitReloc), 8u);
        size_t base_meta = entry_sz + insns_sz + ops_sz + code_copy_sz;
        if ((size_t)e->relocs_off != base_meta ||
            align_up(base_meta + relocs_sz, 16u) != (size_t)e->record_bytes) {
            goto fail_unlock;
        }
        if ((size_t)e->code_off >= code_used || e->code_bytes == 0 ||
            (size_t)e->code_bytes > code_used - (size_t)e->code_off) {
            goto fail_unlock;
        }
        const IrGuest *expected_guest = NULL;
        for (size_t g = 0; g < nguests && !expected_guest; ++g)
            if ((uint64_t)(uintptr_t)e->block.guest + exe_delta == (uint64_t)(uintptr_t)guests[g]) expected_guest = guests[g];
        if (!expected_guest) goto fail_unlock;

        uint8_t *ebase = meta_buf + off;
        uint64_t *dst_insns = (uint64_t *)(void *)(ebase + entry_sz);
        IrOp *dst_ops = (IrOp *)(void *)(ebase + entry_sz + insns_sz);
        uint8_t *dst_orig = ebase + entry_sz + insns_sz + ops_sz;

        for (uint32_t k = 0; k < e->block.nops; ++k) {
            IrOp *op = &dst_ops[k];
            if (op->op == IR_CALL || op->op == IR_CALL_IF) {
                uint64_t hptr = op->imm + exe_delta;
                int matched = 0;
                for (uint32_t hid = 0; hid < expected_guest->helper_count; ++hid) {
                    if (expected_guest->helpers &&
                        (uint64_t)(uintptr_t)expected_guest->helpers[hid] == hptr) {
                        matched = 1;
                        break;
                    }
                }
                if (!matched) goto fail_unlock;
                op->imm = hptr;
            }
        }

        uint8_t *code_dst = code_buf + e->code_off;
        const IrJitReloc *relocs = (const IrJitReloc *)(const void *)(ebase + e->relocs_off);
        uint64_t expected_block_ptr = (uint64_t)(uintptr_t)&e->block;
        for (uint32_t r = 0; r < e->nrelocs; ++r) {
            uint32_t roff = relocs[r].code_off;
            uint32_t rkind = relocs[r].kind;
            int prc = -1;
            switch (rkind) {
            case IR_JIT_RELOC_META_A64:
                if (arch == IR_JIT_SHARE_HOST_AARCH64)
                    prc = patch_a64_mov64(code_dst, e->code_bytes, roff, meta_delta, 1, expected_block_ptr);
                break;
            case IR_JIT_RELOC_EXE_A64:
                if (arch == IR_JIT_SHARE_HOST_AARCH64)
                    prc = patch_a64_mov64(code_dst, e->code_bytes, roff, exe_delta, 0, 0);
                break;
            case IR_JIT_RELOC_META_X64:
                if (arch == IR_JIT_SHARE_HOST_X86_64)
                    prc = patch_x64_imm64(code_dst, e->code_bytes, roff, meta_delta, 1, expected_block_ptr);
                break;
            case IR_JIT_RELOC_EXE_X64:
                if (arch == IR_JIT_SHARE_HOST_X86_64)
                    prc = patch_x64_imm64(code_dst, e->code_bytes, roff, exe_delta, 0, 0);
                break;
            default:
                break;
            }
            if (prc != 0) goto fail_unlock;
        }

        e->fn = (IrJitShareBlockFn)(uintptr_t)code_dst;
        e->orig_code = dst_orig;
        e->block.guest = expected_guest;
        e->block.insn_pc = e->block.ninsns ? dst_insns : NULL;
        e->block.ops = e->block.nops ? dst_ops : NULL;
        e->block.insn_cap = e->block.ninsns;
        e->block.op_cap = e->block.nops;
        e->block.term.ic_target = 0;
        // New blocks take link slots after the loaded ones' (ir_jit_share_take_links).
        uint32_t links_end = e->block.link_base + ir_jit_block_links(&e->block);
        if (links_end > link_next) link_next = links_end;

        bucket_insert(hdr, key_set_index(hdr, &e->key), (uint32_t)off);
        loaded_blocks++;
        off += (size_t)e->record_bytes;
    }

    if (off != meta_end || loaded_blocks == 0) goto fail_unlock;

    if (code_unlocked && share->exec_ops.end_write) {
        share->exec_ops.end_write(code_buf, code_used, share->exec_ops.ctx);
    }

    atomic_store_explicit(&hdr->meta_used, meta_end, memory_order_relaxed);
    atomic_store_explicit(&hdr->code_used, code_used, memory_order_relaxed);
    atomic_store_explicit(&hdr->published, loaded_blocks, memory_order_relaxed);
    atomic_store_explicit(&hdr->loaded_published, loaded_blocks, memory_order_relaxed);
    atomic_store_explicit(&hdr->link_next, link_next, memory_order_relaxed);
    atomic_store_explicit(&hdr->reloc_all, 1u, memory_order_release);
    return 0;

fail_unlock:
    if (code_unlocked && share->exec_ops.end_write) {
        share->exec_ops.end_write(code_buf, 0, share->exec_ops.ctx);
    }
fail_reset:
    (void)ir_jit_share_init(share, meta_buf, meta_cap, code_buf, code_cap, &saved_ops);
    share->emit_reloc = saved_emit;
    share->movable = saved_movable;
    return -1;
}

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
    return atomic_load_explicit(&hdr->loaded_published, memory_order_relaxed);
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
