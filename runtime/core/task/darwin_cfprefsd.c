#include "core/task/darwin_cfprefsd.h"

#include "core/event/kernel_lock.h"
#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/fs/fs.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "core/task/darwin_xpc.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    CFPREFS_OP_DOMAIN = 1,
    CFPREFS_OP_BATCH = 5,
    CFPREFS_PLIST_MAX = 48 * 1024,
    CFPREFS_BPLIST_DEPTH_MAX = 12,
};

typedef struct {
    char *key;
    char *xml_val;
} CfEntry;

typedef struct {
    char domain[128];
    uint8_t is_daemon;
    uint8_t is_byhost;
    uint8_t is_managed;
    uint8_t entries_loaded;
    uint64_t generation;
    CfEntry *entries;
    size_t entry_count;
    size_t entry_cap;
    unsigned char *plist_bytes;
    size_t plist_len;
} CfDomain;

struct DarwinCfprefsdState {
    KernelMutex lock;
    CfDomain *domains;
    size_t domain_count;
    size_t domain_cap;
};

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int failed;
} DynBuf;

static void buf_init(DynBuf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->failed = 0;
}

static void buf_free(DynBuf *b) {
    free(b->data);
    buf_init(b);
}

static void buf_append(DynBuf *b, const void *src, size_t n) {
    if (b->failed || !n) return;
    if (n > 256 * 1024) { // larger than any buffer may grow; also keeps len + n + 1 from wrapping
        b->failed = 1;
        return;
    }
    if (b->len + n + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 256;
        while (ncap < b->len + n + 1) ncap *= 2;
        if (ncap > 256 * 1024) {
            b->failed = 1;
            return;
        }
        char *p = realloc(b->data, ncap);
        if (!p) {
            b->failed = 1;
            return;
        }
        b->data = p;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void buf_append_str(DynBuf *b, const char *s) {
    if (s) buf_append(b, s, strlen(s));
}

static void buf_append_xml_escaped(DynBuf *b, const char *s, size_t n) {
    for (size_t i = 0; i < n && !b->failed; ++i) {
        char c = s[i];
        switch (c) {
        case '&': buf_append_str(b, "&amp;"); break;
        case '<': buf_append_str(b, "&lt;"); break;
        case '>': buf_append_str(b, "&gt;"); break;
        default: buf_append(b, &c, 1); break;
        }
    }
}

static void buf_append_base64(DynBuf *b, const unsigned char *raw, size_t n) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n && !b->failed; i += 3) {
        uint32_t v = (uint32_t)raw[i] << 16;
        if (i + 1 < n) v |= (uint32_t)raw[i + 1] << 8;
        if (i + 2 < n) v |= (uint32_t)raw[i + 2];
        char out[4];
        out[0] = tbl[(v >> 18) & 63];
        out[1] = tbl[(v >> 12) & 63];
        out[2] = (i + 1 < n) ? tbl[(v >> 6) & 63] : '=';
        out[3] = (i + 2 < n) ? tbl[v & 63] : '=';
        buf_append(b, out, 4);
    }
}

static uint64_t rd_be(const unsigned char *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v = (v << 8) | p[i];
    return v;
}

typedef struct {
    const unsigned char *data;
    size_t len;
    uint8_t off_size;
    uint8_t ref_size;
    uint64_t num_objects;
    uint64_t top_object;
    uint64_t offset_table;
} BplistView;

static int bplist_init(const unsigned char *data, size_t len, BplistView *out) {
    if (!data || len < 40 || memcmp(data, "bplist00", 8) != 0) return 0;
    const unsigned char *tr = data + len - 32;
    out->data = data;
    out->len = len;
    out->off_size = tr[6];
    out->ref_size = tr[7];
    out->num_objects = rd_be(tr + 8, 8);
    out->top_object = rd_be(tr + 16, 8);
    out->offset_table = rd_be(tr + 24, 8);
    if ((out->off_size != 1 && out->off_size != 2 && out->off_size != 4 && out->off_size != 8) ||
        (out->ref_size != 1 && out->ref_size != 2 && out->ref_size != 4 && out->ref_size != 8) ||
        !out->num_objects || out->num_objects > 16384 || out->top_object >= out->num_objects ||
        out->offset_table < 8 || out->offset_table > len - 32)
        return 0;
    uint64_t tbl_bytes = out->num_objects * out->off_size;
    if (tbl_bytes > (len - 32) - out->offset_table) return 0;
    return 1;
}

static int bplist_obj_offset(const BplistView *bp, uint64_t idx, size_t *off_out) {
    if (idx >= bp->num_objects) return 0;
    const unsigned char *p = bp->data + bp->offset_table + idx * bp->off_size;
    uint64_t off = rd_be(p, bp->off_size);
    if (off < 8 || off >= bp->offset_table) return 0;
    *off_out = (size_t)off;
    return 1;
}

static int bplist_read_len(const BplistView *bp, size_t *pos, uint8_t low, uint64_t *count_out) {
    if (low != 0x0f) {
        *count_out = low;
        return 1;
    }
    if (*pos >= bp->offset_table) return 0;
    uint8_t m = bp->data[(*pos)++];
    if ((m & 0xf0u) != 0x10u) return 0;
    uint8_t isz = 1u << (m & 0x0fu);
    if (isz > 8 || isz > bp->offset_table - *pos) return 0;
    *count_out = rd_be(bp->data + *pos, isz);
    *pos += isz;
    return 1;
}

static int bplist_emit_xml(const BplistView *bp, uint64_t idx, DynBuf *out, int depth);

