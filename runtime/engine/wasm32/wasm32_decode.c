#include "wasm32_internal.h"

static void set_err(char *err, size_t cap, const char *msg) {
    if (!err || cap == 0) return;
    snprintf(err, cap, "%s", msg ? msg : "wasm32 decode error");
}

static void skip_blocktype(const uint8_t *buf, size_t len, size_t *pos) {
    if (*pos >= len) return;
    uint8_t b = buf[*pos];
    if (b == 0x40u || b == 0x7fu || b == 0x7eu || b == 0x7du || b == 0x7cu ||
        b == 0x7bu || b == 0x70u || b == 0x6fu || b == 0x69u) {
        (*pos)++;
        return;
    }
    (void)wasm_read_sleb32(buf, len, pos);
}

static void blocktype_arity(const WasmModule *mod, const uint8_t *buf, size_t len, size_t *pos,
                            uint32_t *out_params, uint32_t *out_results) {
    *out_params = 0;
    *out_results = 0;
    if (*pos >= len) return;
    uint8_t b = buf[*pos];
    if (b == 0x40u) {
        (*pos)++;
        return;
    }
    if (b == 0x7fu || b == 0x7eu || b == 0x7du || b == 0x7cu ||
        b == 0x7bu || b == 0x70u || b == 0x6fu || b == 0x69u) {
        (*pos)++;
        *out_results = 1;
        return;
    }
    int32_t tidx = wasm_read_sleb32(buf, len, pos);
    if (tidx >= 0 && (uint32_t)tidx < mod->ntypes) {
        *out_params = mod->types[tidx].nparams;
        *out_results = mod->types[tidx].nresults;
    }
}

size_t wasm32_step_instr(const uint8_t *buf, size_t len, size_t pos) {
    if (pos >= len) return len;
    uint8_t op = buf[pos++];
    switch (op) {
    case 0x00: case 0x01: case 0x05: case 0x0a: case 0x0b: case 0x0f:
    case 0x19: case 0x1a: case 0x1b: case 0xd1:
        return pos;
    case 0x02: case 0x03: case 0x04: case 0x06:
        skip_blocktype(buf, len, &pos);
        return pos;
    case 0x1f: { // try_table: blocktype + vec(catch_clause)
        skip_blocktype(buf, len, &pos);
        uint32_t nc = wasm_read_uleb32(buf, len, &pos);
        for (uint32_t i = 0; i < nc && pos < len; ++i) {
            uint8_t kind = buf[pos++];
            if (kind == 0 || kind == 1) (void)wasm_read_uleb32(buf, len, &pos); // tag_idx
            (void)wasm_read_uleb32(buf, len, &pos); // label_idx
        }
        return pos;
    }
    case 0x07: case 0x08: case 0x09: case 0x0c: case 0x0d: case 0x10:
    case 0x18: case 0x20: case 0x21: case 0x22: case 0x23: case 0x24:
    case 0x25: case 0x26: case 0xd0: case 0xd2:
        (void)wasm_read_uleb32(buf, len, &pos);
        return pos;
    case 0x0e: { // br_table
        uint32_t cnt = wasm_read_uleb32(buf, len, &pos);
        for (uint32_t i = 0; i <= cnt && pos < len; ++i) (void)wasm_read_uleb32(buf, len, &pos);
        return pos;
    }
    case 0x11: // call_indirect
        (void)wasm_read_uleb32(buf, len, &pos);
        (void)wasm_read_uleb32(buf, len, &pos);
        return pos;
    case 0x1c: { // select t*
        uint32_t cnt = wasm_read_uleb32(buf, len, &pos);
        pos = (pos + cnt <= len) ? pos + cnt : len;
        return pos;
    }
    case 0x3f: case 0x40: // memory.size / memory.grow
        (void)wasm_read_uleb32(buf, len, &pos);
        return pos;
    case 0x41: (void)wasm_read_sleb32(buf, len, &pos); return pos;
    case 0x42: (void)wasm_read_sleb64(buf, len, &pos); return pos;
    case 0x43: return (pos + 4 <= len) ? pos + 4 : len;
    case 0x44: return (pos + 8 <= len) ? pos + 8 : len;
    case 0xfc: {
        uint32_t sub = wasm_read_uleb32(buf, len, &pos);
        if (sub <= 7) return pos; // trunc_sat
        if (sub == 8 || sub == 10 || sub == 12 || sub == 14) { // memory.init/copy, table.init/copy
            (void)wasm_read_uleb32(buf, len, &pos);
            (void)wasm_read_uleb32(buf, len, &pos);
        } else if (sub == 9 || sub == 11 || sub == 13 || sub == 15 || sub == 16 || sub == 17) {
            (void)wasm_read_uleb32(buf, len, &pos);
        }
        return pos;
    }
    case 0xfe: { // atomics
        uint32_t sub = wasm_read_uleb32(buf, len, &pos);
        if (sub == 0x03) { // atomic.fence
            if (pos < len) pos++;
        } else {
            (void)wasm_read_uleb32(buf, len, &pos); // align
            (void)wasm_read_uleb32(buf, len, &pos); // offset
        }
        return pos;
    }
    default:
        if (op >= 0x28 && op <= 0x3e) { // memarg: align + offset
            (void)wasm_read_uleb32(buf, len, &pos);
            (void)wasm_read_uleb32(buf, len, &pos);
        }
        return pos;
    }
}

