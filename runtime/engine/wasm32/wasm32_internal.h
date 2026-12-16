#ifndef VMIA_ENGINE_WASM32_INTERNAL_H
#define VMIA_ENGINE_WASM32_INTERNAL_H

#include "wasm32_vm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WASM_VAL_I32     0x7fu
#define WASM_VAL_I64     0x7eu
#define WASM_VAL_F32     0x7du
#define WASM_VAL_F64     0x7cu
#define WASM_VAL_FUNCREF 0x70u
#define WASM_VAL_EXNREF  0x69u

typedef union WasmVal {
    uint32_t u32;
    int32_t  i32;
    uint64_t u64;
    int64_t  i64;
    float    f32;
    double   f64;
} WasmVal;

typedef struct WasmFuncType {
    uint8_t *params;
    uint32_t nparams;
    uint8_t *results;
    uint32_t nresults;
} WasmFuncType;

typedef struct WasmCtrlEntry {
    uint32_t pc;       // pc of block/loop/if/try/try_table
    uint32_t else_pc;  // pc after else (for if), or 0
    uint32_t end_pc;   // pc after end (or after delegate)
    uint32_t arity;    // result arity (or param arity for loop br)
    uint32_t param_arity;
    uint8_t  op;       // 0x02 block, 0x03 loop, 0x04 if, 0x06 try, 0x1f try_table
    uint32_t catch_pcs[8];    // pc after catch/catch_all for 0x06 try
    uint32_t catch_tags[8];   // tag_idx (or UINT32_MAX for catch_all)
    uint32_t ncatches;
    int32_t  delegate_depth;  // >= 0 if ended with delegate, else -1
} WasmCtrlEntry;

typedef struct WasmLocalRun {
    uint32_t count;
    uint8_t  valtype;
} WasmLocalRun;

typedef struct WasmCodeFunc {
    uint32_t type_idx;
    const uint8_t *code;
    uint32_t code_len;
    uint8_t *local_types; // params + declared locals
    uint32_t nlocals;     // declared locals (excluding params)
    WasmCtrlEntry *ctrl;
    uint32_t nctrl;
    int32_t *ctrl_map;    // maps byte offset -> index in ctrl[], or -1
} WasmCodeFunc;

typedef struct WasmImport {
    char *module;
    char *name;
    uint8_t kind;     // 0=func, 1=table, 2=mem, 3=global, 4=tag
    uint32_t type_idx;
    uint8_t valtype;
    uint8_t mutability;
} WasmImport;

typedef struct WasmExport {
    char *name;
    uint8_t kind;     // 0=func, 1=table, 2=mem, 3=global, 4=tag
    uint32_t idx;
} WasmExport;

typedef struct WasmGlobalDef {
    uint8_t valtype;
    uint8_t mutability;
    const uint8_t *init_expr;
    uint32_t init_len;
} WasmGlobalDef;

typedef struct WasmElemSeg {
    uint32_t flags;
    uint32_t table_idx;
    const uint8_t *offset_expr;
    uint32_t offset_len;
    uint32_t *func_idxs;
    uint32_t count;
    int dropped;
} WasmElemSeg;

typedef struct WasmDataSeg {
    uint32_t flags;
    uint32_t mem_idx;
    const uint8_t *offset_expr;
    uint32_t offset_len;
    const uint8_t *bytes;
    uint32_t size;
    int dropped;
} WasmDataSeg;

typedef struct WasmDylinkInfo {
    int present;
    uint32_t mem_size;
    uint32_t mem_align;
    uint32_t table_size;
    uint32_t table_align;
    char **needed;
    uint32_t nneeded;
} WasmDylinkInfo;

typedef struct WasmModule {
    uint8_t *raw;         // owned copy of wasm bytes (instrumented if asyncify enabled)
    size_t raw_size;

    WasmFuncType *types;
    uint32_t ntypes;

    WasmImport *imports;
    uint32_t nimports;
    uint32_t num_imp_funcs;
    uint32_t num_imp_globals;
    uint32_t num_imp_tags;

    WasmCodeFunc *funcs;
    uint32_t nfuncs;      // defined funcs

    WasmGlobalDef *globals;
    uint32_t nglobals;

    WasmExport *exports;
    uint32_t nexports;

    uint32_t *tag_types;
    uint32_t ntags;

    WasmElemSeg *elems;
    uint32_t nelems;

    WasmDataSeg *datas;
    uint32_t ndatas;

    uint32_t mem_init_pages;
    uint32_t mem_max_pages;
    int has_mem;

    uint32_t table_init_len;
    int has_table;

    int32_t start_func;   // -1 if none
    WasmDylinkInfo dylink;
} WasmModule;

typedef struct WasmGlobalSlot {
    uint8_t valtype;
    uint8_t mutability;
    WasmVal val;
} WasmGlobalSlot;

typedef struct WasmInstance WasmInstance;
typedef struct Wasm32JitUnit Wasm32JitUnit;

typedef struct WasmFuncRef {
    WasmInstance *inst;   // NULL if host import or empty slot
    uint32_t func_idx;    // defined func index in inst->mod->funcs[] (0-based), OR host tag
    int is_host;          // 1 = vmia.syscall, 2 = dlsym wrapper, 3 = deferred trampoline
    char *deferred_name;  // for is_host == 3
    uint32_t caller_handle; // for is_host == 2 (dlsym RTLD_NEXT caller handle)
} WasmFuncRef;