static int bplist_read_string_bytes(const BplistView *bp, uint64_t idx, DynBuf *str_out) {
    size_t pos = 0;
    if (!bplist_obj_offset(bp, idx, &pos)) return 0;
    uint8_t marker = bp->data[pos++];
    uint8_t hi = marker & 0xf0u, lo = marker & 0x0fu;
    uint64_t n = 0;
    if (!bplist_read_len(bp, &pos, lo, &n)) return 0;
    if (hi == 0x50u) {
        if (n > bp->offset_table - pos) return 0;
        buf_append(str_out, bp->data + pos, (size_t)n);
        return !str_out->failed;
    }
    if (hi == 0x60u) {
        if (n > (bp->offset_table - pos) / 2) return 0;
        for (uint64_t i = 0; i < n && !str_out->failed; ++i) {
            uint16_t u = (uint16_t)rd_be(bp->data + pos + i * 2, 2);
            if (u < 0x80) {
                char c = (char)u;
                buf_append(str_out, &c, 1);
            } else if (u < 0x800) {
                char c[2] = {(char)(0xc0 | (u >> 6)), (char)(0x80 | (u & 0x3f))};
                buf_append(str_out, c, 2);
            } else {
                char c[3] = {(char)(0xe0 | (u >> 12)), (char)(0x80 | ((u >> 6) & 0x3f)),
                             (char)(0x80 | (u & 0x3f))};
                buf_append(str_out, c, 3);
            }
        }
        return !str_out->failed;
    }
    return 0;
}

static int bplist_emit_xml(const BplistView *bp, uint64_t idx, DynBuf *out, int depth) {
    if (depth > CFPREFS_BPLIST_DEPTH_MAX || out->failed) return 0;
    size_t pos = 0;
    if (!bplist_obj_offset(bp, idx, &pos)) return 0;
    uint8_t marker = bp->data[pos++];
    uint8_t hi = marker & 0xf0u, lo = marker & 0x0fu;

    if (marker == 0x08u) {
        buf_append_str(out, "<false/>");
        return !out->failed;
    }
    if (marker == 0x09u) {
        buf_append_str(out, "<true/>");
        return !out->failed;
    }
    if (hi == 0x10u) {
        uint8_t sz = 1u << lo;
        if (sz > 16 || sz > bp->offset_table - pos) return 0;
        int64_t sval = 0;
        if (sz == 8) sval = (int64_t)rd_be(bp->data + pos, 8);
        else if (sz <= 4) sval = (int64_t)rd_be(bp->data + pos, sz);
        else sval = (int64_t)rd_be(bp->data + pos + 8, 8);
        char num[32];
        snprintf(num, sizeof(num), "<integer>%" PRId64 "</integer>", sval);
        buf_append_str(out, num);
        return !out->failed;
    }
    if (hi == 0x20u) {
        uint8_t sz = 1u << lo;
        if ((sz != 4 && sz != 8) || sz > bp->offset_table - pos) return 0;
        double dval = 0.0;
        if (sz == 4) {
            uint32_t u = (uint32_t)rd_be(bp->data + pos, 4);
            float f;
            memcpy(&f, &u, sizeof(f));
            dval = (double)f;
        } else {
            uint64_t u = rd_be(bp->data + pos, 8);
            memcpy(&dval, &u, sizeof(dval));
        }
        char num[64];
        snprintf(num, sizeof(num), "<real>%.17g</real>", isfinite(dval) ? dval : 0.0);
        buf_append_str(out, num);
        return !out->failed;
    }
    if (hi == 0x40u) {
        uint64_t n = 0;
        if (!bplist_read_len(bp, &pos, lo, &n) || n > bp->offset_table - pos) return 0;
        buf_append_str(out, "<data>");
        buf_append_base64(out, bp->data + pos, (size_t)n);
        buf_append_str(out, "</data>");
        return !out->failed;
    }
    if (hi == 0x50u || hi == 0x60u) {
        DynBuf raw;
        buf_init(&raw);
        size_t saved = pos - 1;
        (void)saved;
        int ok = bplist_read_string_bytes(bp, idx, &raw);
        if (ok) {
            buf_append_str(out, "<string>");
            buf_append_xml_escaped(out, raw.data ? raw.data : "", raw.data ? raw.len : 0);
            buf_append_str(out, "</string>");
        }
        buf_free(&raw);
        return ok && !out->failed;
    }
    if (hi == 0xa0u) {
        uint64_t n = 0;
        if (!bplist_read_len(bp, &pos, lo, &n)) return 0;
        if (n > (bp->offset_table - pos) / bp->ref_size) return 0;
        buf_append_str(out, "<array>");
        for (uint64_t i = 0; i < n; ++i) {
            uint64_t sub = rd_be(bp->data + pos + i * bp->ref_size, bp->ref_size);
            if (!bplist_emit_xml(bp, sub, out, depth + 1)) return 0;
        }
        buf_append_str(out, "</array>");
        return !out->failed;
    }
    if (hi == 0xd0u) {
        uint64_t n = 0;
        if (!bplist_read_len(bp, &pos, lo, &n)) return 0;
        if (n > (bp->offset_table - pos) / (2u * bp->ref_size)) return 0;
        buf_append_str(out, "<dict>");
        for (uint64_t i = 0; i < n; ++i) {
            uint64_t kidx = rd_be(bp->data + pos + i * bp->ref_size, bp->ref_size);
            uint64_t vidx = rd_be(bp->data + pos + (n + i) * bp->ref_size, bp->ref_size);
            DynBuf kb;
            buf_init(&kb);
            if (!bplist_read_string_bytes(bp, kidx, &kb)) {
                buf_free(&kb);
                return 0;
            }
            buf_append_str(out, "<key>");
            buf_append_xml_escaped(out, kb.data ? kb.data : "", kb.data ? kb.len : 0);
            buf_append_str(out, "</key>");
            buf_free(&kb);
            if (!bplist_emit_xml(bp, vidx, out, depth + 1)) return 0;
        }
        buf_append_str(out, "</dict>");
        return !out->failed;
    }
    return 0;
}

