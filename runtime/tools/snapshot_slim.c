// snapshot_slim: lays out a snapshot, of one process or of a session, for others to fetch.
//
// Usage:
//   snapshot_slim [--rootfs PACK] [--zstd LEVEL] [--order READS] INPUT.snap OUTPUT.snap
//   snapshot_slim --pages [--zstd LEVEL] INPUT.snap TRACED.snap
//
// What it does knows nothing of the programs in the snapshot (refactor/43-lazy-snapshot-cos.md, sections 5.2, 5.3):
//   1. Memory that is a file's: pages that the root pack PACK (ELFROOT1/2/3) has, in a file or in a section of a
//      PE file, are named there (SNAPSHOT_COLD_PACK) and leave the snapshot.
//   2. The rest of the memory (SNAPSHOT_POOL), each part once, in groups of GROUP bytes that Zstandard compresses
//      whole (`--zstd LEVEL`, 19 by default; 0 compresses nothing), and so every other section of 4 KiB and more.
//   3. Order of use (`--order READS`): what a restore of INPUT read comes first, in the order it was read, so that
//      the next restore over a network reads on through one stretch. READS has a line `offset length` for each read
//      of the pool, as the page's vmiaAotTraining() gives them (`order`). What it did not read follows, as it was;
//      with --rootfs, only that is taken from the pack. What was read of neighbouring pages at about the same time
//      is one part, of up to 64 KiB; what was not read is in no part with what was.
//   4. By page (`--pages`; section 5.2.2): each page is a part of its own, found nowhere else in the pool. What a
//      restore of such a snapshot reads is what the programs in it touch, whatever they are, page by page: the
//      READS to lay TRACED itself out by.
//
// Build: cc -O2 -pthread runtime/tools/snapshot_slim.c -lzstd -o snapshot_slim
//    or, without libzstd (what is compressed with it is refused, and nothing is compressed):
//        cc -O2 -DSNAPSHOT_SLIM_NO_ZSTD runtime/tools/snapshot_slim.c -o snapshot_slim

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef SNAPSHOT_SLIM_NO_ZSTD
#include <pthread.h>
#include <stdatomic.h>
#include <zstd.h>
#endif

// core/snapshot/snapshot.h, codec.h, pool.h.
enum {
    FORMAT = 3,
    SEC_END = 0,
    SEC_HEADER = 1,
    SEC_REGION = 3,
    SEC_SESSION_MEMBER = 16,
    SEC_COLD_PAGES = 26,
    SEC_POOL = 35,
    FLAG_REQUIRED = 1 << 0,
    FLAG_PACKED = 1 << 8,
    PACK_LEAST = 4096,
    PACK_MOST = 1 << 29, // a reader refuses a packed section of more
    CODEC_RAW = 0,
    CODEC_ZSTD = 1,
    CODEC_LZ4 = 2,
    GROUP_SAME = 3,
    GROUP_LENGTH = (1 << 30) - 1,
    GROUP_MOST = 1 << 22,
    ENTRY = 21, // bytes of one in SEC_COLD_PAGES: address, length, offset, flags
    COLD_PACK = 1,

    GROUP = 1 << 18, // what a reader brings and decodes at once
    PAGE_SIZE = 4096,
    PART_MAX = 65536, // of memory, in one part
    // Pages first read this many reads apart are not in one part: those of the second would come long before
    // they are used.
    PART_READS = 4096,
};

