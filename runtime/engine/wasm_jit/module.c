#include "wasm_jit.h"

#include <stdlib.h>
#include <string.h>

// ---- Bounds-checked binary reader -----------------------------------------------------------

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} Rd;

static int rd_u8(Rd *r, uint8_t *out) {
    if (r->p >= r->end) return -1;
    *out = *r->p++;
    return 0;
}

static int rd_bytes(Rd *r, size_t n, const uint8_t **out) {
    if ((size_t)(r->end - r->p) < n) return -1;
    *out = r->p;
    r->p += n;
    return 0;
}

static int rd_u32(Rd *r, uint32_t *out) {
    uint32_t v = 0;
    unsigned shift = 0;
    for (int i = 0; i < 5; ++i) {
        uint8_t b;
        if (rd_u8(r, &b) != 0) return -1;
        if (i == 4 && (b & 0xf0u) != 0) return -1;
        v |= (uint32_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u)) {
            *out = v;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static int rd_i32(Rd *r, int32_t *out) {
    uint32_t v = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    for (int i = 0; i < 5; ++i) {
        if (rd_u8(r, &b) != 0) return -1;
        if (i == 4 && ((b & 0x80u) != 0 || ((b & 0x78u) != 0x00u && (b & 0x78u) != 0x78u))) return -1;
        v |= (uint32_t)(b & 0x7fu) << shift;
        shift += 7;
        if (!(b & 0x80u)) {
            if (shift < 32 && (b & 0x40u)) v |= (~0u << shift);
            *out = (int32_t)v;
            return 0;
        }
    }
    return -1;
}

static int rd_i64(Rd *r, int64_t *out) {
    uint64_t v = 0;
    unsigned shift = 0;
    uint8_t b = 0;
    for (int i = 0; i < 10; ++i) {
        if (rd_u8(r, &b) != 0) return -1;
        if (i == 9 && ((b & 0x80u) != 0 || (b != 0x00u && b != 0x7fu))) return -1;
        v |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
        if (!(b & 0x80u)) {
            if (shift < 64 && (b & 0x40u)) v |= (~UINT64_C(0) << shift);
            *out = (int64_t)v;
            return 0;
        }
    }
    return -1;
}

static int rd_str(Rd *r, char **out) {
    uint32_t n;
    const uint8_t *s;
    if (rd_u32(r, &n) != 0 || rd_bytes(r, n, &s) != 0) return -1;
    char *copy = (char *)malloc((size_t)n + 1);
    if (!copy) return -1;
    memcpy(copy, s, n);
    copy[n] = '\0';
    *out = copy;
    return 0;
}

static int rd_limits(Rd *r, uint32_t *min_out, uint32_t *max_out, int *has_max) {
    uint8_t flags;
    if (rd_u8(r, &flags) != 0 || flags > 1u) return -1;
    if (rd_u32(r, min_out) != 0) return -1;
    *has_max = (flags & 1u) != 0;
    if (*has_max) {
        if (rd_u32(r, max_out) != 0 || *min_out > *max_out) return -1;
    } else {
        *max_out = 0;
    }
    return 0;
}

static int rd_const_expr(Rd *r, uint64_t *bits_out) {
    uint8_t op;
    if (rd_u8(r, &op) != 0) return -1;
    if (op == 0x41) { // i32.const
        int32_t v;
        if (rd_i32(r, &v) != 0) return -1;
        *bits_out = (uint32_t)v;
    } else if (op == 0x42) { // i64.const
        int64_t v;
        if (rd_i64(r, &v) != 0) return -1;
        *bits_out = (uint64_t)v;
    } else if (op == 0x43) { // f32.const
        const uint8_t *b;
        uint32_t w;
        if (rd_bytes(r, 4, &b) != 0) return -1;
        memcpy(&w, b, 4);
        *bits_out = w;
    } else if (op == 0x44) { // f64.const
        const uint8_t *b;
        uint64_t w;
        if (rd_bytes(r, 8, &b) != 0) return -1;
        memcpy(&w, b, 8);
        *bits_out = w;
    } else {
        return -1;
    }
    uint8_t end_op;
    if (rd_u8(r, &end_op) != 0 || end_op != 0x0b) return -1;
    return 0;
}

// ---- Module parsing -------------------------------------------------------------------------

int wasm_jit_module_parse(WasmJitModule *mod, const uint8_t *bytes, size_t len) {
    memset(mod, 0, sizeof(*mod));
    mod->start_func = -1;
    if (!bytes || len < 8) return -1;
    if (bytes[0] != 0x00 || bytes[1] != 0x61 || bytes[2] != 0x73 || bytes[3] != 0x6d) return -1;
    if (bytes[4] != 0x01 || bytes[5] != 0x00 || bytes[6] != 0x00 || bytes[7] != 0x00) return -1;

    mod->raw = (uint8_t *)malloc(len);
    if (!mod->raw) return -1;
    memcpy(mod->raw, bytes, len);
    mod->raw_len = len;

    Rd r = {mod->raw + 8, mod->raw + len};
    uint8_t last_sec_id = 0;
    while (r.p < r.end) {
        uint8_t sec_id;
        uint32_t sec_len;
        const uint8_t *sec_bytes;
        if (rd_u8(&r, &sec_id) != 0 || rd_u32(&r, &sec_len) != 0 || rd_bytes(&r, sec_len, &sec_bytes) != 0) {
            goto fail;
        }
        if (sec_id != 0) {
            // Canonical WASM section order (1..12, no duplicates; DataCount=12 may precede Code=10).
            if (sec_id > 12) goto fail;
            if (sec_id != 12) {
                if (sec_id <= last_sec_id) goto fail;
                last_sec_id = sec_id;
            }
        }
        Rd s = {sec_bytes, sec_bytes + sec_len};

        switch (sec_id) {
        case 0: // custom
            break;

        case 1: { // type
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->types = (WasmFuncType *)calloc(count ? count : 1, sizeof(*mod->types));
            if (!mod->types) goto fail;
            mod->type_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t form;
                uint32_t np, nr;
                const uint8_t *pb, *rb;
                if (rd_u8(&s, &form) != 0 || form != 0x60) goto fail;
                if (rd_u32(&s, &np) != 0 || np > 1024 || rd_bytes(&s, np, &pb) != 0) goto fail;
                if (rd_u32(&s, &nr) != 0 || nr > 1024 || rd_bytes(&s, nr, &rb) != 0) goto fail;
                mod->types[i].param_count = np;
                mod->types[i].result_count = nr;
                if (np) {
                    mod->types[i].params = (uint8_t *)malloc(np);
                    if (!mod->types[i].params) goto fail;
                    memcpy(mod->types[i].params, pb, np);
                }
                if (nr) {
                    mod->types[i].results = (uint8_t *)malloc(nr);
                    if (!mod->types[i].results) goto fail;
                    memcpy(mod->types[i].results, rb, nr);
                }
            }
            break;
        }

        case 2: { // import
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->imports = (WasmImport *)calloc(count ? count : 1, sizeof(*mod->imports));
            if (!mod->imports) goto fail;
            mod->import_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                if (rd_str(&s, &mod->imports[i].module) != 0 || rd_str(&s, &mod->imports[i].name) != 0) goto fail;
                if (rd_u8(&s, &mod->imports[i].kind) != 0) goto fail;
                switch (mod->imports[i].kind) {
                case 0: // func
                    if (rd_u32(&s, &mod->imports[i].type_idx) != 0) goto fail;
                    if (mod->imports[i].type_idx >= mod->type_count) goto fail;
                    mod->import_func_count++;
                    break;
                case 1: { // table
                    uint8_t et;
                    uint32_t mn, mx;
                    int hm;
                    if (mod->has_table || rd_u8(&s, &et) != 0 || et != 0x70 || rd_limits(&s, &mn, &mx, &hm) != 0)
                        goto fail;
                    mod->has_table = 1;
                    mod->table_min = mn;
                    mod->table_max = mx;
                    break;
                }
                case 2: { // memory
                    uint32_t mn, mx;
                    int hm;
                    if (mod->has_memory || rd_limits(&s, &mn, &mx, &hm) != 0) goto fail;
                    mod->has_memory = 1;
                    mod->mem_min_pages = mn;
                    mod->mem_max_pages = mx;
                    mod->has_mem_max = hm;
                    break;
                }
                case 3: { // global
                    uint8_t vt, mut;
                    if (rd_u8(&s, &vt) != 0 || rd_u8(&s, &mut) != 0) goto fail;
                    mod->imports[i].global_val_type = vt;
                    mod->imports[i].global_mut = mut;
                    mod->import_global_count++;
                    break;
                }
                default:
                    goto fail;
                }
            }
            if (mod->import_global_count > 0) {
                mod->globals = (WasmGlobalDef *)calloc(mod->import_global_count, sizeof(*mod->globals));
                if (!mod->globals) goto fail;
                uint32_t gi = 0;
                for (uint32_t i = 0; i < count; ++i) {
                    if (mod->imports[i].kind == 3) {
                        mod->globals[gi].val_type = mod->imports[i].global_val_type;
                        mod->globals[gi].mut = mod->imports[i].global_mut;
                        mod->globals[gi].init_bits = 0;
                        ++gi;
                    }
                }
                mod->global_count = mod->import_global_count;
            }
            break;
        }

        case 3: { // function
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 131072) goto fail;
            mod->func_type_indices = (uint32_t *)calloc(count ? count : 1, sizeof(uint32_t));
            if (!mod->func_type_indices) goto fail;
            mod->func_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                if (rd_u32(&s, &mod->func_type_indices[i]) != 0) goto fail;
                if (mod->func_type_indices[i] >= mod->type_count) goto fail;
            }
            break;
        }

        case 4: { // table
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 1u || (count == 1u && mod->has_table)) goto fail;
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t et;
                uint32_t mn, mx;
                int hm;
                if (rd_u8(&s, &et) != 0 || et != 0x70 || rd_limits(&s, &mn, &mx, &hm) != 0) goto fail;
                mod->has_table = 1;
                mod->table_min = mn;
                mod->table_max = mx;
            }
            break;
        }

        case 5: { // memory
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 1u || (count == 1u && mod->has_memory)) goto fail;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t mn, mx;
                int hm;
                if (rd_limits(&s, &mn, &mx, &hm) != 0) goto fail;
                mod->has_memory = 1;
                mod->mem_min_pages = mn;
                mod->mem_max_pages = mx;
                mod->has_mem_max = hm;
            }
            break;
        }

        case 6: { // global
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            uint32_t base = mod->import_global_count;
            uint32_t total = base + count;
            if (total > 65536) goto fail;
            WasmGlobalDef *g = (WasmGlobalDef *)calloc(total ? total : 1, sizeof(*g));
            if (!g) goto fail;
            if (base > 0 && mod->globals) memcpy(g, mod->globals, base * sizeof(*g));
            free(mod->globals);
            mod->globals = g;
            mod->global_count = total;
            for (uint32_t i = 0; i < count; ++i) {
                if (rd_u8(&s, &mod->globals[base + i].val_type) != 0 ||
                    rd_u8(&s, &mod->globals[base + i].mut) != 0)
                    goto fail;
                if (rd_const_expr(&s, &mod->globals[base + i].init_bits) != 0) goto fail;
            }
            break;
        }

        case 7: { // export
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->exports = (WasmExport *)calloc(count ? count : 1, sizeof(*mod->exports));
            if (!mod->exports) goto fail;
            mod->export_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                if (rd_str(&s, &mod->exports[i].name) != 0) goto fail;
                if (rd_u8(&s, &mod->exports[i].kind) != 0 || rd_u32(&s, &mod->exports[i].index) != 0) goto fail;
            }
            break;
        }

        case 8: { // start
            uint32_t idx;
            if (rd_u32(&s, &idx) != 0 || idx > (uint32_t)INT32_MAX) goto fail;
            mod->start_func = (int32_t)idx;
            break;
        }

        case 9: { // element
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->elems = (WasmElemSeg *)calloc(count ? count : 1, sizeof(*mod->elems));
            if (!mod->elems) goto fail;
            mod->elem_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t flags;
                uint64_t off_bits = 0;
                uint32_t n;
                if (rd_u32(&s, &flags) != 0 || flags != 0) goto fail;
                if (rd_const_expr(&s, &off_bits) != 0) goto fail;
                if (rd_u32(&s, &n) != 0 || n > 131072) goto fail;
                mod->elems[i].offset = (uint32_t)off_bits;
                mod->elems[i].count = n;
                if (n) {
                    mod->elems[i].func_indices = (uint32_t *)malloc(n * sizeof(uint32_t));
                    if (!mod->elems[i].func_indices) goto fail;
                    for (uint32_t j = 0; j < n; ++j) {
                        if (rd_u32(&s, &mod->elems[i].func_indices[j]) != 0) goto fail;
                    }
                }
            }
            break;
        }

        case 10: { // code
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count != mod->func_count) goto fail;
            mod->funcs = (WasmFuncDef *)calloc(count ? count : 1, sizeof(*mod->funcs));
            if (!mod->funcs) goto fail;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t blen;
                const uint8_t *bbytes;
                if (rd_u32(&s, &blen) != 0 || rd_bytes(&s, blen, &bbytes) != 0) goto fail;
                mod->funcs[i].body = bbytes;
                mod->funcs[i].body_len = blen;
                mod->funcs[i].type_idx = mod->func_type_indices[i];
            }
            break;
        }

        case 11: { // data
            uint32_t count;
            if (rd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->datas = (WasmDataSeg *)calloc(count ? count : 1, sizeof(*mod->datas));
            if (!mod->datas) goto fail;
            mod->data_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t flags;
                if (rd_u32(&s, &flags) != 0) goto fail;
                if (flags == 0) {
                    uint64_t off_bits = 0;
                    uint32_t dlen;
                    const uint8_t *dbytes;
                    if (rd_const_expr(&s, &off_bits) != 0) goto fail;
                    if (rd_u32(&s, &dlen) != 0 || rd_bytes(&s, dlen, &dbytes) != 0) goto fail;
                    mod->datas[i].offset = (uint32_t)off_bits;
                    mod->datas[i].bytes = dbytes;
                    mod->datas[i].len = dlen;
                    mod->datas[i].passive = 0;
                } else if (flags == 1) {
                    uint32_t dlen;
                    const uint8_t *dbytes;
                    if (rd_u32(&s, &dlen) != 0 || rd_bytes(&s, dlen, &dbytes) != 0) goto fail;
                    mod->datas[i].bytes = dbytes;
                    mod->datas[i].len = dlen;
                    mod->datas[i].passive = 1;
                } else {
                    goto fail;
                }
            }
            break;
        }

        case 12: // data count
            break;

        default:
            goto fail;
        }
        if (sec_id >= 1 && sec_id <= 11 && s.p != s.end) goto fail;
    }

    if (mod->func_count > 0 && !mod->funcs) goto fail;
    if (mod->has_memory && mod->has_mem_max && mod->mem_min_pages > mod->mem_max_pages) goto fail;
    if (mod->has_table && mod->table_min > 131072u) goto fail;
    uint32_t total_funcs = mod->import_func_count + mod->func_count;
    if (mod->start_func >= 0) {
        uint32_t sf = (uint32_t)mod->start_func;
        if (sf >= total_funcs) goto fail;
        uint32_t stidx = UINT32_MAX;
        if (sf < mod->import_func_count) {
            uint32_t fi = 0;
            for (uint32_t i = 0; i < mod->import_count; ++i) {
                if (mod->imports[i].kind == 0) {
                    if (fi == sf) {
                        stidx = mod->imports[i].type_idx;
                        break;
                    }
                    ++fi;
                }
            }
        } else {
            stidx = mod->func_type_indices[sf - mod->import_func_count];
        }
        if (stidx >= mod->type_count || mod->types[stidx].param_count != 0 || mod->types[stidx].result_count != 0)
            goto fail;
    }
    for (uint32_t i = 0; i < mod->elem_count; ++i) {
        for (uint32_t j = 0; j < mod->elems[i].count; ++j) {
            if (mod->elems[i].func_indices[j] >= total_funcs) goto fail;
        }
    }
    return 0;