static int xpc_value_to_xml(const unsigned char *data, size_t len, size_t *pos, DynBuf *out, int depth) {
    if (depth > CFPREFS_BPLIST_DEPTH_MAX || *pos + 4 > len || out->failed) return 0;
    uint32_t type = darwin_xpc_rd_u32(data + *pos);
    *pos += 4;
    switch (type) {
    case DARWIN_XPC_BOOL: {
        if (*pos + 4 > len) return 0;
        uint32_t v = darwin_xpc_rd_u32(data + *pos);
        *pos += 4;
        buf_append_str(out, v ? "<true/>" : "<false/>");
        return !out->failed;
    }
    case DARWIN_XPC_INT64: {
        if (*pos + 8 > len) return 0;
        int64_t v = (int64_t)darwin_xpc_rd_u64(data + *pos);
        *pos += 8;
        char num[32];
        snprintf(num, sizeof(num), "<integer>%" PRId64 "</integer>", v);
        buf_append_str(out, num);
        return !out->failed;
    }
    case DARWIN_XPC_UINT64: {
        if (*pos + 8 > len) return 0;
        uint64_t v = darwin_xpc_rd_u64(data + *pos);
        *pos += 8;
        char num[32];
        snprintf(num, sizeof(num), "<integer>%" PRIu64 "</integer>", v);
        buf_append_str(out, num);
        return !out->failed;
    }
    case DARWIN_XPC_DOUBLE: {
        if (*pos + 8 > len) return 0;
        uint64_t raw = darwin_xpc_rd_u64(data + *pos);
        *pos += 8;
        double dval;
        memcpy(&dval, &raw, sizeof(dval));
        char num[64];
        snprintf(num, sizeof(num), "<real>%.17g</real>", isfinite(dval) ? dval : 0.0);
        buf_append_str(out, num);
        return !out->failed;
    }
    case DARWIN_XPC_STRING: {
        if (*pos + 4 > len) return 0;
        uint32_t slen = darwin_xpc_rd_u32(data + *pos);
        *pos += 4;
        size_t padded = darwin_xpc_align4(slen);
        if (!slen || padded > len - *pos) return 0;
        buf_append_str(out, "<string>");
        buf_append_xml_escaped(out, (const char *)(data + *pos), slen - 1);
        buf_append_str(out, "</string>");
        *pos += padded;
        return !out->failed;
    }
    case DARWIN_XPC_DATA: {
        if (*pos + 4 > len) return 0;
        uint32_t n = darwin_xpc_rd_u32(data + *pos);
        *pos += 4;
        size_t padded = darwin_xpc_align4(n);
        if (padded > len - *pos) return 0;
        const unsigned char *raw = data + *pos;
        *pos += padded;
        BplistView bp;
        if (n >= 40 && memcmp(raw, "bplist00", 8) == 0 && bplist_init(raw, n, &bp))
            return bplist_emit_xml(&bp, bp.top_object, out, depth + 1);
        buf_append_str(out, "<data>");
        buf_append_base64(out, raw, n);
        buf_append_str(out, "</data>");
        return !out->failed;
    }
    case DARWIN_XPC_ARRAY: {
        if (*pos + 8 > len) return 0;
        uint32_t body_len = darwin_xpc_rd_u32(data + *pos);
        size_t start = *pos + 4;
        if (body_len < 4 || body_len > len - start) return 0;
        size_t end = start + body_len;
        uint32_t count = darwin_xpc_rd_u32(data + start);
        size_t p = start + 4;
        buf_append_str(out, "<array>");
        for (uint32_t i = 0; i < count && p < end; ++i) {
            if (!xpc_value_to_xml(data, end, &p, out, depth + 1)) return 0;
        }
        buf_append_str(out, "</array>");
        *pos = end;
        return !out->failed;
    }
    case DARWIN_XPC_DICTIONARY: {
        if (*pos + 8 > len) return 0;
        uint32_t body_len = darwin_xpc_rd_u32(data + *pos);
        size_t start = *pos + 4;
        if (body_len < 4 || body_len > len - start) return 0;
        size_t end = start + body_len;
        uint32_t count = darwin_xpc_rd_u32(data + start);
        size_t p = start + 4;
        buf_append_str(out, "<dict>");
        for (uint32_t i = 0; i < count && p < end; ++i) {
            const char *k = darwin_xpc_read_key(data, end, &p);
            if (!k) return 0;
            buf_append_str(out, "<key>");
            buf_append_xml_escaped(out, k, strlen(k));
            buf_append_str(out, "</key>");
            if (!xpc_value_to_xml(data, end, &p, out, depth + 1)) return 0;
        }
        buf_append_str(out, "</dict>");
        *pos = end;
        return !out->failed;
    }
    default:
        return 0;
    }
}

