#include "personality/darwin/lsd.h"

#include "core/fd/sys_file.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "personality/darwin/xpc.h"
#include "personality/darwin/shared.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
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

static size_t bp17_begin_container(Bp17Writer *w, uint8_t marker) {
    bp17_write_u8(w, marker);
    size_t off = w->pos;
    bp17_write_u64(w, 0);
    return off;
}

static size_t bp17_begin_array(Bp17Writer *w) {
    return bp17_begin_container(w, 0xa0u);
}

static size_t bp17_begin_dict(Bp17Writer *w) {
    return bp17_begin_container(w, 0xd0u);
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
    if (!inst || !kernel_darwin_shared(inst) || !inst->processes || !scheme || !scheme[0]) return;
    char low[32];
    ascii_lower_copy(low, sizeof(low), scheme, strlen(scheme));
    KernelDarwinLaunchServices *lsd = &kernel_darwin_shared(inst)->lsd;
    kernel_ptable_lock_word(inst->processes, &lsd->lock);
    for (uint32_t i = 0; i < lsd->scheme_count && i < KERNEL_DARWIN_URL_SCHEMES_MAX; ++i) {
        if (!strcmp(lsd->schemes[i].scheme, low)) {
            snprintf(lsd->schemes[i].bundle_id, sizeof(lsd->schemes[i].bundle_id), "%.*s",
                     (int)(sizeof(lsd->schemes[i].bundle_id) - 1), bundle_id ? bundle_id : "");
            kernel_ptable_unlock_word(&lsd->lock);
            return;
        }
    }
    if (lsd->scheme_count < KERNEL_DARWIN_URL_SCHEMES_MAX) {
        uint32_t idx = lsd->scheme_count++;
        snprintf(lsd->schemes[idx].scheme, sizeof(lsd->schemes[idx].scheme), "%.*s",
                 (int)(sizeof(lsd->schemes[idx].scheme) - 1), low);
        snprintf(lsd->schemes[idx].bundle_id, sizeof(lsd->schemes[idx].bundle_id), "%.*s",
                 (int)(sizeof(lsd->schemes[idx].bundle_id) - 1), bundle_id ? bundle_id : "");
    }
    kernel_ptable_unlock_word(&lsd->lock);
}

static void lsd_remove_scheme(struct KernelTask *task, const char *scheme) {
    Instance *inst = (task && task->process) ? task->process->instance : NULL;
    if (!inst || !kernel_darwin_shared(inst) || !inst->processes || !scheme || !scheme[0]) return;
    char low[32];
    ascii_lower_copy(low, sizeof(low), scheme, strlen(scheme));
    KernelDarwinLaunchServices *lsd = &kernel_darwin_shared(inst)->lsd;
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
    if (!inst || !kernel_darwin_shared(inst) || !inst->processes) return 0;
    KernelDarwinLaunchServices *lsd = &kernel_darwin_shared(inst)->lsd;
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
    if (!inst || !kernel_darwin_shared(inst) || !inst->processes || !url || !url[0]) return;
    size_t ulen = strlen(url);
    if (ulen >= KERNEL_DARWIN_OPEN_URL_MAX) return;
    KernelDarwinLaunchServices *lsd = &kernel_darwin_shared(inst)->lsd;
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

static int replysig_first_arg_is_object(const char *replysig) {
    if (!replysig) return 0;
    const char *p = strstr(replysig, "@?");
    if (!p) return 0;
    p += 2;
    while (*p >= '0' && *p <= '9') ++p;
    return *p == '@';
}

static size_t build_nsxpc_empty_dict_reply(const char *replysig, void *out_buf, size_t out_cap) {
    unsigned char bp[256];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, replysig && replysig[0] ? replysig : "v24@?0@\"NSDictionary\"8@\"NSError\"16");
    size_t inner = bp17_begin_array(&bw);
    size_t dict = bp17_begin_dict(&bw);
    bp17_end_array(&bw, dict);
    bp17_write_u8(&bw, 0xe0u); // NSError = nil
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

static size_t build_nsxpc_bool_reply(int ok, int32_t err_code, const char *replysig,
                                     void *out_buf, size_t out_cap) {
    unsigned char bp[256];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, replysig && replysig[0] ? replysig : "v@?B@\"NSError\"");
    size_t inner = bp17_begin_array(&bw);
    if (!ok && replysig_first_arg_is_object(replysig))
        bp17_write_u8(&bw, 0xe0u);
    else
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

static size_t build_nsxpc_u32_reply(uint32_t val, int32_t err_code, const char *replysig,
                                    void *out_buf, size_t out_cap) {
    unsigned char bp[256];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, replysig && replysig[0] ? replysig : "v20@?0I8@\"NSError\"12");
    size_t inner = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0x14u);
    bp17_write_bytes(&bw, &val, 4);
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

static size_t build_nsxpc_register_item_reply(uint32_t bundle_unit, const char *replysig,
                                              void *out_buf, size_t out_cap) {
    unsigned char bp[256];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, replysig && replysig[0] ? replysig : "v36@?0B8I12@\"NSArray\"16B24@\"NSError\"28");
    size_t inner = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xb0u); // arg0: BOOL registered = YES
    bp17_write_u8(&bw, 0x14u); // arg1: uint32_t bundleUnit
    bp17_write_bytes(&bw, &bundle_unit, 4);
    bp17_write_u8(&bw, 0xe0u); // arg2: NSArray * = nil
    bp17_write_u8(&bw, 0xc0u); // arg3: BOOL = NO
    bp17_write_u8(&bw, 0xe0u); // arg4: NSError * = nil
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

typedef struct {
    unsigned char *buf;
    size_t cap;
    size_t pos;
    int overflow;
} CsBuf;

typedef struct {
    uint32_t key;
    uint32_t val;
} CsPair;

static void cs_write_bytes(CsBuf *c, const void *src, size_t n) {
    if (c->overflow || n > c->cap - c->pos) {
        c->overflow = 1;
        return;
    }
    if (n) memcpy(c->buf + c->pos, src, n);
    c->pos += n;
}

static void cs_write_zero(CsBuf *c, size_t n) {
    if (c->overflow || n > c->cap - c->pos) {
        c->overflow = 1;
        return;
    }
    if (n) memset(c->buf + c->pos, 0, n);
    c->pos += n;
}

static void cs_write_u32(CsBuf *c, uint32_t v) { cs_write_bytes(c, &v, 4); }

static void cs_pad4(CsBuf *c) {
    size_t rem = c->pos & 3u;
    if (rem) cs_write_zero(c, 4u - rem);
}

static uint32_t cs_alloc_chunk_hdr(CsBuf *c, uint32_t tag, const void *payload, uint32_t reported_len,
                                   size_t copy_len) {
    uint32_t off = (uint32_t)c->pos;
    cs_write_u32(c, tag);
    cs_write_u32(c, reported_len);
    cs_write_bytes(c, payload, copy_len);
    cs_pad4(c);
    return off;
}

static uint32_t cs_alloc_str(CsBuf *c, uint32_t sid, const char *s) {
    size_t slen = strlen(s);
    return cs_alloc_chunk_hdr(c, sid >> 2, s, (uint32_t)slen, slen + 1u);
}