fail:
    wasm_jit_module_destroy(mod);
    return -1;
}

void wasm_jit_module_destroy(WasmJitModule *mod) {
    if (!mod) return;
    if (mod->types) {
        for (uint32_t i = 0; i < mod->type_count; ++i) {
            free(mod->types[i].params);
            free(mod->types[i].results);
        }
        free(mod->types);
    }
    if (mod->imports) {
        for (uint32_t i = 0; i < mod->import_count; ++i) {
            free(mod->imports[i].module);
            free(mod->imports[i].name);
        }
        free(mod->imports);
    }
    if (mod->exports) {
        for (uint32_t i = 0; i < mod->export_count; ++i) free(mod->exports[i].name);
        free(mod->exports);
    }
    if (mod->elems) {
        for (uint32_t i = 0; i < mod->elem_count; ++i) free(mod->elems[i].func_indices);
        free(mod->elems);
    }
    free(mod->func_type_indices);
    free(mod->funcs);
    free(mod->globals);
    free(mod->datas);
    free(mod->raw);
    memset(mod, 0, sizeof(*mod));
}

int32_t wasm_jit_module_find_export_func(const WasmJitModule *mod, const char *name) {
    if (!mod || !name) return -1;
    for (uint32_t i = 0; i < mod->export_count; ++i) {
        if (mod->exports[i].kind == 0 && strcmp(mod->exports[i].name, name) == 0) {
            return (int32_t)mod->exports[i].index;
        }
    }
    return -1;
}