static char *dup_str(const char *s, size_t n) {
    char *out = malloc(n + 1);
    if (!out) return NULL;
    if (n) memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static void domain_set_entry(CfDomain *d, const char *key, const char *xml_val) {
    for (size_t i = 0; i < d->entry_count; ++i) {
        if (!strcmp(d->entries[i].key, key)) {
            if (!xml_val) {
                free(d->entries[i].key);
                free(d->entries[i].xml_val);
                d->entries[i] = d->entries[--d->entry_count];
            } else {
                char *nv = dup_str(xml_val, strlen(xml_val));
                if (nv) {
                    free(d->entries[i].xml_val);
                    d->entries[i].xml_val = nv;
                }
            }
            return;
        }
    }
    if (!xml_val) return;
    if (d->entry_count == d->entry_cap) {
        size_t ncap = d->entry_cap ? d->entry_cap * 2 : 8;
        CfEntry *p = realloc(d->entries, ncap * sizeof(*p));
        if (!p) return;
        d->entries = p;
        d->entry_cap = ncap;
    }
    char *k = dup_str(key, strlen(key));
    char *v = dup_str(xml_val, strlen(xml_val));
    if (!k || !v) {
        free(k);
        free(v);
        return;
    }
    d->entries[d->entry_count++] = (CfEntry){.key = k, .xml_val = v};
}

static void domain_rebuild_plist(CfDomain *d) {
    DynBuf b;
    buf_init(&b);
    buf_append_str(&b,
                   "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                   "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                   "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                   "<plist version=\"1.0\"><dict>");
    for (size_t i = 0; i < d->entry_count && !b.failed; ++i) {
        buf_append_str(&b, "<key>");
        buf_append_xml_escaped(&b, d->entries[i].key, strlen(d->entries[i].key));
        buf_append_str(&b, "</key>");
        buf_append_str(&b, d->entries[i].xml_val);
    }
    buf_append_str(&b, "</dict></plist>\n");
    if (!b.failed && b.data) {
        free(d->plist_bytes);
        d->plist_bytes = (unsigned char *)b.data;
        d->plist_len = b.len;
    } else {
        buf_free(&b);
    }
}

static void xml_unescape_append(DynBuf *b, const char *s, size_t n) {
    for (size_t i = 0; i < n && !b->failed; ++i) {
        if (s[i] == '&') {
            if (i + 5 <= n && !memcmp(s + i, "&amp;", 5)) { buf_append(b, "&", 1); i += 4; continue; }
            if (i + 4 <= n && !memcmp(s + i, "&lt;", 4)) { buf_append(b, "<", 1); i += 3; continue; }
            if (i + 4 <= n && !memcmp(s + i, "&gt;", 4)) { buf_append(b, ">", 1); i += 3; continue; }
            if (i + 6 <= n && !memcmp(s + i, "&quot;", 6)) { buf_append(b, "\"", 1); i += 5; continue; }
            if (i + 6 <= n && !memcmp(s + i, "&apos;", 6)) { buf_append(b, "'", 1); i += 5; continue; }
        }
        buf_append(b, &s[i], 1);
    }
}

static void skip_xml_ws(const char *s, size_t len, size_t *pos) {
    while (*pos < len && (s[*pos] == ' ' || s[*pos] == '\t' || s[*pos] == '\n' || s[*pos] == '\r'))
        ++(*pos);
}

// Parse top-level XML <dict> key/value pairs into `d->entries`.
static void domain_parse_xml_entries(CfDomain *d, const char *xml, size_t len) {
    const char *dict = strstr(xml, "<dict>");
    if (!dict) return;
    size_t pos = (size_t)(dict - xml) + 6;
    while (pos < len) {
        skip_xml_ws(xml, len, &pos);
        if (pos + 7 <= len && !memcmp(xml + pos, "</dict>", 7)) break;
        if (pos + 5 > len || memcmp(xml + pos, "<key>", 5) != 0) break;
        pos += 5;
        const char *k_end = strstr(xml + pos, "</key>");
        if (!k_end) break;
        DynBuf kb;
        buf_init(&kb);
        xml_unescape_append(&kb, xml + pos, (size_t)(k_end - (xml + pos)));
        pos = (size_t)(k_end - xml) + 6;
        skip_xml_ws(xml, len, &pos);
        if (pos >= len || xml[pos] != '<') {
            buf_free(&kb);
            break;
        }
        size_t val_start = pos;
        int depth = 0;
        while (pos < len) {
            if (xml[pos] != '<') { ++pos; continue; }
            if (pos + 1 < len && xml[pos + 1] == '/') {
                const char *gt = memchr(xml + pos, '>', len - pos);
                if (!gt) { pos = len; break; }
                pos = (size_t)(gt - xml) + 1;
                if (--depth <= 0) break;
            } else {
                const char *gt = memchr(xml + pos, '>', len - pos);
                if (!gt) { pos = len; break; }
                size_t at = (size_t)(gt - xml); // memchr found it at or after pos
                int self_close = (at > pos && xml[at - 1] == '/');
                pos = at + 1;
                if (!self_close) ++depth;
                else if (depth == 0) break;
            }
        }
        if (kb.data && !kb.failed && pos > val_start && depth == 0) {
            char *v = dup_str(xml + val_start, pos - val_start);
            if (v) {
                domain_set_entry(d, kb.data, v);
                free(v);
            }
        }
        buf_free(&kb);
    }
}

static void domain_parse_plist_entries(CfDomain *d) {
    if (d->entries_loaded) return;
    d->entries_loaded = 1;
    if (!d->plist_bytes || d->plist_len == 0) return;

    BplistView bp;
    if (d->plist_len >= 40 && memcmp(d->plist_bytes, "bplist00", 8) == 0 &&
        bplist_init(d->plist_bytes, d->plist_len, &bp)) {
        size_t pos = 0;
        if (!bplist_obj_offset(&bp, bp.top_object, &pos)) return;
        uint8_t marker = bp.data[pos++];
        if ((marker & 0xf0u) != 0xd0u) return;
        uint64_t n = 0;
        if (!bplist_read_len(&bp, &pos, marker & 0x0fu, &n)) return;
        if (n > (bp.offset_table - pos) / (2u * bp.ref_size)) return;
        for (uint64_t i = 0; i < n; ++i) {
            uint64_t kidx = rd_be(bp.data + pos + i * bp.ref_size, bp.ref_size);
            uint64_t vidx = rd_be(bp.data + pos + (n + i) * bp.ref_size, bp.ref_size);
            DynBuf kb, vb;
            buf_init(&kb);
            buf_init(&vb);
            if (bplist_read_string_bytes(&bp, kidx, &kb) && !kb.failed && kb.data &&
                bplist_emit_xml(&bp, vidx, &vb, 0) && !vb.failed && vb.data)
                domain_set_entry(d, kb.data, vb.data);
            buf_free(&kb);
            buf_free(&vb);
        }
        return;
    }

    char *text = dup_str((const char *)d->plist_bytes, d->plist_len);
    if (text) {
        domain_parse_xml_entries(d, text, d->plist_len);
        free(text);
    }
}

static void canonicalize_domain(const char *raw_domain, const char *host_bundle,
                                char *out, size_t out_cap) {
    const char *src = raw_domain;
    if (!src || !src[0] || !strcmp(src, "kCFPreferencesAnyApplication") ||
        !strcmp(src, "NSGlobalDomain") || !strcmp(src, "Apple Global Domain"))
        src = ".GlobalPreferences";
    else if (!strcmp(src, "kCFPreferencesCurrentApplication"))
        src = (host_bundle && host_bundle[0]) ? host_bundle : ".GlobalPreferences";

    size_t len = 0;
    for (; src[len] && len + 1 < out_cap; ++len) {
        char c = src[len];
        out[len] = (c == '/') ? '_' : c;
    }
    if (len >= 2 && out[0] == '.' && out[1] == '.' && out[2] == '\0')
        out[0] = '_';
    out[len] = '\0';
}

static CfDomain *find_or_create_domain(DarwinCfprefsdState *state, const char *domain,
                                       int is_daemon, int is_byhost, int is_managed) {
    for (size_t i = 0; i < state->domain_count; ++i) {
        CfDomain *d = &state->domains[i];
        if (d->is_daemon == (uint8_t)is_daemon && d->is_byhost == (uint8_t)is_byhost &&
            d->is_managed == (uint8_t)is_managed && !strcmp(d->domain, domain))
            return d;
    }
    if (state->domain_count == state->domain_cap) {
        size_t ncap = state->domain_cap ? state->domain_cap * 2 : 8;
        CfDomain *p = realloc(state->domains, ncap * sizeof(*p));
        if (!p) return NULL;
        state->domains = p;
        state->domain_cap = ncap;
    }
    CfDomain *d = &state->domains[state->domain_count++];
    memset(d, 0, sizeof(*d));
    snprintf(d->domain, sizeof(d->domain), "%s", domain);
    d->is_daemon = (uint8_t)is_daemon;
    d->is_byhost = (uint8_t)is_byhost;
    d->is_managed = (uint8_t)is_managed;
    return d;
}

static void build_plist_vfs_path(const char *home, int is_daemon, int is_byhost, int is_managed,
                                 const char *domain, char *out, size_t out_cap) {
    out[0] = '\0';
    if (is_managed) {
        snprintf(out, out_cap, "/Library/Managed Preferences/%s.plist", domain);
    } else if (is_daemon) {
        snprintf(out, out_cap, is_byhost ? "/Library/Preferences/ByHost/%s.plist"
                                         : "/Library/Preferences/%s.plist",
                 domain);
    } else if (home && home[0]) {
        snprintf(out, out_cap, is_byhost ? "%s/Library/Preferences/ByHost/%s.plist"
                                         : "%s/Library/Preferences/%s.plist",
                 home, domain);
    }
}

static unsigned char *vfs_read_plist(KernelFiles *files, const char *path, size_t *len_out) {
    *len_out = 0;
    if (!files || !path || !path[0]) return NULL;
    KernelPath kp;
    KernelOpened opened = {0};
    int err = -LINUX_ENOENT;
    if (!kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW | KERNEL_PATH_OPEN_READ, &kp)) {
        const KernelMount *m = kp.mount;
        if (kp.whole == KERNEL_PATH_OPEN_READ && m && m->open_tree) {
            err = m->open_tree(m->fs, kp.rest, KOPEN_RDONLY, &opened, NULL);
            if (err == KERNEL_FS_WALK || err == KERNEL_FS_LINK) {
                kernel_path_release(&kp);
                if (!kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &kp)) {
                    m = kp.mount;
                    err = (m && m->ops && m->ops->open)
                              ? m->ops->open(m->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened)
                              : -LINUX_ENOENT;
                } else {
                    return NULL;
                }
            }
        } else {
            err = (m && m->ops && m->ops->open)
                      ? m->ops->open(m->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened)
                      : -LINUX_ENOENT;
        }
        if (err == -LINUX_ENOENT && m && m->fallback && m->fallback->ops && m->fallback->ops->open) {
            const char *rel = kernel_mount_relative_path(m->fallback, path);
            if (rel) err = m->fallback->ops->open(m->fallback->fs, m->fallback->root, rel, KOPEN_RDONLY, 0, NULL, &opened);
        }
    } else {
        return NULL;
    }
    unsigned char *buf = NULL;
    if (!err) {
        GuestFdResource res = opened.resource;
        buf = malloc(CFPREFS_PLIST_MAX);
        if (buf) {
            size_t total = 0;
            while (total < CFPREFS_PLIST_MAX) {
                int64_t n = -1;
                if (res.ops && res.ops->pread)
                    n = res.ops->pread(res.metadata, buf + total, CFPREFS_PLIST_MAX - total, (int64_t)total);
                else if (res.ops && res.ops->read)
                    n = res.ops->read(res.metadata, buf + total, CFPREFS_PLIST_MAX - total, 0);
                if (n <= 0) break;
                total += (size_t)n;
            }
            if (total == 0) {
                free(buf);
                buf = NULL;
            } else {
                *len_out = total;
            }
        }
        kernel_opened_release(&opened);
    }
    kernel_path_release(&kp);
    return buf;
}