static uint32_t cs_write_hm(CsBuf *c, const CsPair *pairs, size_t count, uint32_t nbuckets) {
    if (nbuckets == 0) nbuckets = 4;
    uint32_t hm_off = (uint32_t)c->pos;
    cs_write_u32(c, nbuckets);
    size_t bucket_dir_off = c->pos;
    cs_write_zero(c, (size_t)nbuckets * 8u);
    if (c->overflow) return 0;

    for (uint32_t b = 0; b < nbuckets; ++b) {
        uint32_t b_cnt = 0;
        uint32_t node_off = (uint32_t)c->pos;
        for (size_t i = 0; i < count; ++i) {
            if (((pairs[i].key >> 2) % nbuckets) == b) {
                cs_write_u32(c, pairs[i].key);
                cs_write_u32(c, pairs[i].val);
                b_cnt++;
            }
        }
        uint32_t hdr[2] = {b_cnt, b_cnt ? node_off : 0u};
        if (!c->overflow) memcpy(c->buf + bucket_dir_off + (size_t)b * 8u, hdr, 8);
    }
    return hm_off;
}

static uint32_t cs_str_hash(const char *s, size_t len) {
    if (!len) return 0u;
    uint64_t h = (uint64_t)len;
    if (len < 0x81u) {
        for (size_t i = 0; i < len; ++i)
            h = h * 17u + (uint8_t)s[i];
    } else {
        for (size_t i = 0; i < 64u; ++i)
            h = h * 17u + (uint8_t)s[i];
        for (size_t i = 0; i < 64u; ++i)
            h = h * 17u + (uint8_t)s[len - 64u + i];
    }
    uint32_t h32 = (uint32_t)h;
    h32 = (h32 << (len & 7u)) + h32;
    return h32 & 0xffffu;
}

static uint32_t cs_write_str_cache_hm(CsBuf *c, const char *const *strs, const uint32_t *sids,
                                      size_t count, uint32_t nbuckets) {
    if (nbuckets == 0) nbuckets = 16;
    uint32_t hm_off = (uint32_t)c->pos;
    cs_write_u32(c, nbuckets);
    size_t bucket_dir_off = c->pos;
    cs_write_zero(c, (size_t)nbuckets * 8u);
    if (c->overflow) return 0;

    for (uint32_t b = 0; b < nbuckets; ++b) {
        uint32_t b_cnt = 0;
        uint32_t node_off = (uint32_t)c->pos;
        for (size_t i = 0; i < count; ++i) {
            uint32_t h = cs_str_hash(strs[i], strlen(strs[i]));
            if ((h % nbuckets) == b) {
                cs_write_u32(c, sids[i]);
                cs_write_u32(c, 0x101u); // refcount = 1, live entry
                b_cnt++;
            }
        }
        uint32_t hdr[2] = {b_cnt, b_cnt ? node_off : 0u};
        if (!c->overflow) memcpy(c->buf + bucket_dir_off + (size_t)b * 8u, hdr, 8);
    }
    return hm_off;
}

static uint32_t cs_write_csmap_chunk(CsBuf *c, uint32_t unit_tag, const CsPair *pairs,
                                     size_t count, uint32_t nbuckets) {
    uint32_t keys[64];
    uint32_t vals[64];
    if (nbuckets == 0 || nbuckets > 64u) {
        c->overflow = 1;
        return 0;
    }
    for (uint32_t i = 0; i < nbuckets; ++i) {
        keys[i] = 0xddddddd2u;
        vals[i] = 0u;
    }
    for (size_t i = 0; i < count; ++i) {
        uint32_t slot = pairs[i].key % nbuckets;
        for (uint32_t step = 0; step < nbuckets; ++step) {
            uint32_t idx = (slot + step) % nbuckets;
            if (keys[idx] == 0xddddddd2u) {
                keys[idx] = pairs[i].key;
                vals[idx] = pairs[i].val;
                break;
            }
        }
    }
    uint32_t off = (uint32_t)c->pos;
    cs_write_u32(c, unit_tag);
    cs_write_u32(c, nbuckets * 8u);
    cs_write_bytes(c, keys, (size_t)nbuckets * 4u);
    cs_write_bytes(c, vals, (size_t)nbuckets * 4u);
    return off;
}

static void cs_bk_add_rec(CsBuf *c, uint32_t dtype, const void *data, uint32_t len,
                          uint32_t *out_rel_off) {
    *out_rel_off = (uint32_t)(c->pos - 0x30u);
    cs_write_u32(c, len);
    cs_write_u32(c, dtype);
    cs_write_bytes(c, data, len);
    cs_pad4(c);
}

static size_t cs_build_bookmark(unsigned char *dst, size_t cap,
                                const char *const *comps, size_t ncomps) {
    CsBuf c = {.buf = dst, .cap = cap};
    cs_write_zero(&c, 0x40u);
    if (!c.overflow) {
        uint32_t init_rec[3] = {4u, 0x303u, 0x200u};
        memcpy(c.buf + 0x34u, init_rec, sizeof(init_rec));
    }

    uint32_t comp_offs[16];
    if (ncomps > 16u) return 0;
    for (size_t i = 0; i < ncomps; ++i)
        cs_bk_add_rec(&c, 0x0101u, comps[i], (uint32_t)strlen(comps[i]), &comp_offs[i]);
    uint32_t arr_off = 0, flags_off = 0, vpath_off = 0, vurl_off = 0;
    uint32_t vflags_off = 0, bool_off = 0, d010_off = 0;
    cs_bk_add_rec(&c, 0x0601u, comp_offs, (uint32_t)(ncomps * sizeof(uint32_t)), &arr_off);
    uint64_t fdata[3] = {2u, 0xfu, 0u};
    cs_bk_add_rec(&c, 0x0201u, fdata, sizeof(fdata), &flags_off);
    cs_bk_add_rec(&c, 0x0101u, "/", 1u, &vpath_off);
    cs_bk_add_rec(&c, 0x0901u, "file:///", 8u, &vurl_off);
    uint64_t vfdata[3] = {0x0000000100000081ull, 0x00000001000013efull, 0u};
    cs_bk_add_rec(&c, 0x0201u, vfdata, sizeof(vfdata), &vflags_off);
    cs_bk_add_rec(&c, 0x0501u, "", 0u, &bool_off);
    uint32_t d010_val = 0x200u;
    cs_bk_add_rec(&c, 0x0303u, &d010_val, sizeof(d010_val), &d010_off);

    struct {
        uint32_t key;
        uint32_t off;
        uint32_t unk;
    } items[7] = {
        {0x1004u, arr_off, 0u},
        {0x1010u, flags_off, 0u},
        {0x2002u, vpath_off, 0u},
        {0x2005u, vurl_off, 0u},
        {0x2020u, vflags_off, 0u},
        {0x2030u, bool_off, 0u},
        {0xd010u, d010_off, 0u},
    };
    uint32_t toc_off = (uint32_t)(c.pos - 0x30u);
    uint32_t toc_hdr[5] = {20u + 7u * 12u - 8u, 0xfffffffeu, 1u, 0u, 7u};
    cs_write_bytes(&c, toc_hdr, sizeof(toc_hdr));
    for (size_t i = 0; i < 7; ++i) {
        cs_write_u32(&c, items[i].key);
        cs_write_u32(&c, items[i].off);
        cs_write_u32(&c, items[i].unk);
    }
    if (c.overflow) return 0;

    uint32_t hdr[4] = {0x6b6f6f62u, (uint32_t)c.pos, 0x10040000u, 0x30u};
    memcpy(c.buf, hdr, sizeof(hdr));
    memcpy(c.buf + 0x30u, &toc_off, 4);
    return c.pos;
}