static int build_ctrl_table(const WasmModule *mod, WasmCodeFunc *fn) {
    uint32_t len = fn->code_len;
    fn->ctrl_map = (int32_t *)malloc(sizeof(int32_t) * (len ? len : 1));
    if (!fn->ctrl_map) return -1;
    for (uint32_t i = 0; i < len; ++i) fn->ctrl_map[i] = -1;

    uint32_t cap = 16;
    fn->ctrl = (WasmCtrlEntry *)malloc(sizeof(WasmCtrlEntry) * cap);
    if (!fn->ctrl) return -1;
    fn->nctrl = 0;

    uint32_t stk_cap = 32;
    uint32_t *stk = (uint32_t *)malloc(sizeof(uint32_t) * stk_cap);
    if (!stk) return -1;
    uint32_t sp = 0;

    size_t pos = 0;
    while (pos < len) {
        uint32_t pc = (uint32_t)pos;
        uint8_t op = fn->code[pos];
        if (op == 0x02 || op == 0x03 || op == 0x04 || op == 0x06 || op == 0x1f) {
            if (fn->nctrl >= cap) {
                cap *= 2;
                WasmCtrlEntry *nc = (WasmCtrlEntry *)realloc(fn->ctrl, sizeof(WasmCtrlEntry) * cap);
                if (!nc) { free(stk); return -1; }
                fn->ctrl = nc;
            }
            size_t bt_pos = pos + 1;
            uint32_t np = 0, nr = 0;
            blocktype_arity(mod, fn->code, len, &bt_pos, &np, &nr);
            uint32_t idx = fn->nctrl++;
            memset(&fn->ctrl[idx], 0, sizeof(WasmCtrlEntry));
            fn->ctrl[idx].pc = pc;
            fn->ctrl[idx].end_pc = len;
            fn->ctrl[idx].param_arity = np;
            fn->ctrl[idx].arity = (op == 0x03) ? np : nr;
            fn->ctrl[idx].op = op;
            fn->ctrl[idx].delegate_depth = -1;
            fn->ctrl_map[pc] = (int32_t)idx;
            if (sp >= stk_cap) {
                stk_cap *= 2;
                uint32_t *ns = (uint32_t *)realloc(stk, sizeof(uint32_t) * stk_cap);
                if (!ns) { free(stk); return -1; }
                stk = ns;
            }
            stk[sp++] = idx;
            pos = wasm32_step_instr(fn->code, len, pos);
        } else if (op == 0x05) { // else
            if (sp > 0) {
                uint32_t idx = stk[sp - 1];
                fn->ctrl[idx].else_pc = pc + 1;
                fn->ctrl_map[pc] = (int32_t)idx;
            }
            pos = pc + 1;
        } else if (op == 0x07 || op == 0x19) { // catch / catch_all
            size_t next_p = pos + 1;
            uint32_t tag_idx = UINT32_MAX;
            if (op == 0x07) tag_idx = wasm_read_uleb32(fn->code, len, &next_p);
            if (sp > 0) {
                uint32_t idx = stk[sp - 1];
                if (fn->ctrl[idx].ncatches < 8) {
                    uint32_t ci = fn->ctrl[idx].ncatches++;
                    fn->ctrl[idx].catch_pcs[ci] = (uint32_t)next_p;
                    fn->ctrl[idx].catch_tags[ci] = tag_idx;
                }
                fn->ctrl_map[pc] = (int32_t)idx;
            }
            pos = next_p;
        } else if (op == 0x18) { // delegate
            size_t next_p = pos + 1;
            uint32_t d = wasm_read_uleb32(fn->code, len, &next_p);
            if (sp > 0) {
                uint32_t idx = stk[--sp];
                fn->ctrl[idx].end_pc = (uint32_t)next_p;
                fn->ctrl[idx].delegate_depth = (int32_t)d;
                fn->ctrl_map[pc] = (int32_t)idx;
            }
            pos = next_p;
        } else if (op == 0x0b) { // end
            if (sp > 0) {
                uint32_t idx = stk[--sp];
                fn->ctrl[idx].end_pc = pc + 1;
                fn->ctrl_map[pc] = (int32_t)idx;
            }
            pos = pc + 1;
        } else {
            pos = wasm32_step_instr(fn->code, len, pos);
        }
    }
    free(stk);
    return 0;
}

