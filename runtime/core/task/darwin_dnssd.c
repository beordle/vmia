#include "core/task/darwin_dnssd.h"

#include <string.h>

enum {
    XPC_MAGIC = 0x40585043u, // "@XPC"
    XPC_VERSION = 5u,
    XPC_NULL = 0x1000u,
    XPC_BOOL = 0x2000u,
    XPC_INT64 = 0x3000u,
    XPC_UINT64 = 0x4000u,
    XPC_DOUBLE = 0x5000u,
    XPC_POINTER = 0x6000u,
    XPC_DATE = 0x7000u,
    XPC_DATA = 0x8000u,
    XPC_STRING = 0x9000u,
    XPC_UUID = 0xa000u,
    XPC_FD = 0xb000u,
    XPC_SHMEM = 0xc000u,
    XPC_MACH_SEND = 0xd000u,
    XPC_ARRAY = 0xe000u,
    XPC_DICTIONARY = 0xf000u,
    XPC_ERROR = 0x10000u,
    XPC_CONNECTION = 0x11000u,
    XPC_ENDPOINT = 0x12000u,
    XPC_SERIALIZER = 0x13000u,
    XPC_PIPE = 0x14000u,
    XPC_MACH_RECV = 0x15000u,

    DNSSD_FLAG_ADD = 0x40000002u, // kDNSServiceFlagsAdd | 0x40000000 (XPC batch marker)
    DNSSD_ERR_NO_SUCH_RECORD = -65554,
    DNSSD_CLASS_IN = 1,
    DNSSD_TYPE_A = 1,
    DNSSD_TYPE_HTTPS = 65,
};

static inline size_t align4(size_t n) { return (n + 3u) & ~(size_t)3u; }

static inline uint32_t rd_u32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t rd_u64(const unsigned char *p) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

// Skip one serialized XPC value starting at `data + *pos` (pointing at the 4-byte type).
static int xpc_skip_value(const unsigned char *data, size_t len, size_t *pos, int depth) {
    if (depth > 8 || *pos + 4 > len) return 0;
    uint32_t type = rd_u32(data + *pos);
    *pos += 4;
    switch (type) {
    case XPC_NULL:
    case XPC_FD:
    case XPC_MACH_SEND:
    case XPC_MACH_RECV:
        return 1;
    case XPC_BOOL:
        if (*pos + 4 > len) return 0;
        *pos += 4;
        return 1;
    case XPC_INT64:
    case XPC_UINT64:
    case XPC_DOUBLE:
    case XPC_DATE:
    case XPC_POINTER:
        if (*pos + 8 > len) return 0;
        *pos += 8;
        return 1;
    case XPC_UUID:
        if (*pos + 16 > len) return 0;
        *pos += 16;
        return 1;
    case XPC_SHMEM:
        if (*pos + 8 > len) return 0;
        *pos += 8;
        return 1;
    case XPC_DATA:
    case XPC_STRING: {
        if (*pos + 4 > len) return 0;
        uint32_t n = rd_u32(data + *pos);
        *pos += 4;
        size_t padded = align4(n);
        if (padded > len - *pos) return 0;
        *pos += padded;
        return 1;
    }
    case XPC_ARRAY:
    case XPC_DICTIONARY: {
        if (*pos + 4 > len) return 0;
        uint32_t body_len = rd_u32(data + *pos);
        *pos += 4;
        if (body_len > len - *pos) return 0;
        *pos += body_len;
        return 1;
    }
    default:
        return 0;
    }
}

static int xpc_read_string(const unsigned char *data, size_t len, size_t *pos,
                           char *out, size_t out_cap) {
    if (*pos + 8 > len || rd_u32(data + *pos) != XPC_STRING) return 0;
    uint32_t slen = rd_u32(data + *pos + 4);
    size_t start = *pos + 8;
    size_t padded = align4(slen);
    if (!slen || padded > len - start) return 0;
    size_t copy = slen - 1;
    if (copy >= out_cap) copy = out_cap - 1;
    memcpy(out, data + start, copy);
    out[copy] = '\0';
    *pos = start + padded;
    return 1;
}

static int xpc_read_u64(const unsigned char *data, size_t len, size_t *pos, uint64_t *val) {
    if (*pos + 12 > len) return 0;
    uint32_t type = rd_u32(data + *pos);
    if (type != XPC_UINT64 && type != XPC_INT64) return 0;
    *val = rd_u64(data + *pos + 4);
    *pos += 12;
    return 1;
}

