#include "personality/darwin/xpc.h"

#include <string.h>

int darwin_xpc_begin_read_container(const unsigned char *data, size_t len, size_t *pos,
                                    uint32_t expected_type, uint32_t *count, size_t *end) {
    if (!data || !pos || !count || !end) return 0;
    if (*pos + 12 > len || darwin_xpc_rd_u32(data + *pos) != expected_type) return 0;
    uint32_t body_len = darwin_xpc_rd_u32(data + *pos + 4);
    size_t body_start = *pos + 8;
    if (body_len < 4 || body_len > len - body_start) return 0;
    *end = body_start + body_len;
    *count = darwin_xpc_rd_u32(data + body_start);
    *pos = body_start + 4;
    return 1;
}

int darwin_xpc_begin_read_root(const void *xpc, size_t xpc_len,
                               uint32_t *count, size_t *pos, size_t *end) {
    if (!xpc || xpc_len < 20) return 0;
    const unsigned char *data = xpc;
    uint32_t magic = darwin_xpc_rd_u32(data);
    if ((magic != DARWIN_XPC_MAGIC && magic != 0x7870633fu) ||
        darwin_xpc_rd_u32(data + 4) != DARWIN_XPC_VERSION)
        return 0;
    size_t p = 8;
    if (!darwin_xpc_begin_read_container(data, xpc_len, &p, DARWIN_XPC_DICTIONARY, count, end))
        return 0;
    *pos = p;
    return 1;
}

const char *darwin_xpc_read_key(const unsigned char *data, size_t end, size_t *pos) {
    if (!data || !pos || *pos >= end) return NULL;
    const char *key = (const char *)(data + *pos);
    const void *nul = memchr(key, 0, end - *pos);
    if (!nul) return NULL;
    size_t klen = (size_t)((const unsigned char *)nul - (data + *pos)) + 1;
    size_t kpadded = darwin_xpc_align4(klen);
    if (kpadded > end - *pos) return NULL;
    *pos += kpadded;
    return key;
}

int darwin_xpc_skip_value(const unsigned char *data, size_t len, size_t *pos, int depth) {
    if (!data || !pos || depth > 8 || *pos + 4 > len) return 0;
    uint32_t type = darwin_xpc_rd_u32(data + *pos);
    *pos += 4;
    switch (type) {
    case DARWIN_XPC_NULL:
    case DARWIN_XPC_FD:
    case DARWIN_XPC_MACH_SEND:
    case DARWIN_XPC_MACH_RECV:
        return 1;
    case DARWIN_XPC_BOOL:
        if (*pos + 4 > len) return 0;
        *pos += 4;
        return 1;
    case DARWIN_XPC_INT64:
    case DARWIN_XPC_UINT64:
    case DARWIN_XPC_DOUBLE:
    case DARWIN_XPC_DATE:
    case DARWIN_XPC_POINTER:
    case DARWIN_XPC_SHMEM:
        if (*pos + 8 > len) return 0;
        *pos += 8;
        return 1;
    case DARWIN_XPC_UUID:
        if (*pos + 16 > len) return 0;
        *pos += 16;
        return 1;
    case DARWIN_XPC_DATA:
    case DARWIN_XPC_STRING: {
        if (*pos + 4 > len) return 0;
        uint32_t n = darwin_xpc_rd_u32(data + *pos);
        *pos += 4;
        size_t padded = darwin_xpc_align4(n);
        if (padded > len - *pos) return 0;
        *pos += padded;
        return 1;
    }
    case DARWIN_XPC_ARRAY:
    case DARWIN_XPC_DICTIONARY: {
        if (*pos + 4 > len) return 0;
        uint32_t body_len = darwin_xpc_rd_u32(data + *pos);
        *pos += 4;
        if (body_len > len - *pos) return 0;
        *pos += body_len;
        return 1;
    }
    default:
        return 0;
    }
}