static void vfs_ensure_dir(KernelFiles *files, const char *path, const KernelNewOwner *owner) {
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_ENTRY, &kp))
        return;
    if (kp.mount && !(kp.mount->flags & KERNEL_MOUNT_READ_ONLY) &&
        kp.mount->ops && kp.mount->ops->mkdir && kp.rest[0]) {
        int err = kp.mount->ops->mkdir(kp.mount->fs, kp.node, kp.rest, 0755u, owner);
        if (!err) kernel_path_changed(&kp);
    }
    kernel_path_release(&kp);
}

static void vfs_write_file(KernelFiles *files, const char *path, const KernelNewOwner *owner,
                           uint64_t open_flags, const unsigned char *data, size_t len) {
    if (!files || !path || !path[0] || !data || !len) return;
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_ENTRY, &kp))
        return;
    if (kp.mount && kp.mount->ops && kp.mount->ops->open && !(kp.mount->flags & KERNEL_MOUNT_READ_ONLY)) {
        KernelOpened opened = {0};
        if (!kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, open_flags, 0644u, owner, &opened)) {
            size_t written = 0;
            while (written < len && opened.resource.ops && opened.resource.ops->pwrite) {
                int64_t n = opened.resource.ops->pwrite(opened.resource.metadata,
                                                        data + written, len - written, (int64_t)written);
                if (n <= 0) break;
                written += (size_t)n;
            }
            kernel_path_changed(&kp);
            kernel_opened_release(&opened);
        }
    }
    kernel_path_release(&kp);
}