static int parse_params_dict(const unsigned char *data, size_t len, size_t *pos,
                             DarwinDnssdRequest *out) {
    if (*pos + 12 > len || rd_u32(data + *pos) != XPC_DICTIONARY) return 0;
    uint32_t body_len = rd_u32(data + *pos + 4);
    size_t body_start = *pos + 8;
    if (body_len < 4 || body_len > len - body_start) return 0;
    size_t end = body_start + body_len;
    uint32_t count = rd_u32(data + body_start);
    size_t p = body_start + 4;

    for (uint32_t i = 0; i < count && p < end; ++i) {
        const char *key = (const char *)(data + p);
        const void *nul = memchr(key, 0, end - p);
        if (!nul) return 0;
        size_t klen = (size_t)((const unsigned char *)nul - (data + p)) + 1;
        size_t kpadded = align4(klen);
        if (kpadded > end - p) return 0;
        p += kpadded;

        if (!strcmp(key, "hostname")) {
            if (!xpc_read_string(data, end, &p, out->hostname, sizeof(out->hostname))) return 0;
        } else if (!strcmp(key, "protocols")) {
            if (!xpc_read_u64(data, end, &p, &out->protocols)) return 0;
        } else if (!strcmp(key, "flags")) {
            if (!xpc_read_u64(data, end, &p, &out->flags)) return 0;
        } else if (!strcmp(key, "service_scheme")) {
            char tmp[64];
            if (!xpc_read_string(data, end, &p, tmp, sizeof(tmp))) return 0;
            if (tmp[0]) out->has_service_scheme = 1;
        } else {
            if (!xpc_skip_value(data, end, &p, 1)) return 0;
        }
    }
    *pos = end;
    return 1;
}

int darwin_dnssd_parse_request(const void *xpc, size_t xpc_len, DarwinDnssdRequest *out) {
    if (!xpc || !out || xpc_len < 20) return 0;
    memset(out, 0, sizeof(*out));
    const unsigned char *data = xpc;
    if (rd_u32(data) != XPC_MAGIC || rd_u32(data + 4) != XPC_VERSION ||
        rd_u32(data + 8) != XPC_DICTIONARY)
        return 0;
    uint32_t body_len = rd_u32(data + 12);
    if (body_len < 4 || body_len > xpc_len - 16) return 0;
    size_t end = 16 + (size_t)body_len;
    uint32_t count = rd_u32(data + 16);
    size_t p = 20;

    for (uint32_t i = 0; i < count && p < end; ++i) {
        const char *key = (const char *)(data + p);
        const void *nul = memchr(key, 0, end - p);
        if (!nul) return 0;
        size_t klen = (size_t)((const unsigned char *)nul - (data + p)) + 1;
        size_t kpadded = align4(klen);
        if (kpadded > end - p) return 0;
        p += kpadded;

        if (!strcmp(key, "command")) {
            char cmd[64];
            if (!xpc_read_string(data, end, &p, cmd, sizeof(cmd))) return 0;
            if (!strcmp(cmd, "getaddrinfo")) out->command = DARWIN_DNSSD_CMD_GETADDRINFO;
            else if (!strcmp(cmd, "stop")) out->command = DARWIN_DNSSD_CMD_STOP;
        } else if (!strcmp(key, "id")) {
            if (!xpc_read_u64(data, end, &p, &out->id)) return 0;
        } else if (!strcmp(key, "params")) {
            if (!parse_params_dict(data, end, &p, out)) return 0;
        } else {
            if (!xpc_skip_value(data, end, &p, 0)) return 0;
        }
    }
    return 1;
}

// ---- Minimal bounds-checked XPC v5 binary writer ----

typedef struct {
    unsigned char *buf;
    size_t cap;
    size_t pos;
    int overflow;
} XpcWriter;

static void w_bytes(XpcWriter *w, const void *src, size_t n) {
    if (w->overflow || n > w->cap - w->pos) {
        w->overflow = 1;
        return;
    }
    if (n) memcpy(w->buf + w->pos, src, n);
    w->pos += n;
}

static void w_zero(XpcWriter *w, size_t n) {
    if (w->overflow || n > w->cap - w->pos) {
        w->overflow = 1;
        return;
    }
    if (n) memset(w->buf + w->pos, 0, n);
    w->pos += n;
}

static void w_u32(XpcWriter *w, uint32_t v) { w_bytes(w, &v, sizeof(v)); }
static void w_u64(XpcWriter *w, uint64_t v) { w_bytes(w, &v, sizeof(v)); }
static void w_i64(XpcWriter *w, int64_t v) { w_bytes(w, &v, sizeof(v)); }

static void w_key(XpcWriter *w, const char *key) {
    size_t len = strlen(key) + 1;
    size_t padded = align4(len);
    w_bytes(w, key, len);
    w_zero(w, padded - len);
}

static void w_kv_u64(XpcWriter *w, const char *key, uint64_t val) {
    w_key(w, key);
    w_u32(w, XPC_UINT64);
    w_u64(w, val);
}

static void w_kv_i64(XpcWriter *w, const char *key, int64_t val) {
    w_key(w, key);
    w_u32(w, XPC_INT64);
    w_i64(w, val);
}