int darwin_xpc_read_string(const unsigned char *data, size_t len, size_t *pos,
                           char *out, size_t out_cap) {
    if (!data || !pos || !out || !out_cap) return 0;
    if (*pos + 8 > len || darwin_xpc_rd_u32(data + *pos) != DARWIN_XPC_STRING) return 0;
    uint32_t slen = darwin_xpc_rd_u32(data + *pos + 4);
    size_t start = *pos + 8;
    size_t padded = darwin_xpc_align4(slen);
    if (!slen || padded > len - start) return 0;
    size_t copy = slen - 1;
    if (copy >= out_cap) copy = out_cap - 1;
    memcpy(out, data + start, copy);
    out[copy] = '\0';
    *pos = start + padded;
    return 1;
}

int darwin_xpc_read_bool(const unsigned char *data, size_t len, size_t *pos, int *val) {
    if (!data || !pos || !val) return 0;
    if (*pos + 8 > len || darwin_xpc_rd_u32(data + *pos) != DARWIN_XPC_BOOL) return 0;
    *val = darwin_xpc_rd_u32(data + *pos + 4) ? 1 : 0;
    *pos += 8;
    return 1;
}

int darwin_xpc_read_u64(const unsigned char *data, size_t len, size_t *pos, uint64_t *val) {
    if (!data || !pos || !val || *pos + 12 > len) return 0;
    uint32_t type = darwin_xpc_rd_u32(data + *pos);
    if (type != DARWIN_XPC_UINT64 && type != DARWIN_XPC_INT64) return 0;
    *val = darwin_xpc_rd_u64(data + *pos + 4);
    *pos += 12;
    return 1;
}

int darwin_xpc_read_double(const unsigned char *data, size_t len, size_t *pos, double *val) {
    if (!data || !pos || !val || *pos + 12 > len) return 0;
    if (darwin_xpc_rd_u32(data + *pos) != DARWIN_XPC_DOUBLE) return 0;
    uint64_t bits = darwin_xpc_rd_u64(data + *pos + 4);
    memcpy(val, &bits, sizeof(*val));
    *pos += 12;
    return 1;
}

int darwin_xpc_read_uuid(const unsigned char *data, size_t len, size_t *pos, uint8_t uuid_out[16]) {
    if (!data || !pos || !uuid_out || *pos + 20 > len) return 0;
    if (darwin_xpc_rd_u32(data + *pos) != DARWIN_XPC_UUID) return 0;
    memcpy(uuid_out, data + *pos + 4, 16);
    *pos += 20;
    return 1;
}

int darwin_xpc_read_data(const unsigned char *data, size_t len, size_t *pos,
                         const unsigned char **out_ptr, size_t *out_len) {
    if (!data || !pos || !out_ptr || !out_len) return 0;
    if (*pos + 8 > len || darwin_xpc_rd_u32(data + *pos) != DARWIN_XPC_DATA) return 0;
    uint32_t dlen = darwin_xpc_rd_u32(data + *pos + 4);
    size_t start = *pos + 8;
    size_t padded = darwin_xpc_align4(dlen);
    if (padded > len - start) return 0;
    *out_ptr = data + start;
    *out_len = dlen;
    *pos = start + padded;
    return 1;
}

void darwin_xpc_write_bytes(DarwinXpcWriter *w, const void *src, size_t n) {
    if (w->overflow || n > w->cap - w->pos) {
        w->overflow = 1;
        return;
    }
    if (n) memcpy(w->buf + w->pos, src, n);
    w->pos += n;
}

void darwin_xpc_write_zero(DarwinXpcWriter *w, size_t n) {
    if (w->overflow || n > w->cap - w->pos) {
        w->overflow = 1;
        return;
    }
    if (n) memset(w->buf + w->pos, 0, n);
    w->pos += n;
}