static void parse_dylink0(WasmModule *mod, const uint8_t *buf, size_t start, size_t end) {
    mod->dylink.present = 1;
    size_t pos = start;
    while (pos < end) {
        uint8_t sub = buf[pos++];
        if (pos >= end) break;
        uint32_t sz = wasm_read_uleb32(buf, end, &pos);
        size_t sub_end = pos + sz;
        if (sub_end > end) sub_end = end;
        if (sub == 1) { // WASM_DYLINK_MEM_INFO
            if (pos < sub_end) mod->dylink.mem_size = wasm_read_uleb32(buf, sub_end, &pos);
            if (pos < sub_end) mod->dylink.mem_align = wasm_read_uleb32(buf, sub_end, &pos);
            if (pos < sub_end) mod->dylink.table_size = wasm_read_uleb32(buf, sub_end, &pos);
            if (pos < sub_end) mod->dylink.table_align = wasm_read_uleb32(buf, sub_end, &pos);
        } else if (sub == 2) { // WASM_DYLINK_NEEDED
            uint32_t cnt = (pos < sub_end) ? wasm_read_uleb32(buf, sub_end, &pos) : 0;
            if (cnt > 0 && cnt < 4096) {
                mod->dylink.needed = (char **)calloc(cnt, sizeof(char *));
                if (mod->dylink.needed) {
                    for (uint32_t i = 0; i < cnt && pos < sub_end; ++i) {
                        uint32_t slen = wasm_read_uleb32(buf, sub_end, &pos);
                        if (pos + slen > sub_end) break;
                        mod->dylink.needed[mod->dylink.nneeded++] = wasm_strndup((const char *)(buf + pos), slen);
                        pos += slen;
                    }
                }
            }
        }
        pos = sub_end;
    }
}

static size_t skip_const_expr(const uint8_t *buf, size_t end, size_t pos) {
    while (pos < end && buf[pos] != 0x0bu) {
        pos = wasm32_step_instr(buf, end, pos);
    }
    if (pos < end && buf[pos] == 0x0bu) pos++;
    return pos;
}

