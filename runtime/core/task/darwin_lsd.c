#include "core/task/darwin_lsd.h"

#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/task/darwin_xpc.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    unsigned char *buf;
    size_t cap;
    size_t pos;
    int overflow;
} Bp17Writer;

static void bp17_write_bytes(Bp17Writer *w, const void *src, size_t n) {
    if (w->overflow || n > w->cap - w->pos) {
        w->overflow = 1;
        return;
    }
    if (n) memcpy(w->buf + w->pos, src, n);
    w->pos += n;
}

static void bp17_write_u8(Bp17Writer *w, uint8_t v) { bp17_write_bytes(w, &v, 1); }

static void bp17_write_u64(Bp17Writer *w, uint64_t v) { bp17_write_bytes(w, &v, 8); }

static void bp17_write_cstr(Bp17Writer *w, const char *s) {
    size_t slen = s ? strlen(s) : 0;
    size_t wire_len = slen + 1; // bplist17 ASCII C-string length includes NUL terminator
    if (wire_len < 15) {
        bp17_write_u8(w, (uint8_t)(0x70u | wire_len));
    } else if (wire_len <= 0x7fu) {
        bp17_write_u8(w, 0x7fu);
        bp17_write_u8(w, 0x11u);
        bp17_write_u8(w, (uint8_t)wire_len);
    } else {
        uint16_t l16 = (uint16_t)wire_len;
        bp17_write_u8(w, 0x7fu);
        bp17_write_u8(w, 0x12u);
        bp17_write_bytes(w, &l16, 2);
    }
    if (slen) bp17_write_bytes(w, s, slen);
    bp17_write_u8(w, 0);
}

static size_t bp17_begin_array(Bp17Writer *w) {
    bp17_write_u8(w, 0xa0u);
    size_t off = w->pos;
    bp17_write_u64(w, 0);
    return off;
}

static void bp17_end_array(Bp17Writer *w, size_t off) {
    if (w->overflow || w->pos == 0) return;
    uint64_t end_inclusive = (uint64_t)(w->pos - 1);
    memcpy(w->buf + off, &end_inclusive, sizeof(end_inclusive));
}

static size_t bp17_extract_strings(const unsigned char *bp, size_t len,
                                   char out[16][512], size_t max_out) {
    if (!bp || len < 8 || memcmp(bp, "bplist17", 8) != 0) return 0;
    size_t count = 0;
    size_t pos = 8;
    while (pos < len && count < max_out) {
        uint8_t tag = bp[pos++];
        uint8_t hi = tag >> 4;
        uint8_t lo = tag & 0x0fu;
        if (tag == 0xe0u || tag == 0xb0u || tag == 0xc0u) {
            continue;
        } else if (hi == 0x1u) {
            size_t sz = (size_t)lo;
            if (sz > len - pos) break;
            pos += sz;
        } else if (hi == 0xa || hi == 0xd) {
            if (8 > len - pos) break;
            pos += 8;
        } else if (hi == 0x7u) {
            uint64_t slen = lo;
            if (lo == 0x0fu) {
                if (pos >= len) break;
                uint8_t itag = bp[pos++];
                if ((itag >> 4) != 0x1u) break;
                size_t isz = itag & 0x0fu;
                if (isz == 1 && pos < len) { slen = bp[pos]; pos += 1; }
                else if (isz == 2 && pos + 2 <= len) { uint16_t v; memcpy(&v, bp + pos, 2); slen = v; pos += 2; }
                else break;
            }
            if (!slen || slen > len - pos) break;
            size_t nchars = (size_t)slen - 1;
            size_t copy = nchars < 511 ? nchars : 511;
            memcpy(out[count], bp + pos, copy);
            out[count][copy] = '\0';
            count++;
            pos += (size_t)slen;
        } else if (hi == 0x6u) {
            uint64_t ucnt = lo;
            if (lo == 0x0fu) {
                if (pos >= len) break;
                uint8_t itag = bp[pos++];
                if ((itag >> 4) != 0x1u) break;
                size_t isz = itag & 0x0fu;
                if (isz == 1 && pos < len) { ucnt = bp[pos]; pos += 1; }
                else if (isz == 2 && pos + 2 <= len) { uint16_t v; memcpy(&v, bp + pos, 2); ucnt = v; pos += 2; }
                else break;
            }
            if (ucnt * 2 > len - pos) break;
            size_t oi = 0;
            for (uint64_t j = 0; j < ucnt && oi + 4 < 512; ++j) {
                uint16_t ch;
                memcpy(&ch, bp + pos + j * 2, 2);
                if (ch < 0x80u) {
                    out[count][oi++] = (char)ch;
                } else if (ch < 0x800u) {
                    out[count][oi++] = (char)(0xc0u | (ch >> 6));
                    out[count][oi++] = (char)(0x80u | (ch & 0x3fu));
                } else {
                    out[count][oi++] = (char)(0xe0u | (ch >> 12));
                    out[count][oi++] = (char)(0x80u | ((ch >> 6) & 0x3fu));
                    out[count][oi++] = (char)(0x80u | (ch & 0x3fu));
                }
            }
            out[count][oi] = '\0';
            count++;
            pos += (size_t)ucnt * 2;
        } else if (hi == 0x4u || hi == 0x5u) {
            uint64_t blen = lo;
            if (lo == 0x0fu) {
                if (pos >= len) break;
                uint8_t itag = bp[pos++];
                if ((itag >> 4) != 0x1u) break;
                size_t isz = itag & 0x0fu;
                if (isz == 1 && pos < len) { blen = bp[pos]; pos += 1; }
                else if (isz == 2 && pos + 2 <= len) { uint16_t v; memcpy(&v, bp + pos, 2); blen = v; pos += 2; }
                else break;
            }
            if (blen > len - pos) break;
            pos += (size_t)blen;
        } else {
            break;
        }
    }
    return count;
}

