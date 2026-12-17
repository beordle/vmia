#include "engine/wasm_jit/instrument.h"
#include "engine/wasm_jit/wasm_jit.h"

#include <stdlib.h>
#include <string.h>

// ---- Growable byte buffer -------------------------------------------------------------------

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
    int oom;
} Buf;

static void buf_free(Buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static int buf_reserve(Buf *b, size_t add) {
    if (b->oom) return -1;
    if (add > SIZE_MAX - b->len) {
        b->oom = 1;
        return -1;
    }
    size_t need = b->len + add;
    if (need <= b->cap) return 0;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < need) {
        if (nc > SIZE_MAX / 2) {
            nc = need;
            break;
        }
        nc *= 2;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, nc);
    if (!p) {
        b->oom = 1;
        return -1;
    }
    b->data = p;
    b->cap = nc;
    return 0;
}

static void buf_push(Buf *b, uint8_t v) {
    if (buf_reserve(b, 1) == 0) b->data[b->len++] = v;
}

static void buf_append(Buf *b, const uint8_t *src, size_t n) {
    if (n == 0) return;
    if (buf_reserve(b, n) == 0) {
        memcpy(b->data + b->len, src, n);
        b->len += n;
    }
}

static void buf_uleb(Buf *b, uint32_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v != 0) byte |= 0x80u;
        buf_push(b, byte);
    } while (v != 0);
}

static void buf_sleb(Buf *b, int32_t v) {
    for (;;) {
        uint8_t byte = (uint8_t)(v & 0x7f);
        v >>= 7;
        if ((v == 0 && (byte & 0x40) == 0) || (v == -1 && (byte & 0x40) != 0)) {
            buf_push(b, byte);
            break;
        }
        buf_push(b, (uint8_t)(byte | 0x80));
    }
}

// ---- Bounds-safe reader ---------------------------------------------------------------------

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} Rd;

static int rd_u8(Rd *r, uint8_t *out) {
    if (r->p >= r->end) return -1;
    *out = *r->p++;
    return 0;
}

static int rd_uleb(Rd *r, uint32_t *out) {
    uint32_t v = 0;
    unsigned shift = 0;
    for (;;) {
        uint8_t b;
        if (rd_u8(r, &b) != 0) return -1;
        if (shift >= 35) return -1;
        if (shift == 28 && (b & 0xf0u) != 0) return -1;
        v |= (uint32_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = v;
            return 0;
        }
        shift += 7;
    }
}

static int rd_sleb(Rd *r, int32_t *out) {
    uint32_t v = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    for (;;) {
        if (rd_u8(r, &b) != 0) return -1;
        if (shift >= 35) return -1;
        if (shift == 28 && ((b & 0x80u) != 0 || ((b & 0x78u) != 0 && (b & 0x78u) != 0x78u))) return -1;
        v |= (uint32_t)(b & 0x7fu) << shift;
        shift += 7;
        if ((b & 0x80u) == 0) break;
    }
    if (shift < 32 && (b & 0x40u)) v |= (~0u << shift);
    *out = (int32_t)v;
    return 0;
}

static int rd_sleb64_skip(Rd *r) {
    for (int i = 0; i < 10; ++i) {
        uint8_t b;
        if (rd_u8(r, &b) != 0) return -1;
        if ((b & 0x80u) == 0) return 0;
    }
    return -1;
}

static int rd_skip(Rd *r, size_t n) {
    if (n > (size_t)(r->end - r->p)) return -1;
    r->p += n;
    return 0;
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ---- WASM emit helpers ----------------------------------------------------------------------

static uint32_t val_size(uint8_t t) { return (t == WASM_VAL_I64 || t == WASM_VAL_F64) ? 8u : 4u; }

static int val_type_slot(uint8_t t) {
    switch (t) {
    case WASM_VAL_I32: return 0;
    case WASM_VAL_I64: return 1;
    case WASM_VAL_F32: return 2;
    case WASM_VAL_F64: return 3;
    default: return 0;
    }
}

static void emit_const_zero(Buf *b, uint8_t t) {
    static const uint8_t z4[4] = {0};
    static const uint8_t z8[8] = {0};
    if (t == WASM_VAL_I32) {
        buf_push(b, 0x41);
        buf_push(b, 0x00);
    } else if (t == WASM_VAL_I64) {
        buf_push(b, 0x42);
        buf_push(b, 0x00);
    } else if (t == WASM_VAL_F32) {
        buf_push(b, 0x43);
        buf_append(b, z4, 4);
    } else if (t == WASM_VAL_F64) {
        buf_push(b, 0x44);
        buf_append(b, z8, 8);
    }
}

static void emit_load(Buf *b, uint8_t t, uint32_t offset) {
    uint8_t op = (t == WASM_VAL_I32) ? 0x28 : (t == WASM_VAL_I64) ? 0x29 : (t == WASM_VAL_F32) ? 0x2a : 0x2b;
    uint32_t align = (t == WASM_VAL_I64 || t == WASM_VAL_F64) ? 3u : 2u;
    buf_push(b, op);
    buf_uleb(b, align);
    buf_uleb(b, offset);
}

static void emit_store(Buf *b, uint8_t t, uint32_t offset) {
    uint8_t op = (t == WASM_VAL_I32) ? 0x36 : (t == WASM_VAL_I64) ? 0x37 : (t == WASM_VAL_F32) ? 0x38 : 0x39;
    uint32_t align = (t == WASM_VAL_I64 || t == WASM_VAL_F64) ? 3u : 2u;
    buf_push(b, op);
    buf_uleb(b, align);
    buf_uleb(b, offset);
}

static void emit_local_get(Buf *b, uint32_t idx) {
    buf_push(b, 0x20);
    buf_uleb(b, idx);
}

static void emit_local_set(Buf *b, uint32_t idx) {
    buf_push(b, 0x21);
    buf_uleb(b, idx);
}

static void emit_global_get(Buf *b, uint32_t idx) {
    buf_push(b, 0x23);
    buf_uleb(b, idx);
}

static void emit_i32_const(Buf *b, int32_t v) {
    buf_push(b, 0x41);
    buf_sleb(b, v);
}

// ---- Instruction stepper --------------------------------------------------------------------

typedef struct {
    uint8_t op;
    size_t start;
    size_t end;
    uint32_t imm0;
    int32_t block_type;
    uint32_t site_id;
    uint8_t *spill_types;
    uint32_t spill_count;
} Instr;

static int step_instr(const uint8_t *buf, size_t len, size_t pos, Instr *out) {
    Rd r = {buf + pos, buf + len};
    uint8_t op;
    if (rd_u8(&r, &op) != 0) return -1;
    uint32_t imm0 = 0;
    int32_t bt = 0x40;

    switch (op) {
    case 0x00: case 0x01: case 0x05: case 0x0a: case 0x0b: case 0x0f:
    case 0x19: case 0x1a: case 0x1b: case 0xd1:
        break;
    case 0x02: case 0x03: case 0x04: case 0x06: {
        if (r.p >= r.end) return -1;
        uint8_t b = *r.p;
        if (b == 0x40 || b == 0x7f || b == 0x7e || b == 0x7d || b == 0x7c) {
            bt = (int32_t)b;
            r.p++;
        } else {
            if (rd_sleb(&r, &bt) != 0) return -1;
        }
        break;
    }
    case 0x07: case 0x08: case 0x09: case 0x18:
    case 0xd0: case 0xd2:
        if (rd_uleb(&r, &imm0) != 0) return -1;
        break;
    case 0x1f: { // try_table: blocktype + vec(catch)
        if (r.p >= r.end) return -1;
        uint8_t b = *r.p;
        if (b == 0x40 || b == 0x7f || b == 0x7e || b == 0x7d || b == 0x7c) {
            bt = (int32_t)b;
            r.p++;
        } else {
            if (rd_sleb(&r, &bt) != 0) return -1;
        }
        uint32_t n, tmp, tmp2;
        if (rd_uleb(&r, &n) != 0 || n > 65536) return -1;
        for (uint32_t i = 0; i < n; ++i) {
            uint8_t ck;
            if (rd_u8(&r, &ck) != 0) return -1;
            if (ck == 0 || ck == 1) {
                if (rd_uleb(&r, &tmp) != 0 || rd_uleb(&r, &tmp2) != 0) return -1;
            } else {
                if (rd_uleb(&r, &tmp) != 0) return -1;
            }
        }
        break;
    }
    case 0x0c: case 0x0d:
        if (rd_uleb(&r, &imm0) != 0) return -1;
        break;
    case 0x0e: {
        uint32_t n, tmp;
        if (rd_uleb(&r, &n) != 0 || n > 65536) return -1;
        for (uint32_t i = 0; i <= n; ++i) {
            if (rd_uleb(&r, &tmp) != 0) return -1;
        }
        break;
    }
    case 0x10:
        if (rd_uleb(&r, &imm0) != 0) return -1;
        break;
    case 0x11: {
        uint32_t tbl;
        if (rd_uleb(&r, &imm0) != 0 || rd_uleb(&r, &tbl) != 0) return -1;
        break;
    }
    case 0x1c: {
        uint32_t n;
        if (rd_uleb(&r, &n) != 0) return -1;
        if (n > 0) {
            uint8_t t;
            if (rd_u8(&r, &t) != 0) return -1;
            imm0 = t;
            if (rd_skip(&r, n - 1) != 0) return -1;
        } else {
            imm0 = WASM_VAL_I32;
        }
        break;
    }
    case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
    case 0x25: case 0x26:
    case 0x3f: case 0x40:
        if (rd_uleb(&r, &imm0) != 0) return -1;
        break;
    case 0x41: {
        int32_t tmp;
        if (rd_sleb(&r, &tmp) != 0) return -1;
        break;
    }
    case 0x42:
        if (rd_sleb64_skip(&r) != 0) return -1;
        break;
    case 0x43:
        if (rd_skip(&r, 4) != 0) return -1;
        break;
    case 0x44:
        if (rd_skip(&r, 8) != 0) return -1;
        break;
    case 0xfc: {
        uint32_t tmp, tmp2;
        if (rd_uleb(&r, &imm0) != 0) return -1;
        if (imm0 == 8 || imm0 == 10 || imm0 == 12 || imm0 == 14) {
            if (rd_uleb(&r, &tmp) != 0 || rd_uleb(&r, &tmp2) != 0) return -1;
        } else if (imm0 >= 9 && imm0 <= 17) {
            if (rd_uleb(&r, &tmp) != 0) return -1;
        }
        break;
    }
    case 0xfd: {
        uint32_t tmp, tmp2;
        if (rd_uleb(&r, &imm0) != 0) return -1;
        if (imm0 <= 11 || (imm0 >= 84 && imm0 <= 91)) {
            if (rd_uleb(&r, &tmp) != 0 || rd_uleb(&r, &tmp2) != 0) return -1;
            if (imm0 >= 84 && imm0 <= 91) {
                if (rd_skip(&r, 1) != 0) return -1;
            }
        } else if (imm0 == 12 || imm0 == 13) {
            if (rd_skip(&r, 16) != 0) return -1;
        } else if (imm0 >= 21 && imm0 <= 34) {
            if (rd_skip(&r, 1) != 0) return -1;
        }
        break;
    }
    case 0xfe: { // WebAssembly Threads / Atomics
        uint32_t tmp, tmp2;
        if (rd_uleb(&r, &imm0) != 0) return -1;
        if (imm0 == 0x03) {
            if (rd_skip(&r, 1) != 0) return -1;
        } else {
            if (rd_uleb(&r, &tmp) != 0 || rd_uleb(&r, &tmp2) != 0) return -1;
        }
        break;
    }
    default:
        if (op >= 0x28 && op <= 0x3e) {
            uint32_t tmp, tmp2;
            if (rd_uleb(&r, &tmp) != 0 || rd_uleb(&r, &tmp2) != 0) return -1;
        }
        break;
    }

    memset(out, 0, sizeof(*out));
    out->op = op;
    out->start = pos;
    out->end = (size_t)(r.p - buf);
    out->imm0 = imm0;
    out->block_type = bt;
    return 0;
}

// ---- Lightweight operand type stack ---------------------------------------------------------

typedef struct {
    uint8_t *params;
    uint32_t param_count;
    uint8_t *results;
    uint32_t result_count;
} InstType;

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} TypeStack;

