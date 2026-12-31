// snapshot_slim: post-process a multi-process VMIA session snapshot to shrink its cold pool.
//
// Usage:
//   snapshot_slim [--rootfs PACK] [--zstd LEVEL] [--order READS] INPUT.snap OUTPUT.snap
//   snapshot_slim --pages [--zstd LEVEL] INPUT.snap TRACED.snap
//
// Generic optimizations applied to SNAPSHOT_LAZY_TOC (v1) + SNAPSHOT_SESSION_COLD_POOL:
//   1. Content-addressed back-referencing to `PACK` (ELFROOT1/2/3): 4 KiB pages that match a
//      regular file page (or PE section 4 KiB page) in the mounted rootfs pack are replaced by
//      0-byte SNAPSHOT_LAZY_CODEC_PACK (3) references into the pack. Contiguous pack hits are
//      coalesced into single TOC entries.
//   2. Zstd recompression (`--zstd LEVEL`, default 6; 0 leaves what is compressed as it is):
//      unmatched cold runs are compressed with Zstd (SNAPSHOT_LAZY_CODEC_ZSTD = 1, falling back to
//      RAW if larger) and content-deduplicated across all session members into
//      SNAPSHOT_SESSION_COLD_POOL.
//   3. Order of use (`--order READS`; refactor/43-lazy-snapshot-cos.md, section 5.2): what a restore of
//      INPUT read comes first in the pool, in the order it was read, so that the next restore over a
//      network reads on through one stretch. READS has a line `offset length` for each read, as the
//      page's vmiaAotTraining() gives them (`order`). What it did not read follows, as it was;
//      with --rootfs, only that is taken from the pack. What was read of neighbouring pages at about the
//      same time is one part, of up to 64 KiB; what was not read is in no part with what was.
//   4. By page (`--pages`; section 5.2.2): each page is a part of its own, found nowhere else in the pool.
//      Such a snapshot is larger and slower to restore, and what a restore of it reads is what the programs
//      in it touch, whatever they are, page by page: the READS to lay TRACED itself out by.
//
// Build: cc -O2 runtime/tools/snapshot_slim.c -lzstd -o snapshot_slim
//    or, without libzstd (--zstd 0 is the default then, and a pool that has Zstd is refused):
//        cc -O2 -DSNAPSHOT_SLIM_NO_ZSTD runtime/tools/snapshot_slim.c -o snapshot_slim

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef SNAPSHOT_SLIM_NO_ZSTD
#include <zstd.h>
#endif

enum {
    SEC_END = 0,
    SEC_SESSION_MEMBER = 16,
    SEC_LAZY_TOC = 26,
    SEC_SESSION_COLD_POOL = 35,
    SEC_FLAG_REQUIRED = 1u << 16,
    CODEC_RAW = 0,
    CODEC_ZSTD = 1,
    CODEC_LZ4 = 2,
    CODEC_PACK = 3,
    PAGE_SIZE = 4096,
    SEC_HEADER = 1,
    SEC_REGION = 3,
    PART_MAX = 65536, // of memory, in one part: what a restore brings at once
    // Pages first read this many reads apart are not in one part: those of the second would come long before
    // they are used.
    PART_READS = 4096,
};

static inline uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void wr32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void wr64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

typedef struct {
    uint8_t *data;
    size_t size;
    size_t cap;
} Buf;

