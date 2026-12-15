#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_XPC_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_XPC_H

// Portable @XPC v5 binary serializer/deserializer for built-in core/ Mach XPC services.

#include <stddef.h>
#include <stdint.h>

enum {
    DARWIN_XPC_MAGIC = 0x40585043u, // "@XPC"
    DARWIN_XPC_VERSION = 5u,
    DARWIN_XPC_NULL = 0x1000u,
    DARWIN_XPC_BOOL = 0x2000u,
    DARWIN_XPC_INT64 = 0x3000u,
    DARWIN_XPC_UINT64 = 0x4000u,
    DARWIN_XPC_DOUBLE = 0x5000u,
    DARWIN_XPC_POINTER = 0x6000u,
    DARWIN_XPC_DATE = 0x7000u,
    DARWIN_XPC_DATA = 0x8000u,
    DARWIN_XPC_STRING = 0x9000u,
    DARWIN_XPC_UUID = 0xa000u,
    DARWIN_XPC_FD = 0xb000u,
    DARWIN_XPC_SHMEM = 0xc000u,
    DARWIN_XPC_MACH_SEND = 0xd000u,
    DARWIN_XPC_ARRAY = 0xe000u,
    DARWIN_XPC_DICTIONARY = 0xf000u,
    DARWIN_XPC_ERROR = 0x10000u,
    DARWIN_XPC_CONNECTION = 0x11000u,
    DARWIN_XPC_ENDPOINT = 0x12000u,
    DARWIN_XPC_SERIALIZER = 0x13000u,
    DARWIN_XPC_PIPE = 0x14000u,
    DARWIN_XPC_MACH_RECV = 0x15000u,
};

typedef struct {
    unsigned char *buf;
    size_t cap;
    size_t pos;
    int overflow;
} DarwinXpcWriter;

static inline size_t darwin_xpc_align4(size_t n) { return (n + 3u) & ~(size_t)3u; }

static inline uint32_t darwin_xpc_rd_u32(const unsigned char *p) {
    uint32_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

static inline uint64_t darwin_xpc_rd_u64(const unsigned char *p) {
    uint64_t v;
    __builtin_memcpy(&v, p, sizeof(v));
    return v;
}

// Validate the "@XPC" v5 envelope containing a root dictionary and prepare cursor/end/count.
int darwin_xpc_begin_read_root(const void *xpc, size_t xpc_len,
                               uint32_t *count, size_t *pos, size_t *end);

// Validate and enter a nested XPC_DICTIONARY or XPC_ARRAY at `data + *pos`.
int darwin_xpc_begin_read_container(const unsigned char *data, size_t len, size_t *pos,
                                    uint32_t expected_type, uint32_t *count, size_t *end);

// Read a 4-byte padded NUL-terminated dictionary key inside `[0, end)`.
const char *darwin_xpc_read_key(const unsigned char *data, size_t end, size_t *pos);

// Skip one serialized XPC value starting at `data + *pos`.
int darwin_xpc_skip_value(const unsigned char *data, size_t len, size_t *pos, int depth);

// Read an XPC_STRING value into `out` (truncated to `out_cap - 1`).
int darwin_xpc_read_string(const unsigned char *data, size_t len, size_t *pos,
                           char *out, size_t out_cap);

// Read an XPC_BOOL value into `*val` (0 or 1).
int darwin_xpc_read_bool(const unsigned char *data, size_t len, size_t *pos, int *val);

// Read an XPC_INT64 or XPC_UINT64 value into `*val`.
int darwin_xpc_read_u64(const unsigned char *data, size_t len, size_t *pos, uint64_t *val);

// Read an XPC_DOUBLE value into `*val`.
int darwin_xpc_read_double(const unsigned char *data, size_t len, size_t *pos, double *val);

// Read a 16-byte XPC_UUID value into `uuid_out`.
int darwin_xpc_read_uuid(const unsigned char *data, size_t len, size_t *pos, uint8_t uuid_out[16]);
int darwin_xpc_read_data(const unsigned char *data, size_t len, size_t *pos,
                         const unsigned char **out_ptr, size_t *out_len);

void darwin_xpc_write_bytes(DarwinXpcWriter *w, const void *src, size_t n);
void darwin_xpc_write_zero(DarwinXpcWriter *w, size_t n);
void darwin_xpc_write_u32(DarwinXpcWriter *w, uint32_t v);
void darwin_xpc_write_u64(DarwinXpcWriter *w, uint64_t v);
void darwin_xpc_write_i64(DarwinXpcWriter *w, int64_t v);
void darwin_xpc_write_header(DarwinXpcWriter *w);
void darwin_xpc_write_key(DarwinXpcWriter *w, const char *key);
void darwin_xpc_write_null(DarwinXpcWriter *w);
void darwin_xpc_write_str(DarwinXpcWriter *w, const char *str);
void darwin_xpc_write_kv_u64(DarwinXpcWriter *w, const char *key, uint64_t val);
void darwin_xpc_write_kv_i64(DarwinXpcWriter *w, const char *key, int64_t val);
void darwin_xpc_write_kv_bool(DarwinXpcWriter *w, const char *key, int val);
void darwin_xpc_write_kv_str(DarwinXpcWriter *w, const char *key, const char *str);
void darwin_xpc_write_kv_data(DarwinXpcWriter *w, const char *key, const void *data, size_t len);
void darwin_xpc_write_kv_uuid(DarwinXpcWriter *w, const char *key, const uint8_t uuid[16]);
void darwin_xpc_write_kv_empty_array(DarwinXpcWriter *w, const char *key);
size_t darwin_xpc_begin_container(DarwinXpcWriter *w, uint32_t type, uint32_t count);
void darwin_xpc_end_container(DarwinXpcWriter *w, size_t size_off, uint32_t final_count);

#endif