_Noreturn static void die(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void die(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fputs("snapshot_slim: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    exit(1);
}

static void *room(void *old, size_t size) {
    void *bytes = realloc(old, size ? size : 1);
    if (!bytes) die("no memory for %zu bytes", size);
    return bytes;
}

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

static uint8_t *buf_room(Buf *b, size_t extra) {
    if (extra > SIZE_MAX / 2 - b->size) die("a buffer of more than %zu bytes", b->size);
    size_t need = b->size + extra;
    if (need > b->cap) {
        size_t step = b->cap < (32u << 20) ? b->cap + 65536 : 32u << 20;
        b->cap = need > b->cap + step ? need : b->cap + step;
        b->data = room(b->data, b->cap);
    }
    return b->data + b->size;
}

static void buf_put(Buf *b, const void *src, size_t len) {
    uint8_t *to = buf_room(b, len);
    if (len) memcpy(to, src, len);
    b->size += len;
}

static void buf_put_u32(Buf *b, uint32_t v) { wr32(buf_room(b, 4), v); b->size += 4; }
static void buf_put_u64(Buf *b, uint64_t v) { wr64(buf_room(b, 8), v); b->size += 8; }

static void buf_put_section(Buf *b, uint32_t type, uint32_t flags, const void *payload, size_t len) {
    buf_put_u32(b, type);
    buf_put_u32(b, flags);
    buf_put_u64(b, len);
    buf_put(b, payload, len);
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
        if (ll) memcpy(op, ip, ll);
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

// Exactly `raw` bytes from what `codec` made of them.
static void decode(unsigned codec, const uint8_t *src, size_t len, uint8_t *dst, size_t raw) {
    if (codec == CODEC_RAW && len == raw) {
        memcpy(dst, src, len);
        return;
    }
    if (codec == CODEC_LZ4 && !lz4_decompress_block(src, len, dst, raw)) return;
#ifndef SNAPSHOT_SLIM_NO_ZSTD
    if (codec == CODEC_ZSTD) {
        size_t got = ZSTD_decompress(dst, raw, src, len);
        if (!ZSTD_isError(got) && got == raw) return;
    }
#else
    if (codec == CODEC_ZSTD) die("built without Zstandard, which the input is compressed with");
#endif
    die("damaged input: %zu bytes of codec %u are not %zu", len, codec, raw);
}

// `len` bytes at `src`, compressed at `level`, into *out, which grows for them. How many, or 0 when they are not fewer.
static size_t encode(int level, const uint8_t *src, size_t len, Buf *out) {
#ifndef SNAPSHOT_SLIM_NO_ZSTD
    if (level > 0) {
        out->size = 0;
        size_t most = ZSTD_compressBound(len), size = ZSTD_compress(buf_room(out, most), most, src, len, level);
        if (!ZSTD_isError(size) && size < len) return size;
    }
#endif
    (void)level, (void)src, (void)len, (void)out;
    return 0;
}

// A section of the output, compressed where that makes it smaller.
static void put_section(Buf *b, uint32_t type, uint32_t flags, const uint8_t *payload, size_t len, int level) {
    static Buf packed;
    size_t size = len >= PACK_LEAST && len <= PACK_MOST ? encode(level, payload, len, &packed) : 0;
    if (!size || size + 9 >= len) {
        buf_put_section(b, type, flags, payload, len);
        return;
    }
    buf_put_u32(b, type);
    buf_put_u32(b, flags | FLAG_PACKED);
    buf_put_u64(b, size + 9);
    buf_put_u64(b, len);
    *buf_room(b, 1) = CODEC_ZSTD;
    b->size += 1;
    buf_put(b, packed.data, size);
}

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

static void pack_index_grow(PackIndex *idx) {
    size_t ncap = idx->slots ? (idx->mask + 1) * 2 : (1u << 18);
    PackSlot *ns = calloc(ncap, sizeof(*ns));
    if (!ns) die("no memory for the pack's pages");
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
}

static void pack_index_insert(PackIndex *idx, uint64_t off) {
    if (!idx->slots || (idx->count + 1) * 2 > idx->mask + 1) pack_index_grow(idx);
    uint64_t h = hash_bytes(idx->base + off, PAGE_SIZE);
    size_t j = (size_t)h & idx->mask;
    while (idx->slots[j].hash) {
        if (idx->slots[j].hash == h && memcmp(idx->base + idx->slots[j].offset, idx->base + off, PAGE_SIZE) == 0)
            return;
        j = (j + 1) & idx->mask;
    }
    idx->slots[j] = (PackSlot){.hash = h, .offset = off};
    idx->count++;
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
        for (uint64_t o = 0; o + PAGE_SIZE <= len; o += PAGE_SIZE) pack_index_insert(idx, off + o);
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
                    if ((raw_ptr & (PAGE_SIZE - 1)) && (uint64_t)raw_ptr + PAGE_SIZE <= len) {
                        uint64_t lim = (uint64_t)raw_ptr + raw_sz <= len ? raw_sz : len - raw_ptr;
                        for (uint64_t o = 0; o + PAGE_SIZE <= lim; o += PAGE_SIZE)
                            pack_index_insert(idx, off + raw_ptr + o);
                    }
                }
            }
        }
    }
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
            order->reads = room(order->reads, capacity * sizeof(*order->reads));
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