static uint32_t cs_write_table_prefix(CsBuf *c, uint32_t tid, uint32_t payload_len, const char *name) {
    uint32_t toff = (uint32_t)c->pos;
    char name64[64];
    memset(name64, 0, sizeof(name64));
    size_t nlen = strlen(name);
    if (nlen > sizeof(name64)) nlen = sizeof(name64);
    memcpy(name64, name, nlen);
    cs_write_u32(c, 0x40000000u | (tid >> 2));
    cs_write_u32(c, payload_len);
    cs_write_bytes(c, name64, sizeof(name64));
    return toff;
}

static void cs_parse_version_triple(const char *s, uint32_t out[3]) {
    out[0] = 26u;
    out[1] = 0u;
    out[2] = 1u;
    if (!s || !*s) return;
    uint32_t parts[3] = {0u, 0u, 0u};
    size_t idx = 0;
    const char *p = s;
    while (*p && idx < 3) {
        if (*p >= '0' && *p <= '9') {
            uint32_t v = 0;
            while (*p >= '0' && *p <= '9') {
                v = v * 10u + (uint32_t)(*p - '0');
                ++p;
            }
            parts[idx++] = v;
        }
        if (*p == '.') ++p;
        else if (*p) break;
    }
    if (idx > 0) {
        out[0] = parts[0];
        out[1] = parts[1];
        out[2] = parts[2];
    }
}

typedef struct {
    char bundle_path[256];
    char exec_rel[128];
    char bundle_id[128];
    char lower_bid[128];
    char app_name[96];
    char lower_name[96];
    char app_base[104];
    char lower_app[104];
} LsdDynamicApp;