WasmModule *wasm32_module_decode(const uint8_t *bytes, size_t size, char *err, size_t err_cap) {
    if (!wasm32_is_magic(bytes, size)) {
        set_err(err, err_cap, "bad wasm magic");
        return NULL;
    }
    WasmModule *mod = (WasmModule *)calloc(1, sizeof(WasmModule));
    if (!mod) { set_err(err, err_cap, "oom"); return NULL; }
    mod->start_func = -1;
    mod->raw = (uint8_t *)malloc(size);
    if (!mod->raw) { free(mod); set_err(err, err_cap, "oom"); return NULL; }
    memcpy(mod->raw, bytes, size);
    mod->raw_size = size;

    const uint8_t *buf = mod->raw;
    size_t pos = 8;
    while (pos < size) {
        uint8_t sec_id = buf[pos++];
        uint32_t sec_len = wasm_read_uleb32(buf, size, &pos);
        size_t sec_end = pos + sec_len;
        if (sec_end > size) { set_err(err, err_cap, "truncated wasm section"); goto fail; }
        size_t p = pos;

        if (sec_id == 0) { // Custom
            uint32_t nlen = wasm_read_uleb32(buf, sec_end, &p);
            if (p + nlen <= sec_end) {
                if (nlen == 8 && memcmp(buf + p, "dylink.0", 8) == 0) {
                    parse_dylink0(mod, buf, p + nlen, sec_end);
                }
            }
        } else if (sec_id == 1) { // Type
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->types = (WasmFuncType *)calloc(cnt ? cnt : 1, sizeof(WasmFuncType));
            if (!mod->types) goto oom;
            mod->ntypes = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                p++; // 0x60
                uint32_t np = wasm_read_uleb32(buf, sec_end, &p);
                mod->types[i].nparams = np;
                if (np) {
                    mod->types[i].params = (uint8_t *)malloc(np);
                    if (!mod->types[i].params || p + np > sec_end) goto oom;
                    memcpy(mod->types[i].params, buf + p, np);
                    p += np;
                }
                uint32_t nr = wasm_read_uleb32(buf, sec_end, &p);
                mod->types[i].nresults = nr;
                if (nr) {
                    mod->types[i].results = (uint8_t *)malloc(nr);
                    if (!mod->types[i].results || p + nr > sec_end) goto oom;
                    memcpy(mod->types[i].results, buf + p, nr);
                    p += nr;
                }
            }
        } else if (sec_id == 2) { // Import
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->imports = (WasmImport *)calloc(cnt ? cnt : 1, sizeof(WasmImport));
            if (!mod->imports) goto oom;
            mod->nimports = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                uint32_t mlen = wasm_read_uleb32(buf, sec_end, &p);
                if (p + mlen > sec_end) goto fail;
                mod->imports[i].module = wasm_strndup((const char *)(buf + p), mlen);
                p += mlen;
                uint32_t nlen = wasm_read_uleb32(buf, sec_end, &p);
                if (p + nlen > sec_end) goto fail;
                mod->imports[i].name = wasm_strndup((const char *)(buf + p), nlen);
                p += nlen;
                uint8_t kind = buf[p++];
                mod->imports[i].kind = kind;
                if (kind == 0) { // func
                    mod->imports[i].type_idx = wasm_read_uleb32(buf, sec_end, &p);
                    mod->num_imp_funcs++;
                } else if (kind == 1) { // table
                    p++; // reftype
                    uint8_t fl = buf[p++];
                    (void)wasm_read_uleb32(buf, sec_end, &p);
                    if (fl & 1) (void)wasm_read_uleb32(buf, sec_end, &p);
                } else if (kind == 2) { // memory
                    uint8_t fl = buf[p++];
                    uint32_t init_p = wasm_read_uleb32(buf, sec_end, &p);
                    uint32_t max_p = (fl & 1) ? wasm_read_uleb32(buf, sec_end, &p) : 65536u;
                    if (!mod->has_mem) {
                        mod->mem_init_pages = init_p;
                        mod->mem_max_pages = max_p;
                    }
                } else if (kind == 3) { // global
                    mod->imports[i].valtype = buf[p++];
                    mod->imports[i].mutability = buf[p++];
                    mod->num_imp_globals++;
                } else if (kind == 4) { // tag
                    p++; // attr
                    mod->imports[i].type_idx = wasm_read_uleb32(buf, sec_end, &p);
                    mod->num_imp_tags++;
                }
            }
        } else if (sec_id == 3) { // Function
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->funcs = (WasmCodeFunc *)calloc(cnt ? cnt : 1, sizeof(WasmCodeFunc));
            if (!mod->funcs) goto oom;
            mod->nfuncs = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                mod->funcs[i].type_idx = wasm_read_uleb32(buf, sec_end, &p);
            }
        } else if (sec_id == 4) { // Table
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                p++; // reftype
                uint8_t fl = buf[p++];
                uint32_t init_t = wasm_read_uleb32(buf, sec_end, &p);
                if (fl & 1) (void)wasm_read_uleb32(buf, sec_end, &p);
                if (i == 0) { mod->has_table = 1; mod->table_init_len = init_t; }
            }
        } else if (sec_id == 5) { // Memory
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                uint8_t fl = buf[p++];
                uint32_t init_p = wasm_read_uleb32(buf, sec_end, &p);
                uint32_t max_p = (fl & 1) ? wasm_read_uleb32(buf, sec_end, &p) : 65536u;
                if (i == 0) {
                    mod->has_mem = 1;
                    mod->mem_init_pages = init_p;
                    mod->mem_max_pages = max_p;
                }
            }
        } else if (sec_id == 6) { // Global
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->globals = (WasmGlobalDef *)calloc(cnt ? cnt : 1, sizeof(WasmGlobalDef));
            if (!mod->globals) goto oom;
            mod->nglobals = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                mod->globals[i].valtype = buf[p++];
                mod->globals[i].mutability = buf[p++];
                size_t es = p;
                p = skip_const_expr(buf, sec_end, p);
                mod->globals[i].init_expr = buf + es;
                mod->globals[i].init_len = (uint32_t)(p - es);
            }
        } else if (sec_id == 7) { // Export
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->exports = (WasmExport *)calloc(cnt ? cnt : 1, sizeof(WasmExport));
            if (!mod->exports) goto oom;
            mod->nexports = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                uint32_t nlen = wasm_read_uleb32(buf, sec_end, &p);
                if (p + nlen > sec_end) goto fail;
                mod->exports[i].name = wasm_strndup((const char *)(buf + p), nlen);
                p += nlen;
                mod->exports[i].kind = buf[p++];
                mod->exports[i].idx = wasm_read_uleb32(buf, sec_end, &p);
            }
        } else if (sec_id == 8) { // Start
            mod->start_func = (int32_t)wasm_read_uleb32(buf, sec_end, &p);
        } else if (sec_id == 9) { // Element
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->elems = (WasmElemSeg *)calloc(cnt ? cnt : 1, sizeof(WasmElemSeg));
            if (!mod->elems) goto oom;
            mod->nelems = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                uint32_t fl = wasm_read_uleb32(buf, sec_end, &p);
                mod->elems[i].flags = fl;
                if (fl == 0) {
                    size_t es = p;
                    p = skip_const_expr(buf, sec_end, p);
                    mod->elems[i].offset_expr = buf + es;
                    mod->elems[i].offset_len = (uint32_t)(p - es);
                    uint32_t n = wasm_read_uleb32(buf, sec_end, &p);
                    mod->elems[i].count = n;
                    mod->elems[i].func_idxs = (uint32_t *)malloc(sizeof(uint32_t) * (n ? n : 1));
                    if (!mod->elems[i].func_idxs) goto oom;
                    for (uint32_t k = 0; k < n; ++k) mod->elems[i].func_idxs[k] = wasm_read_uleb32(buf, sec_end, &p);
                } else if (fl == 1 || fl == 3) {
                    p++; // elemkind
                    uint32_t n = wasm_read_uleb32(buf, sec_end, &p);
                    mod->elems[i].count = n;
                    mod->elems[i].func_idxs = (uint32_t *)malloc(sizeof(uint32_t) * (n ? n : 1));
                    if (!mod->elems[i].func_idxs) goto oom;
                    for (uint32_t k = 0; k < n; ++k) mod->elems[i].func_idxs[k] = wasm_read_uleb32(buf, sec_end, &p);
                } else if (fl == 2) {
                    mod->elems[i].table_idx = wasm_read_uleb32(buf, sec_end, &p);
                    size_t es = p;
                    p = skip_const_expr(buf, sec_end, p);
                    mod->elems[i].offset_expr = buf + es;
                    mod->elems[i].offset_len = (uint32_t)(p - es);
                    p++; // elemkind
                    uint32_t n = wasm_read_uleb32(buf, sec_end, &p);
                    mod->elems[i].count = n;
                    mod->elems[i].func_idxs = (uint32_t *)malloc(sizeof(uint32_t) * (n ? n : 1));
                    if (!mod->elems[i].func_idxs) goto oom;
                    for (uint32_t k = 0; k < n; ++k) mod->elems[i].func_idxs[k] = wasm_read_uleb32(buf, sec_end, &p);
                } else {
                    // Expr-based element segments (flags 4..7): parse ref.func / ref.null
                    if (fl == 6) mod->elems[i].table_idx = wasm_read_uleb32(buf, sec_end, &p);
                    if ((fl & 1) == 0) {
                        size_t es = p;
                        p = skip_const_expr(buf, sec_end, p);
                        mod->elems[i].offset_expr = buf + es;
                        mod->elems[i].offset_len = (uint32_t)(p - es);
                    }
                    if (fl >= 5) p++; // reftype
                    uint32_t n = wasm_read_uleb32(buf, sec_end, &p);
                    mod->elems[i].count = n;
                    mod->elems[i].func_idxs = (uint32_t *)malloc(sizeof(uint32_t) * (n ? n : 1));
                    if (!mod->elems[i].func_idxs) goto oom;
                    for (uint32_t k = 0; k < n; ++k) {
                        uint32_t fidx = UINT32_MAX;
                        if (p < sec_end && buf[p] == 0xd2u) {
                            p++;
                            fidx = wasm_read_uleb32(buf, sec_end, &p);
                        }
                        p = skip_const_expr(buf, sec_end, p);
                        mod->elems[i].func_idxs[k] = fidx;
                    }
                }
            }
        } else if (sec_id == 10) { // Code
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            if (cnt != mod->nfuncs) { set_err(err, err_cap, "code/func count mismatch"); goto fail; }
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                uint32_t bsz = wasm_read_uleb32(buf, sec_end, &p);
                size_t bend = p + bsz;
                if (bend > sec_end) goto fail;
                uint32_t nruns = wasm_read_uleb32(buf, bend, &p);
                uint32_t total_decl = 0;
                size_t run_start = p;
                for (uint32_t r = 0; r < nruns && p < bend; ++r) {
                    total_decl += wasm_read_uleb32(buf, bend, &p);
                    p++; // valtype
                }
                WasmCodeFunc *fn = &mod->funcs[i];
                uint32_t nparams = (fn->type_idx < mod->ntypes) ? mod->types[fn->type_idx].nparams : 0;
                fn->nlocals = total_decl;
                fn->local_types = (uint8_t *)malloc((nparams + total_decl) ? (nparams + total_decl) : 1);
                if (!fn->local_types) goto oom;
                if (nparams && fn->type_idx < mod->ntypes) {
                    memcpy(fn->local_types, mod->types[fn->type_idx].params, nparams);
                }
                size_t rp = run_start;
                uint32_t loc = nparams;
                for (uint32_t r = 0; r < nruns && rp < bend; ++r) {
                    uint32_t rc = wasm_read_uleb32(buf, bend, &rp);
                    uint8_t vt = buf[rp++];
                    for (uint32_t k = 0; k < rc; ++k) fn->local_types[loc++] = vt;
                }
                fn->code = buf + p;
                fn->code_len = (uint32_t)(bend - p);
                if (build_ctrl_table(mod, fn) != 0) goto oom;
                p = bend;
            }
        } else if (sec_id == 11) { // Data
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->datas = (WasmDataSeg *)calloc(cnt ? cnt : 1, sizeof(WasmDataSeg));
            if (!mod->datas) goto oom;
            mod->ndatas = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                uint32_t fl = wasm_read_uleb32(buf, sec_end, &p);
                mod->datas[i].flags = fl;
                if (fl == 0) {
                    size_t es = p;
                    p = skip_const_expr(buf, sec_end, p);
                    mod->datas[i].offset_expr = buf + es;
                    mod->datas[i].offset_len = (uint32_t)(p - es);
                } else if (fl == 2) {
                    mod->datas[i].mem_idx = wasm_read_uleb32(buf, sec_end, &p);
                    size_t es = p;
                    p = skip_const_expr(buf, sec_end, p);
                    mod->datas[i].offset_expr = buf + es;
                    mod->datas[i].offset_len = (uint32_t)(p - es);
                }
                uint32_t dlen = wasm_read_uleb32(buf, sec_end, &p);
                if (p + dlen > sec_end) goto fail;
                mod->datas[i].bytes = buf + p;
                mod->datas[i].size = dlen;
                p += dlen;
            }
        } else if (sec_id == 13) { // Tag
            uint32_t cnt = wasm_read_uleb32(buf, sec_end, &p);
            mod->tag_types = (uint32_t *)calloc(cnt ? cnt : 1, sizeof(uint32_t));
            if (!mod->tag_types) goto oom;
            mod->ntags = cnt;
            for (uint32_t i = 0; i < cnt && p < sec_end; ++i) {
                p++; // attr
                mod->tag_types[i] = wasm_read_uleb32(buf, sec_end, &p);
            }
        }
        pos = sec_end;
    }
    return mod;