static int ts_push(TypeStack *s, uint8_t t) {
    if (s->len >= s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 64;
        uint8_t *p = (uint8_t *)realloc(s->data, nc);
        if (!p) return -1;
        s->data = p;
        s->cap = nc;
    }
    s->data[s->len++] = t;
    return 0;
}

static void ts_pop(TypeStack *s, size_t n) {
    if (n >= s->len) s->len = 0;
    else s->len -= n;
}

static int apply_stack_effect(uint8_t op, uint32_t imm0, TypeStack *vs, const uint8_t *local_types,
                              uint32_t local_count, const uint8_t *global_types, uint32_t global_count,
                              const InstType *types, uint32_t type_count, const uint32_t *all_func_type_idxs,
                              uint32_t total_funcs, int *unreachable_out) {
    switch (op) {
    case 0x00: case 0x08: case 0x09: case 0x0c: case 0x0e: case 0x0f:
        *unreachable_out = 1;
        return 0;
    case 0x01:
        return 0;
    case 0x0d:
        ts_pop(vs, 1);
        return 0;
    case 0x10: {
        if (imm0 >= total_funcs) return -1;
        const InstType *ft = &types[all_func_type_idxs[imm0]];
        ts_pop(vs, ft->param_count);
        for (uint32_t i = 0; i < ft->result_count; ++i) {
            if (ts_push(vs, ft->results[i]) != 0) return -1;
        }
        return 0;
    }
    case 0x11: {
        if (imm0 >= type_count) return -1;
        const InstType *ft = &types[imm0];
        ts_pop(vs, 1u + ft->param_count);
        for (uint32_t i = 0; i < ft->result_count; ++i) {
            if (ts_push(vs, ft->results[i]) != 0) return -1;
        }
        return 0;
    }
    case 0x1a: ts_pop(vs, 1); return 0;
    case 0x1b: {
        ts_pop(vs, 1);
        uint8_t t = vs->len > 0 ? vs->data[vs->len - 1] : WASM_VAL_I32;
        ts_pop(vs, 2);
        return ts_push(vs, t);
    }
    case 0x1c: ts_pop(vs, 3); return ts_push(vs, (uint8_t)imm0);
    case 0x20: return (imm0 < local_count) ? ts_push(vs, local_types[imm0]) : -1;
    case 0x21: ts_pop(vs, 1); return 0;
    case 0x22: return 0;
    case 0x23: return (imm0 < global_count) ? ts_push(vs, global_types[imm0]) : -1;
    case 0x24: ts_pop(vs, 1); return 0;
    case 0x25: ts_pop(vs, 1); return ts_push(vs, 0x70);
    case 0x26: ts_pop(vs, 2); return 0;
    case 0xd0: case 0xd2: return ts_push(vs, 0x70);
    case 0xd1: ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I32);
    case 0xfe: {
        if (imm0 == 0x00) { ts_pop(vs, 2); return ts_push(vs, WASM_VAL_I32); }
        if (imm0 == 0x01 || imm0 == 0x02) { ts_pop(vs, 3); return ts_push(vs, WASM_VAL_I32); }
        if (imm0 == 0x03) return 0;
        if (imm0 >= 0x10 && imm0 <= 0x16) {
            ts_pop(vs, 1);
            return ts_push(vs, (imm0 == 0x11 || imm0 >= 0x14) ? WASM_VAL_I64 : WASM_VAL_I32);
        }
        if (imm0 >= 0x17 && imm0 <= 0x1d) { ts_pop(vs, 2); return 0; }
        if (imm0 >= 0x1e && imm0 <= 0x47) {
            ts_pop(vs, 2);
            return ts_push(vs, ((imm0 - 0x1e) % 7 == 1 || (imm0 - 0x1e) % 7 >= 4) ? WASM_VAL_I64 : WASM_VAL_I32);
        }
        if (imm0 >= 0x48 && imm0 <= 0x4e) {
            ts_pop(vs, 3);
            return ts_push(vs, (imm0 == 0x49 || imm0 >= 0x4c) ? WASM_VAL_I64 : WASM_VAL_I32);
        }
        return 0;
    }
    case 0x28: case 0x2c: case 0x2d: case 0x2e: case 0x2f:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I32);
    case 0x29: case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I64);
    case 0x2a: ts_pop(vs, 1); return ts_push(vs, WASM_VAL_F32);
    case 0x2b: ts_pop(vs, 1); return ts_push(vs, WASM_VAL_F64);
    case 0x36: case 0x37: case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d: case 0x3e:
        ts_pop(vs, 2); return 0;
    case 0x3f: return ts_push(vs, WASM_VAL_I32);
    case 0x40: ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I32);
    case 0x41: return ts_push(vs, WASM_VAL_I32);
    case 0x42: return ts_push(vs, WASM_VAL_I64);
    case 0x43: return ts_push(vs, WASM_VAL_F32);
    case 0x44: return ts_push(vs, WASM_VAL_F64);
    case 0x45: case 0x50: ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I32);
    case 0x46: case 0x47: case 0x48: case 0x49: case 0x4a: case 0x4b: case 0x4c: case 0x4d: case 0x4e: case 0x4f:
    case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: case 0x58: case 0x59: case 0x5a:
    case 0x5b: case 0x5c: case 0x5d: case 0x5e: case 0x5f: case 0x60:
    case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66:
        ts_pop(vs, 2); return ts_push(vs, WASM_VAL_I32);
    case 0x67: case 0x68: case 0x69: ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I32);
    case 0x6a: case 0x6b: case 0x6c: case 0x6d: case 0x6e: case 0x6f: case 0x70:
    case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77: case 0x78:
        ts_pop(vs, 2); return ts_push(vs, WASM_VAL_I32);
    case 0x79: case 0x7a: case 0x7b: ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I64);
    case 0x7c: case 0x7d: case 0x7e: case 0x7f: case 0x80: case 0x81: case 0x82:
    case 0x83: case 0x84: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8a:
        ts_pop(vs, 2); return ts_push(vs, WASM_VAL_I64);
    case 0x8b: case 0x8c: case 0x8d: case 0x8e: case 0x8f: case 0x90: case 0x91:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_F32);
    case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: case 0x98:
        ts_pop(vs, 2); return ts_push(vs, WASM_VAL_F32);
    case 0x99: case 0x9a: case 0x9b: case 0x9c: case 0x9d: case 0x9e: case 0x9f:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_F64);
    case 0xa0: case 0xa1: case 0xa2: case 0xa3: case 0xa4: case 0xa5: case 0xa6:
        ts_pop(vs, 2); return ts_push(vs, WASM_VAL_F64);
    case 0xa7: case 0xa8: case 0xa9: case 0xaa: case 0xab: case 0xbc: case 0xc0: case 0xc1:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I32);
    case 0xac: case 0xad: case 0xae: case 0xaf: case 0xb0: case 0xb1: case 0xbd: case 0xc2: case 0xc3: case 0xc4:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I64);
    case 0xb2: case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xbe:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_F32);
    case 0xb7: case 0xb8: case 0xb9: case 0xba: case 0xbb: case 0xbf:
        ts_pop(vs, 1); return ts_push(vs, WASM_VAL_F64);
    case 0xfc:
        if (imm0 <= 3) { ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I32); }
        if (imm0 <= 7) { ts_pop(vs, 1); return ts_push(vs, WASM_VAL_I64); }
        if (imm0 == 8 || imm0 == 10 || imm0 == 11) { ts_pop(vs, 3); return 0; }
        return 0;
    default:
        return 0;
    }
}

// ---- Small site-ID set (dynamic sorted unique array) ----------------------------------------

typedef struct {
    uint32_t *ids;
    uint32_t len;
    uint32_t cap;
} SiteSet;

static int siteset_add(SiteSet *s, uint32_t id) {
    for (uint32_t i = 0; i < s->len; ++i) {
        if (s->ids[i] == id) return 0;
    }
    if (s->len >= s->cap) {
        uint32_t nc = s->cap ? s->cap * 2 : 8;
        uint32_t *p = (uint32_t *)realloc(s->ids, nc * sizeof(uint32_t));
        if (!p) return -1;
        s->ids = p;
        s->cap = nc;
    }
    s->ids[s->len++] = id;
    return 0;
}

static void emit_site_in_set(Buf *out, uint32_t site_local, const SiteSet *ss) {
    if (!ss || ss->len == 0) {
        emit_i32_const(out, 0);
        return;
    }
    for (uint32_t i = 0; i < ss->len; ++i) {
        emit_local_get(out, site_local);
        emit_i32_const(out, (int32_t)ss->ids[i]);
        buf_push(out, 0x46); // i32.eq
        if (i > 0) buf_push(out, 0x72); // i32.or
    }
}