static int buf_reserve(Buf *b, size_t extra) {
    if (extra > SIZE_MAX - b->size) return -1;
    size_t need = b->size + extra;
    if (need <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap : 65536;
    while (ncap < need) {
        size_t step = ncap < (32u << 20) ? ncap : (32u << 20);
        ncap = ncap <= SIZE_MAX - step ? ncap + step : need;
    }
    uint8_t *p = realloc(b->data, ncap);
    if (!p) return -1;
    b->data = p;
    b->cap = ncap;
    return 0;
}

static int buf_put(Buf *b, const void *src, size_t len) {
    if (buf_reserve(b, len)) return -1;
    if (len) memcpy(b->data + b->size, src, len);
    b->size += len;
    return 0;
}

static int buf_put_u8(Buf *b, uint8_t v) { return buf_put(b, &v, 1); }
static int buf_put_u32(Buf *b, uint32_t v) { uint8_t tmp[4]; wr32(tmp, v); return buf_put(b, tmp, 4); }
static int buf_put_u64(Buf *b, uint64_t v) { uint8_t tmp[8]; wr64(tmp, v); return buf_put(b, tmp, 8); }

static int buf_put_section(Buf *b, uint32_t type, uint32_t flags, const void *payload, uint64_t len) {
    uint8_t hdr[16];
    wr32(hdr, type);
    wr32(hdr + 4, flags);
    wr64(hdr + 8, len);
    if (buf_put(b, hdr, 16)) return -1;
    return buf_put(b, payload, (size_t)len);
}

static int lz4_decompress_block(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len) {
    const uint8_t *ip = src, *iend = src + src_len;
    uint8_t *op = dst, *oend = dst + dst_len;
    while (ip < iend) {
        unsigned tok = *ip++;
        size_t ll = tok >> 4;
        if (ll == 15) {
            uint8_t b;
            do {
                if (ip >= iend) return -1;
                b = *ip++;
                ll += b;
            } while (b == 255);
        }
        if (ll > (size_t)(iend - ip) || ll > (size_t)(oend - op)) return -1;
        memcpy(op, ip, ll);
        ip += ll;
        op += ll;
        if (ip >= iend) break;
        if (iend - ip < 2) return -1;
        unsigned off = (unsigned)ip[0] | ((unsigned)ip[1] << 8);
        ip += 2;
        if (!off || (size_t)(op - dst) < off) return -1;
        size_t ml = (tok & 15u) + 4u;
        if ((tok & 15u) == 15u) {
            uint8_t b;
            do {
                if (ip >= iend) return -1;
                b = *ip++;
                ml += b;
            } while (b == 255);
        }
        if (ml > (size_t)(oend - op)) return -1;
        uint8_t *m = op - off;
        while (ml--) *op++ = *m++;
    }
    return op == oend ? 0 : -1;
}

// Zstd, when the tool is built with it.
typedef struct {
    int level; // 0: compress nothing
#ifndef SNAPSHOT_SLIM_NO_ZSTD
    ZSTD_CCtx *pack;
    ZSTD_DCtx *unpack;
#endif
} Zstd;

#ifdef SNAPSHOT_SLIM_NO_ZSTD
static int zstd_init(Zstd *z, int level) { z->level = 0; return level; }
static void zstd_destroy(Zstd *z) { (void)z; }
static size_t zstd_pack(Zstd *z, const uint8_t *src, size_t len, Buf *out) {
    (void)z, (void)src, (void)len, (void)out;
    return 0;
}
static int zstd_unpack(Zstd *z, const uint8_t *src, size_t len, uint8_t *dst, size_t dst_len) {
    (void)z, (void)src, (void)len, (void)dst, (void)dst_len;
    return -1;
}
#else
static int zstd_init(Zstd *z, int level) {
    *z = (Zstd){.level = level, .pack = ZSTD_createCCtx(), .unpack = ZSTD_createDCtx()};
    return z->pack && z->unpack ? 0 : -1;
}
static void zstd_destroy(Zstd *z) {
    ZSTD_freeCCtx(z->pack);
    ZSTD_freeDCtx(z->unpack);
}
// Appends `src` compressed to `out`; how long that is, or 0, and nothing appended, when it is not shorter.
static size_t zstd_pack(Zstd *z, const uint8_t *src, size_t len, Buf *out) {
    size_t most = ZSTD_compressBound(len);
    if (z->level <= 0 || buf_reserve(out, most)) return 0;
    size_t size = ZSTD_compressCCtx(z->pack, out->data + out->size, most, src, len, z->level);
    if (ZSTD_isError(size) || size >= len) return 0;
    out->size += size;
    return size;
}
static int zstd_unpack(Zstd *z, const uint8_t *src, size_t len, uint8_t *dst, size_t dst_len) {
    size_t got = ZSTD_decompressDCtx(z->unpack, dst, dst_len, src, len);
    return ZSTD_isError(got) || got != dst_len ? -1 : 0;
}
#endif

static uint64_t hash_bytes(const uint8_t *p, size_t len) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        h ^= rd64(p + i);
        h *= UINT64_C(0x100000001b3);
    }
    for (; i < len; ++i) {
        h ^= p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h ? h : 1;
}

// ---- Rootfs pack 4 KiB page index ---------------------------------------------------------------

typedef struct {
    uint64_t hash;
    uint64_t offset;
} PackSlot;

typedef struct {
    const uint8_t *base;
    uint64_t size;
    PackSlot *slots;
    size_t mask;
    size_t count;
} PackIndex;

static int pack_index_grow(PackIndex *idx) {
    size_t ncap = idx->slots ? (idx->mask + 1) * 2 : (1u << 18);
    PackSlot *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return -1;
    size_t nmask = ncap - 1;
    if (idx->slots) {
        size_t ocap = idx->mask + 1;
        for (size_t i = 0; i < ocap; ++i) {
            if (!idx->slots[i].hash) continue;
            size_t j = (size_t)idx->slots[i].hash & nmask;
            while (ns[j].hash) j = (j + 1) & nmask;
            ns[j] = idx->slots[i];
        }
        free(idx->slots);
    }
    idx->slots = ns;
    idx->mask = nmask;
    return 0;
}