typedef struct {
    const unsigned char *data;
    size_t len;
    uint8_t off_sz;
    uint8_t ref_sz;
    uint64_t num_objects;
    uint64_t top_object;
    uint64_t offset_table;
} Bp00View;

static uint64_t bp00_be(const unsigned char *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v = (v << 8) | p[i];
    return v;
}

static int bp00_init(const unsigned char *data, size_t len, Bp00View *out) {
    if (!data || len < 40 || memcmp(data, "bplist00", 8) != 0) return 0;
    const unsigned char *tr = data + len - 32;
    out->data = data;
    out->len = len;
    out->off_sz = tr[6];
    out->ref_sz = tr[7];
    out->num_objects = bp00_be(tr + 8, 8);
    out->top_object = bp00_be(tr + 16, 8);
    out->offset_table = bp00_be(tr + 24, 8);
    if (out->off_sz < 1 || out->off_sz > 8 || out->ref_sz < 1 || out->ref_sz > 8) return 0;
    if (!out->num_objects || out->top_object >= out->num_objects) return 0;
    if (out->offset_table < 8 || out->offset_table >= len - 32) return 0;
    if (out->num_objects > (len - 32 - out->offset_table) / out->off_sz) return 0;
    return 1;
}

static int bp00_obj_offset(const Bp00View *bp, uint64_t idx, size_t *off_out) {
    if (idx >= bp->num_objects) return 0;
    uint64_t off = bp00_be(bp->data + bp->offset_table + idx * bp->off_sz, bp->off_sz);
    if (off < 8 || off >= bp->offset_table) return 0;
    *off_out = (size_t)off;
    return 1;
}

static int bp00_read_len(const Bp00View *bp, size_t *pos, uint8_t low, uint64_t *count_out) {
    if (low != 0x0fu) {
        *count_out = low;
        return 1;
    }
    if (*pos >= bp->offset_table) return 0;
    uint8_t m = bp->data[(*pos)++];
    if ((m & 0xf0u) != 0x10u) return 0;
    size_t nbytes = 1u << (m & 0x0fu);
    if (nbytes > 8 || nbytes > bp->offset_table - *pos) return 0;
    *count_out = bp00_be(bp->data + *pos, nbytes);
    *pos += nbytes;
    return 1;
}

static int bp00_read_uid(const Bp00View *bp, uint64_t idx, uint64_t *uid_out) {
    size_t pos = 0;
    if (!bp00_obj_offset(bp, idx, &pos)) return 0;
    uint8_t m = bp->data[pos++];
    if ((m & 0xf0u) != 0x80u) return 0;
    size_t sz = (size_t)(m & 0x0fu) + 1u;
    if (sz > 8 || sz > bp->offset_table - pos) return 0;
    *uid_out = bp00_be(bp->data + pos, sz);
    return 1;
}