// ---- Global shifting helpers ----------------------------------------------------------------

static int shift_global_refs_in_code(const uint8_t *buf, size_t body_start, size_t body_end, uint32_t min_idx,
                                     Buf *out) {
    Rd r = {buf + body_start, buf + body_end};
    uint32_t lc;
    if (rd_uleb(&r, &lc) != 0) return -1;
    for (uint32_t i = 0; i < lc; ++i) {
        uint32_t cnt;
        uint8_t t;
        if (rd_uleb(&r, &cnt) != 0 || rd_u8(&r, &t) != 0) return -1;
    }
    size_t code_start = (size_t)(r.p - buf);
    if (code_start >= body_end || buf[body_end - 1] != 0x0b) return -1;
    buf_append(out, buf + body_start, code_start - body_start);

    size_t p = code_start;
    size_t end = body_end - 1;
    while (p < end) {
        Instr st;
        if (step_instr(buf, end, p, &st) != 0) return -1;
        if ((st.op == 0x23 || st.op == 0x24) && st.imm0 >= min_idx) {
            buf_push(out, st.op);
            buf_uleb(out, st.imm0 + 1);
        } else {
            buf_append(out, buf + st.start, st.end - st.start);
        }
        p = st.end;
    }
    buf_push(out, 0x0b);
    return out->oom ? -1 : 0;
}

static int shift_global_refs_in_export(const uint8_t *buf, size_t data_start, size_t data_end, uint32_t min_idx,
                                       Buf *out) {
    Rd r = {buf + data_start, buf + data_end};
    uint32_t n;
    if (rd_uleb(&r, &n) != 0) return -1;
    Buf body = {0};
    buf_uleb(&body, n);
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t slen, idx;
        uint8_t kind;
        if (rd_uleb(&r, &slen) != 0 || slen > (size_t)(r.end - r.p)) {
            buf_free(&body);
            return -1;
        }
        buf_uleb(&body, slen);
        buf_append(&body, r.p, slen);
        r.p += slen;
        if (rd_u8(&r, &kind) != 0 || rd_uleb(&r, &idx) != 0) {
            buf_free(&body);
            return -1;
        }
        buf_push(&body, kind);
        buf_uleb(&body, (kind == 3 && idx >= min_idx) ? idx + 1 : idx);
    }
    buf_push(out, 7);
    buf_uleb(out, (uint32_t)body.len);
    buf_append(out, body.data, body.len);
    buf_free(&body);
    return out->oom ? -1 : 0;
}

static int add_global_import(const uint8_t *buf, size_t data_start, size_t data_end, Buf *out) {
    static const uint8_t entry[] = {
        4, 'v', 'm', 'i', 'a',
        12, '_', '_', 'a', 's', 'y', 'n', 'c', '_', 'b', 'a', 's', 'e',
        0x03, WASM_VAL_I32, 0x01,
    };
    Rd r = {buf + data_start, buf + data_end};
    uint32_t old_count;
    if (rd_uleb(&r, &old_count) != 0 || old_count >= 65536) return -1;
    size_t body_len = (size_t)(r.end - r.p);
    Buf cnt = {0};
    buf_uleb(&cnt, old_count + 1);
    size_t new_data_len = cnt.len + body_len + sizeof(entry);
    buf_push(out, 2);
    buf_uleb(out, (uint32_t)new_data_len);
    buf_append(out, cnt.data, cnt.len);
    buf_append(out, r.p, body_len);
    buf_append(out, entry, sizeof(entry));
    buf_free(&cnt);
    return out->oom ? -1 : 0;
}

// ---- Tainted function body rewriter ---------------------------------------------------------

typedef struct {
    uint32_t count;
    uint8_t type;
} LocalDecl;

typedef struct {
    size_t instr_idx;
    uint8_t op;
    int in_else;
} AnalysisBlock;

typedef struct {
    size_t base_depth;
    int32_t block_type;
    int outer_unreachable;
} StackFrame;

typedef struct {
    uint8_t op;
    uint8_t result_type; // 0 for void, or WASM_VAL_* for single-result block/loop/if
    int has_sites;
    int guard_open;
    uint32_t *spill_assign;
    uint32_t spill_count;
} CtrlEntry;

static uint8_t block_single_result(int32_t bt) {
    if (bt == WASM_VAL_I32 || bt == WASM_VAL_I64 || bt == WASM_VAL_F32 || bt == WASM_VAL_F64) return (uint8_t)bt;
    return 0;
}

static void emit_open_guard(Buf *out, CtrlEntry *ctrl, size_t ctrl_len, int *top_guard_open, uint32_t site_local) {
    if (ctrl_len > 0) {
        if (!ctrl[ctrl_len - 1].guard_open) {
            emit_local_get(out, site_local);
            buf_push(out, 0x45); // i32.eqz
            buf_push(out, 0x04);
            buf_push(out, 0x40);
            ctrl[ctrl_len - 1].guard_open = 1;
        }
    } else if (!*top_guard_open) {
        emit_local_get(out, site_local);
        buf_push(out, 0x45);
        buf_push(out, 0x04);
        buf_push(out, 0x40);
        *top_guard_open = 1;
    }
}

static void emit_close_guard(Buf *out, CtrlEntry *ctrl, size_t ctrl_len, int *top_guard_open) {
    if (ctrl_len > 0) {
        if (ctrl[ctrl_len - 1].guard_open) {
            buf_push(out, 0x0b);
            ctrl[ctrl_len - 1].guard_open = 0;
        }
    } else if (*top_guard_open) {
        buf_push(out, 0x0b);
        *top_guard_open = 0;
    }
}

static uint32_t adjust_branch_depth(uint32_t depth, const CtrlEntry *ctrl, size_t ctrl_len, int top_guard_open) {
    uint32_t extra = 0;
    for (uint32_t d = 0; d <= depth; ++d) {
        if (d < ctrl_len) {
            if (ctrl[ctrl_len - 1 - d].guard_open) ++extra;
        } else if (top_guard_open) {
            ++extra;
        }
    }
    return depth + extra;
}

static int in_pure_block(const CtrlEntry *ctrl, size_t ctrl_len) {
    for (size_t i = 0; i < ctrl_len; ++i) {
        if (!ctrl[i].has_sites) return 1;
    }
    return 0;
}

// Whether two type section entries are the same signature to call_indirect.
static int inst_type_equal(const InstType *a, const InstType *b) {
    return a->param_count == b->param_count && a->result_count == b->result_count &&
           (!a->param_count || memcmp(a->params, b->params, a->param_count) == 0) &&
           (!a->result_count || memcmp(a->results, b->results, a->result_count) == 0);
}

// The type of what a suspendable site calls: its callee's, or a call_indirect's own.
static const InstType *site_callee(const Instr *ins, const InstType *types, const uint32_t *all_func_type_idxs) {
    return ins->op == 0x11 ? &types[ins->imm0] : &types[all_func_type_idxs[ins->imm0]];
}