static int pack_index_insert(PackIndex *idx, uint64_t off) {
    if (!idx->slots || (idx->count + 1) * 2 > idx->mask + 1) {
        if (pack_index_grow(idx)) return -1;
    }
    uint64_t h = hash_bytes(idx->base + off, PAGE_SIZE);
    size_t j = (size_t)h & idx->mask;
    while (idx->slots[j].hash) {
        if (idx->slots[j].hash == h && memcmp(idx->base + idx->slots[j].offset, idx->base + off, PAGE_SIZE) == 0)
            return 0;
        j = (j + 1) & idx->mask;
    }
    idx->slots[j] = (PackSlot){.hash = h, .offset = off};
    idx->count++;
    return 0;
}

static uint64_t pack_index_find(const PackIndex *idx, const uint8_t *page) {
    if (!idx->slots) return UINT64_MAX;
    uint64_t h = hash_bytes(page, PAGE_SIZE);
    size_t j = (size_t)h & idx->mask;
    while (idx->slots[j].hash) {
        if (idx->slots[j].hash == h && memcmp(idx->base + idx->slots[j].offset, page, PAGE_SIZE) == 0)
            return idx->slots[j].offset;
        j = (j + 1) & idx->mask;
    }
    return UINT64_MAX;
}

static int pack_index_build(PackIndex *idx, const uint8_t *base, uint64_t size) {
    memset(idx, 0, sizeof(*idx));
    idx->base = base;
    idx->size = size;
    if (size < 24) return -1;
    size_t rec_size = 0;
    if (memcmp(base, "ELFROOT3", 8) == 0) rec_size = 40;
    else if (memcmp(base, "ELFROOT2", 8) == 0) rec_size = 32;
    else if (memcmp(base, "ELFROOT1", 8) == 0) rec_size = 24;
    else return -1;

    uint64_t count = rd64(base + 8);
    if (count > (size - 24) / rec_size) return -1;
    for (uint64_t i = 0; i < count; ++i) {
        const uint8_t *rec = base + 24 + i * rec_size;
        uint64_t off = rd64(rec + 8);
        uint64_t len = rd64(rec + 16);
        uint32_t mode = rec_size >= 32 ? rd32(rec + 24) : 0100755u;
        if ((mode & 0170000u) != 0100000u || len < PAGE_SIZE || off > size || len > size - off) continue;
        for (uint64_t o = 0; o + PAGE_SIZE <= len; o += PAGE_SIZE) {
            if (pack_index_insert(idx, off + o)) return -1;
        }
        // PE sections have FileAlignment (often 512 bytes) != SectionAlignment (4096 bytes).
        if (len >= 0x100 && base[off] == 'M' && base[off + 1] == 'Z') {
            uint32_t pe = rd32(base + off + 0x3c);
            if (pe <= len - 24 && memcmp(base + off + pe, "PE\0\0", 4) == 0) {
                uint16_t nsec = rd16(base + off + pe + 6);
                uint16_t optsz = rd16(base + off + pe + 20);
                uint64_t sec_off = (uint64_t)pe + 24 + optsz;
                for (uint16_t s = 0; s < nsec && sec_off + (uint64_t)(s + 1) * 40 <= len; ++s) {
                    const uint8_t *sh = base + off + sec_off + (uint64_t)s * 40;
                    uint32_t raw_sz = rd32(sh + 16);
                    uint32_t raw_ptr = rd32(sh + 20);
                    if ((raw_ptr & (PAGE_SIZE - 1)) && raw_ptr + PAGE_SIZE <= len) {
                        uint32_t lim = (uint64_t)raw_ptr + raw_sz <= len ? raw_sz : (uint32_t)(len - raw_ptr);
                        for (uint32_t o = 0; o + PAGE_SIZE <= lim; o += PAGE_SIZE) {
                            if (pack_index_insert(idx, off + raw_ptr + o)) return -1;
                        }
                    }
                }
            }
        }
    }
    return 0;
}

// ---- Deduplicated output cold pool --------------------------------------------------------------

typedef struct {
    uint64_t hash;
    uint64_t pool_off;
    uint64_t rank; // of its first use (Order), UINT64_MAX: not used
    uint32_t len;
} PoolSlot;

typedef struct {
    Buf buf;
    PoolSlot *slots;
    size_t mask;
    size_t count;
} ColdPool;

static int pool_grow(ColdPool *p) {
    size_t ncap = p->slots ? (p->mask + 1) * 2 : 16384;
    PoolSlot *ns = calloc(ncap, sizeof(*ns));
    if (!ns) return -1;
    size_t nmask = ncap - 1;
    if (p->slots) {
        size_t ocap = p->mask + 1;
        for (size_t i = 0; i < ocap; ++i) {
            if (!p->slots[i].hash) continue;
            size_t j = (size_t)p->slots[i].hash & nmask;
            while (ns[j].hash) j = (j + 1) & nmask;
            ns[j] = p->slots[i];
        }
        free(p->slots);
    }
    p->slots = ns;
    p->mask = nmask;
    return 0;
}