static int bp00_read_string(const Bp00View *bp, uint64_t idx, char *out, size_t cap) {
    size_t pos = 0;
    if (!bp00_obj_offset(bp, idx, &pos) || !cap) return 0;
    uint8_t m = bp->data[pos++];
    uint8_t hi = m >> 4;
    uint64_t n = 0;
    if (hi != 0x5u && hi != 0x6u) return 0;
    if (!bp00_read_len(bp, &pos, m & 0x0fu, &n)) return 0;
    if (hi == 0x5u) {
        if (n > bp->offset_table - pos) return 0;
        size_t copy = n < cap - 1 ? (size_t)n : cap - 1;
        memcpy(out, bp->data + pos, copy);
        out[copy] = '\0';
        return 1;
    }
    if (n > (bp->offset_table - pos) / 2u) return 0;
    size_t oi = 0;
    for (uint64_t i = 0; i < n && oi + 4 < cap; ++i) {
        uint16_t ch = ((uint16_t)bp->data[pos + i * 2] << 8) | bp->data[pos + i * 2 + 1];
        if (ch < 0x80u) {
            out[oi++] = (char)ch;
        } else if (ch < 0x800u) {
            out[oi++] = (char)(0xc0u | (ch >> 6));
            out[oi++] = (char)(0x80u | (ch & 0x3fu));
        } else {
            out[oi++] = (char)(0xe0u | (ch >> 12));
            out[oi++] = (char)(0x80u | ((ch >> 6) & 0x3fu));
            out[oi++] = (char)(0x80u | (ch & 0x3fu));
        }
    }
    out[oi] = '\0';
    return 1;
}

static int bp00_dict_get(const Bp00View *bp, uint64_t dict_idx, const char *key, uint64_t *val_idx) {
    size_t pos = 0;
    if (!bp00_obj_offset(bp, dict_idx, &pos)) return 0;
    uint8_t m = bp->data[pos++];
    if ((m & 0xf0u) != 0xd0u) return 0;
    uint64_t cnt = 0;
    if (!bp00_read_len(bp, &pos, m & 0x0fu, &cnt)) return 0;
    if (cnt > (bp->offset_table - pos) / (2u * bp->ref_sz)) return 0;
    char kbuf[128];
    for (uint64_t i = 0; i < cnt; ++i) {
        uint64_t kidx = bp00_be(bp->data + pos + i * bp->ref_sz, bp->ref_sz);
        if (bp00_read_string(bp, kidx, kbuf, sizeof(kbuf)) && !strcmp(kbuf, key)) {
            *val_idx = bp00_be(bp->data + pos + (cnt + i) * bp->ref_sz, bp->ref_sz);
            return 1;
        }
    }
    return 0;
}

static int bp00_array_get(const Bp00View *bp, uint64_t arr_idx, uint64_t elem_i, uint64_t *val_idx) {
    size_t pos = 0;
    if (!bp00_obj_offset(bp, arr_idx, &pos)) return 0;
    uint8_t m = bp->data[pos++];
    if ((m & 0xf0u) != 0xa0u) return 0;
    uint64_t cnt = 0;
    if (!bp00_read_len(bp, &pos, m & 0x0fu, &cnt) || elem_i >= cnt) return 0;
    if (cnt > (bp->offset_table - pos) / bp->ref_sz) return 0;
    *val_idx = bp00_be(bp->data + pos + elem_i * bp->ref_sz, bp->ref_sz);
    return 1;
}

// Resolve NSKeyedArchiver "$top.root -> inputs -> inURLs -> NS.objects[0] -> NS.relative".
static int bp00_extract_open_url(const unsigned char *raw, size_t raw_len, char *url_out, size_t cap) {
    Bp00View bp;
    if (!bp00_init(raw, raw_len, &bp)) return 0;
    uint64_t objs_arr = 0, top_dict = 0, root_uid_obj = 0, root_uid = 0;
    if (!bp00_dict_get(&bp, bp.top_object, "$objects", &objs_arr) ||
        !bp00_dict_get(&bp, bp.top_object, "$top", &top_dict) ||
        !bp00_dict_get(&bp, top_dict, "root", &root_uid_obj) ||
        !bp00_read_uid(&bp, root_uid_obj, &root_uid))
        return 0;

    uint64_t root_obj = 0, inputs_uid_obj = 0, inputs_uid = 0, inputs_obj = 0;
    uint64_t inurls_uid_obj = 0, inurls_uid = 0, inurls_obj = 0;
    uint64_t nsobjs = 0, url_uid_obj = 0, url_uid = 0, url_obj = 0;
    uint64_t rel_uid_obj = 0, rel_uid = 0, rel_obj = 0;
    if (!bp00_array_get(&bp, objs_arr, root_uid, &root_obj) ||
        !bp00_dict_get(&bp, root_obj, "inputs", &inputs_uid_obj) ||
        !bp00_read_uid(&bp, inputs_uid_obj, &inputs_uid) ||
        !bp00_array_get(&bp, objs_arr, inputs_uid, &inputs_obj) ||
        !bp00_dict_get(&bp, inputs_obj, "inURLs", &inurls_uid_obj) ||
        !bp00_read_uid(&bp, inurls_uid_obj, &inurls_uid) ||
        !bp00_array_get(&bp, objs_arr, inurls_uid, &inurls_obj) ||
        !bp00_dict_get(&bp, inurls_obj, "NS.objects", &nsobjs) ||
        !bp00_array_get(&bp, nsobjs, 0, &url_uid_obj) ||
        !bp00_read_uid(&bp, url_uid_obj, &url_uid) ||
        !bp00_array_get(&bp, objs_arr, url_uid, &url_obj) ||
        !bp00_dict_get(&bp, url_obj, "NS.relative", &rel_uid_obj) ||
        !bp00_read_uid(&bp, rel_uid_obj, &rel_uid) ||
        !bp00_array_get(&bp, objs_arr, rel_uid, &rel_obj))
        return 0;

    return bp00_read_string(&bp, rel_obj, url_out, cap);
}

