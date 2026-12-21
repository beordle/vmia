// snapshot_slim: post-process a multi-process VMIA session snapshot to shrink its cold pool.
//
// Usage:
//   snapshot_slim [--rootfs PACK] [--zstd LEVEL] INPUT.snap OUTPUT.snap
//
// Generic optimizations applied to SNAPSHOT_LAZY_TOC (v1) + SNAPSHOT_SESSION_COLD_POOL:
//   1. Content-addressed back-referencing to `PACK` (ELFROOT1/2/3): 4 KiB pages that match a
//      regular file page (or PE section 4 KiB page) in the mounted rootfs pack are replaced by
//      0-byte SNAPSHOT_LAZY_CODEC_PACK (3) references into the pack. Contiguous pack hits are
//      coalesced into single TOC entries.
//   2. Zstd recompression (`--zstd LEVEL`, default 6; 0 disables): unmatched cold runs are
//      compressed with Zstd (SNAPSHOT_LAZY_CODEC_ZSTD = 1, falling back to RAW if larger) and
//      content-deduplicated across all session members into SNAPSHOT_SESSION_COLD_POOL.
//
// Build: cc -O2 runtime/tools/snapshot_slim.c -lzstd -o snapshot_slim

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zstd.h>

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

static int pool_intern(ColdPool *p, const uint8_t *data, uint32_t len, uint64_t *out_off) {
    if (!p->slots || (p->count + 1) * 2 > p->mask + 1) {
        if (pool_grow(p)) return -1;
    }
    uint64_t h = hash_bytes(data, len);
    size_t j = (size_t)h & p->mask;
    while (p->slots[j].hash) {
        if (p->slots[j].hash == h && p->slots[j].len == len &&
            memcmp(p->buf.data + p->slots[j].pool_off, data, len) == 0) {
            *out_off = p->slots[j].pool_off;
            return 0;
        }
        j = (j + 1) & p->mask;
    }
    uint64_t off = p->buf.size;
    if (buf_put(&p->buf, data, len)) return -1;
    p->slots[j] = (PoolSlot){.hash = h, .pool_off = off, .len = len};
    p->count++;
    *out_off = off;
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

int main(int argc, char **argv) {
    const char *rootfs_path = NULL;
    int zstd_level = 6;
    const char *in_path = NULL;
    const char *out_path = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc) {
            rootfs_path = argv[++i];
        } else if (strcmp(argv[i], "--zstd") == 0 && i + 1 < argc) {
            zstd_level = atoi(argv[++i]);
        } else if (!in_path) {
            in_path = argv[i];
        } else if (!out_path) {
            out_path = argv[i];
        } else {
            fprintf(stderr, "usage: snapshot_slim [--rootfs PACK] [--zstd LEVEL] INPUT.snap OUTPUT.snap\n");
            return 2;
        }
    }
    if (!in_path || !out_path) {
        fprintf(stderr, "usage: snapshot_slim [--rootfs PACK] [--zstd LEVEL] INPUT.snap OUTPUT.snap\n");
        return 2;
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
    ColdPool out_pool = {0};
    if (buf_put(&out, imap, 16)) return 1;

    ZSTD_CCtx *cctx = zstd_level > 0 ? ZSTD_createCCtx() : NULL;
    ZSTD_DCtx *dctx = ZSTD_createDCtx();
    uint8_t *raw_buf = NULL;
    size_t raw_cap = 0;
    uint8_t *zbuf = NULL;
    size_t zcap = 0;
    uint64_t pack_ref_bytes = 0, unmatched_raw_bytes = 0;

    for (uint64_t pos = 16; pos + 16 <= isize;) {
        uint32_t t = rd32(imap + pos);
        uint32_t fl = rd32(imap + pos + 4);
        uint64_t ln = rd64(imap + pos + 8);
        const uint8_t *pay = imap + pos + 16;
        pos += 16 + ln;

        if (t == SEC_SESSION_COLD_POOL || t == SEC_END) continue; // rewritten at the end
        if (t == 15 /* SNAPSHOT_SESSION_OBJECT */ && cctx && fl == 1u /* SNAPSHOT_REQUIRED */ && ln >= 8192) {
            size_t bound = ZSTD_compressBound((size_t)ln);
            uint8_t *obuf = malloc(8 + bound);
            if (!obuf) return 1;
            wr64(obuf, ln);
            size_t csz = ZSTD_compressCCtx(cctx, obuf + 8, bound, pay, (size_t)ln, zstd_level);
            if (!ZSTD_isError(csz) && 8 + csz < ln) {
                int werr = buf_put_section(&out, t, fl | 0x100u, obuf, 8 + csz);
                free(obuf);
                if (werr) return 1;
                continue;
            }
            free(obuf);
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

        for (uint64_t mp = 16; mp + 16 <= msz;) {
            uint32_t st = rd32(mimg + mp);
            uint32_t sfl = rd32(mimg + mp + 4);
            uint64_t sln = rd64(mimg + mp + 8);
            const uint8_t *spay = mimg + mp + 16;
            mp += 16 + sln;

            uint32_t sver = sfl & 0xffffu;
            if (st != SEC_LAZY_TOC || sver != 1 || sln < 4) {
                if (buf_put_section(&mbuf, st, sfl, spay, sln)) return 1;
                continue;
            }
            uint32_t cnt = rd32(spay);
            if ((uint64_t)cnt * 26 + 4 > sln) {
                fprintf(stderr, "snapshot_slim: damaged LAZY_TOC\n");
                return 1;
            }
            Buf toc = {0};
            uint32_t out_cnt = 0;
            if (buf_put_u32(&toc, 0)) return 1; // placeholder for count

            for (uint32_t i = 0; i < cnt; ++i) {
                const uint8_t *e = spay + 4 + (size_t)i * 26;
                uint64_t estart = rd64(e);
                uint32_t eraw = rd32(e + 8);
                uint32_t ecomp = rd32(e + 12);
                uint64_t erel = rd64(e + 16);
                uint8_t ecodec = e[24];
                uint8_t eshared = e[25];

                if (ecodec == CODEC_PACK) {
                    if (emit_toc_entry(&toc, &out_cnt, estart, eraw, 0, erel, CODEC_PACK, eshared)) return 1;
                    pack_ref_bytes += eraw;
                    continue;
                }
                if (!in_pool || erel > in_pool_size || ecomp > in_pool_size - erel) {
                    fprintf(stderr, "snapshot_slim: cold pool entry out of bounds\n");
                    return 1;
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
                    size_t got = ZSTD_decompressDCtx(dctx, raw_buf, eraw, in_pool + erel, ecomp);
                    if (ZSTD_isError(got) || got != eraw) {
                        fprintf(stderr, "snapshot_slim: zstd decode failed\n");
                        return 1;
                    }
                } else {
                    fprintf(stderr, "snapshot_slim: unknown codec %u\n", ecodec);
                    return 1;
                }

                // Partition pages into contiguous pack-matched runs vs unmatched runs.
                uint32_t npages = eraw / PAGE_SIZE;
                uint32_t p = 0;
                while (p < npages) {
                    uint64_t poff = pack_index_find(&pack, raw_buf + (size_t)p * PAGE_SIZE);
                    if (poff != UINT64_MAX) {
                        uint32_t run = 1;
                        while (p + run < npages &&
                               poff + (uint64_t)(run + 1) * PAGE_SIZE <= pack.size &&
                               memcmp(pack.base + poff + (uint64_t)run * PAGE_SIZE,
                                      raw_buf + (size_t)(p + run) * PAGE_SIZE, PAGE_SIZE) == 0) {
                            run++;
                        }
                        uint32_t rbytes = run * PAGE_SIZE;
                        if (emit_toc_entry(&toc, &out_cnt, estart + (uint64_t)p * PAGE_SIZE, rbytes, 0, poff,
                                           CODEC_PACK, eshared))
                            return 1;
                        pack_ref_bytes += rbytes;
                        p += run;
                    } else {
                        uint32_t run = 1;
                        while (p + run < npages &&
                               pack_index_find(&pack, raw_buf + (size_t)(p + run) * PAGE_SIZE) == UINT64_MAX) {
                            run++;
                        }
                        uint32_t rbytes = run * PAGE_SIZE;
                        const uint8_t *rsrc = raw_buf + (size_t)p * PAGE_SIZE;
                        unmatched_raw_bytes += rbytes;

                        const uint8_t *store_ptr = rsrc;
                        uint32_t store_len = rbytes;
                        uint8_t out_codec = CODEC_RAW;
                        if (cctx) {
                            size_t bound = ZSTD_compressBound(rbytes);
                            if (bound > zcap) {
                                uint8_t *g = realloc(zbuf, bound);
                                if (!g) return 1;
                                zbuf = g;
                                zcap = bound;
                            }
                            size_t csz = ZSTD_compressCCtx(cctx, zbuf, zcap, rsrc, rbytes, zstd_level);
                            if (!ZSTD_isError(csz) && csz < rbytes) {
                                store_ptr = zbuf;
                                store_len = (uint32_t)csz;
                                out_codec = CODEC_ZSTD;
                            }
                        }
                        uint64_t pool_off = 0;
                        if (pool_intern(&out_pool, store_ptr, store_len, &pool_off)) return 1;
                        if (emit_toc_entry(&toc, &out_cnt, estart + (uint64_t)p * PAGE_SIZE, rbytes, store_len,
                                           pool_off, out_codec, eshared))
                            return 1;
                        p += run;
                    }
                }
            }
            wr32(toc.data, out_cnt);
            if (buf_put_section(&mbuf, st, sfl, toc.data, toc.size)) return 1;
            free(toc.data);
        }

        if (buf_put_section(&out, SEC_SESSION_MEMBER, fl, mbuf.data, mbuf.size)) return 1;
        free(mbuf.data);
    }

    if (out_pool.buf.size > 0) {
        if (buf_put_section(&out, SEC_SESSION_COLD_POOL, SEC_FLAG_REQUIRED, out_pool.buf.data, out_pool.buf.size))
            return 1;
    }
    if (buf_put_section(&out, SEC_END, 0, NULL, 0)) return 1;

    int ofd = open(out_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (ofd < 0 || write_all(ofd, out.data, out.size) || close(ofd)) {
        perror("write output");
        return 1;
    }

    printf("snapshot_slim: %.1f MiB -> %.1f MiB (pack_refs=%.1f MiB raw, cold_pool=%.1f MiB from %.1f MiB raw, zstd=%d)\n",
           isize / 1048576.0, out.size / 1048576.0, pack_ref_bytes / 1048576.0, out_pool.buf.size / 1048576.0,
           unmatched_raw_bytes / 1048576.0, zstd_level);

    free(zbuf);
    free(raw_buf);
    if (cctx) ZSTD_freeCCtx(cctx);
    if (dctx) ZSTD_freeDCtx(dctx);
    free(out.data);
    free(out_pool.buf.data);
    free(out_pool.slots);
    free(pack.slots);
    munmap(imap, isize);
    close(ifd);
    if (pmap) munmap(pmap, psize);
    if (pfd >= 0) close(pfd);
    return 0;
}