static void lsd_tolower_copy(char *dst, size_t cap, const char *src) {
    size_t i = 0;
    for (; src && src[i] && i + 1 < cap; ++i) {
        unsigned char ch = (unsigned char)src[i];
        dst[i] = (char)((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch);
    }
    dst[i] = '\0';
}

static size_t lsd_collect_running_apps(struct KernelTask *task, LsdDynamicApp *out, size_t max_apps) {
    if (!task || !task->process || !out || !max_apps) return 0;
    KernelProcessTable *ptable = kernel_cred_table(task->process);
    if (!ptable) return 0;
    size_t n = 0;
    for (int32_t p = 1; p <= 64 && n < max_apps; ++p) {
        char exe[512] = {0};
        if (kernel_ptable_darwin_pidpath(ptable, task->process->pid, p, exe, sizeof(exe)) != 0 || !exe[0])
            continue;
        const char *app_end = strstr(exe, ".app/");
        if (!app_end) continue;
        size_t bplen = (size_t)(app_end - exe) + 4u;
        if (bplen >= sizeof(out[0].bundle_path)) continue;
        char bpath[256];
        memcpy(bpath, exe, bplen);
        bpath[bplen] = '\0';
        if (strstr(bpath, "/Safari.app")) continue;
        int dup = 0;
        for (size_t j = 0; j < n; ++j) {
            if (!strcmp(out[j].bundle_path, bpath)) { dup = 1; break; }
        }
        if (dup) continue;

        LsdDynamicApp *a = &out[n];
        memset(a, 0, sizeof(*a));
        snprintf(a->bundle_path, sizeof(a->bundle_path), "%s", bpath);
        snprintf(a->exec_rel, sizeof(a->exec_rel), "%s", app_end + 5u);
        const char *base = strrchr(bpath, '/');
        base = base ? base + 1 : bpath;
        snprintf(a->app_base, sizeof(a->app_base), "%.*s", (int)(sizeof(a->app_base) - 1), base);
        lsd_tolower_copy(a->lower_app, sizeof(a->lower_app), base);
        size_t nlen = strlen(base);
        if (nlen > 4u) nlen -= 4u;
        if (nlen >= sizeof(a->app_name)) nlen = sizeof(a->app_name) - 1u;
        memcpy(a->app_name, base, nlen);
        a->app_name[nlen] = '\0';
        lsd_tolower_copy(a->lower_name, sizeof(a->lower_name), a->app_name);

        KernelDarwinEntitlements ent = {0};
        if (kernel_ptable_darwin_signature(ptable, task->process->pid, p, 0, NULL, &ent,
                                           KERNEL_DARWIN_SIGNING_METADATA) == 0 &&
            ent.identity[0]) {
            snprintf(a->bundle_id, sizeof(a->bundle_id), "%s", ent.identity);
        } else {
            char lname[96];
            lsd_tolower_copy(lname, sizeof(lname), a->app_name);
            snprintf(a->bundle_id, sizeof(a->bundle_id), "com.apple.%s", lname);
        }
        lsd_tolower_copy(a->lower_bid, sizeof(a->lower_bid), a->bundle_id);
        ++n;
    }
    return n;
}

static size_t cs_build_minimal_store(struct KernelTask *task, unsigned char *out, size_t cap,
                                     const DarwinLsdDbInfo *db_info) {
    static const char *const kTableNames[32] = {
        "DB Header",
        "Bundle",
        "Claim",
        "Service",
        "Type",
        "HandlerPref",
        "Container",
        "Alias",
        "Plugin",
        "ExtensionPoint",
        "BindingList",
        "PropertyList",
        "LocalizedString",
        "CanonicalString",
        "BindableKeyMap",
        "UTIBinding",
        "ExtensionBinding",
        "OSTypeBinding",
        "MIMEBinding",
        "NSPasteboardBinding",
        "DeviceModelCodeBinding",
        "BluetoothVendorProductIDBinding",
        "URLSchemeBinding",
        "BundleIDBinding",
        "BundleNameBinding",
        "ActivityTypeBinding",
        "PluginBundleIDBinding",
        "PluginProtocolBinding",
        "PluginUUIDBinding",
        "ExtensionPointIDBinding",
        "<string>",
        "<array>",
    };

    LsdDynamicApp dyn_apps[8];
    size_t ndyn = lsd_collect_running_apps(task, dyn_apps, 8u);

    CsBuf c = {.buf = out, .cap = cap};
    cs_write_zero(&c, 0x64u);

    static const char *const kBaseStrings[14] = {
        "com.apple.Safari",
        "com.apple.safari",
        "Safari",
        "safari.app",
        "Contents/MacOS/Safari",
        "1.0",
        "com.apple.uniform-type-identifier",
        "public.filename-extension",
        "com.apple.ostype",
        "public.mime-type",
        "com.apple.nspboard-type",
        "com.apple.device-model-code",
        "public.bluetooth-vendor-product-id",
        "public.url-scheme",
    };
    const char *all_strs[14 + 8 * 7];
    uint32_t st_sids[14 + 8 * 7];
    CsPair st_pairs[14 + 8 * 7];
    size_t nstrs = 0;
    for (size_t i = 0; i < 14; ++i) {
        all_strs[nstrs] = kBaseStrings[i];
        st_sids[nstrs] = (uint32_t)((nstrs + 1u) * 4u);
        st_pairs[nstrs] = (CsPair){st_sids[nstrs], cs_alloc_str(&c, st_sids[nstrs], all_strs[nstrs])};
        ++nstrs;
    }
    uint32_t dyn_bid_sid[8], dyn_lbid_sid[8], dyn_name_sid[8], dyn_lname_sid[8], dyn_base_sid[8], dyn_lapp_sid[8], dyn_exec_sid[8];
    for (size_t i = 0; i < ndyn; ++i) {
        const char *ds[7] = {
            dyn_apps[i].bundle_id, dyn_apps[i].lower_bid, dyn_apps[i].app_name,
            dyn_apps[i].lower_name, dyn_apps[i].app_base, dyn_apps[i].lower_app, dyn_apps[i].exec_rel,
        };
        uint32_t *dsts[7] = {
            &dyn_bid_sid[i], &dyn_lbid_sid[i], &dyn_name_sid[i], &dyn_lname_sid[i],
            &dyn_base_sid[i], &dyn_lapp_sid[i], &dyn_exec_sid[i],
        };
        for (size_t k = 0; k < 7; ++k) {
            all_strs[nstrs] = ds[k];
            st_sids[nstrs] = (uint32_t)((nstrs + 1u) * 4u);
            *dsts[k] = st_sids[nstrs];
            st_pairs[nstrs] = (CsPair){st_sids[nstrs], cs_alloc_str(&c, st_sids[nstrs], ds[k])};
            ++nstrs;
        }
    }
    uint32_t st_hm = cs_write_hm(&c, st_pairs, nstrs, 128);
    uint32_t st_cache_hm = cs_write_str_cache_hm(&c, all_strs, st_sids, nstrs, 128);

    static const char *const kSafariComps[8] = {
        "System", "Volumes", "Preboot", "Cryptexes", "App", "System", "Applications", "Safari.app"
    };
    static const char *const kPrebootComps[3] = {"System", "Volumes", "Preboot"};
    static const char *const kSysAppsComps[2] = {"System", "Applications"};
    unsigned char bm[512];
    size_t bm_len = cs_build_bookmark(bm, sizeof(bm), kSafariComps, 8);
    if (!bm_len) return 0;
    uint32_t al_safari_off = cs_alloc_chunk_hdr(&c, 1u, bm, (uint32_t)bm_len, bm_len);

    size_t bm2_len = cs_build_bookmark(bm, sizeof(bm), kPrebootComps, 3);
    if (!bm2_len) return 0;
    uint32_t al_preboot_off = cs_alloc_chunk_hdr(&c, 2u, bm, (uint32_t)bm2_len, bm2_len);

    size_t bm3_len = cs_build_bookmark(bm, sizeof(bm), kSysAppsComps, 2);
    if (!bm3_len) return 0;
    uint32_t al_sysapps_off = cs_alloc_chunk_hdr(&c, 3u, bm, (uint32_t)bm3_len, bm3_len);

    CsPair alias_pairs[3 + 8];
    size_t naliases = 0;
    alias_pairs[naliases++] = (CsPair){4u, al_safari_off};
    alias_pairs[naliases++] = (CsPair){8u, al_preboot_off};
    alias_pairs[naliases++] = (CsPair){12u, al_sysapps_off};

    uint32_t cn_payload[6] = {0x00010011u, 0u, 0u, 0u, 8u, 0u};
    uint32_t cn_off = cs_alloc_chunk_hdr(&c, 1u, cn_payload, sizeof(cn_payload), sizeof(cn_payload));
    // Compute the root volume's Darwin f_fsid.val[0] (matching NSURLVolumeIdentifierKey /
    // darwin_mount_fsid0("/", NULL, 0)): FNV-1a of "/" masked to 24 bits + 256 = 0x006523c6.
    uint32_t sys_vol_id = 256u + ((((uint32_t)2166136261u ^ (uint8_t)'/') * 16777619u) & 0x00ffffffu);
    uint32_t cn_sys_payload[6] = {0x00010011u, 0u, sys_vol_id, 0u, 12u, 0u};
    uint32_t cn_sys_off = cs_alloc_chunk_hdr(&c, 2u, cn_sys_payload, sizeof(cn_sys_payload), sizeof(cn_sys_payload));

    uint32_t bd_words[572 / 4];
    memset(bd_words, 0, sizeof(bd_words));
    bd_words[0x000 / 4] = 4u;    // alias_uid
    bd_words[0x004 / 4] = 4u;    // container_uid
    bd_words[0x008 / 4] = 0x14u; // exec rel path
    bd_words[0x00c / 4] = 0x04u; // bundleID
    bd_words[0x014 / 4] = 1u;
    bd_words[0x018 / 4] = 0x2e911960u;
    bd_words[0x01c / 4] = 0x00005476u;
    bd_words[0x024 / 4] = 1u;
    bd_words[0x02c / 4] = 0x00000016u;
    bd_words[0x03c / 4] = 0x0000001au;
    bd_words[0x064 / 4] = 0x0cu; // name
    bd_words[0x06c / 4] = 0x0cu; // displayName
    bd_words[0x084 / 4] = 1u;
    bd_words[0x08c / 4] = 0x00310108u; // sliceMask + arch flags
    bd_words[0x090 / 4] = 2u;          // _LSBundleClassApplication
    bd_words[0x094 / 4] = 0x08000402u;
    bd_words[0x09c / 4] = 0x00010000u;
    bd_words[0x0a0 / 4] = 0x0030088eu;
    bd_words[0x0a4 / 4] = 0x05010005u;
    bd_words[0x0a8 / 4] = 0x05010101u;
    bd_words[0x0ac / 4] = 0x00010005u;
    bd_words[0x0b4 / 4] = 0x4150504cu; // 'APPL'
    bd_words[0x0b8 / 4] = 0x73667269u; // 'sfri'
    bd_words[0x0bc / 4] = 0x000d12f7u;
    bd_words[0x0c4 / 4] = 0x000d1616u;
    bd_words[0x0cc / 4] = 0x2e7d25b2u;
    bd_words[0x0d0 / 4] = 1u;
    bd_words[0x0d4 / 4] = 0x0000001au;
    bd_words[0x118 / 4] = 0x2e7d25b2u;
    bd_words[0x11c / 4] = 0x0000001au;
    bd_words[0x13c / 4] = 4u;
    bd_words[0x150 / 4] = 0x08u; // lower bundleID
    bd_words[0x164 / 4] = 0x10u; // lower bundleName
    bd_words[0x168 / 4] = 0x18u; // version
    bd_words[0x16c / 4] = 0x18u; // shortVersion
    bd_words[0x210 / 4] = 0x0bu; // platform
    bd_words[0x220 / 4] = 0x2e911960u;
    uint32_t bd_off = cs_alloc_chunk_hdr(&c, 1u, bd_words, sizeof(bd_words), sizeof(bd_words));

    CsPair bundle_pairs[1 + 8];
    size_t nbundles = 0;
    bundle_pairs[nbundles++] = (CsPair){4u, bd_off};

    uint32_t cl_words[44 / 4];
    memset(cl_words, 0, sizeof(cl_words));
    cl_words[0x00 / 4] = 1u;
    cl_words[0x04 / 4] = 0x00a208d4u;
    cl_words[0x08 / 4] = 0x45u;
    cl_words[0x0c / 4] = 0x00020002u;
    cl_words[0x10 / 4] = 4u; // bundle_uid
    uint32_t cl_off = cs_alloc_chunk_hdr(&c, 1u, cl_words, sizeof(cl_words), sizeof(cl_words));

    uint32_t ar_claims[2] = {1u, 4u | 2u};
    uint32_t ar_claims_off = cs_alloc_chunk_hdr(&c, 1u, ar_claims, sizeof(ar_claims), sizeof(ar_claims));
    uint32_t ar_bundles[2] = {1u, 4u};
    uint32_t ar_bundles_off = cs_alloc_chunk_hdr(&c, 2u, ar_bundles, sizeof(ar_bundles), sizeof(ar_bundles));

    CsPair arr_pairs[2 + 8];
    size_t narrs = 0;
    arr_pairs[narrs++] = (CsPair){4u, ar_claims_off};
    arr_pairs[narrs++] = (CsPair){8u, ar_bundles_off};

    CsPair bib_entries[2 + 8 * 2];
    size_t nbib = 0;
    bib_entries[nbib++] = (CsPair){0x04u, 8u};
    bib_entries[nbib++] = (CsPair){0x08u, 8u};

    CsPair bnb_entries[1 + 8 * 4];
    size_t nbnb = 0;
    bnb_entries[nbnb++] = (CsPair){0x10u, 8u};

    for (size_t i = 0; i < ndyn; ++i) {
        char path_copy[256];
        memcpy(path_copy, dyn_apps[i].bundle_path, sizeof(path_copy));
        path_copy[sizeof(path_copy) - 1] = '\0';
        const char *comps[16];
        size_t ncomps = 0;
        char *p = path_copy;
        while (*p && ncomps < 16u) {
            while (*p == '/') ++p;
            if (!*p) break;
            comps[ncomps++] = p;
            while (*p && *p != '/') ++p;
            if (*p == '/') *p++ = '\0';
        }
        if (ncomps == 0) continue;
        size_t dlen = cs_build_bookmark(bm, sizeof(bm), comps, ncomps);
        if (!dlen) continue;
        uint32_t al_tag = (uint32_t)(naliases + 1u);
        uint32_t al_uid = al_tag * 4u;
        uint32_t al_off = cs_alloc_chunk_hdr(&c, al_tag, bm, (uint32_t)dlen, dlen);
        alias_pairs[naliases++] = (CsPair){al_uid, al_off};

        uint32_t b_tag = (uint32_t)(nbundles + 1u);
        uint32_t b_uid = b_tag * 4u;
        uint32_t dbd[572 / 4];
        memcpy(dbd, bd_words, sizeof(dbd));
        dbd[0x000 / 4] = al_uid;
        dbd[0x004 / 4] = 8u; // mounted /System/Applications container
        dbd[0x008 / 4] = dyn_exec_sid[i];
        dbd[0x00c / 4] = dyn_bid_sid[i];
        dbd[0x064 / 4] = dyn_name_sid[i];
        dbd[0x06c / 4] = dyn_name_sid[i];
        dbd[0x150 / 4] = dyn_lbid_sid[i];
        dbd[0x164 / 4] = dyn_lapp_sid[i];
        if (task && task->process && task->process->files) {
            KernelStat bst = {0};
            char bpath_full[KERNEL_PATH_MAX];
            memcpy(bpath_full, dyn_apps[i].bundle_path, sizeof(dyn_apps[i].bundle_path));
            bpath_full[sizeof(dyn_apps[i].bundle_path) - 1] = '\0';
            if (kernel_files_stat_named(task->process->files, KERNEL_AT_FDCWD,
                                        bpath_full, 0, &bst, NULL, NULL, 0) == 0) {
                uint64_t dino = (bst.file_flags & KERNEL_FILE_BACKING_ID) ? bst.backing_ino : bst.ino;
                dbd[0x0bc / 4] = (uint32_t)(dino & 0xffffffffu);
                dbd[0x0c0 / 4] = (uint32_t)(dino >> 32);
                if (bst.mtime.sec > 978307200LL) {
                    uint32_t cf_mt = (uint32_t)(bst.mtime.sec - 978307200LL);
                    dbd[0x018 / 4] = cf_mt;
                    dbd[0x0cc / 4] = cf_mt;
                    dbd[0x118 / 4] = cf_mt;
                    dbd[0x220 / 4] = cf_mt;
                }
            }
        }
        uint32_t dbd_off = cs_alloc_chunk_hdr(&c, b_tag, dbd, sizeof(dbd), sizeof(dbd));
        bundle_pairs[nbundles++] = (CsPair){b_uid, dbd_off};

        uint32_t ar_tag = (uint32_t)(narrs + 1u);
        uint32_t ar_uid = ar_tag * 4u;
        uint32_t dar[2] = {1u, b_uid};
        uint32_t dar_off = cs_alloc_chunk_hdr(&c, ar_tag, dar, sizeof(dar), sizeof(dar));
        arr_pairs[narrs++] = (CsPair){ar_uid, dar_off};

        bib_entries[nbib++] = (CsPair){dyn_bid_sid[i], ar_uid};
        if (dyn_lbid_sid[i] != dyn_bid_sid[i])
            bib_entries[nbib++] = (CsPair){dyn_lbid_sid[i], ar_uid};
        bnb_entries[nbnb++] = (CsPair){dyn_lapp_sid[i], ar_uid};
        bnb_entries[nbnb++] = (CsPair){dyn_base_sid[i], ar_uid};
        bnb_entries[nbnb++] = (CsPair){dyn_lname_sid[i], ar_uid};
        bnb_entries[nbnb++] = (CsPair){dyn_name_sid[i], ar_uid};
    }

    uint32_t empty_hm = cs_write_hm(&c, NULL, 0, 4);

    // Inline CSString IDs for "http" (0x955545) and "https" (0x25555151) map to Claim Array 0x4.
    CsPair usb_entries[2] = {{0x00955545u, 4u}, {0x25555151u, 4u}};
    uint32_t usb_map_chunk = cs_write_csmap_chunk(&c, 2u, usb_entries, 2, 16);
    CsPair usb_hm_pair = {8u, usb_map_chunk};
    uint32_t usb_hm = cs_write_hm(&c, &usb_hm_pair, 1, 4);

    uint32_t bib_map_chunk = cs_write_csmap_chunk(&c, 3u, bib_entries, nbib, 64);
    CsPair bib_hm_pair = {12u, bib_map_chunk};
    uint32_t bib_hm = cs_write_hm(&c, &bib_hm_pair, 1, 4);

    uint32_t bnb_map_chunk = cs_write_csmap_chunk(&c, 4u, bnb_entries, nbnb, 64);
    CsPair bnb_hm_pair = {16u, bnb_map_chunk};
    uint32_t bnb_hm = cs_write_hm(&c, &bnb_hm_pair, 1, 4);

    CsPair cat_pairs[32];
    for (uint32_t idx = 0; idx < 32; ++idx) {
        uint32_t tid = (idx + 1u) * 4u;
        const char *tname = kTableNames[idx];
        uint32_t toff = 0;
        if (tid == 4u) {
            toff = cs_write_table_prefix(&c, tid, 0x108u, tname);
            const char *osver = (db_info && db_info->osversion[0]) ? db_info->osversion : "25A362";
            const char *prod = (db_info && db_info->osproductversion[0]) ? db_info->osproductversion : "26.0.1";
            const char *model = (db_info && db_info->hw_model[0]) ? db_info->hw_model : "Mac";
            uint32_t ver[3];
            cs_parse_version_triple(prod, ver);

            uint32_t db_words[200 / 4];
            memset(db_words, 0, sizeof(db_words));
            db_words[0] = 0u;
            db_words[1] = empty_hm;
            db_words[2] = 0x01000015u; // DB+0x00 schema version
            db_words[3] = 0xc0u;       // DB+0x04 body size
            db_words[4] = ver[0];      // DB+0x08 LSVersionNumber major
            db_words[6] = ver[1];      // DB+0x10 LSVersionNumber minor
            db_words[8] = ver[2];      // DB+0x18 LSVersionNumber patch
            db_words[12] = 0x0f000001u; // DB+0x28 flags

            char osver_buf[16];
            memset(osver_buf, 0, sizeof(osver_buf));
            snprintf(osver_buf, sizeof(osver_buf), "%.*s", (int)(sizeof(osver_buf) - 1), osver);
            memcpy(&db_words[14], osver_buf, sizeof(osver_buf)); // DB+0x30 build version

            char model_buf[32];
            memset(model_buf, 0, sizeof(model_buf));
            snprintf(model_buf, sizeof(model_buf), "VMIA/%.*s", (int)(sizeof(model_buf) - 6), model);
            memcpy(&db_words[18], model_buf, sizeof(model_buf)); // DB+0x40 target/model
            cs_write_bytes(&c, db_words, sizeof(db_words));
        } else if (tid == 8u) {
            uint32_t hm = cs_write_hm(&c, bundle_pairs, nbundles, 16);
            toff = cs_write_table_prefix(&c, tid, 0x48u, tname);
            cs_write_u32(&c, (uint32_t)(nbundles * 4u));
            cs_write_u32(&c, hm);
        } else if (tid == 12u) {
            CsPair p = {4u, cl_off};
            uint32_t hm = cs_write_hm(&c, &p, 1, 4);
            toff = cs_write_table_prefix(&c, tid, 0x48u, tname);
            cs_write_u32(&c, 4u);
            cs_write_u32(&c, hm);
        } else if (tid == 28u) {
            CsPair p[2] = {{4u, cn_off}, {8u, cn_sys_off}};
            uint32_t hm = cs_write_hm(&c, p, 2, 4);
            toff = cs_write_table_prefix(&c, tid, 0x48u, tname);
            cs_write_u32(&c, 8u);
            cs_write_u32(&c, hm);
        } else if (tid == 32u) {
            uint32_t hm = cs_write_hm(&c, alias_pairs, naliases, 16);
            toff = cs_write_table_prefix(&c, tid, 0x48u, tname);
            cs_write_u32(&c, (uint32_t)(naliases * 4u));
            cs_write_u32(&c, hm);
        } else if (tid == 128u) {
            uint32_t hm = cs_write_hm(&c, arr_pairs, narrs, 16);
            toff = cs_write_table_prefix(&c, tid, 0x48u, tname);
            cs_write_u32(&c, (uint32_t)(narrs * 4u));
            cs_write_u32(&c, hm);
        } else if (tid == 60u) {
            uint32_t mc = cs_write_csmap_chunk(&c, 1u, NULL, 0, 4);
            CsPair mp = {4u, mc};
            uint32_t mhm = cs_write_hm(&c, &mp, 1, 4);
            toff = cs_write_table_prefix(&c, tid, 0x68u, tname);
            uint32_t w[10] = {1u, mhm, 0u, 4u, 4u, 0u, 2u, 0xeeeeeee1u, 0xddddddd2u, 0u};
            cs_write_bytes(&c, w, sizeof(w));
        } else if (tid >= 64u && tid <= 120u) {
            uint32_t mhm = (tid == 92u) ? usb_hm : (tid == 96u) ? bib_hm : (tid == 100u) ? bnb_hm : 0u;
            uint32_t hdr_id = (tid == 92u) ? 2u : (tid == 96u) ? 3u : (tid == 100u) ? 4u : 1u;
            uint32_t nb = (tid == 92u) ? 16u : (tid == 96u || tid == 100u) ? 64u : 4u;
            uint32_t nitems = (tid == 92u) ? 2u : (tid == 96u) ? (uint32_t)nbib : (tid == 100u) ? (uint32_t)nbnb : 0u;
            if (!mhm) {
                uint32_t mc = cs_write_csmap_chunk(&c, 1u, NULL, 0, 4);
                CsPair mp = {4u, mc};
                mhm = cs_write_hm(&c, &mp, 1, 4);
            }
            toff = cs_write_table_prefix(&c, tid, 0x64u, tname);
            uint32_t w[9] = {hdr_id, mhm, 0u, hdr_id * 4u, nb, nitems, nb / 2u,
                             0xeeeeeee1u, 0xddddddd2u};
            cs_write_bytes(&c, w, sizeof(w));
        } else if (tid == 124u) {
            toff = cs_write_table_prefix(&c, tid, 0x4cu, tname);
            cs_write_u32(&c, (uint32_t)(nstrs * 4u));
            cs_write_u32(&c, st_hm);
            cs_write_u32(&c, st_cache_hm);
        } else {
            toff = cs_write_table_prefix(&c, tid, 0x48u, tname);
            cs_write_u32(&c, 0u);
            cs_write_u32(&c, empty_hm);
        }
        cat_pairs[idx] = (CsPair){tid, toff};
    }

    uint32_t cat_hm = cs_write_hm(&c, cat_pairs, 32, 32);
    if (c.overflow) return 0;

    uint32_t used = (uint32_t)c.pos;
    uint32_t hdr[7] = {0x6c736462u, 2u, 1u, used, used, 0x7fffdb5du, 0x48u};
    memcpy(c.buf, hdr, sizeof(hdr));
    char cat_name[64];
    memset(cat_name, 0, sizeof(cat_name));
    memcpy(cat_name, "<catalog>", 9);
    memcpy(c.buf + 0x1cu, cat_name, sizeof(cat_name));
    uint32_t cat_tail[2] = {32u, cat_hm};
    memcpy(c.buf + 0x5cu, cat_tail, sizeof(cat_tail));
    return c.pos;
}

static size_t build_nsxpc_mapdb_store_reply(struct KernelTask *task, const DarwinLsdDbInfo *db_info,
                                            void *out_buf, size_t out_cap) {
    unsigned char *store = malloc(32768u);
    if (!store) return 0;
    size_t store_len = cs_build_minimal_store(task, store, 32768u, db_info);
    if (!store_len) { free(store); return 0; }

    unsigned char bp[512];
    Bp17Writer bw = {.buf = bp, .cap = sizeof(bp)};
    bp17_write_bytes(&bw, "bplist17", 8);
    size_t outer = bp17_begin_array(&bw);
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, "v@?@@\"FSNode\"@\"NSXPCListenerEndpoint\"B@\"NSError\"");
    size_t inner = bp17_begin_array(&bw);

    // arg0: _CSStore referencing "ool"[0]
    size_t store_dict = bp17_begin_dict(&bw);
    bp17_write_cstr(&bw, "$class");
    bp17_write_cstr(&bw, "_CSStore");
    bp17_write_cstr(&bw, "XPCRepresentation");
    bp17_write_u8(&bw, 0x11u);
    bp17_write_u8(&bw, 0x00u);
    bp17_end_array(&bw, store_dict);

    // arg1: FSNode pointing to a synthetic .csstore URL
    size_t node_dict = bp17_begin_dict(&bw);
    bp17_write_cstr(&bw, "$class");
    bp17_write_cstr(&bw, "FSNode");
    bp17_write_cstr(&bw, "URL");
    size_t url_dict = bp17_begin_dict(&bw);
    bp17_write_cstr(&bw, "$class");
    bp17_write_cstr(&bw, "NSURL");
    bp17_write_cstr(&bw, "NS.base");
    bp17_write_u8(&bw, 0xe0u);
    bp17_write_cstr(&bw, "NS.relative");
    bp17_write_cstr(&bw, "file:///tmp/com.apple.LaunchServices-16777237-v2.csstore");
    bp17_end_array(&bw, url_dict);
    bp17_write_cstr(&bw, "isDirectory");
    bp17_write_u8(&bw, 0x11u);
    bp17_write_u8(&bw, 0x00u);
    bp17_write_cstr(&bw, "referringAliasNode");
    bp17_write_u8(&bw, 0xe0u);
    bp17_end_array(&bw, node_dict);

    bp17_write_u8(&bw, 0xe0u); // arg2: NSXPCListenerEndpoint = nil
    bp17_write_u8(&bw, 0xc0u); // arg3: BOOL = NO
    bp17_write_u8(&bw, 0xe0u); // arg4: NSError = nil
    bp17_end_array(&bw, inner);
    bp17_end_array(&bw, outer);
    if (bw.overflow) { free(store); return 0; }

    DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_data(&xw, "root", bw.buf, bw.pos);
    darwin_xpc_write_key(&xw, "ool");
    size_t ool_arr = darwin_xpc_begin_container(&xw, DARWIN_XPC_ARRAY, 1u);
    size_t store_pad = (store_len + 3u) & ~(size_t)3u;
    darwin_xpc_write_u32(&xw, DARWIN_XPC_DATA);
    darwin_xpc_write_u32(&xw, (uint32_t)store_len);
    darwin_xpc_write_bytes(&xw, store, store_len);
    darwin_xpc_write_zero(&xw, store_pad - store_len);
    darwin_xpc_end_container(&xw, ool_arr, 1u);
    darwin_xpc_end_container(&xw, root, 2u);
    free(store);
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

static size_t handle_launchservicesd_xpc(KernelTask *task, const unsigned char *data, size_t end,
                                         uint32_t count, size_t pos,
                                         void *out_buf, size_t out_cap,
                                         void (*trace_cb)(const char *data, size_t size)) {
    int64_t cmd = -1;
    int64_t session_id = 100024;
    char keys_log[256] = {0};
    size_t klen = 0;
    char bundle_id[128] = "com.vmia.app";
    char bundle_name[128] = {0};
    char bundle_path[256] = "/";
    char exec_path[256] = "/";

    if (task && task->comm[0]) snprintf(bundle_name, sizeof(bundle_name), "%s", task->comm);
    else snprintf(bundle_name, sizeof(bundle_name), "App");

    for (uint32_t i = 0; i < count && pos < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) break;
        if (klen + strlen(key) + 2 < sizeof(keys_log))
            klen += (size_t)snprintf(keys_log + klen, sizeof(keys_log) - klen, "%s%s", klen ? "," : "", key);
        if (!strcmp(key, "command")) {
            uint64_t v = 0;
            if (!darwin_xpc_read_u64(data, end, &pos, &v)) break;
            cmd = (int64_t)v;
        } else if (!strcmp(key, "session") || !strcmp(key, "sessionID")) {
            uint64_t v = 0;
            if (!darwin_xpc_read_u64(data, end, &pos, &v)) break;
            session_id = (int64_t)v;
        } else if (!strcmp(key, "info")) {
            uint32_t icount = 0;
            size_t iend = 0;
            if (darwin_xpc_begin_read_container(data, end, &pos, DARWIN_XPC_DICTIONARY, &icount, &iend)) {
                for (uint32_t j = 0; j < icount && pos < iend; ++j) {
                    const char *ik = darwin_xpc_read_key(data, iend, &pos);
                    if (!ik) break;
                    if (!strcmp(ik, "CFBundleIdentifier")) {
                        (void)darwin_xpc_read_string(data, iend, &pos, bundle_id, sizeof(bundle_id));
                    } else if (!strcmp(ik, "CFBundleName")) {
                        (void)darwin_xpc_read_string(data, iend, &pos, bundle_name, sizeof(bundle_name));
                    } else if (!strcmp(ik, "LSBundlePath")) {
                        (void)darwin_xpc_read_string(data, iend, &pos, bundle_path, sizeof(bundle_path));
                    } else if (!strcmp(ik, "CFBundleExecutablePath")) {
                        (void)darwin_xpc_read_string(data, iend, &pos, exec_path, sizeof(exec_path));
                    } else {
                        if (!darwin_xpc_skip_value(data, iend, &pos, 0)) break;
                    }
                }
                pos = iend;
            } else {
                if (!darwin_xpc_skip_value(data, end, &pos, 0)) break;
            }
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0)) break;
        }
    }

    uint64_t pid = (task && task->process) ? (uint64_t)task->process->pid : 100u;
    uint64_t asn = (UINT64_C(1) << 32) | (pid & 0xffffffffu);

    if (trace_cb) {
        char line[512];
        int n = snprintf(line, sizeof(line),
                         "vmia launchservicesd cmd=%lld session=%lld keys=[%s] bid=%s\n",
                         (long long)cmd, (long long)session_id, keys_log, bundle_id);
        if (n > 0) trace_cb(line, (size_t)n);
    }

    // LaunchServices ASN XPC type-tag UUID (C96172A0-CE74-4D62-AFEF-ECFE4D04D827)
    // recognized by _MyCFXPCCreateCFObjectFromXPCObject to construct an LSASN CFType.
    static const uint8_t kAsnUuid[16] = {
        0xc9, 0x61, 0x72, 0xa0, 0xce, 0x74, 0x4d, 0x62,
        0xaf, 0xef, 0xec, 0xfe, 0x4d, 0x04, 0xd8, 0x27,
    };
    uint32_t audit[8] = {501, 501, 20, 501, 20, (uint32_t)pid, 100024, (uint32_t)pid};

    DarwinXpcWriter xw = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    if (cmd == 100) {
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 3u);
        darwin_xpc_write_kv_u64(&xw, "serverversion", 277872640u);
        darwin_xpc_write_kv_bool(&xw, "success", 1);
        darwin_xpc_write_kv_i64(&xw, "session", 100024);
        darwin_xpc_end_container(&xw, root, 3u);
    } else if (cmd == 110) {
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 1u);
        darwin_xpc_write_kv_bool(&xw, "success", 1);
        darwin_xpc_end_container(&xw, root, 1u);
    } else if (cmd == 500 || cmd == 360 || cmd == 300 || cmd == 310 || cmd == 320 || cmd == 340) {
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_bool(&xw, "success", 1);
        darwin_xpc_write_key(&xw, "result");
        size_t res = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 14u);
        darwin_xpc_write_key(&xw, "LSASN");
        size_t lsasn = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 3u);
        darwin_xpc_write_kv_u64(&xw, "com.apple.coreservices.asn.lo", 0x1000u + pid);
        darwin_xpc_write_kv_u64(&xw, "com.apple.coreservices.asn.hi", 0u);
        darwin_xpc_write_kv_uuid(&xw, "com.apple.coreservices.asn", kAsnUuid);
        darwin_xpc_end_container(&xw, lsasn, 3u);
        darwin_xpc_write_key(&xw, "LSParentASN");
        size_t pasn = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 3u);
        darwin_xpc_write_kv_u64(&xw, "com.apple.coreservices.asn.lo", 0x100u);
        darwin_xpc_write_kv_u64(&xw, "com.apple.coreservices.asn.hi", 0u);
        darwin_xpc_write_kv_uuid(&xw, "com.apple.coreservices.asn", kAsnUuid);
        darwin_xpc_end_container(&xw, pasn, 3u);
        darwin_xpc_write_kv_data(&xw, "LSAuditToken", audit, sizeof(audit));
        darwin_xpc_write_kv_i64(&xw, "pid", (int64_t)pid);
        darwin_xpc_write_kv_bool(&xw, "LSApplicationHasRegistered", 1);
        darwin_xpc_write_kv_bool(&xw, "CanBecomeFrontmost", 1);
        darwin_xpc_write_kv_str(&xw, "LSApplicationType", "Foreground");
        darwin_xpc_write_kv_str(&xw, "ApplicationType", "Foreground");
        darwin_xpc_write_kv_str(&xw, "CFBundleIdentifier", bundle_id);
        darwin_xpc_write_kv_str(&xw, "CFBundleName", bundle_name);
        darwin_xpc_write_kv_str(&xw, "LSDisplayName", bundle_name);
        darwin_xpc_write_kv_str(&xw, "LSBundlePath", bundle_path);
        darwin_xpc_write_kv_str(&xw, "CFBundleExecutablePath", exec_path);
        darwin_xpc_write_kv_i64(&xw, "ChangeCount", 1);
        darwin_xpc_end_container(&xw, res, 14u);
        darwin_xpc_end_container(&xw, root, 2u);
    } else {
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 3u);
        darwin_xpc_write_kv_bool(&xw, "success", 1);
        darwin_xpc_write_kv_i64(&xw, "error", 0);
        darwin_xpc_write_kv_u64(&xw, "asn", asn);
        darwin_xpc_end_container(&xw, root, 3u);
    }
    return xw.overflow ? 0 : xw.pos;
}