typedef struct WasmSymEntry {
    char *name;
    uint8_t kind;         // 0 = function, 1 = memory
    WasmFuncRef fn;       // when kind == 0
    uint32_t table_idx;   // >= 16 when assigned a table slot, 0 otherwise
    uint32_t addr;        // linear memory addr when kind == 1
    uint32_t owner_handle;// 1 = main, >=2 = lib handle
} WasmSymEntry;

typedef struct WasmGotEntry {
    char *name;
    WasmGlobalSlot slot;
} WasmGotEntry;

struct WasmInstance {
    uint32_t handle;      // 1 = main, >= 2 = .so
    char *name;
    char *path;
    WasmModule *mod;
    WasmFuncRef *func_imports;     // [mod->num_imp_funcs]
    WasmGlobalSlot **global_ptrs;  // [mod->num_imp_globals + mod->nglobals]
    WasmGlobalSlot *own_globals;   // [mod->nglobals]
    WasmGlobalSlot mem_base_slot;
    WasmGlobalSlot tbl_base_slot;
    uint32_t *tag_ids;             // [mod->num_imp_tags + mod->ntags]
    uint32_t mem_base;
    uint32_t mem_size;
    uint32_t table_base;
    uint32_t table_size;
    int is_global;
    int used_local_got;
    int ref_count;
    int dynamic_async_base;
    uint32_t *dep_handles;
    uint32_t ndep_handles;
    WasmSymEntry *exports;
    uint32_t nexports;
    WasmGotEntry *local_got_mem;
    uint32_t nlocal_got_mem;
    WasmGotEntry *local_got_func;
    uint32_t nlocal_got_func;
    Wasm32Vm *vm;
    Wasm32JitUnit *jit;
    uint32_t jit_compiled_funcs;
};

// Growable byte buffer helper
typedef struct WasmBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
} WasmBuf;

static inline int wasm_buf_reserve(WasmBuf *b, size_t extra) {
    if (b->len + extra <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + extra) ncap *= 2;
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) return -1;
    b->data = nd;
    b->cap = ncap;
    return 0;
}

static inline int wasm_buf_push(WasmBuf *b, uint8_t v) {
    if (wasm_buf_reserve(b, 1)) return -1;
    b->data[b->len++] = v;
    return 0;
}

static inline int wasm_buf_append(WasmBuf *b, const void *src, size_t n) {
    if (n == 0) return 0;
    if (wasm_buf_reserve(b, n)) return -1;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return 0;
}

static inline int wasm_buf_uleb(WasmBuf *b, uint32_t v) {
    do {
        uint8_t byte = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v) byte |= 0x80u;
        if (wasm_buf_push(b, byte)) return -1;
    } while (v);
    return 0;
}

static inline int wasm_buf_sleb(WasmBuf *b, int32_t v) {
    for (;;) {
        uint8_t byte = (uint8_t)(v & 0x7f);
        v >>= 7;
        if ((v == 0 && (byte & 0x40) == 0) || (v == -1 && (byte & 0x40) != 0)) {
            return wasm_buf_push(b, byte);
        }
        if (wasm_buf_push(b, (uint8_t)(byte | 0x80u))) return -1;
    }
}

static inline uint32_t wasm_read_uleb32(const uint8_t *buf, size_t len, size_t *pos) {
    uint32_t val = 0;
    unsigned shift = 0;
    while (*pos < len) {
        uint8_t b = buf[(*pos)++];
        val |= (uint32_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) break;
        shift += 7;
        if (shift >= 35) break;
    }
    return val;
}

static inline int32_t wasm_read_sleb32(const uint8_t *buf, size_t len, size_t *pos) {
    uint32_t val = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (*pos < len) {
        b = buf[(*pos)++];
        val |= (uint32_t)(b & 0x7fu) << shift;
        shift += 7;
        if ((b & 0x80u) == 0) break;
        if (shift >= 35) break;
    }
    if (shift < 32 && (b & 0x40u)) val |= (~0u << shift);
    return (int32_t)val;
}

static inline int64_t wasm_read_sleb64(const uint8_t *buf, size_t len, size_t *pos) {
    uint64_t val = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    while (*pos < len) {
        b = buf[(*pos)++];
        val |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
        if ((b & 0x80u) == 0) break;
        if (shift >= 70) break;
    }
    if (shift < 64 && (b & 0x40u)) val |= (~UINT64_C(0) << shift);
    return (int64_t)val;
}

static inline uint32_t wasm_read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t wasm_read_u64_le(const uint8_t *p) {
    return (uint64_t)wasm_read_u32_le(p) | ((uint64_t)wasm_read_u32_le(p + 4) << 32);
}

static inline void wasm_write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void wasm_write_u64_le(uint8_t *p, uint64_t v) {
    wasm_write_u32_le(p, (uint32_t)(v & 0xffffffffu));
    wasm_write_u32_le(p + 4, (uint32_t)(v >> 32));
}

static inline char *wasm_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *r = (char *)malloc(n + 1);
    if (r) memcpy(r, s, n + 1);
    return r;
}

static inline char *wasm_strndup(const char *s, size_t n) {
    char *r = (char *)malloc(n + 1);
    if (r) {
        memcpy(r, s, n);
        r[n] = '\0';
    }
    return r;
}

// Decoder (wasm32_decode.c)
WasmModule *wasm32_module_decode(const uint8_t *bytes, size_t size, char *err, size_t err_cap);
void wasm32_module_free(WasmModule *mod);
// Step past a single Wasm instruction at buf[pos..len), returning the byte offset of the next instruction.
size_t wasm32_step_instr(const uint8_t *buf, size_t len, size_t pos);

#endif