int32_t wasm_jit_module_find_import_func(const WasmJitModule *mod, const char *module_name, const char *name) {
    if (!mod || !module_name || !name) return -1;
    uint32_t fi = 0;
    for (uint32_t i = 0; i < mod->import_count; ++i) {
        if (mod->imports[i].kind == 0) {
            if (strcmp(mod->imports[i].module, module_name) == 0 && strcmp(mod->imports[i].name, name) == 0) {
                return (int32_t)fi;
            }
            ++fi;
        }
    }
    return -1;
}

int32_t wasm_jit_module_find_import_global(const WasmJitModule *mod, const char *module_name, const char *name) {
    if (!mod || !module_name || !name) return -1;
    uint32_t gi = 0;
    for (uint32_t i = 0; i < mod->import_count; ++i) {
        if (mod->imports[i].kind == 3) {
            if (strcmp(mod->imports[i].module, module_name) == 0 && strcmp(mod->imports[i].name, name) == 0) {
                return (int32_t)gi;
            }
            ++gi;
        }
    }
    return -1;
}

void wasm_jit_compiled_destroy(WasmJitCompiled *comp) {
    if (!comp) return;
    free(comp->func_offsets);
    memset(comp, 0, sizeof(*comp));
}

// ---- Instance lifecycle ---------------------------------------------------------------------