static int rewrite_func_body(const uint8_t *buf, size_t body_start, size_t body_end, const InstType *ft,
                             const InstType *types, uint32_t type_count, const uint32_t *all_func_type_idxs,
                             uint32_t total_funcs, const uint8_t *global_types, uint32_t global_count,
                             const uint8_t *tainted, const uint8_t *suspend_types, int indirect_all,
                             int32_t syscall_func_idx, uint32_t async_global_idx, Buf *out) {
    int rc = -1;
    LocalDecl *orig_locals = NULL;
    uint32_t orig_decl_count = 0;
    uint8_t *all_local_types = NULL;
    uint32_t orig_local_total = 0;
    Instr *instrs = NULL;
    size_t instr_count = 0, instr_cap = 0;
    SiteSet *block_sites = NULL;
    SiteSet *else_sites = NULL;
    AnalysisBlock *ab_stack = NULL;
    StackFrame *sf_stack = NULL;
    TypeStack vs = {0};
    uint8_t *saved_local_types = NULL;
    uint32_t *spill_pools[4] = {NULL, NULL, NULL, NULL};
    uint32_t *arg_pools[4] = {NULL, NULL, NULL, NULL};
    CtrlEntry *ctrl = NULL;
    size_t ctrl_len = 0, ctrl_cap = 0;

    Rd r = {buf + body_start, buf + body_end};
    if (rd_uleb(&r, &orig_decl_count) != 0 || orig_decl_count > 65536) goto cleanup;
    orig_locals = (LocalDecl *)calloc(orig_decl_count ? orig_decl_count : 1, sizeof(*orig_locals));
    if (!orig_locals) goto cleanup;

    orig_local_total = ft->param_count;
    for (uint32_t i = 0; i < orig_decl_count; ++i) {
        uint32_t cnt;
        uint8_t t;
        if (rd_uleb(&r, &cnt) != 0 || rd_u8(&r, &t) != 0) goto cleanup;
        if (cnt > 65536 || orig_local_total > 65536 - cnt) goto cleanup;
        orig_locals[i].count = cnt;
        orig_locals[i].type = t;
        orig_local_total += cnt;
    }

    all_local_types = (uint8_t *)malloc(orig_local_total ? orig_local_total : 1);
    if (!all_local_types) goto cleanup;
    if (ft->param_count) memcpy(all_local_types, ft->params, ft->param_count);
    {
        uint32_t at = ft->param_count;
        for (uint32_t i = 0; i < orig_decl_count; ++i) {
            memset(all_local_types + at, orig_locals[i].type, orig_locals[i].count);
            at += orig_locals[i].count;
        }
    }

    size_t code_start = (size_t)(r.p - buf);
    if (code_start >= body_end || buf[body_end - 1] != 0x0b) goto cleanup;
    size_t code_end = body_end - 1;

    uint32_t site_count = 0;
    uint32_t indirect_sites = 0;
    int has_eh = 0;
    size_t p = code_start;
    while (p < code_end) {
        if (instr_count >= instr_cap) {
            size_t nc = instr_cap ? instr_cap * 2 : 64;
            Instr *ni = (Instr *)realloc(instrs, nc * sizeof(Instr));
            if (!ni) goto cleanup;
            instrs = ni;
            instr_cap = nc;
        }
        Instr ins;
        if (step_instr(buf, code_end, p, &ins) != 0) goto cleanup;
        if (ins.op == 0x06 || ins.op == 0x08 || ins.op == 0x0a || ins.op == 0x1f) has_eh = 1;
        if (ins.op == 0x10 && ins.imm0 < total_funcs && tainted[ins.imm0]) {
            ins.site_id = ++site_count;
        } else if (ins.op == 0x11 && ins.imm0 < type_count && (indirect_all || suspend_types[ins.imm0])) {
            ins.site_id = ++site_count;
            ++indirect_sites;
        }
        instrs[instr_count++] = ins;
        p = ins.end;
    }

    if (site_count == 0 || has_eh) {
        buf_append(out, buf + body_start, body_end - body_start);
        rc = out->oom ? -1 : 0;
        goto cleanup;
    }

    block_sites = (SiteSet *)calloc(instr_count, sizeof(SiteSet));
    else_sites = (SiteSet *)calloc(instr_count, sizeof(SiteSet));
    ab_stack = (AnalysisBlock *)calloc(instr_count + 1, sizeof(AnalysisBlock));
    sf_stack = (StackFrame *)calloc(instr_count + 1, sizeof(StackFrame));
    if (!block_sites || !else_sites || !ab_stack || !sf_stack) goto cleanup;

    // Pass 2a: track block nesting & which sites lie inside each block
    size_t ab_len = 0, sf_len = 0;
    for (size_t i = 0; i < instr_count; ++i) {
        Instr *ins = &instrs[i];
        if (ins->op == 0x02 || ins->op == 0x03 || ins->op == 0x04) {
            ab_stack[ab_len].instr_idx = i;
            ab_stack[ab_len].op = ins->op;
            ab_stack[ab_len].in_else = 0;
            ++ab_len;
        } else if (ins->op == 0x05) {
            if (ab_len == 0 || ab_stack[ab_len - 1].op != 0x04) goto cleanup;
            ab_stack[ab_len - 1].in_else = 1;
        } else if (ins->op == 0x0b) {
            if (ab_len == 0) goto cleanup;
            --ab_len;
        } else if (ins->site_id) {
            for (size_t b = 0; b < ab_len; ++b) {
                SiteSet *dst = ab_stack[b].in_else ? &else_sites[ab_stack[b].instr_idx]
                                                   : &block_sites[ab_stack[b].instr_idx];
                if (siteset_add(dst, ins->site_id) != 0) goto cleanup;
            }
        }
    }
    if (ab_len != 0) goto cleanup;

    // Pass 2b: simulate operand type stack and compute non-aliasing spill pools for both
    // block/loop/if entries with sites and suspendable call sites.
    int unreachable = 0;
    uint32_t active_spill[4] = {0, 0, 0, 0};
    uint32_t max_spill[4] = {0, 0, 0, 0};
    uint32_t max_arg[4] = {0, 0, 0, 0};
    size_t *spill_base_stack = (size_t *)calloc(instr_count + 1, sizeof(size_t));
    size_t *block_spill_idx = (size_t *)calloc(instr_count + 1, sizeof(size_t));
    if (!spill_base_stack || !block_spill_idx) {
        free(spill_base_stack);
        free(block_spill_idx);
        goto cleanup;
    }
    size_t cur_spill_base = 0;

    for (size_t i = 0; i < instr_count; ++i) {
        Instr *ins = &instrs[i];
        if (ins->op == 0x02 || ins->op == 0x03 || ins->op == 0x04) {
            if (ins->op == 0x04 && !unreachable) ts_pop(&vs, 1);
            int hs = (block_sites[i].len > 0 || else_sites[i].len > 0);
            spill_base_stack[sf_len] = cur_spill_base;
            block_spill_idx[sf_len] = i;
            if (hs && !unreachable && vs.len > cur_spill_base) {
                uint32_t sc = (uint32_t)(vs.len - cur_spill_base);
                ins->spill_count = sc;
                ins->spill_types = (uint8_t *)malloc(sc);
                if (!ins->spill_types) {
                    free(spill_base_stack);
                    free(block_spill_idx);
                    goto cleanup;
                }
                memcpy(ins->spill_types, vs.data + cur_spill_base, sc);
                for (uint32_t k = 0; k < sc; ++k) {
                    int s = val_type_slot(ins->spill_types[k]);
                    active_spill[s]++;
                    if (active_spill[s] > max_spill[s]) max_spill[s] = active_spill[s];
                }
            }
            if (hs) cur_spill_base = vs.len;
            sf_stack[sf_len].base_depth = vs.len;
            sf_stack[sf_len].block_type = ins->block_type;
            sf_stack[sf_len].outer_unreachable = unreachable;
            ++sf_len;
        } else if (ins->op == 0x05) {
            vs.len = sf_stack[sf_len - 1].base_depth;
            unreachable = sf_stack[sf_len - 1].outer_unreachable;
        } else if (ins->op == 0x0b) {
            --sf_len;
            StackFrame sf = sf_stack[sf_len];
            size_t bi = block_spill_idx[sf_len];
            for (uint32_t k = 0; k < instrs[bi].spill_count; ++k) {
                active_spill[val_type_slot(instrs[bi].spill_types[k])]--;
            }
            cur_spill_base = spill_base_stack[sf_len];
            vs.len = sf.base_depth;
            if (sf.block_type == 0x7f || sf.block_type == 0x7e || sf.block_type == 0x7d || sf.block_type == 0x7c) {
                if (ts_push(&vs, (uint8_t)sf.block_type) != 0) {
                    free(spill_base_stack);
                    free(block_spill_idx);
                    goto cleanup;
                }
            } else if (sf.block_type != 0x40 && sf.block_type >= 0 && (uint32_t)sf.block_type < type_count) {
                const InstType *bt = &types[sf.block_type];
                for (uint32_t k = 0; k < bt->result_count; ++k) {
                    if (ts_push(&vs, bt->results[k]) != 0) {
                        free(spill_base_stack);
                        free(block_spill_idx);
                        goto cleanup;
                    }
                }
            }
            unreachable = sf.outer_unreachable;
        } else {
            if (ins->site_id) {
                const InstType *callee = site_callee(ins, types, all_func_type_idxs);
                // A call_indirect also pops its target.
                uint32_t operands = callee->param_count + (ins->op == 0x11 ? 1u : 0u);
                uint32_t spill_cnt = (!unreachable && vs.len > cur_spill_base + operands)
                                         ? (uint32_t)(vs.len - cur_spill_base - operands)
                                         : 0u;
                ins->spill_count = spill_cnt;
                if (spill_cnt > 0) {
                    ins->spill_types = (uint8_t *)malloc(spill_cnt);
                    if (!ins->spill_types) {
                        free(spill_base_stack);
                        free(block_spill_idx);
                        goto cleanup;
                    }
                    memcpy(ins->spill_types, vs.data + cur_spill_base, spill_cnt);
                    uint32_t sc[4] = {0, 0, 0, 0};
                    for (uint32_t k = 0; k < spill_cnt; ++k) sc[val_type_slot(ins->spill_types[k])]++;
                    for (int t = 0; t < 4; ++t) {
                        if (active_spill[t] + sc[t] > max_spill[t]) max_spill[t] = active_spill[t] + sc[t];
                    }
                    uint32_t ac[4] = {0, 0, 0, 0};
                    for (uint32_t k = 0; k < callee->param_count; ++k) ac[val_type_slot(callee->params[k])]++;
                    for (int t = 0; t < 4; ++t) {
                        if (ac[t] > max_arg[t]) max_arg[t] = ac[t];
                    }
                }
            }
            if (!unreachable) {
                if (apply_stack_effect(ins->op, ins->imm0, &vs, all_local_types, orig_local_total, global_types,
                                       global_count, types, type_count, all_func_type_idxs, total_funcs,
                                       &unreachable) != 0) {
                    free(spill_base_stack);
                    free(block_spill_idx);
                    goto cleanup;
                }
            }
        }
    }
    free(spill_base_stack);
    free(block_spill_idx);

    static const uint8_t k_vtypes[4] = {WASM_VAL_I32, WASM_VAL_I64, WASM_VAL_F32, WASM_VAL_F64};
    // The target of the call_indirect being made is saved with the frame, for its rewind.
    uint32_t spill_total = max_spill[0] + max_spill[1] + max_spill[2] + max_spill[3];
    uint32_t target_local = orig_local_total + spill_total;
    uint32_t saved_local_count = target_local + (indirect_sites ? 1u : 0u);
    saved_local_types = (uint8_t *)malloc(saved_local_count ? saved_local_count : 1);
    if (!saved_local_types) goto cleanup;
    if (orig_local_total) memcpy(saved_local_types, all_local_types, orig_local_total);
    {
        uint32_t at = orig_local_total;
        for (int t = 0; t < 4; ++t) {
            if (max_spill[t] > 0) {
                spill_pools[t] = (uint32_t *)malloc(max_spill[t] * sizeof(uint32_t));
                if (!spill_pools[t]) goto cleanup;
                for (uint32_t k = 0; k < max_spill[t]; ++k) {
                    spill_pools[t][k] = at;
                    saved_local_types[at++] = k_vtypes[t];
                }
            }
        }
        if (indirect_sites) saved_local_types[at++] = WASM_VAL_I32;
    }

    uint32_t next_extra = saved_local_count;
    uint32_t site_local = next_extra++;
    uint32_t sp_local = next_extra++;
    uint32_t ret_locals[4];
    ret_locals[0] = next_extra++;
    ret_locals[1] = next_extra++;
    ret_locals[2] = next_extra++;
    ret_locals[3] = next_extra++;
    for (int t = 0; t < 4; ++t) {
        if (max_arg[t] > 0) {
            arg_pools[t] = (uint32_t *)malloc(max_arg[t] * sizeof(uint32_t));
            if (!arg_pools[t]) goto cleanup;
            for (uint32_t k = 0; k < max_arg[t]; ++k) arg_pools[t][k] = next_extra++;
        }
    }

    // Emit local declarations
    LocalDecl extra_decls[13];
    uint32_t extra_decl_count = 0;
    for (int t = 0; t < 4; ++t) {
        if (max_spill[t] > 0) {
            extra_decls[extra_decl_count].count = max_spill[t];
            extra_decls[extra_decl_count].type = k_vtypes[t];
            ++extra_decl_count;
        }
    }
    if (indirect_sites) {
        extra_decls[extra_decl_count].count = 1; // target_local
        extra_decls[extra_decl_count].type = WASM_VAL_I32;
        ++extra_decl_count;
    }
    extra_decls[extra_decl_count].count = 3;
    extra_decls[extra_decl_count].type = WASM_VAL_I32;
    ++extra_decl_count;
    extra_decls[extra_decl_count].count = 1;
    extra_decls[extra_decl_count].type = WASM_VAL_I64;
    ++extra_decl_count;
    extra_decls[extra_decl_count].count = 1;
    extra_decls[extra_decl_count].type = WASM_VAL_F32;
    ++extra_decl_count;
    extra_decls[extra_decl_count].count = 1;
    extra_decls[extra_decl_count].type = WASM_VAL_F64;
    ++extra_decl_count;
    for (int t = 0; t < 4; ++t) {
        if (max_arg[t] > 0) {
            extra_decls[extra_decl_count].count = max_arg[t];
            extra_decls[extra_decl_count].type = k_vtypes[t];
            ++extra_decl_count;
        }
    }

    buf_uleb(out, orig_decl_count + extra_decl_count);
    for (uint32_t i = 0; i < orig_decl_count; ++i) {
        buf_uleb(out, orig_locals[i].count);
        buf_push(out, orig_locals[i].type);
    }
    for (uint32_t i = 0; i < extra_decl_count; ++i) {
        buf_uleb(out, extra_decls[i].count);
        buf_push(out, extra_decls[i].type);
    }

    // Prologue: pop saved frame when REWINDING (state == 2)
    {
        uint32_t total_frame_bytes = 4;
        for (uint32_t li = 0; li < saved_local_count; ++li) total_frame_bytes += val_size(saved_local_types[li]);
        emit_global_get(out, async_global_idx);
        emit_load(out, WASM_VAL_I32, 0);
        emit_i32_const(out, 2);
        buf_push(out, 0x46);
        buf_push(out, 0x04);
        buf_push(out, 0x40);
        emit_global_get(out, async_global_idx);
        emit_load(out, WASM_VAL_I32, 4);
        emit_i32_const(out, (int32_t)total_frame_bytes);
        buf_push(out, 0x6b); // i32.sub
        emit_local_set(out, sp_local);
        emit_global_get(out, async_global_idx);
        emit_local_get(out, sp_local);
        emit_store(out, WASM_VAL_I32, 4);
        uint32_t off = 0;
        for (uint32_t li = 0; li < saved_local_count; ++li) {
            uint8_t t = saved_local_types[li];
            emit_local_get(out, sp_local);
            emit_load(out, t, off);
            emit_local_set(out, li);
            off += val_size(t);
        }
        emit_local_get(out, sp_local);
        emit_load(out, WASM_VAL_I32, off);
        emit_local_set(out, site_local);
        buf_push(out, 0x0b);
    }

    int top_guard_open = 0;
    uint32_t emit_spill_used[4] = {0, 0, 0, 0};
    ctrl_cap = instr_count + 1;
    ctrl = (CtrlEntry *)calloc(ctrl_cap, sizeof(CtrlEntry));
    if (!ctrl) goto cleanup;

    for (size_t i = 0; i < instr_count; ++i) {
        const Instr *ins = &instrs[i];
        int has_sites = (ins->op == 0x02 || ins->op == 0x03 || ins->op == 0x04) &&
                        (block_sites[i].len > 0 || else_sites[i].len > 0);

        if (ins->op == 0x04 && has_sites) {
            int was_open = ctrl_len ? ctrl[ctrl_len - 1].guard_open : top_guard_open;
            emit_local_set(out, ret_locals[0]);
            uint32_t *bsp = NULL;
            if (ins->spill_count > 0) {
                bsp = (uint32_t *)malloc(ins->spill_count * sizeof(uint32_t));
                if (!bsp) goto cleanup;
                for (uint32_t k = 0; k < ins->spill_count; ++k) {
                    int s = val_type_slot(ins->spill_types[k]);
                    bsp[k] = spill_pools[s][emit_spill_used[s]++];
                }
                if (was_open) {
                    for (uint32_t k = ins->spill_count; k > 0; --k) emit_local_set(out, bsp[k - 1]);
                } else {
                    for (uint32_t k = ins->spill_count; k > 0; --k) {
                        uint8_t t = ins->spill_types[k - 1];
                        uint32_t tmp = (t == WASM_VAL_I32) ? sp_local : ret_locals[val_type_slot(t)];
                        emit_local_set(out, tmp);
                        emit_local_get(out, site_local);
                        buf_push(out, 0x45);
                        buf_push(out, 0x04);
                        buf_push(out, 0x40);
                        emit_local_get(out, tmp);
                        emit_local_set(out, bsp[k - 1]);
                        buf_push(out, 0x0b);
                    }
                }
            }
            emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);
            emit_local_get(out, site_local);
            buf_push(out, 0x45);
            buf_push(out, 0x04);
            buf_push(out, WASM_VAL_I32);
            emit_local_get(out, ret_locals[0]);
            buf_push(out, 0x05);
            emit_site_in_set(out, site_local, &block_sites[i]);
            buf_push(out, 0x0b);
            buf_append(out, buf + ins->start, ins->end - ins->start);
            ctrl[ctrl_len].op = 0x04;
            ctrl[ctrl_len].result_type = block_single_result(ins->block_type);
            ctrl[ctrl_len].has_sites = 1;
            ctrl[ctrl_len].guard_open = 0;
            ctrl[ctrl_len].spill_assign = bsp;
            ctrl[ctrl_len].spill_count = ins->spill_count;
            ++ctrl_len;
            continue;
        }

        if ((ins->op == 0x02 || ins->op == 0x03) && has_sites) {
            int was_open = ctrl_len ? ctrl[ctrl_len - 1].guard_open : top_guard_open;
            uint32_t *bsp = NULL;
            if (ins->spill_count > 0) {
                bsp = (uint32_t *)malloc(ins->spill_count * sizeof(uint32_t));
                if (!bsp) goto cleanup;
                for (uint32_t k = 0; k < ins->spill_count; ++k) {
                    int s = val_type_slot(ins->spill_types[k]);
                    bsp[k] = spill_pools[s][emit_spill_used[s]++];
                }
                if (was_open) {
                    for (uint32_t k = ins->spill_count; k > 0; --k) emit_local_set(out, bsp[k - 1]);
                } else {
                    for (uint32_t k = ins->spill_count; k > 0; --k) {
                        uint8_t t = ins->spill_types[k - 1];
                        uint32_t tmp = (t == WASM_VAL_I32) ? sp_local : ret_locals[val_type_slot(t)];
                        emit_local_set(out, tmp);
                        emit_local_get(out, site_local);
                        buf_push(out, 0x45);
                        buf_push(out, 0x04);
                        buf_push(out, 0x40);
                        emit_local_get(out, tmp);
                        emit_local_set(out, bsp[k - 1]);
                        buf_push(out, 0x0b);
                    }
                }
            }
            emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);
            buf_append(out, buf + ins->start, ins->end - ins->start);
            ctrl[ctrl_len].op = ins->op;
            ctrl[ctrl_len].result_type = block_single_result(ins->block_type);
            ctrl[ctrl_len].has_sites = 1;
            ctrl[ctrl_len].guard_open = 0;
            ctrl[ctrl_len].spill_assign = bsp;
            ctrl[ctrl_len].spill_count = ins->spill_count;
            ++ctrl_len;
            continue;
        }

        if (ins->op == 0x02 || ins->op == 0x03 || ins->op == 0x04) {
            if (!in_pure_block(ctrl, ctrl_len)) emit_open_guard(out, ctrl, ctrl_len, &top_guard_open, site_local);
            buf_append(out, buf + ins->start, ins->end - ins->start);
            ctrl[ctrl_len].op = ins->op;
            ctrl[ctrl_len].result_type = 0;
            ctrl[ctrl_len].has_sites = 0;
            ctrl[ctrl_len].guard_open = 0;
            ctrl[ctrl_len].spill_assign = NULL;
            ctrl[ctrl_len].spill_count = 0;
            ++ctrl_len;
            continue;
        }

        if (ins->op == 0x05) {
            if (ctrl_len == 0) goto cleanup;
            CtrlEntry *top = &ctrl[ctrl_len - 1];
            if (top->has_sites) {
                if (top->result_type && top->guard_open) {
                    uint32_t rh = ret_locals[val_type_slot(top->result_type)];
                    emit_local_set(out, rh);
                    emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);
                    emit_local_get(out, rh);
                } else {
                    emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);
                    if (top->result_type) emit_const_zero(out, top->result_type);
                }
            }
            buf_push(out, 0x05);
            continue;
        }

        if (ins->op == 0x0b) {
            if (ctrl_len == 0) goto cleanup;
            CtrlEntry top = ctrl[ctrl_len - 1];
            if (top.has_sites) {
                if (top.result_type && top.guard_open) {
                    uint32_t rh = ret_locals[val_type_slot(top.result_type)];
                    emit_local_set(out, rh);
                    emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);
                    emit_local_get(out, rh);
                } else {
                    emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);
                    if (top.result_type) emit_const_zero(out, top.result_type);
                }
            }
            buf_push(out, 0x0b);
            --ctrl_len;
            if (top.spill_count > 0) {
                if (top.result_type) emit_local_set(out, ret_locals[val_type_slot(top.result_type)]);
                emit_open_guard(out, ctrl, ctrl_len, &top_guard_open, site_local);
                for (uint32_t k = 0; k < top.spill_count; ++k) {
                    emit_local_get(out, top.spill_assign[k]);
                    int s = val_type_slot(saved_local_types[top.spill_assign[k]]);
                    emit_spill_used[s]--;
                }
                if (top.result_type) emit_local_get(out, ret_locals[val_type_slot(top.result_type)]);
                free(top.spill_assign);
            }
            continue;
        }

        if (ins->site_id) {
            emit_open_guard(out, ctrl, ctrl_len, &top_guard_open, site_local);
            int indirect = ins->op == 0x11;
            const InstType *callee = site_callee(ins, types, all_func_type_idxs);
            int has_ret = (callee->result_count == 1);
            uint8_t ret_type = has_ret ? callee->results[0] : 0;
            if (indirect) emit_local_set(out, target_local); // the target is on top of the arguments

            uint32_t *spill_assign = NULL;
            if (ins->spill_count > 0) {
                spill_assign = (uint32_t *)malloc(ins->spill_count * sizeof(uint32_t));
                uint32_t *arg_assign = callee->param_count
                                           ? (uint32_t *)malloc(callee->param_count * sizeof(uint32_t))
                                           : NULL;
                if (!spill_assign || (callee->param_count && !arg_assign)) {
                    free(spill_assign);
                    free(arg_assign);
                    goto cleanup;
                }
                uint32_t used[4] = {emit_spill_used[0], emit_spill_used[1], emit_spill_used[2], emit_spill_used[3]};
                for (uint32_t k = 0; k < ins->spill_count; ++k) {
                    int s = val_type_slot(ins->spill_types[k]);
                    spill_assign[k] = spill_pools[s][used[s]++];
                }
                uint32_t a_used[4] = {0, 0, 0, 0};
                for (uint32_t k = 0; k < callee->param_count; ++k) {
                    int s = val_type_slot(callee->params[k]);
                    arg_assign[k] = arg_pools[s][a_used[s]++];
                }
                for (uint32_t k = callee->param_count; k > 0; --k) emit_local_set(out, arg_assign[k - 1]);
                for (uint32_t k = ins->spill_count; k > 0; --k) emit_local_set(out, spill_assign[k - 1]);
                for (uint32_t k = 0; k < callee->param_count; ++k) emit_local_get(out, arg_assign[k]);
                free(arg_assign);
            }
            if (indirect) emit_local_get(out, target_local);

            // Normal call inside open guard
            buf_append(out, buf + ins->start, ins->end - ins->start);
            if (has_ret) emit_local_set(out, ret_locals[val_type_slot(ret_type)]);
            emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);

            // Rewind path for this site_id
            emit_local_get(out, site_local);
            emit_i32_const(out, (int32_t)ins->site_id);
            buf_push(out, 0x46);
            buf_push(out, 0x04);
            buf_push(out, 0x40);
            if (!indirect && syscall_func_idx >= 0 && (int32_t)ins->imm0 == syscall_func_idx) {
                emit_global_get(out, async_global_idx);
                emit_i32_const(out, 0);
                emit_store(out, WASM_VAL_I32, 0);
                emit_i32_const(out, 0);
                emit_local_set(out, site_local);
                if (has_ret) {
                    emit_global_get(out, async_global_idx);
                    emit_load(out, ret_type, 8);
                    emit_local_set(out, ret_locals[val_type_slot(ret_type)]);
                }
            } else {
                emit_i32_const(out, 0);
                emit_local_set(out, site_local);
                for (uint32_t k = 0; k < callee->param_count; ++k) emit_const_zero(out, callee->params[k]);
                if (indirect) emit_local_get(out, target_local);
                buf_append(out, buf + ins->start, ins->end - ins->start);
                if (has_ret) emit_local_set(out, ret_locals[val_type_slot(ret_type)]);
            }
            buf_push(out, 0x0b);

            // Unwind return check
            {
                emit_global_get(out, async_global_idx);
                emit_load(out, WASM_VAL_I32, 0);
                emit_i32_const(out, 1);
                buf_push(out, 0x46);
                buf_push(out, 0x04);
                buf_push(out, 0x40);
                emit_global_get(out, async_global_idx);
                emit_load(out, WASM_VAL_I32, 4);
                emit_local_set(out, sp_local);
                uint32_t off = 0;
                for (uint32_t li = 0; li < saved_local_count; ++li) {
                    uint8_t t = saved_local_types[li];
                    emit_local_get(out, sp_local);
                    emit_local_get(out, li);
                    emit_store(out, t, off);
                    off += val_size(t);
                }
                emit_local_get(out, sp_local);
                emit_i32_const(out, (int32_t)ins->site_id);
                emit_store(out, WASM_VAL_I32, off);
                off += 4;
                emit_global_get(out, async_global_idx);
                emit_local_get(out, sp_local);
                emit_i32_const(out, (int32_t)off);
                buf_push(out, 0x6a); // i32.add
                emit_store(out, WASM_VAL_I32, 4);
                for (uint32_t k = 0; k < ft->result_count; ++k) emit_const_zero(out, ft->results[k]);
                buf_push(out, 0x0f); // return
                buf_push(out, 0x0b); // end if
            }

            // Re-open guard, restore spilled values and push call result
            emit_open_guard(out, ctrl, ctrl_len, &top_guard_open, site_local);
            for (uint32_t k = 0; k < ins->spill_count; ++k) emit_local_get(out, spill_assign[k]);
            free(spill_assign);
            if (has_ret) emit_local_get(out, ret_locals[val_type_slot(ret_type)]);
            continue;
        }

        if (!in_pure_block(ctrl, ctrl_len)) emit_open_guard(out, ctrl, ctrl_len, &top_guard_open, site_local);
        if (ins->op == 0x0c || ins->op == 0x0d) {
            Rd br = {buf + ins->start + 1, buf + ins->end};
            uint32_t depth;
            if (rd_uleb(&br, &depth) != 0) goto cleanup;
            buf_push(out, ins->op);
            buf_uleb(out, adjust_branch_depth(depth, ctrl, ctrl_len, top_guard_open));
            continue;
        }
        if (ins->op == 0x0e) {
            Rd br = {buf + ins->start + 1, buf + ins->end};
            uint32_t cnt;
            if (rd_uleb(&br, &cnt) != 0) goto cleanup;
            buf_push(out, 0x0e);
            buf_uleb(out, cnt);
            for (uint32_t t = 0; t <= cnt; ++t) {
                uint32_t d;
                if (rd_uleb(&br, &d) != 0) goto cleanup;
                buf_uleb(out, adjust_branch_depth(d, ctrl, ctrl_len, top_guard_open));
            }
            continue;
        }
        buf_append(out, buf + ins->start, ins->end - ins->start);
    }

    if (top_guard_open) {
        if (ft->result_count > 0) buf_push(out, 0x0f);
        emit_close_guard(out, ctrl, ctrl_len, &top_guard_open);
        for (uint32_t k = 0; k < ft->result_count; ++k) emit_const_zero(out, ft->results[k]);
    }
    buf_push(out, 0x0b);

    rc = out->oom ? -1 : 0;