// `apart`: not where the same bytes are already.
static int pool_intern(ColdPool *p, const uint8_t *data, uint32_t len, uint64_t rank, int apart, uint64_t *out_off) {
    if (apart) {
        *out_off = p->buf.size;
        return buf_put(&p->buf, data, len);
    }
    if (!p->slots || (p->count + 1) * 2 > p->mask + 1) {
        if (pool_grow(p)) return -1;
    }
    uint64_t h = hash_bytes(data, len);
    size_t j = (size_t)h & p->mask;
    while (p->slots[j].hash) {
        if (p->slots[j].hash == h && p->slots[j].len == len &&
            memcmp(p->buf.data + p->slots[j].pool_off, data, len) == 0) {
            if (rank < p->slots[j].rank) p->slots[j].rank = rank;
            *out_off = p->slots[j].pool_off;
            return 0;
        }
        j = (j + 1) & p->mask;
    }
    uint64_t off = p->buf.size;
    if (buf_put(&p->buf, data, len)) return -1;
    p->slots[j] = (PoolSlot){.hash = h, .pool_off = off, .rank = rank, .len = len};
    p->count++;
    *out_off = off;
    return 0;
}

// ---- The order of use ---------------------------------------------------------------------------

typedef struct {
    uint64_t start, end, rank;
} OrderRead;

typedef struct {
    OrderRead *reads; // by start
    size_t count;
    uint64_t longest;
} Order;

static int by_start(const void *a, const void *b) {
    const OrderRead *x = a, *y = b;
    if (x->start != y->start) return x->start < y->start ? -1 : 1;
    return x->rank < y->rank ? -1 : x->rank > y->rank;
}

static int order_load(Order *order, const char *path) {
    FILE *in = fopen(path, "r");
    if (!in) return -1;
    size_t capacity = 0;
    unsigned long long offset, length;
    int fields;
    while ((fields = fscanf(in, "%llu %llu", &offset, &length)) == 2) {
        if (!length || length > UINT64_MAX - offset) continue;
        if (order->count == capacity) {
            capacity = capacity ? capacity * 2 : 4096;
            OrderRead *reads = realloc(order->reads, capacity * sizeof(*reads));
            if (!reads) break;
            order->reads = reads;
        }
        order->reads[order->count] = (OrderRead){offset, offset + length, order->count};
        ++order->count;
        if (length > order->longest) order->longest = length;
    }
    fclose(in);
    if (fields != EOF || !order->count) return -1;
    qsort(order->reads, order->count, sizeof(*order->reads), by_start);
    return 0;
}

// The first read of any of [start, end) of the input, or UINT64_MAX.
static uint64_t order_rank(const Order *order, uint64_t start, uint64_t end) {
    size_t low = 0, high = order->count;
    uint64_t from = start > order->longest ? start - order->longest : 0, rank = UINT64_MAX;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (order->reads[middle].start < from) low = middle + 1;
        else high = middle;
    }
    for (; low < order->count && order->reads[low].start < end; ++low)
        if (order->reads[low].end > start && order->reads[low].rank < rank) rank = order->reads[low].rank;
    return rank;
}

typedef struct {
    uint64_t from, to, rank;
    uint32_t len;
} Placed;

static int by_rank(const void *a, const void *b) {
    const Placed *x = a, *y = b;
    if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
    return x->from < y->from ? -1 : x->from > y->from;
}

static int by_from(const void *a, const void *b) {
    const Placed *x = a, *y = b;
    return x->from < y->from ? -1 : x->from > y->from;
}

// Lays the pool out by rank and has the TOC entries of `out`, whose top-level sections are all there but
// the pool, say where their bytes are now. How much of it is used, into `used`.
static int pool_arrange(ColdPool *p, Buf *out, uint64_t *used) {
    Placed *placed = malloc((p->count ? p->count : 1) * sizeof(*placed));
    uint8_t *data = malloc(p->buf.size ? p->buf.size : 1);
    if (!placed || !data) {
        free(placed);
        free(data);
        return -1;
    }
    size_t count = 0;
    for (size_t j = 0; p->slots && j <= p->mask; ++j)
        if (p->slots[j].hash)
            placed[count++] = (Placed){p->slots[j].pool_off, 0, p->slots[j].rank, p->slots[j].len};
    qsort(placed, count, sizeof(*placed), by_rank);
    uint64_t at = 0;
    for (size_t i = 0; i < count; ++i) {
        memcpy(data + at, p->buf.data + placed[i].from, placed[i].len);
        placed[i].to = at;
        at += placed[i].len;
        if (placed[i].rank != UINT64_MAX) *used = at;
    }
    free(p->buf.data);
    p->buf.data = data;
    qsort(placed, count, sizeof(*placed), by_from);
    for (size_t pos = 16; pos + 16 <= out->size;) {
        uint8_t *section = out->data + pos;
        uint64_t size = rd64(section + 8);
        pos += 16 + size;
        if (rd32(section) != SEC_SESSION_MEMBER || size < 20) continue;
        for (uint64_t m = 20; m + 16 <= size;) {
            uint8_t *part = section + 16 + m;
            uint64_t length = rd64(part + 8);
            m += 16 + length;
            if (rd32(part) != SEC_LAZY_TOC || (rd32(part + 4) & 0xffffu) != 1 || length < 4) continue;
            for (uint32_t i = 0, n = rd32(part + 16); i < n; ++i) {
                uint8_t *entry = part + 20 + (size_t)i * 26;
                if (entry[24] == CODEC_PACK) continue;
                Placed key = {.from = rd64(entry + 16)};
                const Placed *found = bsearch(&key, placed, count, sizeof(*placed), by_from);
                if (!found) {
                    free(placed);
                    return -1;
                }
                wr64(entry + 16, found->to);
            }
        }
    }
    free(placed);
    return 0;
}