static void ascii_lower_copy(char *dst, size_t cap, const char *src, size_t slen) {
    if (!cap) return;
    size_t n = slen < cap - 1 ? slen : cap - 1;
    for (size_t i = 0; i < n; ++i) {
        char c = src[i];
        dst[i] = (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
    }
    dst[n] = '\0';
}

static void lsd_register_scheme(struct KernelTask *task, const char *scheme, const char *bundle_id) {
    Instance *inst = (task && task->process) ? task->process->instance : NULL;
    if (!inst || !inst->darwin_lsd || !inst->processes || !scheme || !scheme[0]) return;
    char low[32];
    ascii_lower_copy(low, sizeof(low), scheme, strlen(scheme));
    KernelDarwinLaunchServices *lsd = inst->darwin_lsd;
    kernel_ptable_lock_word(inst->processes, &lsd->lock);
    for (uint32_t i = 0; i < lsd->scheme_count && i < KERNEL_DARWIN_URL_SCHEMES_MAX; ++i) {
        if (!strcmp(lsd->schemes[i].scheme, low)) {
            snprintf(lsd->schemes[i].bundle_id, sizeof(lsd->schemes[i].bundle_id), "%s",
                     bundle_id ? bundle_id : "");
            kernel_ptable_unlock_word(&lsd->lock);
            return;
        }
    }
    if (lsd->scheme_count < KERNEL_DARWIN_URL_SCHEMES_MAX) {
        uint32_t idx = lsd->scheme_count++;
        snprintf(lsd->schemes[idx].scheme, sizeof(lsd->schemes[idx].scheme), "%s", low);
        snprintf(lsd->schemes[idx].bundle_id, sizeof(lsd->schemes[idx].bundle_id), "%s",
                 bundle_id ? bundle_id : "");
    }
    kernel_ptable_unlock_word(&lsd->lock);
}

static void lsd_remove_scheme(struct KernelTask *task, const char *scheme) {
    Instance *inst = (task && task->process) ? task->process->instance : NULL;
    if (!inst || !inst->darwin_lsd || !inst->processes || !scheme || !scheme[0]) return;
    char low[32];
    ascii_lower_copy(low, sizeof(low), scheme, strlen(scheme));
    KernelDarwinLaunchServices *lsd = inst->darwin_lsd;
    kernel_ptable_lock_word(inst->processes, &lsd->lock);
    for (uint32_t i = 0; i < lsd->scheme_count && i < KERNEL_DARWIN_URL_SCHEMES_MAX; ++i) {
        if (!strcmp(lsd->schemes[i].scheme, low)) {
            uint32_t last = lsd->scheme_count - 1;
            if (i != last) lsd->schemes[i] = lsd->schemes[last];
            memset(&lsd->schemes[last], 0, sizeof(lsd->schemes[last]));
            --lsd->scheme_count;
            break;
        }
    }
    kernel_ptable_unlock_word(&lsd->lock);
}

static int lsd_url_scheme(const char *url, char *scheme_out, size_t cap) {
    const char *colon = url ? strchr(url, ':') : NULL;
    if (!colon || colon == url) return 0;
    ascii_lower_copy(scheme_out, cap, url, (size_t)(colon - url));
    return 1;
}

static int lsd_scheme_supported(struct KernelTask *task, const char *scheme) {
    if (!scheme || !scheme[0]) return 0;
    if (!strcmp(scheme, "http") || !strcmp(scheme, "https")) return 1;
    Instance *inst = (task && task->process) ? task->process->instance : NULL;
    if (!inst || !inst->darwin_lsd || !inst->processes) return 0;
    KernelDarwinLaunchServices *lsd = inst->darwin_lsd;
    int found = 0;
    kernel_ptable_lock_word(inst->processes, &lsd->lock);
    for (uint32_t i = 0; i < lsd->scheme_count && i < KERNEL_DARWIN_URL_SCHEMES_MAX; ++i) {
        if (!strcmp(lsd->schemes[i].scheme, scheme)) {
            found = 1;
            break;
        }
    }
    kernel_ptable_unlock_word(&lsd->lock);
    return found;
}

static void lsd_record_open_url(struct KernelTask *task, const char *url) {
    Instance *inst = (task && task->process) ? task->process->instance : NULL;
    if (!inst || !inst->darwin_lsd || !inst->processes || !url || !url[0]) return;
    size_t ulen = strlen(url);
    if (ulen >= KERNEL_DARWIN_OPEN_URL_MAX) return;
    KernelDarwinLaunchServices *lsd = inst->darwin_lsd;
    kernel_ptable_lock_word(inst->processes, &lsd->lock);
    memcpy(lsd->url, url, ulen + 1);
    lsd->length = (uint32_t)ulen;
    atomic_store(&lsd->serial, atomic_load(&lsd->serial) + 1);
    kernel_ptable_unlock_word(&lsd->lock);
}

static size_t build_nsxpc_nil_reply(const char *sig, void *out_buf, size_t out_cap) {
    unsigned char bp[256];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, sig);
    size_t inner = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_end_array(&bw, inner);
    bp17_end_array(&bw, outer);
    if (bw.overflow) return 0;

    DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_data(&xw, "root", bw.buf, bw.pos);
    darwin_xpc_end_container(&xw, root, 1u);
    return xw.overflow ? 0 : xw.pos;
}