oom:
    set_err(err, err_cap, "wasm32 decode oom");
fail:
    wasm32_module_free(mod);
    return NULL;
}

void wasm32_module_free(WasmModule *mod) {
    if (!mod) return;
    for (uint32_t i = 0; i < mod->ntypes; ++i) {
        free(mod->types[i].params);
        free(mod->types[i].results);
    }
    free(mod->types);
    for (uint32_t i = 0; i < mod->nimports; ++i) {
        free(mod->imports[i].module);
        free(mod->imports[i].name);
    }
    free(mod->imports);
    for (uint32_t i = 0; i < mod->nfuncs; ++i) {
        free(mod->funcs[i].local_types);
        free(mod->funcs[i].ctrl);
        free(mod->funcs[i].ctrl_map);
    }
    free(mod->funcs);
    free(mod->globals);
    for (uint32_t i = 0; i < mod->nexports; ++i) free(mod->exports[i].name);
    free(mod->exports);
    free(mod->tag_types);
    for (uint32_t i = 0; i < mod->nelems; ++i) free(mod->elems[i].func_idxs);
    free(mod->elems);
    free(mod->datas);
    for (uint32_t i = 0; i < mod->dylink.nneeded; ++i) free(mod->dylink.needed[i]);
    free(mod->dylink.needed);
    free(mod->raw);
    free(mod);
}