static void w_kv_str(XpcWriter *w, const char *key, const char *str) {
    size_t len = strlen(str) + 1;
    size_t padded = align4(len);
    w_key(w, key);
    w_u32(w, XPC_STRING);
    w_u32(w, (uint32_t)len);
    w_bytes(w, str, len);
    w_zero(w, padded - len);
}

static void w_kv_data(XpcWriter *w, const char *key, const void *data, size_t len) {
    size_t padded = align4(len);
    w_key(w, key);
    w_u32(w, XPC_DATA);
    w_u32(w, (uint32_t)len);
    if (len) w_bytes(w, data, len);
    w_zero(w, padded - len);
}

static void w_kv_empty_array(XpcWriter *w, const char *key) {
    w_key(w, key);
    w_u32(w, XPC_ARRAY);
    w_u32(w, 4u); // body_len = 4 (count only)
    w_u32(w, 0u); // count = 0
}

static size_t w_begin_container(XpcWriter *w, uint32_t type, uint32_t count) {
    w_u32(w, type);
    size_t size_off = w->pos;
    w_u32(w, 0u); // placeholder for body_len
    w_u32(w, count);
    return size_off;
}

static void w_end_container(XpcWriter *w, size_t size_off) {
    if (w->overflow || w->pos < size_off + 4) return;
    uint32_t body_len = (uint32_t)(w->pos - (size_off + 4));
    memcpy(w->buf + size_off, &body_len, sizeof(body_len));
}

static void w_result_positive(XpcWriter *w, const char *fqdn, const DarwinDnsRecord *rec) {
    size_t off = w_begin_container(w, XPC_DICTIONARY, 9u);
    w_kv_u64(w, "flags", DNSSD_FLAG_ADD);
    w_kv_i64(w, "error", 0);
    w_kv_u64(w, "interface_index", 0xffffffffULL);
    w_kv_u64(w, "rclass", DNSSD_CLASS_IN);
    w_kv_empty_array(w, "cname_update");
    w_kv_data(w, "rdata", rec->rdata, rec->rdlen);
    w_kv_str(w, "rname", fqdn);
    w_kv_u64(w, "rtype", rec->type);
    w_kv_u64(w, "rprotocol", 0);
    w_end_container(w, off);
}

static void w_result_negative(XpcWriter *w, const char *fqdn, uint16_t rtype) {
    size_t off = w_begin_container(w, XPC_DICTIONARY, 9u);
    w_kv_u64(w, "flags", DNSSD_FLAG_ADD);
    w_kv_i64(w, "error", DNSSD_ERR_NO_SUCH_RECORD);
    w_kv_u64(w, "interface_index", 0);
    w_kv_u64(w, "rclass", DNSSD_CLASS_IN);
    w_kv_data(w, "rdata", NULL, 0);
    w_kv_i64(w, "negative_reason", 3);
    w_kv_str(w, "rname", fqdn);
    w_kv_u64(w, "rtype", rtype);
    w_kv_u64(w, "rprotocol", 0);
    w_end_container(w, off);
}

size_t darwin_dnssd_build_response(const DarwinDnssdRequest *req,
                                   const DarwinDnsRecord *records, size_t count,
                                   void *out, size_t cap) {
    if (!req || !out || cap < 64) return 0;

    char fqdn[260];
    size_t hlen = strlen(req->hostname);
    if (hlen > 255) hlen = 255;
    memcpy(fqdn, req->hostname, hlen);
    if (hlen > 0 && fqdn[hlen - 1] != '.') fqdn[hlen++] = '.';
    fqdn[hlen] = '\0';

    uint32_t total_items = (uint32_t)count;
    int emit_neg_https = req->has_service_scheme ? 1 : 0;
    int emit_neg_a = (count == 0) ? 1 : 0;
    total_items += (uint32_t)(emit_neg_https + emit_neg_a);

    XpcWriter w = {.buf = out, .cap = cap, .pos = 0, .overflow = 0};
    w_u32(&w, XPC_MAGIC);
    w_u32(&w, XPC_VERSION);
    size_t root_off = w_begin_container(&w, XPC_DICTIONARY, 3u);
    w_kv_u64(&w, "id", req->id);
    w_key(&w, "results");
    size_t arr_off = w_begin_container(&w, XPC_ARRAY, total_items);
    if (emit_neg_https) w_result_negative(&w, fqdn, DNSSD_TYPE_HTTPS);
    if (emit_neg_a) {
        w_result_negative(&w, fqdn, DNSSD_TYPE_A);
    } else {
        for (size_t i = 0; i < count; ++i) w_result_positive(&w, fqdn, &records[i]);
    }
    w_end_container(&w, arr_off);
    w_kv_i64(&w, "error", 0);
    w_end_container(&w, root_off);

    return w.overflow ? 0 : w.pos;
}