static void bp17_write_nserror(Bp17Writer *bw, int32_t err_code) {
    if (!err_code) {
        bp17_write_u8(bw, 0xe0u);
        return;
    }
    bp17_write_u8(bw, 0xd0u);
    size_t dict_end = bw->pos;
    bp17_write_u64(bw, 0);
    bp17_write_cstr(bw, "$class");
    bp17_write_cstr(bw, "NSError");
    bp17_write_cstr(bw, "NSCode");
    int64_t c64 = err_code;
    bp17_write_u8(bw, 0x18u);
    bp17_write_bytes(bw, &c64, 8);
    bp17_write_cstr(bw, "NSDomain");
    bp17_write_cstr(bw, "NSOSStatusErrorDomain");
    bp17_write_cstr(bw, "NSUserInfo");
    bp17_write_u8(bw, 0xe0u);
    uint64_t de = (uint64_t)(bw->pos - 1);
    if (!bw->overflow && dict_end + 8 <= bw->cap)
        memcpy(bw->buf + dict_end, &de, 8);
}

static size_t build_nsxpc_bool_reply(int ok, int32_t err_code, const char *replysig,
                                     void *out_buf, size_t out_cap) {
    unsigned char bp[256];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, replysig && replysig[0] ? replysig : "v@?B@\"NSError\"");
    size_t inner = bp17_begin_array(&bw);
    bp17_write_u8(&bw, ok ? 0xb0u : 0xc0u);
    bp17_write_nserror(&bw, err_code);
    bp17_end_array(&bw, inner);
    bp17_end_array(&bw, outer);
    if (bw.overflow) return 0;

    DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_data(&xw, "root", bw.buf, bw.pos);
    darwin_xpc_end_container(&xw, root, 1u);
    return xw.overflow ? 0 : xw.pos;
}

static size_t build_nsxpc_mapdb_err_reply(int32_t err_code, void *out_buf, size_t out_cap) {
    unsigned char bp[256];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, "v@?@@\"FSNode\"@\"NSXPCListenerEndpoint\"B@\"NSError\"");
    size_t inner = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u); // store = nil
    bp17_write_u8(&bw, 0xe0u); // FSNode = nil
    bp17_write_u8(&bw, 0xe0u); // NSXPCListenerEndpoint = nil
    bp17_write_u8(&bw, 0xc0u); // cached/seeded = NO
    bp17_write_nserror(&bw, err_code);
    bp17_end_array(&bw, inner);
    bp17_end_array(&bw, outer);
    if (bw.overflow) return 0;

    DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_data(&xw, "root", bw.buf, bw.pos);
    darwin_xpc_end_container(&xw, root, 1u);
    return xw.overflow ? 0 : xw.pos;
}