void darwin_xpc_write_u32(DarwinXpcWriter *w, uint32_t v) { darwin_xpc_write_bytes(w, &v, sizeof(v)); }
void darwin_xpc_write_u64(DarwinXpcWriter *w, uint64_t v) { darwin_xpc_write_bytes(w, &v, sizeof(v)); }
void darwin_xpc_write_i64(DarwinXpcWriter *w, int64_t v) { darwin_xpc_write_bytes(w, &v, sizeof(v)); }

void darwin_xpc_write_header(DarwinXpcWriter *w) {
    darwin_xpc_write_u32(w, DARWIN_XPC_MAGIC);
    darwin_xpc_write_u32(w, DARWIN_XPC_VERSION);
}

void darwin_xpc_write_key(DarwinXpcWriter *w, const char *key) {
    size_t len = strlen(key) + 1;
    size_t padded = darwin_xpc_align4(len);
    darwin_xpc_write_bytes(w, key, len);
    darwin_xpc_write_zero(w, padded - len);
}

void darwin_xpc_write_null(DarwinXpcWriter *w) {
    darwin_xpc_write_u32(w, DARWIN_XPC_NULL);
}

void darwin_xpc_write_kv_u64(DarwinXpcWriter *w, const char *key, uint64_t val) {
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_u32(w, DARWIN_XPC_UINT64);
    darwin_xpc_write_u64(w, val);
}

void darwin_xpc_write_kv_i64(DarwinXpcWriter *w, const char *key, int64_t val) {
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_u32(w, DARWIN_XPC_INT64);
    darwin_xpc_write_i64(w, val);
}

void darwin_xpc_write_kv_bool(DarwinXpcWriter *w, const char *key, int val) {
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_u32(w, DARWIN_XPC_BOOL);
    darwin_xpc_write_u32(w, val ? 1u : 0u);
}

void darwin_xpc_write_str(DarwinXpcWriter *w, const char *str) {
    size_t len = strlen(str) + 1;
    size_t padded = darwin_xpc_align4(len);
    darwin_xpc_write_u32(w, DARWIN_XPC_STRING);
    darwin_xpc_write_u32(w, (uint32_t)len);
    darwin_xpc_write_bytes(w, str, len);
    darwin_xpc_write_zero(w, padded - len);
}

void darwin_xpc_write_kv_str(DarwinXpcWriter *w, const char *key, const char *str) {
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_str(w, str);
}

void darwin_xpc_write_kv_data(DarwinXpcWriter *w, const char *key, const void *data, size_t len) {
    size_t padded = darwin_xpc_align4(len);
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_u32(w, DARWIN_XPC_DATA);
    darwin_xpc_write_u32(w, (uint32_t)len);
    if (len) darwin_xpc_write_bytes(w, data, len);
    darwin_xpc_write_zero(w, padded - len);
}

void darwin_xpc_write_kv_uuid(DarwinXpcWriter *w, const char *key, const uint8_t uuid[16]) {
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_u32(w, DARWIN_XPC_UUID);
    darwin_xpc_write_bytes(w, uuid, 16);
}

void darwin_xpc_write_kv_empty_array(DarwinXpcWriter *w, const char *key) {
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_u32(w, DARWIN_XPC_ARRAY);
    darwin_xpc_write_u32(w, 4u);
    darwin_xpc_write_u32(w, 0u);
}

size_t darwin_xpc_begin_container(DarwinXpcWriter *w, uint32_t type, uint32_t count) {
    darwin_xpc_write_u32(w, type);
    size_t size_off = w->pos;
    darwin_xpc_write_u32(w, 0u);
    darwin_xpc_write_u32(w, count);
    return size_off;
}

void darwin_xpc_end_container(DarwinXpcWriter *w, size_t size_off, uint32_t final_count) {
    if (w->overflow || w->pos < size_off + 8) return;
    uint32_t body_len = (uint32_t)(w->pos - (size_off + 4));
    memcpy(w->buf + size_off, &body_len, sizeof(body_len));
    memcpy(w->buf + size_off + 4, &final_count, sizeof(final_count));
}