// ---- The input ----------------------------------------------------------------------------------

typedef struct {
    const uint8_t *data;
    size_t size, at;
} In;

typedef struct {
    uint32_t type, flags;       // FLAG_PACKED is gone: the payload is plain
    const uint8_t *payload;
    size_t size;
    uint8_t *owned;
} Section;

// The next section, or 0 at the end of what there is.
static int next_section(In *in, Section *section) {
    if (in->at == in->size) return 0;
    if (in->size - in->at < 16) die("damaged input: a section begins at its end");
    const uint8_t *head = in->data + in->at;
    uint64_t size = rd64(head + 8);
    if (size > in->size - in->at - 16) die("damaged input: a section of type %u is longer than it", rd32(head));
    *section = (Section){.type = rd32(head), .flags = rd32(head + 4), .payload = head + 16, .size = (size_t)size};
    in->at += 16 + (size_t)size;
    if (section->flags & FLAG_PACKED) {
        uint64_t raw = size > 9 ? rd64(section->payload) : 0;
        if (!raw || raw > PACK_MOST) die("damaged input: a packed section of type %u", section->type);
        section->owned = room(NULL, (size_t)raw);
        decode(section->payload[8], section->payload + 9, (size_t)size - 9, section->owned, (size_t)raw);
        section->flags &= ~(uint32_t)FLAG_PACKED;
        section->payload = section->owned;
        section->size = (size_t)raw;
    }
    return 1;
}

// The input's pool, decoded.
typedef struct {
    uint64_t size;
    uint32_t group;         // bytes of one
    uint8_t *stored;        // the groups that are stored, one after another
    const uint8_t **groups; // where each is in `stored`: that of a GROUP_SAME is another's
} Pool;

static void pool_read(Pool *pool, const uint8_t *section, size_t size) {
    uint32_t group = size >= 8 ? rd32(section) : 0, count = size >= 8 ? rd32(section + 4) : 0;
    if (group < PAGE_SIZE || group > GROUP_MOST || group & (group - 1) || count > (size - 8) / 4)
        die("damaged input: its pool");
    size_t stored = 0;
    for (uint32_t i = 0; i < count; ++i) stored += rd32(section + 8 + (size_t)i * 4) >> 30 != GROUP_SAME;
    *pool = (Pool){.size = (uint64_t)group * count, .group = group, .stored = room(NULL, stored * group),
                   .groups = room(NULL, count * sizeof(*pool->groups))};
    const uint8_t *from = section + 8 + (size_t)count * 4, *end = section + size;
    uint8_t *to = pool->stored;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t word = rd32(section + 8 + (size_t)i * 4), value = word & GROUP_LENGTH;
        if (word >> 30 == GROUP_SAME) {
            if (value >= i) die("damaged input: its pool");
            pool->groups[i] = pool->groups[value];
            continue;
        }
        if (value > (size_t)(end - from)) die("damaged input: its pool");
        decode(word >> 30, from, value, to, group);
        pool->groups[i] = to;
        from += value;
        to += group;
    }
}