static size_t handle_qres_xpc(struct KernelTask *task, const unsigned char *data, size_t end,
                              uint32_t count, size_t pos, void *out_buf, size_t out_cap,
                              void (*trace_cb)(const char *data, size_t size)) {
    static const unsigned char qres_outputs_bp00[373] = {
        0x62,0x70,0x6c,0x69,0x73,0x74,0x30,0x30,0xd4,0x01,0x02,0x03,0x04,0x05,0x06,0x1f,
        0x22,0x59,0x24,0x61,0x72,0x63,0x68,0x69,0x76,0x65,0x72,0x58,0x24,0x6f,0x62,0x6a,
        0x65,0x63,0x74,0x73,0x54,0x24,0x74,0x6f,0x70,0x58,0x24,0x76,0x65,0x72,0x73,0x69,
        0x6f,0x6e,0x5f,0x10,0x0f,0x4e,0x53,0x4b,0x65,0x79,0x65,0x64,0x41,0x72,0x63,0x68,
        0x69,0x76,0x65,0x72,0xa5,0x07,0x08,0x11,0x15,0x1c,0x55,0x24,0x6e,0x75,0x6c,0x6c,
        0xd4,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,0x56,0x24,0x63,0x6c,0x61,0x73,0x73,
        0x59,0x6f,0x75,0x74,0x41,0x70,0x70,0x55,0x52,0x4c,0x5f,0x10,0x11,0x6f,0x75,0x74,
        0x41,0x70,0x70,0x57,0x61,0x73,0x4c,0x61,0x75,0x6e,0x63,0x68,0x65,0x64,0x57,0x6f,
        0x75,0x74,0x50,0x53,0x4e,0x73,0x80,0x04,0x80,0x00,0x08,0x80,0x02,0xd2,0x09,0x12,
        0x13,0x14,0x5a,0x4e,0x53,0x2e,0x6f,0x62,0x6a,0x65,0x63,0x74,0x73,0x80,0x03,0xa0,
        0xd2,0x16,0x17,0x18,0x19,0x58,0x24,0x63,0x6c,0x61,0x73,0x73,0x65,0x73,0x5a,0x24,
        0x63,0x6c,0x61,0x73,0x73,0x6e,0x61,0x6d,0x65,0xa3,0x19,0x1a,0x1b,0x5e,0x4e,0x53,
        0x4d,0x75,0x74,0x61,0x62,0x6c,0x65,0x41,0x72,0x72,0x61,0x79,0x57,0x4e,0x53,0x41,
        0x72,0x72,0x61,0x79,0x58,0x4e,0x53,0x4f,0x62,0x6a,0x65,0x63,0x74,0xd2,0x16,0x17,
        0x1d,0x1e,0xa2,0x1e,0x1b,0x5f,0x10,0x18,0x5f,0x4c,0x53,0x52,0x65,0x6d,0x6f,0x74,
        0x65,0x4f,0x70,0x65,0x6e,0x43,0x61,0x6c,0x6c,0x4f,0x75,0x74,0x70,0x75,0x74,0x73,
        0xd1,0x20,0x21,0x54,0x72,0x6f,0x6f,0x74,0x80,0x01,0x12,0x00,0x01,0x86,0xa0,0x00,
        0x08,0x00,0x11,0x00,0x1b,0x00,0x24,0x00,0x29,0x00,0x32,0x00,0x44,0x00,0x4a,0x00,
        0x50,0x00,0x59,0x00,0x60,0x00,0x6a,0x00,0x7e,0x00,0x86,0x00,0x88,0x00,0x8a,0x00,
        0x8b,0x00,0x8d,0x00,0x92,0x00,0x9d,0x00,0x9f,0x00,0xa0,0x00,0xa5,0x00,0xae,0x00,
        0xb9,0x00,0xbd,0x00,0xcc,0x00,0xd4,0x00,0xdd,0x00,0xe2,0x00,0xe5,0x01,0x00,0x01,
        0x03,0x01,0x08,0x01,0x0a,0x00,0x00,0x00,0x00,0x00,0x00,0x02,0x01,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x23,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x01,0x0f,
    };
    static const unsigned char qres_err_bp00[380] = {
        0x62,0x70,0x6c,0x69,0x73,0x74,0x30,0x30,0xd4,0x01,0x02,0x03,0x04,0x05,0x06,0x21,
        0x24,0x59,0x24,0x61,0x72,0x63,0x68,0x69,0x76,0x65,0x72,0x58,0x24,0x6f,0x62,0x6a,
        0x65,0x63,0x74,0x73,0x54,0x24,0x74,0x6f,0x70,0x58,0x24,0x76,0x65,0x72,0x73,0x69,
        0x6f,0x6e,0x5f,0x10,0x0f,0x4e,0x53,0x4b,0x65,0x79,0x65,0x64,0x41,0x72,0x63,0x68,
        0x69,0x76,0x65,0x72,0xa6,0x07,0x08,0x11,0x12,0x18,0x1e,0x55,0x24,0x6e,0x75,0x6c,
        0x6c,0xd4,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,0x10,0x56,0x24,0x63,0x6c,0x61,0x73,
        0x73,0x56,0x4e,0x53,0x43,0x6f,0x64,0x65,0x58,0x4e,0x53,0x44,0x6f,0x6d,0x61,0x69,
        0x6e,0x5a,0x4e,0x53,0x55,0x73,0x65,0x72,0x49,0x6e,0x66,0x6f,0x80,0x05,0x13,0xff,
        0xff,0xff,0xff,0xff,0xff,0xd5,0xc2,0x80,0x02,0x80,0x03,0x5f,0x10,0x15,0x4e,0x53,
        0x4f,0x53,0x53,0x74,0x61,0x74,0x75,0x73,0x45,0x72,0x72,0x6f,0x72,0x44,0x6f,0x6d,
        0x61,0x69,0x6e,0xd3,0x09,0x13,0x14,0x15,0x16,0x17,0x57,0x4e,0x53,0x2e,0x6b,0x65,
        0x79,0x73,0x5a,0x4e,0x53,0x2e,0x6f,0x62,0x6a,0x65,0x63,0x74,0x73,0x80,0x04,0xa0,
        0xa0,0xd2,0x19,0x1a,0x1b,0x1c,0x58,0x24,0x63,0x6c,0x61,0x73,0x73,0x65,0x73,0x5a,
        0x24,0x63,0x6c,0x61,0x73,0x73,0x6e,0x61,0x6d,0x65,0xa2,0x1c,0x1d,0x5c,0x4e,0x53,
        0x44,0x69,0x63,0x74,0x69,0x6f,0x6e,0x61,0x72,0x79,0x58,0x4e,0x53,0x4f,0x62,0x6a,
        0x65,0x63,0x74,0xd2,0x19,0x1a,0x1f,0x20,0xa2,0x20,0x1d,0x57,0x4e,0x53,0x45,0x72,
        0x72,0x6f,0x72,0xd1,0x22,0x23,0x54,0x72,0x6f,0x6f,0x74,0x80,0x01,0x12,0x00,0x01,
        0x86,0xa0,0x00,0x08,0x00,0x11,0x00,0x1b,0x00,0x24,0x00,0x29,0x00,0x32,0x00,0x44,
        0x00,0x4b,0x00,0x51,0x00,0x5a,0x00,0x61,0x00,0x68,0x00,0x71,0x00,0x7c,0x00,0x7e,
        0x00,0x87,0x00,0x89,0x00,0x8b,0x00,0xa3,0x00,0xaa,0x00,0xb2,0x00,0xbd,0x00,0xbf,
        0x00,0xc0,0x00,0xc1,0x00,0xc6,0x00,0xcf,0x00,0xda,0x00,0xdd,0x00,0xea,0x00,0xf3,
        0x00,0xf8,0x00,0xfb,0x01,0x03,0x01,0x06,0x01,0x0b,0x01,0x0d,0x00,0x00,0x00,0x00,
        0x00,0x00,0x02,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x25,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x01,0x12,
    };

    uint64_t cmd = 0;
    const unsigned char *call_bp = NULL;
    size_t call_len = 0;
    for (uint32_t i = 0; i < count && pos < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) return 0;
        if (!strcmp(key, "cmd")) {
            if (!darwin_xpc_read_u64(data, end, &pos, &cmd)) return 0;
        } else if (!strcmp(key, "call")) {
            if (pos + 8 > end || darwin_xpc_rd_u32(data + pos) != DARWIN_XPC_DATA) return 0;
            uint32_t dlen = darwin_xpc_rd_u32(data + pos + 4);
            size_t start = pos + 8;
            size_t padded = darwin_xpc_align4(dlen);
            if (padded > end - start) return 0;
            call_bp = data + start;
            call_len = dlen;
            pos = start + padded;
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0)) return 0;
        }
    }

    if (cmd == 98) {
        DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
        darwin_xpc_write_header(&xw);
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 1u);
        darwin_xpc_write_kv_i64(&xw, "com.apple.coreservices.uiagent.status", 0);
        darwin_xpc_end_container(&xw, root, 1u);
        return xw.overflow ? 0 : xw.pos;
    }
    if (cmd == 3) {
        char url[KERNEL_DARWIN_OPEN_URL_MAX];
        char scheme[32];
        int ok = bp00_extract_open_url(call_bp, call_len, url, sizeof(url)) &&
                 lsd_url_scheme(url, scheme, sizeof(scheme)) &&
                 lsd_scheme_supported(task, scheme);
        if (trace_cb) {
            char line[512];
            int n = snprintf(line, sizeof(line), "vmia lsd qres cmd=3 ok=%d url=\"%.380s\"\n",
                             ok, ok ? url : "-");
            if (n > 0) trace_cb(line, (size_t)n);
        }
        if (ok && (!strcmp(scheme, "http") || !strcmp(scheme, "https")))
            lsd_record_open_url(task, url);
        DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
        darwin_xpc_write_header(&xw);
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_bool(&xw, "success", ok ? 1 : 0);
        if (ok) {
            darwin_xpc_write_kv_data(&xw, "outputs", qres_outputs_bp00, sizeof(qres_outputs_bp00));
        } else {
            darwin_xpc_write_kv_data(&xw, "error", qres_err_bp00, sizeof(qres_err_bp00));
        }
        darwin_xpc_end_container(&xw, root, 2u);
        return xw.overflow ? 0 : xw.pos;
    }

    DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_bool(&xw, "success", 0);
    darwin_xpc_end_container(&xw, root, 1u);
    return xw.overflow ? 0 : xw.pos;
}