size_t darwin_lsd_handle_xpc_ex(struct KernelTask *task, uint8_t variant,
                                const void *xpc_in, size_t xpc_len,
                                void *out_buf, size_t out_cap,
                                const DarwinLsdDbInfo *db_info,
                                void (*trace_cb)(const char *data, size_t size)) {
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!out_buf || out_cap < 512) return 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &count, &pos, &end))
        return 0;

    const unsigned char *data = xpc_in;
    if (variant == DARWIN_LSD_QRES)
        return handle_qres_xpc(task, data, end, count, pos, out_buf, out_cap, trace_cb);
    if (variant == DARWIN_LSD_LAUNCHSERVICESD)
        return handle_launchservicesd_xpc(task, data, end, count, pos, out_buf, out_cap, trace_cb);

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
    if (nstrs >= 1 && !strcmp(strs[0], "getPreferencesWithCompletionHandler:"))
        return build_nsxpc_empty_dict_reply(replysig, out_buf, out_cap);
    if (nstrs >= 1 && !strcmp(strs[0], "getServerStoreNonBlockingWithCompletionHandler:")) {
        size_t r = build_nsxpc_mapdb_store_reply(task, db_info, out_buf, out_cap);
        return r ? r : build_nsxpc_mapdb_err_reply(-10814, out_buf, out_cap);
    }
    if (nstrs >= 1 && !strcmp(strs[0], "registerContainerURL:completionHandler:")) {
        return build_nsxpc_u32_reply(8u, 0, replysig, out_buf, out_cap);
    }
    if (nstrs >= 1 && !strcmp(strs[0], "registerItemInfo:alias:diskImageAlias:bundleURL:installationPlist:completionHandler:")) {
        // Match the bundle URL in the bplist against our dynamic CSStore bundle units (8, 12, 16, ...).
        uint32_t b_uid = 8u;
        LsdDynamicApp dyn[8];
        size_t ndyn = lsd_collect_running_apps(task, dyn, 8u);
        for (size_t i = 0; i < ndyn; ++i) {
            int matched = 0;
            for (size_t s = 1; s < nstrs; ++s) {
                if (strstr(strs[s], dyn[i].bundle_path) || strstr(strs[s], dyn[i].app_base)) {
                    matched = 1;
                    break;
                }
            }
            if (!matched && root_bp && root_bp_len > 0) {
                size_t blen = strlen(dyn[i].app_base);
                for (size_t off = 0; off + blen <= root_bp_len; ++off) {
                    if (memcmp(root_bp + off, dyn[i].app_base, blen) == 0) {
                        matched = 1;
                        break;
                    }
                }
            }
            if (matched) {
                b_uid = (uint32_t)((i + 2u) * 4u);
                break;
            }
        }
        return build_nsxpc_register_item_reply(b_uid, replysig, out_buf, out_cap);
    }
    if (nstrs >= 1 && !strcmp(strs[0], "unregisterBundleUnit:options:completionHandler:")) {
        return build_nsxpc_bool_reply(1, 0, replysig, out_buf, out_cap);
    }

    return build_nsxpc_bool_reply(0, -10814, replysig[0] ? replysig : "v@?B@\"NSError\"", out_buf, out_cap);
}

size_t darwin_lsd_handle_xpc(struct KernelTask *task, uint8_t variant,
                             const void *xpc_in, size_t xpc_len,
                             void *out_buf, size_t out_cap,
                             void (*trace_cb)(const char *data, size_t size)) {
    return darwin_lsd_handle_xpc_ex(task, variant, xpc_in, xpc_len, out_buf, out_cap, NULL, trace_cb);
}