// A guest page of the pool, until the next call: where it is decoded, or put together when it lies in several groups.
static const uint8_t *pool_page(const Pool *pool, uint64_t offset, uint32_t size) {
    static uint8_t page[PART_MAX];
    uint32_t from = (uint32_t)(offset % pool->group);
    const uint8_t *const *group = &pool->groups[offset / pool->group];
    if (size <= pool->group - from) return *group + from;
    for (uint32_t done = 0, part; done < size; done += part, from = 0) {
        part = pool->group - from < size - done ? pool->group - from : size - done;
        memcpy(page + done, *group++ + from, part);
    }
    return page;
}

// ---- The parts of the output's memory ------------------------------------------------------------

typedef struct {
    uint64_t hash, from, place, rank; // where its bytes are gathered, and where they go; its first use (Order)
    uint32_t size;
} Stored;

// One entry of a process's SEC_COLD_PAGES.
typedef struct {
    uint64_t start, pack; // `pack`: where the root pack has it, when it has no part
    size_t part;          // SIZE_MAX: none
    uint32_t size;
} Entry;

typedef struct {
    size_t first, count; // entries
} Table;

// Pages that follow one another, gathered from the input's entries to be one of the output's.
typedef struct {
    uint64_t start, first, last; // the address; the first and the last read of any of it (UINT64_MAX: none)
    uint32_t size;
    uint8_t bytes[PART_MAX];
} Part;

typedef struct {
    int level, pages; // --zstd, --pages
    const char *path; // of the input
    PackIndex pack;
    Order order;
    Pool pool; // of the input
    Buf data; // of all parts
    Stored *parts;
    size_t part_count, part_capacity;
    size_t *slots; // of the parts by hash: the number of each plus one
    size_t slot_mask;
    Entry *entries;
    size_t entry_count, entry_capacity;
    Table *tables; // in the order the input has them
    size_t table_count, table_capacity, table_next;
    uint64_t pack_bytes, used;
    // Of the process that is read now:
    uint32_t page;      // the guest's page: no part begins or ends within one
    uint64_t *mappings; // where they start, ascending once sorted: a part lies in one of them
    size_t mapping_count, mapping_capacity;
    Part part;
} Writer;

#define ADD(array, count, capacity) \
    ((count) == (capacity) ? (void)((array) = room((array), ((capacity) = (capacity) ? (capacity) * 2 : 1024) * sizeof(*(array)))) : (void)0, \
     &(array)[(count)++])

static size_t part_number(Writer *w, const uint8_t *bytes, uint32_t size, uint64_t rank) {
    uint64_t hash = hash_bytes(bytes, size);
    if (!w->pages) {
        if (!w->slots || (w->part_count + 1) * 2 > w->slot_mask + 1) {
            size_t capacity = w->slots ? (w->slot_mask + 1) * 2 : 16384;
            free(w->slots);
            if (!(w->slots = calloc(capacity, sizeof(*w->slots)))) die("no memory for the parts");
            w->slot_mask = capacity - 1;
            for (size_t i = 0; i < w->part_count; ++i) {
                size_t j = (size_t)w->parts[i].hash & w->slot_mask;
                while (w->slots[j]) j = (j + 1) & w->slot_mask;
                w->slots[j] = i + 1;
            }
        }
        size_t j = (size_t)hash & w->slot_mask;
        for (; w->slots[j]; j = (j + 1) & w->slot_mask) {
            Stored *had = &w->parts[w->slots[j] - 1];
            if (had->hash != hash || had->size != size || memcmp(w->data.data + had->from, bytes, size)) continue;
            if (rank < had->rank) had->rank = rank;
            return w->slots[j] - 1;
        }
        w->slots[j] = w->part_count + 1;
    }
    *ADD(w->parts, w->part_count, w->part_capacity) =
        (Stored){.hash = hash, .from = w->data.size, .rank = rank, .size = size};
    buf_put(&w->data, bytes, size);
    return w->part_count - 1;
}

static void store(Writer *w, uint64_t start, const uint8_t *bytes, uint32_t size, uint64_t rank) {
    size_t part = part_number(w, bytes, size, rank);
    *ADD(w->entries, w->entry_count, w->entry_capacity) = (Entry){.start = start, .part = part, .size = size};
}