size_t darwin_lsd_handle_xpc(struct KernelTask *task, uint8_t variant,
                             const void *xpc_in, size_t xpc_len,
                             void *out_buf, size_t out_cap,
                             void (*trace_cb)(const char *data, size_t size)) {
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!out_buf || out_cap < 512) return 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &count, &pos, &end))
        return 0;

    const unsigned char *data = xpc_in;
    if (variant == DARWIN_LSD_QRES)
        return handle_qres_xpc(task, data, end, count, pos, out_buf, out_cap, trace_cb);

    char replysig[128] = {0};
    const unsigned char *root_bp = NULL;
    size_t root_bp_len = 0;

    for (uint32_t i = 0; i < count && pos < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) return 0;
        if (!strcmp(key, "replysig")) {
            if (!darwin_xpc_read_string(data, end, &pos, replysig, sizeof(replysig))) return 0;
        } else if (!strcmp(key, "root")) {
            if (pos + 8 > end || darwin_xpc_rd_u32(data + pos) != DARWIN_XPC_DATA) return 0;
            uint32_t dlen = darwin_xpc_rd_u32(data + pos + 4);
            size_t start = pos + 8;
            size_t padded = darwin_xpc_align4(dlen);
            if (padded > end - start) return 0;
            root_bp = data + start;
            root_bp_len = dlen;
            pos = start + padded;
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0)) return 0;
        }
    }

    char strs[16][512];
    size_t nstrs = bp17_extract_strings(root_bp, root_bp_len, strs, 16);
    if (trace_cb) {
        char line[1024];
        int n = snprintf(line, sizeof(line),
                         "vmia lsd variant=%u bp_len=%zu replysig=%s strs=%zu",
                         variant, root_bp_len, replysig[0] ? replysig : "-", nstrs);
        for (size_t i = 0; i < nstrs && i < 10 && n > 0 && (size_t)n < sizeof(line) - 4; ++i)
            n += snprintf(line + n, sizeof(line) - (size_t)n, " [%zu]=\"%s\"", i, strs[i]);
        if (n > 0 && (size_t)n < sizeof(line) - 2) {
            line[n++] = '\n';
            trace_cb(line, (size_t)n);
        } else if (n > 0) {
            line[sizeof(line) - 1] = '\n';
            trace_cb(line, sizeof(line));
        }
    }

    if (nstrs >= 4 && !strcmp(strs[0], "setHandler:version:forURLScheme:completionHandler:")) {
        lsd_register_scheme(task, strs[3], strs[2]);
        return build_nsxpc_bool_reply(1, 0, "v@?B@\"NSError\"", out_buf, out_cap);
    }
    if (nstrs >= 3 && !strcmp(strs[0], "removeHandlerForURLScheme:completionHandler:")) {
        lsd_remove_scheme(task, strs[2]);
        return build_nsxpc_bool_reply(1, 0, "v@?B@\"NSError\"", out_buf, out_cap);
    }
    if (nstrs >= 1 && !strcmp(strs[0], "getiCloudHostNamesWithCompletionHandler:"))
        return build_nsxpc_nil_reply("v@?@\"NSSet\"", out_buf, out_cap);
    if (nstrs >= 1 && !strcmp(strs[0], "getServerStoreNonBlockingWithCompletionHandler:"))
        return build_nsxpc_mapdb_err_reply(-10814, out_buf, out_cap);

    return build_nsxpc_bool_reply(0, -10814, replysig[0] ? replysig : "v@?B@\"NSError\"", out_buf, out_cap);
}