static int emit_toc_entry(Buf *toc, uint32_t *count, uint64_t start, uint32_t raw_len, uint32_t comp_len,
                          uint64_t rel_off, uint8_t codec, uint8_t shared) {
    if (buf_put_u64(toc, start) || buf_put_u32(toc, raw_len) || buf_put_u32(toc, comp_len) ||
        buf_put_u64(toc, rel_off) || buf_put_u8(toc, codec) || buf_put_u8(toc, shared))
        return -1;
    (*count)++;
    return 0;
}

// ---- The parts of a member's memory -------------------------------------------------------------

// Pages that follow one another, gathered from the input's parts to be one of the output's.
typedef struct {
    uint64_t start, first, last; // the address; the first and the last read of any of it (UINT64_MAX: none)
    uint32_t size;
    uint8_t shared;
    uint8_t bytes[PART_MAX];
} Part;

typedef struct {
    const PackIndex *pack;
    Zstd zstd;
    int pages; // --pages
    ColdPool pool;
    Buf packed; // room for one part
    uint64_t pack_bytes, raw_bytes;
    // Of the member that is written now:
    uint32_t page; // the guest's page: no part begins or ends within one
    Buf toc;
    uint32_t count;
    uint64_t *mappings; // where they start, ascending: a part lies in one of them
    size_t mapping_count, mapping_capacity;
    Part part;
} Writer;

static int store(Writer *w, uint64_t start, const uint8_t *bytes, uint32_t size, uint64_t rank, uint8_t shared) {
    uint32_t length = size;
    uint8_t codec = CODEC_RAW;
    uint64_t at;
    w->packed.size = 0;
    if (zstd_pack(&w->zstd, bytes, size, &w->packed)) {
        bytes = w->packed.data;
        length = (uint32_t)w->packed.size;
        codec = CODEC_ZSTD;
    }
    w->raw_bytes += size;
    return pool_intern(&w->pool, bytes, length, rank, w->pages, &at) ||
           emit_toc_entry(&w->toc, &w->count, start, size, length, at, codec, shared) ? -1 : 0;
}

// Where the pack has the guest page at `page`, or UINT64_MAX.
static uint64_t page_in(const Writer *w, const PackIndex *files, const uint8_t *page) {
    uint64_t at = pack_index_find(files, page);
    if (at == UINT64_MAX || w->page == PAGE_SIZE) return at;
    return w->page <= files->size - at && !memcmp(files->base + at, page, w->page) ? at : UINT64_MAX;
}

// Writes the part, and leaves it empty. What is used stays in the pool, where it is read in one stretch: the pack is
// as scattered as the pool was.
static int part_flush(Writer *w) {
    static const PackIndex none;
    Part *part = &w->part;
    const PackIndex *files = part->first == UINT64_MAX ? w->pack : &none;
    for (uint32_t at = 0, size; at < part->size; at += size) {
        uint64_t found = page_in(w, files, part->bytes + at);
        for (size = w->page; at + size < part->size; size += w->page) {
            const uint8_t *page = part->bytes + at + size;
            if (found == UINT64_MAX ? page_in(w, files, page) != UINT64_MAX
                                    : found + size + w->page > files->size || memcmp(files->base + found + size, page, w->page)) break;
        }
        if (found == UINT64_MAX) {
            if (store(w, part->start + at, part->bytes + at, size, part->first, part->shared)) return -1;
        } else {
            if (emit_toc_entry(&w->toc, &w->count, part->start + at, size, 0, found, CODEC_PACK, part->shared)) return -1;
            w->pack_bytes += size;
        }
    }
    part->size = 0;
    return 0;
}

static int starts_mapping(const Writer *w, uint64_t address) {
    size_t low = 0, high = w->mapping_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (w->mappings[middle] < address) low = middle + 1;
        else high = middle;
    }
    return low < w->mapping_count && w->mappings[low] == address;
}