// Memory that the pack has at `at`.
static void name_pack(Writer *w, uint64_t start, uint32_t size, uint64_t at) {
    *ADD(w->entries, w->entry_count, w->entry_capacity) =
        (Entry){.start = start, .pack = at, .part = SIZE_MAX, .size = size};
    w->pack_bytes += size;
}

// Where the pack has the guest page at `page`, or UINT64_MAX.
static uint64_t page_in(const Writer *w, const PackIndex *files, const uint8_t *page) {
    uint64_t at = pack_index_find(files, page);
    if (at == UINT64_MAX || w->page == PAGE_SIZE) return at;
    return w->page <= files->size - at && !memcmp(files->base + at, page, w->page) ? at : UINT64_MAX;
}

// Writes the part, and leaves it empty. What is used stays in the pool, where it is read in one stretch: the pack is
// as scattered as the pool was.
static void part_flush(Writer *w) {
    static const PackIndex none;
    Part *part = &w->part;
    const PackIndex *files = part->first == UINT64_MAX ? &w->pack : &none;
    for (uint32_t at = 0, size; at < part->size; at += size) {
        uint64_t found = page_in(w, files, part->bytes + at);
        for (size = w->page; at + size < part->size; size += w->page) {
            const uint8_t *page = part->bytes + at + size;
            if (found == UINT64_MAX ? page_in(w, files, page) != UINT64_MAX
                                    : found + size + w->page > files->size || memcmp(files->base + found + size, page, w->page)) break;
        }
        if (found == UINT64_MAX) store(w, part->start + at, part->bytes + at, size, part->first);
        else name_pack(w, part->start + at, size, found);
    }
    part->size = 0;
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

// Adds a page first read at `rank`; the part so far is written when this does not belong in it.
static void part_add(Writer *w, uint64_t start, const uint8_t *bytes, uint64_t rank) {
    Part *part = &w->part;
    if (part->size) {
        uint64_t first = rank < part->first ? rank : part->first, last = rank > part->last ? rank : part->last;
        if (part->start + part->size != start || w->page > PART_MAX - part->size ||
            (rank == UINT64_MAX) != (part->first == UINT64_MAX) || last - first >= PART_READS || starts_mapping(w, start))
            part_flush(w);
    }
    if (!part->size) part->start = start, part->first = part->last = rank;
    memcpy(part->bytes + part->size, bytes, w->page);
    part->size += w->page;
    if (rank < part->first) part->first = rank;
    if (rank > part->last) part->last = rank;
}

static int by_address(const void *a, const void *b) {
    uint64_t x = rd64(a), y = rd64(b); // an entry of a table is not aligned
    return x < y ? -1 : x > y;
}

// Entries by address, so that what is next to each other in memory comes one after the other.
static int by_entry(const void *a, const void *b) {
    return by_address(*(const uint8_t *const *)a, *(const uint8_t *const *)b);
}

static void read_table(Writer *w, const Section *section) {
    uint32_t count = section->size >= 4 ? rd32(section->payload) : UINT32_MAX;
    if (section->size < 4 || (section->size - 4) / ENTRY != count || (section->size - 4) % ENTRY)
        die("damaged input: a table of memory");
    if (w->mapping_count) qsort(w->mappings, w->mapping_count, sizeof(*w->mappings), by_address);
    const uint8_t **sorted = room(NULL, count * sizeof(*sorted));
    for (uint32_t i = 0; i < count; ++i) sorted[i] = section->payload + 4 + (size_t)i * ENTRY;
    qsort(sorted, count, sizeof(*sorted), by_entry);
    Table *table = ADD(w->tables, w->table_count, w->table_capacity);
    table->first = w->entry_count;
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t start = rd64(sorted[i]), offset = rd64(sorted[i] + 12);
        uint32_t size = rd32(sorted[i] + 8);
        if (sorted[i][20] & ~COLD_PACK) die("memory of a kind (%u) this tool does not know", sorted[i][20]);
        if (sorted[i][20] & COLD_PACK) {
            // A restore reads these from the pack: their use would not be seen.
            if (w->pages) die("%s refers to a root pack already: --pages is of the snapshot before that", w->path);
            part_flush(w);
            name_pack(w, start, size, offset);
            continue;
        }
        if (size % w->page || start % w->page || offset > w->pool.size || size > w->pool.size - offset)
            die("damaged input: a table names memory that is not there");
        for (uint32_t at = 0; at < size; at += w->page) {
            const uint8_t *page = pool_page(&w->pool, offset + at, w->page);
            if (w->pages) store(w, start + at, page, w->page, UINT64_MAX);
            else part_add(w, start + at, page, w->order.count ? order_rank(&w->order, offset + at, offset + at + w->page) : UINT64_MAX);
        }
    }
    part_flush(w);
    table->count = w->entry_count - table->first;
    free(sorted);
}