enum { WASM_PAGE_BYTES = 65536, WASM_STACK_SLOTS = 65536 };

int wasm_jit_instance_init(WasmJitInstance *inst, const WasmJitCompiled *comp, WasmJitImportFn import_fn,
                           void *import_ctx) {
    memset(inst, 0, sizeof(*inst));
    if (!comp || !comp->module) return -1;
    const WasmJitModule *m = comp->module;
    inst->module = m;
    inst->compiled = comp;
    inst->import_fn = import_fn;
    inst->import_ctx = import_ctx;

    // Linear memory
    uint32_t pages = m->has_memory ? m->mem_min_pages : 0;
    inst->mem_max_pages = m->has_memory ? (m->has_mem_max ? m->mem_max_pages : 65536u) : 0;
    if (pages > 16384u) goto fail; // 1 GiB cap
    if (pages > 0) {
        inst->mem_size = (uint64_t)pages * WASM_PAGE_BYTES;
        inst->mem = (uint8_t *)calloc(1, (size_t)inst->mem_size);
        if (!inst->mem) goto fail;
    }

    // Active data segments
    for (uint32_t i = 0; i < m->data_count; ++i) {
        if (m->datas[i].passive) continue;
        uint64_t off = m->datas[i].offset;
        uint64_t len = m->datas[i].len;
        if (len > inst->mem_size || off > inst->mem_size - len) goto fail;
        if (len > 0) memcpy(inst->mem + off, m->datas[i].bytes, (size_t)len);
    }

    // Globals
    inst->global_count = m->global_count;
    if (m->global_count > 0) {
        inst->globals = (uint64_t *)calloc(m->global_count, sizeof(uint64_t));
        if (!inst->globals) goto fail;
        for (uint32_t i = 0; i < m->global_count; ++i) inst->globals[i] = m->globals[i].init_bits;
    }

    // Indirect call table
    if (m->has_table) {
        inst->table_len = m->table_min;
        if (inst->table_len > 0) {
            inst->table = (uint32_t *)malloc(inst->table_len * sizeof(uint32_t));
            if (!inst->table) goto fail;
            for (uint32_t i = 0; i < inst->table_len; ++i) inst->table[i] = UINT32_MAX;
        }
        for (uint32_t i = 0; i < m->elem_count; ++i) {
            uint32_t off = m->elems[i].offset;
            uint32_t n = m->elems[i].count;
            if (n > inst->table_len || off > inst->table_len - n) goto fail;
            for (uint32_t j = 0; j < n; ++j) inst->table[off + j] = m->elems[i].func_indices[j];
        }
    }

    // Function dispatch table (imports followed by defined functions)
    inst->total_funcs = m->import_func_count + m->func_count;
    if (inst->total_funcs > 0) {
        inst->fn_ptrs = (uintptr_t *)calloc(inst->total_funcs, sizeof(uintptr_t));
        inst->fn_type_indices = (uint32_t *)calloc(inst->total_funcs, sizeof(uint32_t));
        if (!inst->fn_ptrs || !inst->fn_type_indices) goto fail;
        uint32_t imp_idx = 0;
        for (uint32_t i = 0; i < m->import_count; ++i) {
            if (m->imports[i].kind == 0) {
                inst->fn_ptrs[imp_idx] = 0;
                inst->fn_type_indices[imp_idx] = m->imports[i].type_idx;
                ++imp_idx;
            }
        }
        for (uint32_t i = 0; i < m->func_count; ++i) {
            inst->fn_ptrs[m->import_func_count + i] = comp->code_base + comp->func_offsets[i];
            inst->fn_type_indices[m->import_func_count + i] = m->func_type_indices[i];
        }
    }

    // Operand + local stack
    inst->stack = (uint64_t *)calloc(WASM_STACK_SLOTS, sizeof(uint64_t));
    if (!inst->stack) goto fail;
    inst->stack_end = inst->stack + WASM_STACK_SLOTS;
    inst->sp = inst->stack;

    if (m->start_func >= 0) {
        uint64_t dummy = 0;
        if (wasm_jit_call(inst, (uint32_t)m->start_func, &dummy) != 0) goto fail;
    }
    return 0;

fail:
    wasm_jit_instance_destroy(inst);
    return -1;
}