cleanup:
    if (ctrl) {
        for (size_t i = 0; i < ctrl_len; ++i) free(ctrl[i].spill_assign);
        free(ctrl);
    }
    for (int t = 0; t < 4; ++t) {
        free(spill_pools[t]);
        free(arg_pools[t]);
    }
    free(saved_local_types);
    free(vs.data);
    free(sf_stack);
    free(ab_stack);
    if (block_sites) {
        for (size_t i = 0; i < instr_count; ++i) free(block_sites[i].ids);
        free(block_sites);
    }
    if (else_sites) {
        for (size_t i = 0; i < instr_count; ++i) free(else_sites[i].ids);
        free(else_sites);
    }
    if (instrs) {
        for (size_t i = 0; i < instr_count; ++i) free(instrs[i].spill_types);
        free(instrs);
    }
    free(all_local_types);
    free(orig_locals);
    return rc;
}

// ---- Top-level module instrumenter ----------------------------------------------------------

typedef struct {
    uint8_t id;
    size_t start;
    size_t data_start;
    size_t data_end;
    size_t end;
} Section;

typedef struct {
    size_t entry_start;
    size_t body_start;
    size_t body_end;
    size_t size;
} FuncBody;

typedef struct {
    uint32_t *targets;
    uint32_t len;
    uint32_t cap;
} CallList;