// A snapshot in the input: of the file, or of one process of a session in it.
static In image_of(const uint8_t *data, size_t size) {
    if (size < 16 || memcmp(data, "VMIASNAP", 8)) die("not a snapshot");
    if (rd32(data + 8) != FORMAT) die("a snapshot of format %u: this tool reads %u", rd32(data + 8), FORMAT);
    return (In){data, size, 16};
}

static void read_image(Writer *w, const uint8_t *data, size_t size, int member) {
    In in = image_of(data, size);
    w->mapping_count = 0;
    w->page = PAGE_SIZE;
    for (Section section; next_section(&in, &section); free(section.owned)) {
        if (member && (section.type == SEC_SESSION_MEMBER || section.type == SEC_POOL))
            die("damaged input: a section of type %u in a member of a session", section.type);
        if (section.type == SEC_SESSION_MEMBER && section.size > 4) read_image(w, section.payload + 4, section.size - 4, 1);
        if (section.type == SEC_HEADER && section.size >= 6) {
            w->page = rd32(section.payload + 2); // after the machine
            if (w->page < PAGE_SIZE || w->page > PART_MAX || w->page & (w->page - 1)) die("a guest with pages of %u bytes", w->page);
        }
        if (section.type == SEC_REGION && section.size >= 8)
            *ADD(w->mappings, w->mapping_count, w->mapping_capacity) = rd64(section.payload);
        if (section.type == SEC_COLD_PAGES) read_table(w, &section);
    }
}

// ---- The output -----------------------------------------------------------------------------------

static const Stored *all_parts;

static int by_rank(const void *a, const void *b) {
    size_t x = *(const size_t *)a, y = *(const size_t *)b;
    if (all_parts[x].rank != all_parts[y].rank) return all_parts[x].rank < all_parts[y].rank ? -1 : 1;
    return x < y ? -1 : x > y;
}

typedef struct {
    const Writer *w;
    const size_t *order; // of the parts, by place
    size_t count;        // groups
    size_t *first;       // in `order`, of each group, and one more
    Buf *packed;         // of each group; empty: it is stored as it is
#ifndef SNAPSHOT_SLIM_NO_ZSTD
    atomic_size_t next;
#endif
} Groups;

static void group_bytes(const Groups *groups, size_t number, uint8_t *bytes) {
    memset(bytes, 0, GROUP);
    for (size_t i = groups->first[number]; i < groups->first[number + 1]; ++i) {
        const Stored *part = &groups->w->parts[groups->order[i]];
        memcpy(bytes + part->place % GROUP, groups->w->data.data + part->from, part->size);
    }
}

#ifndef SNAPSHOT_SLIM_NO_ZSTD
static void *compress_groups(void *context) {
    Groups *groups = context;
    uint8_t *bytes = room(NULL, GROUP);
    Buf work = {0};
    for (size_t i; (i = atomic_fetch_add(&groups->next, 1)) < groups->count;) {
        group_bytes(groups, i, bytes);
        size_t size = encode(groups->w->level, bytes, GROUP, &work);
        if (!size) continue;
        groups->packed[i] = (Buf){.data = room(NULL, size), .size = size};
        memcpy(groups->packed[i].data, work.data, size);
    }
    free(work.data);
    free(bytes);
    return NULL;
}
#endif