// Synthetic default com.apple.wallpaper/Store/Index.plist (`bplist00`, 296 bytes, Provider="default")
// with zero host state, matching macOS Sequoia/Tahoe's Store schema so wallpaper observers and readers
// succeed in sandboxed guests without falling back to ENOENT.
static const unsigned char default_wallpaper_index_plist[] = {
    0x62,0x70,0x6c,0x69,0x73,0x74,0x30,0x30,0xd4,0x01,0x02,0x03,0x04,0x05,0x1b,0x1c,
    0x05,0x5f,0x10,0x14,0x41,0x6c,0x6c,0x53,0x70,0x61,0x63,0x65,0x73,0x41,0x6e,0x64,
    0x44,0x69,0x73,0x70,0x6c,0x61,0x79,0x73,0x58,0x44,0x69,0x73,0x70,0x6c,0x61,0x79,
    0x73,0x56,0x53,0x70,0x61,0x63,0x65,0x73,0x5d,0x53,0x79,0x73,0x74,0x65,0x6d,0x44,
    0x65,0x66,0x61,0x75,0x6c,0x74,0xd2,0x06,0x07,0x08,0x1a,0x56,0x4c,0x69,0x6e,0x6b,
    0x65,0x64,0x54,0x54,0x79,0x70,0x65,0xd3,0x09,0x0a,0x0b,0x0c,0x19,0x19,0x57,0x43,
    0x6f,0x6e,0x74,0x65,0x6e,0x74,0x57,0x4c,0x61,0x73,0x74,0x53,0x65,0x74,0x57,0x4c,
    0x61,0x73,0x74,0x55,0x73,0x65,0xd3,0x0d,0x0e,0x0f,0x10,0x18,0x18,0x57,0x43,0x68,
    0x6f,0x69,0x63,0x65,0x73,0x5f,0x10,0x13,0x45,0x6e,0x63,0x6f,0x64,0x65,0x64,0x4f,
    0x70,0x74,0x69,0x6f,0x6e,0x56,0x61,0x6c,0x75,0x65,0x73,0x57,0x53,0x68,0x75,0x66,
    0x66,0x6c,0x65,0xa1,0x11,0xd3,0x12,0x13,0x14,0x15,0x16,0x17,0x5d,0x43,0x6f,0x6e,
    0x66,0x69,0x67,0x75,0x72,0x61,0x74,0x69,0x6f,0x6e,0x55,0x46,0x69,0x6c,0x65,0x73,
    0x58,0x50,0x72,0x6f,0x76,0x69,0x64,0x65,0x72,0x40,0xa0,0x57,0x64,0x65,0x66,0x61,
    0x75,0x6c,0x74,0x55,0x24,0x6e,0x75,0x6c,0x6c,0x33,0x41,0xc5,0x55,0xa9,0x07,0xff,
    0x0a,0xf6,0x56,0x6c,0x69,0x6e,0x6b,0x65,0x64,0xd0,0xd0,0x08,0x11,0x28,0x31,0x38,
    0x46,0x4b,0x52,0x57,0x5e,0x66,0x6e,0x76,0x7d,0x85,0x9b,0xa3,0xa5,0xac,0xba,0xc0,
    0xc9,0xca,0xcb,0xd3,0xd9,0xe2,0xe9,0xea,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x01,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x1d,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xeb,
};

void darwin_cfprefsd_seed_home(KernelFiles *files, uint32_t uid, uint32_t gid, const char *home) {
    if (!files || !home || home[0] != '/') return;
    char home_buf[KERNEL_PATH_MAX];
    if (snprintf(home_buf, sizeof(home_buf), "%s", home) >= (int)sizeof(home_buf)) return;
    KernelStat st = {0};
    const KernelMount *mount = NULL;
    if (kernel_files_stat_named(files, KERNEL_AT_FDCWD, home_buf, 0, &st, &mount, NULL, 0) != 0)
        return;
    if (!mount || (mount->flags & KERNEL_MOUNT_READ_ONLY) || (st.mode & KERNEL_S_IFMT) != KERNEL_S_IFDIR)
        return;

    const char *base = (home[1] == '\0') ? "" : home;
    char index_path[KERNEL_PATH_MAX];
    if (snprintf(index_path, sizeof(index_path),
                 "%s/Library/Application Support/com.apple.wallpaper/Store/Index.plist", base) >=
        (int)sizeof(index_path))
        return;
    if (kernel_files_stat_named(files, KERNEL_AT_FDCWD, index_path, 0, &st, &mount, NULL, 0) == 0)
        return;

    static const char *const wallpaper_dirs[] = {
        "Library",
        "Library/Application Support",
        "Library/Application Support/com.apple.wallpaper",
        "Library/Application Support/com.apple.wallpaper/Store",
    };
    KernelNewOwner owner = {.uid = uid, .gid = gid};
    char dir_path[KERNEL_PATH_MAX];
    for (size_t i = 0; i < sizeof(wallpaper_dirs) / sizeof(wallpaper_dirs[0]); ++i) {
        if (snprintf(dir_path, sizeof(dir_path), "%s/%s", base, wallpaper_dirs[i]) >= (int)sizeof(dir_path))
            return;
        vfs_ensure_dir(files, dir_path, &owner);
    }
    if (snprintf(index_path, sizeof(index_path),
                 "%s/Library/Application Support/com.apple.wallpaper/Store/Index.plist", base) >=
        (int)sizeof(index_path))
        return;
    vfs_write_file(files, index_path, &owner, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL,
                   default_wallpaper_index_plist, sizeof(default_wallpaper_index_plist));
}

void darwin_cfprefsd_prepare_home(KernelFiles *files, uint32_t uid, uint32_t gid,
                                  int is_darwin_macho, char *const envp[], size_t envc,
                                  char *home_out, size_t home_cap) {
    if (!home_out || !home_cap) return;
    home_out[0] = '\0';
    for (size_t i = 0; envp && i < envc; ++i) {
        if (envp[i] && !strncmp(envp[i], "HOME=", 5)) {
            size_t len = strlen(envp[i] + 5);
            if (len >= home_cap) len = home_cap - 1;
            memcpy(home_out, envp[i] + 5, len);
            home_out[len] = '\0';
            break;
        }
    }
    if (is_darwin_macho && home_out[0] == '/')
        darwin_cfprefsd_seed_home(files, uid, gid, home_out);
}

static void vfs_write_plist(KernelTask *task, const char *home, int is_system, int is_byhost,
                            const char *domain, const unsigned char *data, size_t len) {
    if (!task || !task->process || !task->process->files || !data || !len || is_system) return;
    if (!home || !home[0]) return;
    KernelFiles *files = task->process->files;
    const KernelCredentials *cred = kernel_task_cred(task);
    KernelNewOwner owner = {.uid = cred->fsuid, .gid = cred->fsgid};

    char dir_path[512];
    snprintf(dir_path, sizeof(dir_path), "%s/Library", home);
    vfs_ensure_dir(files, dir_path, &owner);
    snprintf(dir_path, sizeof(dir_path), "%s/Library/Preferences", home);
    vfs_ensure_dir(files, dir_path, &owner);
    if (is_byhost) {
        snprintf(dir_path, sizeof(dir_path), "%s/Library/Preferences/ByHost", home);
        vfs_ensure_dir(files, dir_path, &owner);
    }

    char path[640];
    build_plist_vfs_path(home, 0, is_byhost, 0, domain, path, sizeof(path));
    vfs_write_file(files, path, &owner, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, data, len);
}