// Adds memory first read at `rank`; the part so far is written when this does not belong in it.
static int part_add(Writer *w, uint64_t start, const uint8_t *bytes, uint32_t size, uint64_t rank, uint8_t shared) {
    Part *part = &w->part;
    if (part->size) {
        uint64_t first = rank < part->first ? rank : part->first, last = rank > part->last ? rank : part->last;
        int together = part->start + part->size == start && part->shared == shared && size <= PART_MAX - part->size &&
                       (rank == UINT64_MAX) == (part->first == UINT64_MAX) && last - first < PART_READS &&
                       !starts_mapping(w, start);
        if (!together && part_flush(w)) return -1;
    }
    if (size > PART_MAX) { // larger than this tool makes them: in pieces, each a part
        for (uint64_t at = 0; at < size; at += PART_MAX)
            if (part_add(w, start + at, bytes + at, (uint32_t)(size - at < PART_MAX ? size - at : PART_MAX), rank, shared)) return -1;
        return 0;
    }
    if (!part->size) *part = (Part){.start = start, .first = UINT64_MAX, .shared = shared};
    memcpy(part->bytes + part->size, bytes, size);
    part->size += size;
    if (rank < part->first) part->first = rank;
    if (rank > part->last) part->last = rank;
    return 0;
}

static int by_address(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

// TOC entries by address, so that what is next to each other in memory comes one after the other.
static int by_entry(const void *a, const void *b) {
    const uint8_t *x = *(const uint8_t *const *)a, *y = *(const uint8_t *const *)b;
    if (rd64(x) != rd64(y)) return rd64(x) < rd64(y) ? -1 : 1;
    return x < y ? -1 : x > y;
}

static int mapping_add(Writer *w, uint64_t start) {
    if (w->mapping_count == w->mapping_capacity) {
        size_t capacity = w->mapping_capacity ? w->mapping_capacity * 2 : 256;
        uint64_t *mappings = realloc(w->mappings, capacity * sizeof(*mappings));
        if (!mappings) return -1;
        w->mappings = mappings;
        w->mapping_capacity = capacity;
    }
    w->mappings[w->mapping_count++] = start;
    return 0;
}

static int write_all(int fd, const uint8_t *data, size_t size) {
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, data + done, size - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

static void usage(void) {
    fprintf(stderr, "usage: snapshot_slim [--rootfs PACK] [--zstd LEVEL] [--order READS] INPUT.snap OUTPUT.snap\n"
                    "       snapshot_slim --pages [--zstd LEVEL] INPUT.snap TRACED.snap\n");
}

int main(int argc, char **argv) {
    const char *rootfs_path = NULL;
#ifdef SNAPSHOT_SLIM_NO_ZSTD
    int zstd_level = 0;
#else
    int zstd_level = 6;
#endif
    const char *order_path = NULL;
    int pages = 0;
    const char *in_path = NULL;
    const char *out_path = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc) {
            rootfs_path = argv[++i];
        } else if (strcmp(argv[i], "--zstd") == 0 && i + 1 < argc) {
            zstd_level = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--order") == 0 && i + 1 < argc) {
            order_path = argv[++i];
        } else if (strcmp(argv[i], "--pages") == 0) {
            pages = 1;
        } else if (!in_path) {
            in_path = argv[i];
        } else if (!out_path) {
            out_path = argv[i];
        } else {
            usage();
            return 2;
        }
    }
    if (!in_path || !out_path || (pages && (order_path || rootfs_path))) {
        usage();
        return 2;
    }
    Order order = {0};
    if (order_path && order_load(&order, order_path)) {
        fprintf(stderr, "snapshot_slim: %s: no list of reads\n", order_path);
        return 1;
    }

    PackIndex pack = {0};
    int pfd = -1;
    uint8_t *pmap = NULL;
    uint64_t psize = 0;
    if (rootfs_path) {
        pfd = open(rootfs_path, O_RDONLY);
        struct stat pst;
        if (pfd < 0 || fstat(pfd, &pst) < 0) {
            perror("open rootfs");
            return 1;
        }
        psize = (uint64_t)pst.st_size;
        pmap = mmap(NULL, psize, PROT_READ, MAP_PRIVATE, pfd, 0);
        if (pmap == MAP_FAILED) {
            perror("mmap rootfs");
            return 1;
        }
        if (pack_index_build(&pack, pmap, psize)) {
            fprintf(stderr, "snapshot_slim: invalid rootfs pack %s\n", rootfs_path);
            return 1;
        }
    }

    int ifd = open(in_path, O_RDONLY);
    struct stat ist;
    if (ifd < 0 || fstat(ifd, &ist) < 0) {
        perror("open input");
        return 1;
    }
    uint64_t isize = (uint64_t)ist.st_size;
    if (isize < 16) {
        fprintf(stderr, "snapshot_slim: input too small\n");
        return 1;
    }
    uint8_t *imap = mmap(NULL, isize, PROT_READ, MAP_PRIVATE, ifd, 0);
    if (imap == MAP_FAILED) {
        perror("mmap input");
        return 1;
    }

    // Locate input SNAPSHOT_SESSION_COLD_POOL.
    const uint8_t *in_pool = NULL;
    uint64_t in_pool_size = 0;
    for (uint64_t pos = 16; pos + 16 <= isize;) {
        uint32_t t = rd32(imap + pos);
        uint64_t ln = rd64(imap + pos + 8);
        if (ln > isize - (pos + 16)) {
            fprintf(stderr, "snapshot_slim: damaged top-level section\n");
            return 1;
        }
        if (t == SEC_SESSION_COLD_POOL) {
            in_pool = imap + pos + 16;
            in_pool_size = ln;
        }
        pos += 16 + ln;
    }

    Buf out = {0};
    static Writer writer; // a part is too large for a stack
    Writer *w = &writer;
    w->pack = &pack;
    w->pages = pages;
    if (buf_put(&out, imap, 16)) return 1;

    if (zstd_init(&w->zstd, zstd_level)) {
        fprintf(stderr, "snapshot_slim: no Zstd here (--zstd 0)\n");
        return 1;
    }
    unsigned tocs = 0;
    uint8_t *raw_buf = NULL;
    size_t raw_cap = 0;

    for (uint64_t pos = 16; pos + 16 <= isize;) {
        uint32_t t = rd32(imap + pos);
        uint32_t fl = rd32(imap + pos + 4);
        uint64_t ln = rd64(imap + pos + 8);
        const uint8_t *pay = imap + pos + 16;
        pos += 16 + ln;

        if (t == SEC_SESSION_COLD_POOL || t == SEC_END) continue; // rewritten at the end
        if (t == 15 /* SNAPSHOT_SESSION_OBJECT */ && fl == 1u /* SNAPSHOT_REQUIRED */ && ln >= 8192) {
            w->packed.size = 0;
            if (buf_put_u64(&w->packed, ln)) return 1;
            if (zstd_pack(&w->zstd, pay, (size_t)ln, &w->packed) && w->packed.size < ln) {
                if (buf_put_section(&out, t, fl | 0x100u, w->packed.data, w->packed.size)) return 1;
                continue;
            }
        }
        if (t != SEC_SESSION_MEMBER || ln < 20) {
            if (buf_put_section(&out, t, fl, pay, ln)) return 1;
            continue;
        }

        uint32_t pid = rd32(pay);
        const uint8_t *mimg = pay + 4;
        uint64_t msz = ln - 4;
        Buf mbuf = {0};
        if (buf_put_u32(&mbuf, pid) || buf_put(&mbuf, mimg, 16)) return 1;
        w->mapping_count = 0;
        w->page = PAGE_SIZE;

        for (uint64_t mp = 16; mp + 16 <= msz;) {
            uint32_t st = rd32(mimg + mp);
            uint32_t sfl = rd32(mimg + mp + 4);
            uint64_t sln = rd64(mimg + mp + 8);
            const uint8_t *spay = mimg + mp + 16;
            mp += 16 + sln;

            uint32_t sver = sfl & 0xffffu;
            if (st == SEC_HEADER && sln >= 6) w->page = rd32(spay + 2); // after the machine
            if (w->page < PAGE_SIZE || w->page > PART_MAX || w->page & (w->page - 1)) {
                fprintf(stderr, "snapshot_slim: a guest with pages of %u bytes\n", w->page);
                return 1;
            }
            if (st == SEC_REGION && sln >= 8 && mapping_add(w, rd64(spay))) return 1;
            if (st != SEC_LAZY_TOC || sver != 1 || sln < 4) {
                if (buf_put_section(&mbuf, st, sfl, spay, sln)) return 1;
                continue;
            }
            uint32_t cnt = rd32(spay);
            if ((uint64_t)cnt * 26 + 4 > sln) {
                fprintf(stderr, "snapshot_slim: damaged LAZY_TOC\n");
                return 1;
            }
            ++tocs;
            if (w->mapping_count) qsort(w->mappings, w->mapping_count, sizeof(*w->mappings), by_address);
            w->toc.size = 0;
            w->count = 0;
            if (buf_put_u32(&w->toc, 0)) return 1; // placeholder for count

            const uint8_t **entries = malloc((cnt ? cnt : 1) * sizeof(*entries));
            if (!entries) return 1;
            for (uint32_t i = 0; i < cnt; ++i) entries[i] = spay + 4 + (size_t)i * 26;
            qsort(entries, cnt, sizeof(*entries), by_entry);
            for (uint32_t i = 0; i < cnt; ++i) {
                const uint8_t *e = entries[i];
                uint64_t estart = rd64(e);
                uint32_t eraw = rd32(e + 8);
                uint32_t ecomp = rd32(e + 12);
                uint64_t erel = rd64(e + 16);
                uint8_t ecodec = e[24];
                uint8_t eshared = e[25];

                if (ecodec == CODEC_PACK) {
                    if (pages) { // a restore reads these from the pack: their use would not be seen
                        fprintf(stderr, "snapshot_slim: %s refers to a rootfs pack already: --pages is of the snapshot before that\n",
                                in_path);
                        return 1;
                    }
                    if (part_flush(w) || emit_toc_entry(&w->toc, &w->count, estart, eraw, 0, erel, CODEC_PACK, eshared))
                        return 1;
                    w->pack_bytes += eraw;
                    continue;
                }
                if (!in_pool || erel > in_pool_size || ecomp > in_pool_size - erel) {
                    fprintf(stderr, "snapshot_slim: cold pool entry out of bounds\n");
                    return 1;
                }
                const uint64_t at = (uint64_t)(in_pool - imap) + erel;
                const uint64_t rank = order.count ? order_rank(&order, at, at + ecomp) : UINT64_MAX;
                if (!pages && zstd_level <= 0 && ecodec != CODEC_RAW && (rank != UINT64_MAX || !pack.slots)) { // as it is
                    uint64_t kept = 0;
                    if (part_flush(w) || pool_intern(&w->pool, in_pool + erel, ecomp, rank, 0, &kept) ||
                        emit_toc_entry(&w->toc, &w->count, estart, eraw, ecomp, kept, ecodec, eshared))
                        return 1;
                    w->raw_bytes += eraw;
                    continue;
                }
                if (eraw > raw_cap) {
                    uint8_t *g = realloc(raw_buf, eraw);
                    if (!g) return 1;
                    raw_buf = g;
                    raw_cap = eraw;
                }
                if (ecodec == CODEC_RAW) {
                    if (ecomp != eraw) return 1;
                    memcpy(raw_buf, in_pool + erel, eraw);
                } else if (ecodec == CODEC_LZ4) {
                    if (lz4_decompress_block(in_pool + erel, ecomp, raw_buf, eraw)) {
                        fprintf(stderr, "snapshot_slim: lz4 decode failed\n");
                        return 1;
                    }
                } else if (ecodec == CODEC_ZSTD) {
                    if (zstd_unpack(&w->zstd, in_pool + erel, ecomp, raw_buf, eraw)) {
                        fprintf(stderr, "snapshot_slim: zstd decode failed\n");
                        return 1;
                    }
                } else {
                    fprintf(stderr, "snapshot_slim: unknown codec %u\n", ecodec);
                    return 1;
                }

                if (eraw % w->page || estart % w->page) return 1;
                for (uint64_t p = 0; pages && p < eraw; p += w->page)
                    if (store(w, estart + p, raw_buf + p, w->page, UINT64_MAX, eshared)) return 1;
                if (!pages && part_add(w, estart, raw_buf, eraw, rank, eshared)) return 1;
            }
            free(entries);
            if (part_flush(w)) return 1;
            wr32(w->toc.data, w->count);
            if (buf_put_section(&mbuf, st, sfl, w->toc.data, w->toc.size)) return 1;
        }

        if (buf_put_section(&out, SEC_SESSION_MEMBER, fl, mbuf.data, mbuf.size)) return 1;
        free(mbuf.data);
    }

    if ((pages || order.count) && !tocs) {
        fprintf(stderr, "snapshot_slim: %s: no session with a cold pool, so no parts to lay out\n", in_path);
        return 1;
    }
    uint64_t used = 0;
    if (order.count && pool_arrange(&w->pool, &out, &used)) {
        fprintf(stderr, "snapshot_slim: cannot lay the pool out\n");
        return 1;
    }
    if (w->pool.buf.size > 0) {
        if (buf_put_section(&out, SEC_SESSION_COLD_POOL, SEC_FLAG_REQUIRED, w->pool.buf.data, w->pool.buf.size))
            return 1;
    }
    if (buf_put_section(&out, SEC_END, 0, NULL, 0)) return 1;

    int ofd = open(out_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (ofd < 0 || write_all(ofd, out.data, out.size) || close(ofd)) {
        perror("write output");
        return 1;
    }

    printf("snapshot_slim: %.1f MiB -> %.1f MiB (pack_refs=%.1f MiB raw, cold_pool=%.1f MiB from %.1f MiB raw, zstd=%d)\n",
           isize / 1048576.0, out.size / 1048576.0, w->pack_bytes / 1048576.0, w->pool.buf.size / 1048576.0,
           w->raw_bytes / 1048576.0, zstd_level);

    if (order.count)
        printf("snapshot_slim: of the pool, %.1f MiB are used, by %zu reads, and come first\n", used / 1048576.0, order.count);
    free(order.reads);
    free(w->packed.data);
    free(w->toc.data);
    free(w->mappings);
    free(raw_buf);
    zstd_destroy(&w->zstd);
    free(out.data);
    free(w->pool.buf.data);
    free(w->pool.slots);
    free(pack.slots);
    munmap(imap, isize);
    close(ifd);
    if (pmap) munmap(pmap, psize);
    if (pfd >= 0) close(pfd);
    return 0;
}