// Gives every part its place, by first use, and writes the pool.
static void write_pool(Writer *w, Buf *out) {
    if (!w->part_count) return;
    size_t *order = room(NULL, w->part_count * sizeof(*order));
    for (size_t i = 0; i < w->part_count; ++i) order[i] = i;
    all_parts = w->parts;
    qsort(order, w->part_count, sizeof(*order), by_rank);
    Groups groups = {.w = w, .order = order, .first = room(NULL, (w->part_count + 1) * sizeof(size_t))};
    uint64_t at = 0;
    for (size_t i = 0; i < w->part_count; ++i) {
        Stored *part = &w->parts[order[i]];
        if (at % GROUP + part->size > GROUP) at += GROUP - at % GROUP; // a part is in one group
        if (at % GROUP == 0) groups.first[groups.count++] = i;
        part->place = at;
        at += part->size;
        if (part->rank != UINT64_MAX) w->used = at;
    }
    groups.first[groups.count] = w->part_count;
    if (groups.count > GROUP_LENGTH) die("too much memory for one pool");
    if (!(groups.packed = calloc(groups.count, sizeof(*groups.packed)))) die("no memory for the pool's groups");
#ifndef SNAPSHOT_SLIM_NO_ZSTD
    pthread_t threads[16];
    long processors = sysconf(_SC_NPROCESSORS_ONLN);
    int count = 0;
    while (w->level > 0 && count < 16 && count + 1 < processors &&
           !pthread_create(&threads[count], NULL, compress_groups, &groups)) ++count;
    if (w->level > 0) compress_groups(&groups);
    while (count) pthread_join(threads[--count], NULL);
#endif
    uint64_t stored = 8 + (uint64_t)groups.count * 4;
    for (size_t i = 0; i < groups.count; ++i) stored += groups.packed[i].size ? groups.packed[i].size : GROUP;
    buf_put_u32(out, SEC_POOL);
    buf_put_u32(out, FLAG_REQUIRED);
    buf_put_u64(out, stored);
    buf_put_u32(out, GROUP);
    buf_put_u32(out, (uint32_t)groups.count);
    for (size_t i = 0; i < groups.count; ++i)
        buf_put_u32(out, groups.packed[i].size ? (uint32_t)CODEC_ZSTD << 30 | (uint32_t)groups.packed[i].size : GROUP);
    for (size_t i = 0; i < groups.count; ++i) {
        if (groups.packed[i].size) {
            buf_put(out, groups.packed[i].data, groups.packed[i].size);
        } else {
            group_bytes(&groups, i, buf_room(out, GROUP));
            out->size += GROUP;
        }
        free(groups.packed[i].data);
    }
    free(groups.packed);
    free(groups.first);
    free(order);
}

// The image of the input again, its memory as the parts lie now. read_image() saw that no member has members.
static void write_image(Writer *w, const uint8_t *data, size_t size, Buf *out) {
    In in = image_of(data, size);
    buf_put(out, data, 16);
    for (Section section; next_section(&in, &section); free(section.owned)) {
        if (section.type == SEC_POOL || section.type == SEC_END) continue; // the caller's
        if (section.type == SEC_SESSION_MEMBER && section.size > 4) {
            Buf member = {0};
            buf_put(&member, section.payload, 4);
            write_image(w, section.payload + 4, section.size - 4, &member);
            buf_put_section(&member, SEC_END, FLAG_REQUIRED, NULL, 0);
            buf_put_section(out, section.type, section.flags, member.data, member.size);
            free(member.data);
        } else if (section.type == SEC_COLD_PAGES) {
            const Table *table = &w->tables[w->table_next++];
            Buf bytes = {0};
            buf_put_u32(&bytes, (uint32_t)table->count);
            for (size_t i = table->first; i < table->first + table->count; ++i) {
                const Entry *entry = &w->entries[i];
                int packed = entry->part == SIZE_MAX;
                buf_put_u64(&bytes, entry->start);
                buf_put_u32(&bytes, entry->size);
                buf_put_u64(&bytes, packed ? entry->pack : w->parts[entry->part].place);
                buf_put(&bytes, &(uint8_t){packed ? COLD_PACK : 0}, 1);
            }
            put_section(out, section.type, section.flags, bytes.data, bytes.size, w->level);
            free(bytes.data);
        } else {
            put_section(out, section.type, section.flags, section.payload, section.size, w->level);
        }
    }
}