static void domain_sync_from_vfs(CfDomain *d, KernelTask *task, const char *home) {
    if (d->generation > 0) return;
    size_t len = 0;
    unsigned char *raw = NULL;
    if (task && task->process && task->process->files) {
        char path[640];
        build_plist_vfs_path(home, d->is_daemon, d->is_byhost, d->is_managed, d->domain, path, sizeof(path));
        if (path[0]) raw = vfs_read_plist(task->process->files, path, &len);
    }
    if (!raw && !d->is_daemon && !d->is_byhost && !d->is_managed &&
        !strcmp(d->domain, "com.apple.dock")) {
        static const char default_dock_plist[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\">\n"
            "<dict>\n"
            "\t<key>persistent-apps</key>\n"
            "\t<array/>\n"
            "</dict>\n"
            "</plist>\n";
        len = sizeof(default_dock_plist) - 1;
        raw = malloc(len);
        if (raw) memcpy(raw, default_dock_plist, len);
    } else if (!raw && !d->is_daemon && !d->is_byhost && !d->is_managed &&
               !strcmp(d->domain, ".GlobalPreferences")) {
        static const char default_global_plist[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\">\n"
            "<dict>\n"
            "\t<key>AppleLanguages</key>\n"
            "\t<array>\n"
            "\t\t<string>en-US</string>\n"
            "\t</array>\n"
            "\t<key>AppleLocale</key>\n"
            "\t<string>en_US</string>\n"
            "</dict>\n"
            "</plist>\n";
        len = sizeof(default_global_plist) - 1;
        raw = malloc(len);
        if (raw) memcpy(raw, default_global_plist, len);
    }
    if (raw) {
        d->plist_bytes = raw;
        d->plist_len = len;
        d->generation = 1;
    }
}

static void emit_domain_reply_dict(DarwinXpcWriter *w, const CfDomain *d, int is_write) {
    if (is_write) {
        size_t off = darwin_xpc_begin_container(w, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_i64(w, "CFPreferencesByteCountThreshold", 0);
        darwin_xpc_write_kv_u64(w, "CFPreferencesShmemState", d ? d->generation : 1u);
        darwin_xpc_end_container(w, off, 2u);
        return;
    }

    int include_plist = (d && d->plist_bytes && d->plist_len > 0 && d->plist_len <= CFPREFS_PLIST_MAX);
    uint32_t count = include_plist ? 2u : 1u;
    size_t off = darwin_xpc_begin_container(w, DARWIN_XPC_DICTIONARY, count);
    darwin_xpc_write_kv_u64(w, "CFPreferencesShmemState", d ? d->generation : 0u);
    if (include_plist)
        darwin_xpc_write_kv_data(w, "CFPreferencesPropertyList", d->plist_bytes, d->plist_len);
    darwin_xpc_end_container(w, off, count);
}

static int handle_sub_dict(DarwinCfprefsdState *state, KernelTask *task, const char *home,
                           int default_daemon, const unsigned char *data, size_t len, size_t *pos,
                           DarwinXpcWriter *w) {
    uint32_t count = 0;
    size_t end = 0;
    if (!darwin_xpc_begin_read_container(data, len, pos, DARWIN_XPC_DICTIONARY, &count, &end))
        return 0;

    int64_t op = CFPREFS_OP_DOMAIN;
    char raw_domain[128] = {0};
    char host_bundle[128] = {0};
    char user[128] = {0};
    char key[128] = {0};
    int has_key = 0, multi_key = 0, is_byhost = 0, is_managed = 0;
    size_t value_pos = 0;
    int has_value = 0;

    for (uint32_t i = 0; i < count && *pos < end; ++i) {
        const char *k = darwin_xpc_read_key(data, end, pos);
        if (!k) return 0;

        if (!strcmp(k, "CFPreferencesOperation")) {
            uint64_t uv = 0;
            if (!darwin_xpc_read_u64(data, end, pos, &uv)) return 0;
            op = (int64_t)uv;
        } else if (!strcmp(k, "CFPreferencesDomain")) {
            if (!darwin_xpc_read_string(data, end, pos, raw_domain, sizeof(raw_domain))) return 0;
        } else if (!strcmp(k, "CFPreferencesHostBundleIdentifier")) {
            if (!darwin_xpc_read_string(data, end, pos, host_bundle, sizeof(host_bundle))) return 0;
        } else if (!strcmp(k, "CFPreferencesUser")) {
            if (!darwin_xpc_read_string(data, end, pos, user, sizeof(user))) return 0;
        } else if (!strcmp(k, "CFPreferencesIsByHost")) {
            if (!darwin_xpc_read_bool(data, end, pos, &is_byhost)) return 0;
        } else if (!strcmp(k, "CFPreferencesIsManaged")) {
            if (!darwin_xpc_read_bool(data, end, pos, &is_managed)) return 0;
        } else if (!strcmp(k, "Key")) {
            if (!darwin_xpc_read_string(data, end, pos, key, sizeof(key))) return 0;
            has_key = 1;
        } else if (!strcmp(k, "MultiKeySet")) {
            if (!darwin_xpc_read_bool(data, end, pos, &multi_key)) return 0;
        } else if (!strcmp(k, "Value")) {
            value_pos = *pos;
            if (!darwin_xpc_skip_value(data, end, pos, 1)) return 0;
            has_value = 1;
        } else {
            if (!darwin_xpc_skip_value(data, end, pos, 1)) return 0;
        }
    }
    *pos = end;
    (void)op;

    int is_system = !strcmp(user, "kCFPreferencesAnyUser") || (default_daemon && !user[0]);
    char domain[128];
    canonicalize_domain(raw_domain, host_bundle, domain, sizeof(domain));

    CfDomain *d = find_or_create_domain(state, domain, is_system, is_byhost, is_managed);
    if (d) domain_sync_from_vfs(d, task, home);

    int is_write = has_key || multi_key;
    if (d && is_write && !is_managed) {
        domain_parse_plist_entries(d);
        int changed = 0;
        if (has_key && has_value && value_pos + 4 <= end) {
            uint32_t vtype = darwin_xpc_rd_u32(data + value_pos);
            if (vtype == DARWIN_XPC_NULL) {
                domain_set_entry(d, key, NULL);
                changed = 1;
            } else {
                size_t vp = value_pos;
                DynBuf vb;
                buf_init(&vb);
                if (xpc_value_to_xml(data, end, &vp, &vb, 0) && vb.data && !vb.failed) {
                    domain_set_entry(d, key, vb.data);
                    changed = 1;
                }
                buf_free(&vb);
            }
        } else if (multi_key && has_value && value_pos + 12 <= end) {
            size_t vp = value_pos;
            uint32_t mcnt = 0;
            size_t mend = 0;
            if (darwin_xpc_begin_read_container(data, end, &vp, DARWIN_XPC_DICTIONARY, &mcnt, &mend)) {
                for (uint32_t mi = 0; mi < mcnt && vp < mend; ++mi) {
                    const char *mk = darwin_xpc_read_key(data, mend, &vp);
                    if (!mk || vp + 4 > mend) break;
                    uint32_t vt = darwin_xpc_rd_u32(data + vp);
                    if (vt == DARWIN_XPC_NULL) {
                        domain_set_entry(d, mk, NULL);
                        vp += 4;
                        changed = 1;
                    } else {
                        DynBuf vb;
                        buf_init(&vb);
                        if (!xpc_value_to_xml(data, mend, &vp, &vb, 0)) {
                            buf_free(&vb);
                            break;
                        }
                        if (vb.data && !vb.failed) {
                            domain_set_entry(d, mk, vb.data);
                            changed = 1;
                        }
                        buf_free(&vb);
                    }
                }
            }
        }
        if (changed) {
            domain_rebuild_plist(d);
            ++d->generation;
            vfs_write_plist(task, home, is_system, is_byhost, domain, d->plist_bytes, d->plist_len);
        } else if (d->generation == 0) {
            d->generation = 1;
        }
    }

    emit_domain_reply_dict(w, d, is_write);
    return !w->overflow;
}

DarwinCfprefsdState *darwin_cfprefsd_create(void) {
    DarwinCfprefsdState *s = calloc(1, sizeof(*s));
    if (s) kernel_mutex_init_fair(&s->lock);
    return s;
}

void darwin_cfprefsd_destroy(DarwinCfprefsdState *state) {
    if (!state) return;
    for (size_t i = 0; i < state->domain_count; ++i) {
        CfDomain *d = &state->domains[i];
        for (size_t j = 0; j < d->entry_count; ++j) {
            free(d->entries[j].key);
            free(d->entries[j].xml_val);
        }
        free(d->entries);
        free(d->plist_bytes);
    }
    free(state->domains);
    kernel_mutex_destroy(&state->lock);
    free(state);
}

size_t darwin_cfprefsd_handle_xpc(DarwinCfprefsdState *state, KernelTask *task,
                                  const char *home, int is_daemon,
                                  const void *xpc_in, size_t xpc_len,
                                  void *out_buf, size_t out_cap) {
    if (!state || !xpc_in || !out_buf || out_cap < 64) return 0;

    const unsigned char *data = xpc_in;
    uint32_t root_count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &root_count, &pos, &end))
        return 0;

    int64_t op = CFPREFS_OP_DOMAIN;
    size_t msgs_pos = 0;
    int has_msgs = 0;
    size_t scan = pos;
    for (uint32_t i = 0; i < root_count && scan < end; ++i) {
        const char *k = darwin_xpc_read_key(data, end, &scan);
        if (!k) return 0;
        if (!strcmp(k, "CFPreferencesOperation")) {
            uint64_t uv = 0;
            if (!darwin_xpc_read_u64(data, end, &scan, &uv)) return 0;
            op = (int64_t)uv;
        } else if (!strcmp(k, "CFPreferencesMessages")) {
            msgs_pos = scan;
            has_msgs = 1;
            if (!darwin_xpc_skip_value(data, end, &scan, 0)) return 0;
        } else {
            if (!darwin_xpc_skip_value(data, end, &scan, 0)) return 0;
        }
    }

    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap, .pos = 0, .overflow = 0};
    darwin_xpc_write_header(&w);

    kernel_mutex_lock(&state->lock);
    if (op == CFPREFS_OP_BATCH && has_msgs) {
        uint32_t arr_count = 0;
        size_t arr_end = 0;
        size_t ap = msgs_pos;
        if (!darwin_xpc_begin_read_container(data, end, &ap, DARWIN_XPC_ARRAY, &arr_count, &arr_end)) {
            kernel_mutex_unlock(&state->lock);
            return 0;
        }
        size_t reply_root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
        darwin_xpc_write_key(&w, "CFPreferencesMessages");
        size_t reply_arr = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, arr_count);
        for (uint32_t i = 0; i < arr_count && ap < arr_end && !w.overflow; ++i) {
            if (ap + 4 > arr_end) {
                w.overflow = 1;
                break;
            }
            if (darwin_xpc_rd_u32(data + ap) == DARWIN_XPC_NULL) {
                ap += 4;
                darwin_xpc_write_null(&w);
            } else {
                if (!handle_sub_dict(state, task, home, is_daemon, data, arr_end, &ap, &w)) {
                    w.overflow = 1;
                    break;
                }
            }
        }
        darwin_xpc_end_container(&w, reply_arr, arr_count);
        darwin_xpc_end_container(&w, reply_root, 1u);
    } else if (op == CFPREFS_OP_DOMAIN) {
        size_t sub_pos = 8;
        if (!handle_sub_dict(state, task, home, is_daemon, (const unsigned char *)xpc_in,
                             xpc_len, &sub_pos, &w))
            w.overflow = 1;
    } else {
        size_t off = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
        darwin_xpc_write_kv_u64(&w, "CFPreferencesShmemState", 0);
        darwin_xpc_end_container(&w, off, 1u);
    }
    kernel_mutex_unlock(&state->lock);

    return w.overflow ? 0 : w.pos;
}