static int calllist_push(CallList *c, uint32_t target) {
    if (c->len >= c->cap) {
        uint32_t nc = c->cap ? c->cap * 2 : 8;
        uint32_t *p = (uint32_t *)realloc(c->targets, nc * sizeof(uint32_t));
        if (!p) return -1;
        c->targets = p;
        c->cap = nc;
    }
    c->targets[c->len++] = target;
    return 0;
}

static int make_bypass(const uint8_t *raw, size_t len, int has_meta, uint32_t async_base, uint32_t total_funcs,
                       WasmJitInstrumentResult *out) {
    out->bytes = (uint8_t *)malloc(len);
    if (!out->bytes) return -1;
    memcpy(out->bytes, raw, len);
    out->len = len;
    out->instrumented = 0;
    out->dynamic_async_base = 0;
    out->async_base = async_base;
    out->has_meta = has_meta;
    out->fast_bypass = 1;
    out->total_funcs = total_funcs;
    out->rewritten_funcs = 0;
    out->passthrough_bytes = len;
    out->total_code_bytes = 0;
    return 0;
}

int wasm_jit_instrument_ex(const uint8_t *raw_bytes, size_t raw_len, uint32_t inst_flags, WasmJitInstrumentResult *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!raw_bytes || raw_len < 8) return -1;
    if (raw_bytes[0] != 0x00 || raw_bytes[1] != 0x61 || raw_bytes[2] != 0x73 || raw_bytes[3] != 0x6d) return -1;

    int rc = -1;
    Section *sections = NULL;
    size_t sec_count = 0, sec_cap = 0;
    InstType *types = NULL;
    uint32_t type_count = 0;
    uint32_t *all_func_type_idxs = NULL;
    uint32_t total_funcs = 0, func_cap = 0;
    uint32_t num_imported_funcs = 0;
    uint32_t num_defined = 0;
    uint8_t *imported_global_types = NULL;
    uint32_t num_imported_globals = 0;
    uint8_t *defined_global_types = NULL;
    uint32_t num_defined_globals = 0;
    uint8_t *shifted_global_types = NULL;
    FuncBody *func_bodies = NULL;
    uint8_t *tainted = NULL;
    uint8_t *suspend_types = NULL;
    CallList *direct_calls = NULL;
    CallList *indirect_calls = NULL;
    // Whether functions this module cannot see may enter its table (an imported table, or a
    // dynamic library's): then any call_indirect may reach one that suspends.
    int table_imported = 0;
    int dynamic_table = 0;
    int has_thread_entry = 0;
    Buf new_code_sec = {0};
    Buf new_import_sec = {0};
    Buf final_buf = {0};

    int32_t syscall_func_idx = -1;
    int has_meta = 0;
    uint32_t meta_flags = 0;
    uint32_t meta_async_base = 0;
    const uint8_t *meta_bitset = NULL;
    size_t meta_bitset_len = 0;
    int import_sec_idx = -1;
    int code_sec_idx = -1;

    // 1. Parse section directory (enforce canonical order & no duplicates for sections 1..11)
    {
        Rd r = {raw_bytes + 8, raw_bytes + raw_len};
        uint8_t last_sec_id = 0;
        while (r.p < r.end) {
            size_t start = (size_t)(r.p - raw_bytes);
            uint8_t id;
            uint32_t sz;
            if (rd_u8(&r, &id) != 0 || rd_uleb(&r, &sz) != 0) goto cleanup;
            if (id != 0) {
                if (id > 13) goto cleanup;
                if (id != 12 && id != 13) {
                    if (id <= last_sec_id) goto cleanup;
                    last_sec_id = id;
                }
            }
            size_t dstart = (size_t)(r.p - raw_bytes);
            if (rd_skip(&r, sz) != 0) goto cleanup;
            if (sec_count >= sec_cap) {
                size_t nc = sec_cap ? sec_cap * 2 : 16;
                Section *ns = (Section *)realloc(sections, nc * sizeof(Section));
                if (!ns) goto cleanup;
                sections = ns;
                sec_cap = nc;
            }
            sections[sec_count].id = id;
            sections[sec_count].start = start;
            sections[sec_count].data_start = dstart;
            sections[sec_count].data_end = dstart + sz;
            sections[sec_count].end = dstart + sz;
            if (id == 2 && import_sec_idx < 0) import_sec_idx = (int)sec_count;
            if (id == 10 && code_sec_idx < 0) code_sec_idx = (int)sec_count;
            ++sec_count;
        }
    }

    // 2. Scan Type, Import, Function, Global, and Custom("vmia.meta") sections
    for (size_t si = 0; si < sec_count; ++si) {
        const Section *sec = &sections[si];
        Rd r = {raw_bytes + sec->data_start, raw_bytes + sec->data_end};
        if (sec->id == 1) {
            uint32_t n;
            if (rd_uleb(&r, &n) != 0 || n > 65536) goto cleanup;
            types = (InstType *)calloc(n ? n : 1, sizeof(InstType));
            if (!types) goto cleanup;
            type_count = n;
            for (uint32_t i = 0; i < n; ++i) {
                uint8_t form;
                uint32_t pc, rc_n;
                if (rd_u8(&r, &form) != 0 || form != 0x60) goto cleanup;
                if (rd_uleb(&r, &pc) != 0 || pc > 1024 || pc > (size_t)(r.end - r.p)) goto cleanup;
                types[i].param_count = pc;
                if (pc) {
                    types[i].params = (uint8_t *)malloc(pc);
                    if (!types[i].params) goto cleanup;
                    memcpy(types[i].params, r.p, pc);
                    r.p += pc;
                }
                if (rd_uleb(&r, &rc_n) != 0 || rc_n > 1024 || rc_n > (size_t)(r.end - r.p)) goto cleanup;
                types[i].result_count = rc_n;
                if (rc_n) {
                    types[i].results = (uint8_t *)malloc(rc_n);
                    if (!types[i].results) goto cleanup;
                    memcpy(types[i].results, r.p, rc_n);
                    r.p += rc_n;
                }
            }
        } else if (sec->id == 2) {
            uint32_t n;
            if (rd_uleb(&r, &n) != 0 || n > 65536) goto cleanup;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t mlen, nlen;
                if (rd_uleb(&r, &mlen) != 0 || mlen > (size_t)(r.end - r.p)) goto cleanup;
                const uint8_t *mstr = r.p;
                r.p += mlen;
                if (rd_uleb(&r, &nlen) != 0 || nlen > (size_t)(r.end - r.p)) goto cleanup;
                const uint8_t *nstr = r.p;
                r.p += nlen;
                uint8_t kind;
                if (rd_u8(&r, &kind) != 0) goto cleanup;
                if (kind == 0) {
                    uint32_t tidx;
                    if (rd_uleb(&r, &tidx) != 0 || tidx >= type_count) goto cleanup;
                    if (mlen == 4 && memcmp(mstr, "vmia", 4) == 0 && nlen == 7 && memcmp(nstr, "syscall", 7) == 0) {
                        syscall_func_idx = (int32_t)num_imported_funcs;
                    }
                    if (total_funcs >= func_cap) {
                        uint32_t nc = func_cap ? func_cap * 2 : 64;
                        uint32_t *p = (uint32_t *)realloc(all_func_type_idxs, nc * sizeof(uint32_t));
                        if (!p) goto cleanup;
                        all_func_type_idxs = p;
                        func_cap = nc;
                    }
                    all_func_type_idxs[total_funcs++] = tidx;
                    ++num_imported_funcs;
                } else if (kind == 1) {
                    table_imported = 1;
                    uint8_t et, flags;
                    uint32_t tmp;
                    if (rd_u8(&r, &et) != 0 || rd_u8(&r, &flags) != 0 || rd_uleb(&r, &tmp) != 0) goto cleanup;
                    if ((flags & 1) && rd_uleb(&r, &tmp) != 0) goto cleanup;
                } else if (kind == 2) {
                    uint8_t flags;
                    uint32_t tmp;
                    if (rd_u8(&r, &flags) != 0 || rd_uleb(&r, &tmp) != 0) goto cleanup;
                    if ((flags & 1) && rd_uleb(&r, &tmp) != 0) goto cleanup;
                } else if (kind == 3) {
                    uint8_t vt, mut;
                    if (rd_u8(&r, &vt) != 0 || rd_u8(&r, &mut) != 0) goto cleanup;
                    uint8_t *p = (uint8_t *)realloc(imported_global_types, num_imported_globals + 1);
                    if (!p) goto cleanup;
                    imported_global_types = p;
                    imported_global_types[num_imported_globals++] = vt;
                } else if (kind == 4) { // Wasm EH Tag import (attribute + typeidx)
                    uint8_t attr;
                    uint32_t tidx;
                    if (rd_u8(&r, &attr) != 0 || rd_uleb(&r, &tidx) != 0) goto cleanup;
                } else {
                    goto cleanup;
                }
            }
        } else if (sec->id == 3) {
            uint32_t n;
            if (rd_uleb(&r, &n) != 0 || n > 131072) goto cleanup;
            if (total_funcs + n > func_cap) {
                uint32_t nc = total_funcs + n;
                uint32_t *p = (uint32_t *)realloc(all_func_type_idxs, nc * sizeof(uint32_t));
                if (!p) goto cleanup;
                all_func_type_idxs = p;
                func_cap = nc;
            }
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t tidx;
                if (rd_uleb(&r, &tidx) != 0 || tidx >= type_count) goto cleanup;
                all_func_type_idxs[total_funcs++] = tidx;
            }
        } else if (sec->id == 6) {
            uint32_t n;
            if (rd_uleb(&r, &n) != 0 || n > 65536) goto cleanup;
            defined_global_types = (uint8_t *)malloc(n ? n : 1);
            if (!defined_global_types) goto cleanup;
            num_defined_globals = n;
            for (uint32_t i = 0; i < n; ++i) {
                uint8_t vt, mut;
                if (rd_u8(&r, &vt) != 0 || rd_u8(&r, &mut) != 0) goto cleanup;
                defined_global_types[i] = vt;
                while (r.p < r.end && *r.p != 0x0b) {
                    Instr st;
                    if (step_instr(raw_bytes, sec->data_end, (size_t)(r.p - raw_bytes), &st) != 0) goto cleanup;
                    r.p = raw_bytes + st.end;
                }
                if (r.p >= r.end || *r.p != 0x0b) goto cleanup;
                r.p++;
            }
        } else if (sec->id == 7) {
            uint32_t n;
            if (rd_uleb(&r, &n) != 0 || n > 65536) goto cleanup;
            for (uint32_t i = 0; i < n; ++i) {
                uint32_t nlen;
                if (rd_uleb(&r, &nlen) != 0 || nlen > (size_t)(r.end - r.p)) goto cleanup;
                const uint8_t *nstr = r.p;
                r.p += nlen;
                uint8_t kind;
                uint32_t idx;
                if (rd_u8(&r, &kind) != 0 || rd_uleb(&r, &idx) != 0) goto cleanup;
                if (kind == 0 && nlen == 19 && memcmp(nstr, "__vmia_thread_entry", 19) == 0) {
                    has_thread_entry = 1;
                }
            }
        } else if (sec->id == 0) {
            uint32_t nlen;
            if (rd_uleb(&r, &nlen) != 0 || nlen > (size_t)(r.end - r.p)) continue;
            const uint8_t *nstr = r.p;
            r.p += nlen;
            if ((nlen == 8 && memcmp(nstr, "dylink.0", 8) == 0) || (nlen == 6 && memcmp(nstr, "dylink", 6) == 0))
                dynamic_table = 1;
            if (nlen == 9 && memcmp(nstr, "vmia.meta", 9) == 0 && (size_t)(r.end - r.p) >= 12) {
                if (r.p[0] == 'V' && r.p[1] == 'M' && r.p[2] == 'I' && r.p[3] == 'A') {
                    has_meta = 1;
                    meta_flags = rd_u32_le(r.p + 4);
                    meta_async_base = rd_u32_le(r.p + 8);
                    meta_bitset = r.p + 12;
                    meta_bitset_len = (size_t)(r.end - (r.p + 12));
                }
            }
        }
    }

    num_defined = total_funcs - num_imported_funcs;
    int dylink_ok = ((inst_flags & WASM_JIT_INST_DYLINK) != 0 && dynamic_table && num_imported_funcs > 0);
    if ((syscall_func_idx < 0 && !dylink_ok) || (has_meta && (meta_flags & 1u) == 0) ||
        code_sec_idx < 0 || import_sec_idx < 0) {
        rc = make_bypass(raw_bytes, raw_len, has_meta, meta_async_base, num_defined, out);
        goto cleanup;
    }

    // 3. Index function bodies in Code section
    {
        const Section *csec = &sections[code_sec_idx];
        Rd r = {raw_bytes + csec->data_start, raw_bytes + csec->data_end};
        uint32_t n;
        if (rd_uleb(&r, &n) != 0 || n != num_defined) goto cleanup;
        func_bodies = (FuncBody *)calloc(n ? n : 1, sizeof(FuncBody));
        if (!func_bodies) goto cleanup;
        for (uint32_t i = 0; i < n; ++i) {
            func_bodies[i].entry_start = (size_t)(r.p - raw_bytes);
            uint32_t sz;
            if (rd_uleb(&r, &sz) != 0 || sz > (size_t)(r.end - r.p) || sz == 0) goto cleanup;
            func_bodies[i].body_start = (size_t)(r.p - raw_bytes);
            func_bodies[i].body_end = func_bodies[i].body_start + sz;
            func_bodies[i].size = sz;
            r.p += sz;
        }
    }

    // 4. Taint analysis: which functions may be on the stack when the guest suspends, the syscall
    // import and every function that may call one, directly or through the table (call_indirect).
    // An indirect call may reach a tainted function of its signature (suspend_types, by type
    // index, every index of a structure alike); one whose table others may fill (indirect_all) may
    // reach anything. vmia.meta's bitset only adds to what the scan finds: what the runtime unwinds
    // is its own to get right. Mirrors wasm_stream_instrument.mjs, which gets the same set.
    int dylink_mode = (inst_flags & WASM_JIT_INST_DYLINK) != 0;
    int indirect_all = !dylink_mode && (table_imported || dynamic_table);
    tainted = (uint8_t *)calloc(total_funcs ? total_funcs : 1, 1);
    suspend_types = (uint8_t *)calloc(type_count ? type_count : 1, 1);
    direct_calls = (CallList *)calloc(num_defined ? num_defined : 1, sizeof(CallList));
    indirect_calls = (CallList *)calloc(num_defined ? num_defined : 1, sizeof(CallList));
    if (!tainted || !suspend_types || !direct_calls || !indirect_calls) goto cleanup;
    if (syscall_func_idx >= 0) tainted[syscall_func_idx] = 1;
    if (dylink_mode && dynamic_table) {
        for (uint32_t i = 0; i < num_imported_funcs; ++i) tainted[i] = 1;
    }
    if (dylink_mode) {
        for (uint32_t i = 0; i < num_imported_funcs; ++i) {
            if (!tainted[i]) continue;
            uint32_t ti = all_func_type_idxs[i];
            if (ti < type_count && !suspend_types[ti]) {
                for (uint32_t tj = 0; tj < type_count; ++tj)
                    if (inst_type_equal(&types[ti], &types[tj])) suspend_types[tj] = 1;
            }
        }
    }
    if (has_meta && (meta_flags & 2u) && meta_bitset_len > 0) {
        for (uint32_t i = 0; i < num_defined; ++i) {
            size_t bi = i >> 3;
            if (bi < meta_bitset_len && ((meta_bitset[bi] >> (i & 7)) & 1u)) {
                tainted[num_imported_funcs + i] = 1;
            }
        }
    }
    for (uint32_t i = 0; i < num_defined; ++i) {
        Rd r = {raw_bytes + func_bodies[i].body_start, raw_bytes + func_bodies[i].body_end};
        uint32_t lc;
        if (rd_uleb(&r, &lc) != 0) goto cleanup;
        for (uint32_t k = 0; k < lc; ++k) {
            uint32_t cnt;
            uint8_t t;
            if (rd_uleb(&r, &cnt) != 0 || rd_u8(&r, &t) != 0) goto cleanup;
        }
        size_t p = (size_t)(r.p - raw_bytes);
        size_t end = func_bodies[i].body_end - 1;
        int saw_loop = 0;
        while (p < end) {
            Instr st;
            if (step_instr(raw_bytes, end, p, &st) != 0) goto cleanup;
            if (st.op == 0x03) saw_loop = 1;
            if (st.op == 0x10 && st.imm0 < total_funcs) {
                if (calllist_push(&direct_calls[i], st.imm0) != 0) goto cleanup;
            } else if (st.op == 0x11 && st.imm0 < type_count) {
                if (calllist_push(&indirect_calls[i], st.imm0) != 0) goto cleanup;
            }
            p = st.end;
        }
        if (dylink_mode && has_thread_entry && saw_loop) tainted[num_imported_funcs + i] = 1;
        if (indirect_all && indirect_calls[i].len) tainted[num_imported_funcs + i] = 1;
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < num_defined; ++i) {
            uint32_t fidx = num_imported_funcs + i;
            if (!tainted[fidx]) {
                for (uint32_t k = 0; k < direct_calls[i].len && !tainted[fidx]; ++k)
                    if (tainted[direct_calls[i].targets[k]]) tainted[fidx] = 1;
                for (uint32_t k = 0; k < indirect_calls[i].len && !tainted[fidx]; ++k)
                    if (suspend_types[indirect_calls[i].targets[k]]) tainted[fidx] = 1;
                if (!tainted[fidx]) continue;
                changed = 1;
            }
            // A tainted function makes its signature one an indirect call may suspend through.
            uint32_t ti = all_func_type_idxs[fidx];
            if (suspend_types[ti]) continue;
            for (uint32_t tj = 0; tj < type_count; ++tj)
                if (inst_type_equal(&types[ti], &types[tj])) suspend_types[tj] = 1;
            changed = 1;
        }
    }

    // 5. Build shifted global types & rewrite Code section
    uint32_t async_global_idx = num_imported_globals;
    int need_global_shift = (num_defined_globals > 0);
    uint32_t shifted_global_count = num_imported_globals + 1 + num_defined_globals;
    shifted_global_types = (uint8_t *)malloc(shifted_global_count);
    if (!shifted_global_types) goto cleanup;
    if (num_imported_globals) memcpy(shifted_global_types, imported_global_types, num_imported_globals);
    shifted_global_types[async_global_idx] = WASM_VAL_I32;
    if (num_defined_globals) memcpy(shifted_global_types + async_global_idx + 1, defined_global_types, num_defined_globals);

    Buf code_body = {0};
    buf_uleb(&code_body, num_defined);

    uint32_t rewritten_funcs = 0;
    size_t passthrough_bytes = 0;
    size_t total_code_bytes = 0;

    for (uint32_t i = 0; i < num_defined; ++i) {
        const FuncBody *fb = &func_bodies[i];
        total_code_bytes += fb->size;
        uint32_t fidx = num_imported_funcs + i;
        if (!tainted[fidx]) {
            int has_global_op = 0;
            if (need_global_shift) {
                for (size_t k = fb->body_start; k < fb->body_end; ++k) {
                    if (raw_bytes[k] == 0x23 || raw_bytes[k] == 0x24) {
                        has_global_op = 1;
                        break;
                    }
                }
            }
            if (!need_global_shift || !has_global_op) {
                buf_append(&code_body, raw_bytes + fb->entry_start, fb->body_end - fb->entry_start);
            } else {
                Buf shifted = {0};
                if (shift_global_refs_in_code(raw_bytes, fb->body_start, fb->body_end, async_global_idx, &shifted) != 0) {
                    buf_free(&shifted);
                    buf_free(&code_body);
                    goto cleanup;
                }
                buf_uleb(&code_body, (uint32_t)shifted.len);
                buf_append(&code_body, shifted.data, shifted.len);
                buf_free(&shifted);
            }
            passthrough_bytes += fb->size;
        } else {
            Buf shifted = {0};
            const uint8_t *src_buf = raw_bytes;
            size_t bstart = fb->body_start, bend = fb->body_end;
            if (need_global_shift) {
                if (shift_global_refs_in_code(raw_bytes, fb->body_start, fb->body_end, async_global_idx, &shifted) != 0) {
                    buf_free(&shifted);
                    buf_free(&code_body);
                    goto cleanup;
                }
                src_buf = shifted.data;
                bstart = 0;
                bend = shifted.len;
            }
            Buf rewritten = {0};
            int rrc = rewrite_func_body(src_buf, bstart, bend, &types[all_func_type_idxs[fidx]], types, type_count,
                                        all_func_type_idxs, total_funcs, shifted_global_types, shifted_global_count,
                                        tainted, suspend_types, indirect_all, syscall_func_idx,
                                        async_global_idx, &rewritten);
            buf_free(&shifted);
            if (rrc != 0) {
                buf_free(&rewritten);
                buf_free(&code_body);
                goto cleanup;
            }
            buf_uleb(&code_body, (uint32_t)rewritten.len);
            buf_append(&code_body, rewritten.data, rewritten.len);
            buf_free(&rewritten);
            ++rewritten_funcs;
        }
    }

    if (code_body.oom) {
        buf_free(&code_body);
        goto cleanup;
    }
    buf_push(&new_code_sec, 10);
    buf_uleb(&new_code_sec, (uint32_t)code_body.len);
    buf_append(&new_code_sec, code_body.data, code_body.len);
    buf_free(&code_body);
    if (new_code_sec.oom) goto cleanup;

    if (add_global_import(raw_bytes, sections[import_sec_idx].data_start, sections[import_sec_idx].data_end,
                          &new_import_sec) != 0) {
        goto cleanup;
    }

    // 6. Reassemble final module
    buf_append(&final_buf, raw_bytes, 8);
    for (size_t si = 0; si < sec_count; ++si) {
        const Section *sec = &sections[si];
        if ((int)si == import_sec_idx) {
            buf_append(&final_buf, new_import_sec.data, new_import_sec.len);
        } else if (sec->id == 7 && need_global_shift) {
            if (shift_global_refs_in_export(raw_bytes, sec->data_start, sec->data_end, async_global_idx, &final_buf) != 0) {
                goto cleanup;
            }
        } else if ((int)si == code_sec_idx) {
            buf_append(&final_buf, new_code_sec.data, new_code_sec.len);
        } else {
            buf_append(&final_buf, raw_bytes + sec->start, sec->end - sec->start);
        }
    }
    if (final_buf.oom) goto cleanup;

    out->bytes = final_buf.data;
    out->len = final_buf.len;
    final_buf.data = NULL;
    out->instrumented = (rewritten_funcs > 0);
    out->dynamic_async_base = 1;
    out->async_global_idx = async_global_idx;
    out->async_base = 0;
    out->has_meta = has_meta;
    out->fast_bypass = 0;
    out->total_funcs = num_defined;
    out->rewritten_funcs = rewritten_funcs;
    out->passthrough_bytes = passthrough_bytes;
    out->total_code_bytes = total_code_bytes;
    rc = 0;

cleanup:
    buf_free(&final_buf);
    buf_free(&new_import_sec);
    buf_free(&new_code_sec);
    if (direct_calls) {
        for (uint32_t i = 0; i < num_defined; ++i) free(direct_calls[i].targets);
        free(direct_calls);
    }
    if (indirect_calls) {
        for (uint32_t i = 0; i < num_defined; ++i) free(indirect_calls[i].targets);
        free(indirect_calls);
    }
    free(tainted);
    free(suspend_types);
    free(func_bodies);
    free(shifted_global_types);
    free(defined_global_types);
    free(imported_global_types);
    free(all_func_type_idxs);
    if (types) {
        for (uint32_t i = 0; i < type_count; ++i) {
            free(types[i].params);
            free(types[i].results);
        }
        free(types);
    }
    free(sections);
    return rc;
}

int wasm_jit_instrument(const uint8_t *raw_bytes, size_t raw_len, WasmJitInstrumentResult *out) {
    return wasm_jit_instrument_ex(raw_bytes, raw_len, 0u, out);
}

void wasm_jit_instrument_destroy(WasmJitInstrumentResult *res) {
    if (!res) return;
    free(res->bytes);
    memset(res, 0, sizeof(*res));
}