void wasm_jit_instance_destroy(WasmJitInstance *inst) {
    if (!inst) return;
    free(inst->mem);
    free(inst->globals);
    free(inst->table);
    free(inst->fn_ptrs);
    free(inst->fn_type_indices);
    free(inst->stack);
    memset(inst, 0, sizeof(*inst));
}

uint32_t wasm_jit_memory_grow(WasmJitInstance *inst, uint32_t delta_pages) {
    uint32_t cur = (uint32_t)(inst->mem_size / WASM_PAGE_BYTES);
    if (delta_pages == 0) return cur;
    if (delta_pages > inst->mem_max_pages || cur > inst->mem_max_pages - delta_pages) return UINT32_MAX;
    uint32_t next = cur + delta_pages;
    if (next > 16384u) return UINT32_MAX;
    uint64_t new_size = (uint64_t)next * WASM_PAGE_BYTES;
    uint8_t *p = (uint8_t *)realloc(inst->mem, (size_t)new_size);
    if (!p) return UINT32_MAX;
    memset(p + inst->mem_size, 0, (size_t)(new_size - inst->mem_size));
    inst->mem = p;
    inst->mem_size = new_size;
    return cur;
}

int wasm_jit_call(WasmJitInstance *inst, uint32_t func_idx, uint64_t *args_and_results) {
    if (!inst || func_idx >= inst->total_funcs) {
        if (inst) inst->last_trap = WASM_TRAP_CALL_INDIRECT_OOB;
        return WASM_TRAP_CALL_INDIRECT_OOB;
    }
    if (func_idx < inst->module->import_func_count) {
        if (!inst->import_fn) {
            inst->last_trap = WASM_TRAP_IMPORT_MISSING;
            return WASM_TRAP_IMPORT_MISSING;
        }
        int rc = inst->import_fn(inst, func_idx, args_and_results, inst->import_ctx);
        if (rc) inst->last_trap = (uint32_t)rc;
        return rc;
    }
    WasmJitEntryFn fn = (WasmJitEntryFn)inst->fn_ptrs[func_idx];
    return fn(inst, args_and_results);
}