static const uint8_t *map_file(const char *path, size_t *size) {
    int fd = open(path, O_RDONLY);
    struct stat status;
    if (fd < 0 || fstat(fd, &status) || status.st_size <= 0) die("%s: cannot be read", path);
    *size = (size_t)status.st_size;
    const uint8_t *data = mmap(NULL, *size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) die("%s: cannot be read", path);
    close(fd);
    return data;
}

static void write_file(const char *path, const uint8_t *data, size_t size) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) die("%s: %s", path, strerror(errno));
    for (size_t done = 0; done < size;) {
        ssize_t n = write(fd, data + done, size - done);
        if (n < 0 && errno != EINTR) die("%s: %s", path, strerror(errno));
        if (n > 0) done += (size_t)n;
    }
    if (close(fd)) die("%s: %s", path, strerror(errno));
}

static int usage(void) {
    fprintf(stderr, "usage: snapshot_slim [--rootfs PACK] [--zstd LEVEL] [--order READS] INPUT.snap OUTPUT.snap\n"
                    "       snapshot_slim --pages [--zstd LEVEL] INPUT.snap TRACED.snap\n");
    return 2;
}

int main(int argc, char **argv) {
    static Writer writer; // a part is too large for a stack
    Writer *w = &writer;
    const char *pack_path = NULL, *order_path = NULL, *paths[2];
    int path_count = 0;
    w->level = 19;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--rootfs") && i + 1 < argc) pack_path = argv[++i];
        else if (!strcmp(argv[i], "--zstd") && i + 1 < argc) w->level = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--order") && i + 1 < argc) order_path = argv[++i];
        else if (!strcmp(argv[i], "--pages")) w->pages = 1;
        else if (path_count < 2 && strncmp(argv[i], "--", 2)) paths[path_count++] = argv[i];
        else return usage();
    }
    if (path_count != 2 || (w->pages && (order_path || pack_path))) return usage();
    if (order_path && order_load(&w->order, order_path)) die("%s: no list of reads", order_path);
    if (pack_path) {
        size_t size;
        const uint8_t *bytes = map_file(pack_path, &size);
        if (pack_index_build(&w->pack, bytes, size)) die("%s: no root pack", pack_path);
    }
    size_t size;
    w->path = paths[0];
    const uint8_t *data = map_file(paths[0], &size);
    In in = image_of(data, size);
    for (Section section; next_section(&in, &section); free(section.owned))
        if (section.type == SEC_POOL && !w->pool.groups) pool_read(&w->pool, section.payload, section.size);
    read_image(w, data, size, 0);
    if ((w->pages || w->order.count) && !w->table_count) die("%s has no memory to lay out", paths[0]);
    free(w->pool.groups);
    free(w->pool.stored);

    Buf pool = {0}, out = {0};
    write_pool(w, &pool);
    write_image(w, data, size, &out);
    buf_put(&out, pool.data, pool.size);
    buf_put_section(&out, SEC_END, FLAG_REQUIRED, NULL, 0);
    write_file(paths[1], out.data, out.size);

    const double mib = 1 << 20;
    printf("snapshot_slim: %.1f MiB -> %.1f MiB: memory %.1f of %.1f MiB, %.1f more in the root pack; the rest %.1f\n",
           size / mib, out.size / mib, pool.size / mib, w->data.size / mib, w->pack_bytes / mib, (out.size - pool.size) / mib);
    if (w->order.count)
        printf("snapshot_slim: of the memory, %.1f MiB are used, by %zu reads, and come first\n", w->used / mib, w->order.count);
    return 0; // what it holds goes with it
}
