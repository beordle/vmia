#include "wasm32_internal.h"

// Exact C11 port of runtime/embed/js/wasm_stream_instrument.mjs so VMIAWASM v1/v2/v3
// snapshots are 100% bit-exact interoperable between browser/Node vmia.wasm and native desktop vmia!

typedef struct {
    uint8_t id;
    size_t start;
    size_t data_start;
    size_t data_end;
    size_t end;
} SecInfo;

typedef struct {
    uint8_t *params;
    uint32_t nparams;
    uint8_t *results;
    uint32_t nresults;
    char sig[128];
} AType;

typedef struct {
    uint8_t op;
    size_t start;
    size_t end;
    uint32_t imm0;
    int32_t block_type;
    uint32_t site_id;
    uint8_t spill_types[64];
    uint32_t nspills;
} AInstr;

static inline int is_num_type(uint8_t t) {
    return t == WASM_VAL_I32 || t == WASM_VAL_I64 || t == WASM_VAL_F32 || t == WASM_VAL_F64;
}

static inline uint32_t val_size(uint8_t t) {
    return (t == WASM_VAL_I64 || t == WASM_VAL_F64) ? 8u : 4u;
}

static void make_sig(AType *t) {
    size_t p = 0;
    for (uint32_t i = 0; i < t->nparams && p + 3 < sizeof(t->sig); ++i) {
        p += (size_t)snprintf(t->sig + p, sizeof(t->sig) - p, "%02x", t->params[i]);
    }
    if (p + 2 < sizeof(t->sig)) t->sig[p++] = ':';
    for (uint32_t i = 0; i < t->nresults && p + 3 < sizeof(t->sig); ++i) {
        p += (size_t)snprintf(t->sig + p, sizeof(t->sig) - p, "%02x", t->results[i]);
    }
    t->sig[p] = '\0';
}

static void emit_local_get(WasmBuf *o, uint32_t i) { wasm_buf_push(o, 0x20); wasm_buf_uleb(o, i); }
static void emit_local_set(WasmBuf *o, uint32_t i) { wasm_buf_push(o, 0x21); wasm_buf_uleb(o, i); }
static void emit_global_get(WasmBuf *o, uint32_t i) { wasm_buf_push(o, 0x23); wasm_buf_uleb(o, i); }
static void emit_i32_const(WasmBuf *o, int32_t v) { wasm_buf_push(o, 0x41); wasm_buf_sleb(o, v); }

static void emit_const_zero(WasmBuf *o, uint8_t t) {
    if (t == WASM_VAL_I32) { wasm_buf_push(o, 0x41); wasm_buf_push(o, 0x00); }
    else if (t == WASM_VAL_I64) { wasm_buf_push(o, 0x42); wasm_buf_push(o, 0x00); }
    else if (t == WASM_VAL_F32) { uint8_t z[5] = {0x43, 0, 0, 0, 0}; wasm_buf_append(o, z, 5); }
    else if (t == WASM_VAL_F64) { uint8_t z[9] = {0x44, 0, 0, 0, 0, 0, 0, 0, 0}; wasm_buf_append(o, z, 9); }
}

static void emit_load(WasmBuf *o, uint8_t t, uint32_t off) {
    uint8_t op = (t == WASM_VAL_I32) ? 0x28 : (t == WASM_VAL_I64) ? 0x29 : (t == WASM_VAL_F32) ? 0x2a : 0x2b;
    uint32_t al = (t == WASM_VAL_I64 || t == WASM_VAL_F64) ? 3u : 2u;
    wasm_buf_push(o, op); wasm_buf_uleb(o, al); wasm_buf_uleb(o, off);
}

static void emit_store(WasmBuf *o, uint8_t t, uint32_t off) {
    uint8_t op = (t == WASM_VAL_I32) ? 0x36 : (t == WASM_VAL_I64) ? 0x37 : (t == WASM_VAL_F32) ? 0x38 : 0x39;
    uint32_t al = (t == WASM_VAL_I64 || t == WASM_VAL_F64) ? 3u : 2u;
    wasm_buf_push(o, op); wasm_buf_uleb(o, al); wasm_buf_uleb(o, off);
}

static void emit_section(WasmBuf *o, uint8_t id, const uint8_t *payload, size_t len) {
    wasm_buf_push(o, id);
    wasm_buf_uleb(o, (uint32_t)len);
    wasm_buf_append(o, payload, len);
}

static void shift_const_expr(const uint8_t *buf, size_t end, size_t *pos, uint32_t ag, WasmBuf *o) {
    while (*pos < end) {
        size_t s = *pos;
        uint8_t op = buf[s];
        size_t nxt = wasm32_step_instr(buf, end, s);
        if (op == 0x23) {
            size_t p = s + 1;
            uint32_t gi = wasm_read_uleb32(buf, end, &p);
            emit_global_get(o, gi >= ag ? gi + 1 : gi);
        } else {
            wasm_buf_append(o, buf + s, nxt - s);
        }
        *pos = nxt;
        if (op == 0x0b) break;
    }
}

static void shift_global_sec(const uint8_t *buf, SecInfo sec, uint32_t ag, WasmBuf *out) {
    WasmBuf pay = {0};
    size_t p = sec.data_start;
    uint32_t n = wasm_read_uleb32(buf, sec.data_end, &p);
    wasm_buf_uleb(&pay, n);
    for (uint32_t i = 0; i < n && p < sec.data_end; ++i) {
        wasm_buf_push(&pay, buf[p++]); // valtype
        wasm_buf_push(&pay, buf[p++]); // mutability
        shift_const_expr(buf, sec.data_end, &p, ag, &pay);
    }
    emit_section(out, 6, pay.data, pay.len);
    free(pay.data);
}

static void shift_export_sec(const uint8_t *buf, SecInfo sec, uint32_t ag, WasmBuf *out) {
    WasmBuf pay = {0};
    size_t p = sec.data_start;
    uint32_t n = wasm_read_uleb32(buf, sec.data_end, &p);
    wasm_buf_uleb(&pay, n);
    for (uint32_t i = 0; i < n && p < sec.data_end; ++i) {
        uint32_t nl = wasm_read_uleb32(buf, sec.data_end, &p);
        wasm_buf_uleb(&pay, nl);
        wasm_buf_append(&pay, buf + p, nl); p += nl;
        uint8_t kind = buf[p++];
        uint32_t idx = wasm_read_uleb32(buf, sec.data_end, &p);
        wasm_buf_push(&pay, kind);
        wasm_buf_uleb(&pay, (kind == 3 && idx >= ag) ? idx + 1 : idx);
    }
    emit_section(out, 7, pay.data, pay.len);
    free(pay.data);
}

static void shift_elem_sec(const uint8_t *buf, SecInfo sec, uint32_t ag, WasmBuf *out) {
    WasmBuf pay = {0};
    size_t p = sec.data_start;
    uint32_t n = wasm_read_uleb32(buf, sec.data_end, &p);
    wasm_buf_uleb(&pay, n);
    for (uint32_t i = 0; i < n && p < sec.data_end; ++i) {
        uint32_t fl = wasm_read_uleb32(buf, sec.data_end, &p);
        wasm_buf_uleb(&pay, fl);
        if (fl == 0) {
            shift_const_expr(buf, sec.data_end, &p, ag, &pay);
            uint32_t c = wasm_read_uleb32(buf, sec.data_end, &p);
            wasm_buf_uleb(&pay, c);
            for (uint32_t k = 0; k < c; ++k) wasm_buf_uleb(&pay, wasm_read_uleb32(buf, sec.data_end, &p));
        } else if (fl == 1 || fl == 3) {
            wasm_buf_push(&pay, buf[p++]);
            uint32_t c = wasm_read_uleb32(buf, sec.data_end, &p);
            wasm_buf_uleb(&pay, c);
            for (uint32_t k = 0; k < c; ++k) wasm_buf_uleb(&pay, wasm_read_uleb32(buf, sec.data_end, &p));
        } else if (fl == 2) {
            wasm_buf_uleb(&pay, wasm_read_uleb32(buf, sec.data_end, &p));
            shift_const_expr(buf, sec.data_end, &p, ag, &pay);
            wasm_buf_push(&pay, buf[p++]);
            uint32_t c = wasm_read_uleb32(buf, sec.data_end, &p);
            wasm_buf_uleb(&pay, c);
            for (uint32_t k = 0; k < c; ++k) wasm_buf_uleb(&pay, wasm_read_uleb32(buf, sec.data_end, &p));
        } else {
            if (fl == 6) wasm_buf_uleb(&pay, wasm_read_uleb32(buf, sec.data_end, &p));
            if ((fl & 1) == 0) shift_const_expr(buf, sec.data_end, &p, ag, &pay);
            if (fl >= 5) wasm_buf_push(&pay, buf[p++]);
            uint32_t c = wasm_read_uleb32(buf, sec.data_end, &p);
            wasm_buf_uleb(&pay, c);
            for (uint32_t k = 0; k < c; ++k) shift_const_expr(buf, sec.data_end, &p, ag, &pay);
        }
    }
    emit_section(out, 9, pay.data, pay.len);
    free(pay.data);
}

static void shift_data_sec(const uint8_t *buf, SecInfo sec, uint32_t ag, WasmBuf *out) {
    WasmBuf pay = {0};
    size_t p = sec.data_start;
    uint32_t n = wasm_read_uleb32(buf, sec.data_end, &p);
    wasm_buf_uleb(&pay, n);
    for (uint32_t i = 0; i < n && p < sec.data_end; ++i) {
        uint32_t fl = wasm_read_uleb32(buf, sec.data_end, &p);
        wasm_buf_uleb(&pay, fl);
        if (fl == 0) shift_const_expr(buf, sec.data_end, &p, ag, &pay);
        else if (fl == 2) {
            wasm_buf_uleb(&pay, wasm_read_uleb32(buf, sec.data_end, &p));
            shift_const_expr(buf, sec.data_end, &p, ag, &pay);
        }
        uint32_t dl = wasm_read_uleb32(buf, sec.data_end, &p);
        wasm_buf_uleb(&pay, dl);
        wasm_buf_append(&pay, buf + p, dl); p += dl;
    }
    emit_section(out, 11, pay.data, pay.len);
    free(pay.data);
}

static void shift_code_body(const uint8_t *buf, size_t bstart, size_t bend, uint32_t ag, WasmBuf *out) {
    size_t p = bstart;
    uint32_t lc = wasm_read_uleb32(buf, bend, &p);
    for (uint32_t i = 0; i < lc && p < bend; ++i) { (void)wasm_read_uleb32(buf, bend, &p); p++; }
    wasm_buf_append(out, buf + bstart, p - bstart);
    while (p < bend) {
        uint8_t op = buf[p];
        size_t nxt = wasm32_step_instr(buf, bend, p);
        if (op == 0x23 || op == 0x24) {
            size_t q = p + 1;
            uint32_t gi = wasm_read_uleb32(buf, bend, &q);
            wasm_buf_push(out, op);
            wasm_buf_uleb(out, gi >= ag ? gi + 1 : gi);
        } else {
            wasm_buf_append(out, buf + p, nxt - p);
        }
        p = nxt;
    }
}

// Lightweight operand stack effect tracker matching wasm_stream_instrument.mjs
static int apply_stack_effect(uint8_t op, uint32_t imm0, uint8_t *vs, uint32_t *vsp,
                              const uint8_t *locals, uint32_t nlocals,
                              const uint8_t *globals, uint32_t nglobals,
                              const AType *types, uint32_t ntypes,
                              const uint32_t *func_tidxs, uint32_t nfuncs) {
    #define POP(n) do { uint32_t _n = (n); *vsp = (*vsp >= _n) ? (*vsp - _n) : 0; } while (0)
    #define PUSH(t) do { if (*vsp < 256) vs[(*vsp)++] = (t); } while (0)
    if (op == 0x00 || op == 0x0c || op == 0x0e || op == 0x0f || op == 0x08 || op == 0x09 || op == 0x0a) return 1;
    if (op == 0x01) return 0;
    if (op == 0x0d) { POP(1); return 0; }
    if (op == 0x10) {
        if (imm0 < nfuncs && func_tidxs[imm0] < ntypes) {
            const AType *ft = &types[func_tidxs[imm0]];
            POP(ft->nparams);
            for (uint32_t i = 0; i < ft->nresults; ++i) PUSH(ft->results[i]);
        }
        return 0;
    }
    if (op == 0x11) {
        if (imm0 < ntypes) {
            const AType *ft = &types[imm0];
            POP(ft->nparams + 1);
            for (uint32_t i = 0; i < ft->nresults; ++i) PUSH(ft->results[i]);
        }
        return 0;
    }
    if (op == 0x1a) { POP(1); return 0; }
    if (op == 0x1b || op == 0x1c) { POP(1); uint8_t t = *vsp ? vs[*vsp - 1] : WASM_VAL_I32; POP(2); PUSH(t); return 0; }
    if (op == 0x20) { PUSH(imm0 < nlocals ? locals[imm0] : WASM_VAL_I32); return 0; }
    if (op == 0x21) { POP(1); return 0; }
    if (op == 0x22) { return 0; }
    if (op == 0x23) { PUSH(imm0 < nglobals ? globals[imm0] : WASM_VAL_I32); return 0; }
    if (op == 0x24) { POP(1); return 0; }
    if (op >= 0x28 && op <= 0x35) {
        POP(1);
        uint8_t rt = (op == 0x29 || (op >= 0x30 && op <= 0x35)) ? WASM_VAL_I64
                   : (op == 0x2a) ? WASM_VAL_F32 : (op == 0x2b) ? WASM_VAL_F64 : WASM_VAL_I32;
        PUSH(rt);
        return 0;
    }
    if (op >= 0x36 && op <= 0x3e) { POP(2); return 0; }
    if (op == 0x3f) { PUSH(WASM_VAL_I32); return 0; }
    if (op == 0x40) { POP(1); PUSH(WASM_VAL_I32); return 0; }
    if (op == 0x41) { PUSH(WASM_VAL_I32); return 0; }
    if (op == 0x42) { PUSH(WASM_VAL_I64); return 0; }
    if (op == 0x43) { PUSH(WASM_VAL_F32); return 0; }
    if (op == 0x44) { PUSH(WASM_VAL_F64); return 0; }
    if (op == 0x45 || op == 0x50) { POP(1); PUSH(WASM_VAL_I32); return 0; }
    if (op >= 0x46 && op <= 0x66) { POP(2); PUSH(WASM_VAL_I32); return 0; }
    if (op >= 0x67 && op <= 0x69) { POP(1); PUSH(WASM_VAL_I32); return 0; }
    if (op >= 0x6a && op <= 0x78) { POP(2); PUSH(WASM_VAL_I32); return 0; }
    if (op >= 0x79 && op <= 0x7b) { POP(1); PUSH(WASM_VAL_I64); return 0; }
    if (op >= 0x7c && op <= 0x8a) { POP(2); PUSH(WASM_VAL_I64); return 0; }
    if (op >= 0x8b && op <= 0x91) { POP(1); PUSH(WASM_VAL_F32); return 0; }
    if (op >= 0x92 && op <= 0x98) { POP(2); PUSH(WASM_VAL_F32); return 0; }
    if (op >= 0x99 && op <= 0x9f) { POP(1); PUSH(WASM_VAL_F64); return 0; }
    if (op >= 0xa0 && op <= 0xa6) { POP(2); PUSH(WASM_VAL_F64); return 0; }
    if (op >= 0xa7 && op <= 0xab) { POP(1); PUSH(WASM_VAL_I32); return 0; }
    if (op >= 0xac && op <= 0xb1) { POP(1); PUSH(WASM_VAL_I64); return 0; }
    if (op >= 0xb2 && op <= 0xb6) { POP(1); PUSH(WASM_VAL_F32); return 0; }
    if (op >= 0xb7 && op <= 0xbb) { POP(1); PUSH(WASM_VAL_F64); return 0; }
    if (op == 0xbc) { POP(1); PUSH(WASM_VAL_I32); return 0; }
    if (op == 0xbd) { POP(1); PUSH(WASM_VAL_I64); return 0; }
    if (op == 0xbe) { POP(1); PUSH(WASM_VAL_F32); return 0; }
    if (op == 0xbf) { POP(1); PUSH(WASM_VAL_F64); return 0; }
    if (op == 0xc0 || op == 0xc1) { POP(1); PUSH(WASM_VAL_I32); return 0; }
    if (op >= 0xc2 && op <= 0xc4) { POP(1); PUSH(WASM_VAL_I64); return 0; }
    if (op == 0xd0 || op == 0xd2) { PUSH(WASM_VAL_FUNCREF); return 0; }
    if (op == 0xd1) { POP(1); PUSH(WASM_VAL_I32); return 0; }
    if (op == 0xfc) {
        if (imm0 <= 3) { POP(1); PUSH(WASM_VAL_I32); }
        else if (imm0 <= 7) { POP(1); PUSH(WASM_VAL_I64); }
        else if (imm0 == 8 || imm0 == 10 || imm0 == 11) { POP(3); }
        else if (imm0 == 16) { PUSH(WASM_VAL_I32); }
        return 0;
    }
    if (op == 0xfe) {
        if (imm0 == 0x00) { POP(2); PUSH(WASM_VAL_I32); }
        else if (imm0 == 0x01 || imm0 == 0x02) { POP(3); PUSH(WASM_VAL_I32); }
        else if (imm0 == 0x10 || imm0 == 0x12 || imm0 == 0x13) { POP(1); PUSH(WASM_VAL_I32); }
        else if (imm0 == 0x11) { POP(1); PUSH(WASM_VAL_I64); }
        else if (imm0 >= 0x17 && imm0 <= 0x1a) { POP(2); }
        else if (imm0 >= 0x1e && imm0 <= 0x47) { POP(2); PUSH(WASM_VAL_I32); }
        else if (imm0 == 0x48) { POP(3); PUSH(WASM_VAL_I32); }
        else if (imm0 == 0x49) { POP(3); PUSH(WASM_VAL_I64); }
        return 0;
    }
    #undef POP
    #undef PUSH
    return 0;
}

typedef struct {
    uint32_t sites[64];
    uint32_t count;
} SiteSet;

static void siteset_add(SiteSet *s, uint32_t id) {
    for (uint32_t i = 0; i < s->count; ++i) if (s->sites[i] == id) return;
    if (s->count < 64) s->sites[s->count++] = id;
}

static void emit_site_in_set(WasmBuf *o, uint32_t site_local, const SiteSet *s) {
    if (!s || s->count == 0) { emit_i32_const(o, 0); return; }
    for (uint32_t i = 0; i < s->count; ++i) {
        emit_local_get(o, site_local);
        emit_i32_const(o, (int32_t)s->sites[i]);
        wasm_buf_push(o, 0x46); // i32.eq
        if (i > 0) wasm_buf_push(o, 0x72); // i32.or
    }
}

typedef struct {
    uint8_t op;
    int has_sites;
    int guard_open;
    int in_catch;
} CtrlRec;

static uint32_t adjust_depth(const CtrlRec *cs, uint32_t csp, int top_guard, uint32_t depth) {
    uint32_t extra = 0;
    for (uint32_t d = 0; d <= depth; ++d) {
        if (d < csp) {
            if (cs[csp - 1 - d].guard_open) extra++;
        } else if (top_guard) {
            extra++;
        }
    }
    return depth + extra;
}

static int rewrite_func_body(const uint8_t *buf, size_t bstart, size_t bend,
                             const AType *ft, const AType *types, uint32_t ntypes,
                             const uint32_t *func_tidxs, uint32_t nfuncs,
                             const uint8_t *global_types, uint32_t nglobals,
                             const uint8_t *tainted, const char **tainted_sigs, uint32_t ntainted_sigs,
                             int32_t syscall_fidx, uint32_t async_gidx, int shift_g,
                             WasmBuf *out) {
    // 1. Parse local declarations
    size_t p = bstart;
    uint32_t nruns = wasm_read_uleb32(buf, bend, &p);
    typedef struct { uint32_t count; uint8_t type; } LRun;
    LRun *orig_runs = (LRun *)calloc(nruns ? nruns : 1, sizeof(LRun));
    uint32_t n_decl = 0;
    for (uint32_t i = 0; i < nruns && p < bend; ++i) {
        orig_runs[i].count = wasm_read_uleb32(buf, bend, &p);
        orig_runs[i].type = buf[p++];
        n_decl += orig_runs[i].count;
    }
    size_t n_orig_locals = (size_t)ft->nparams + (size_t)n_decl;
    uint8_t *all_locals = (uint8_t *)calloc(n_orig_locals ? n_orig_locals : 1, 1);
    if (!all_locals) { free(orig_runs); return 0; }
    for (uint32_t i = 0; i < ft->nparams && (size_t)i < n_orig_locals; ++i) all_locals[i] = ft->params[i];
    size_t li = ft->nparams;
    for (uint32_t i = 0; i < nruns; ++i) {
        for (uint32_t k = 0; k < orig_runs[i].count && li < n_orig_locals; ++k) all_locals[li++] = orig_runs[i].type;
    }

    // 2. Scan instructions in body (excluding final 0x0b)
    size_t code_end = bend > p ? bend - 1 : p;
    uint32_t icap = 64, nins = 0;
    AInstr *ins = (AInstr *)calloc(icap, sizeof(AInstr));
    if (!ins) { free(all_locals); free(orig_runs); return 0; }
    while (p < code_end) {
        if (nins >= icap) {
            icap *= 2;
            AInstr *next_ins = (AInstr *)realloc(ins, sizeof(AInstr) * icap);
            if (!next_ins) { free(ins); free(all_locals); free(orig_runs); return 0; }
            ins = next_ins;
        }
        AInstr *ci = &ins[nins++];
        memset(ci, 0, sizeof(*ci));
        ci->op = buf[p];
        ci->start = p;
        ci->end = wasm32_step_instr(buf, code_end, p);
        size_t q = p + 1;
        if (ci->op == 0x02 || ci->op == 0x03 || ci->op == 0x04 || ci->op == 0x06) {
            ci->block_type = wasm_read_sleb32(buf, code_end, &q);
        } else if (ci->op == 0x10 || ci->op == 0x11 || ci->op == 0x20 || ci->op == 0x21 ||
                   ci->op == 0x22 || ci->op == 0x23 || ci->op == 0x24 || ci->op == 0xfc || ci->op == 0xfe) {
            ci->imm0 = wasm_read_uleb32(buf, code_end, &q);
        }
        p = ci->end;
    }

    // 3. Assign site IDs, track blockSites/elseSites and operand stack spills
    SiteSet *block_sites = (SiteSet *)calloc(nins ? nins : 1, sizeof(SiteSet));
    SiteSet *else_sites = (SiteSet *)calloc(nins ? nins : 1, sizeof(SiteSet));
    typedef struct { uint32_t ins_idx; int in_else; int in_catch; uint32_t base_vsp; int had_unreach; } ScanFrame;
    ScanFrame sstk[256];
    uint32_t ssp = 0;
    uint8_t vs[256];
    uint32_t vsp = 0;
    int unreach = 0;
    int unsafe = (ft->nresults > 1);
    for (uint32_t i = 0; i < ft->nresults; ++i) if (!is_num_type(ft->results[i])) unsafe = 1;
    uint32_t next_site = 1;
    uint32_t max_sp[4] = {0}, max_arg[4] = {0}; // 0:i32 1:i64 2:f32 3:f64
    int has_indirect_site = 0;

    for (uint32_t i = 0; i < nins; ++i) {
        AInstr *ci = &ins[i];
        if (ci->op == 0x02 || ci->op == 0x03 || ci->op == 0x04 || ci->op == 0x06) {
            if (ci->op == 0x04 && !unreach && vsp > 0) vsp--;
            if (ssp < 256) sstk[ssp++] = (ScanFrame){i, 0, 0, vsp, unreach};
            if (ci->block_type != -64) { /* multi-value or typed block handled below */ }
        } else if (ci->op == 0x05) {
            if (ssp > 0) { sstk[ssp - 1].in_else = 1; vsp = sstk[ssp - 1].base_vsp; unreach = sstk[ssp - 1].had_unreach; }
        } else if (ci->op == 0x07 || ci->op == 0x19) {
            if (ssp > 0) {
                sstk[ssp - 1].in_catch = 1;
                vsp = sstk[ssp - 1].base_vsp;
                unreach = sstk[ssp - 1].had_unreach;
                if (ci->op == 0x07 && vsp < 256) vs[vsp++] = WASM_VAL_I32; // catch i32 payload
            }
        } else if (ci->op == 0x0b || ci->op == 0x18) {
            if (ssp > 0) {
                ScanFrame sf = sstk[--ssp];
                vsp = sf.base_vsp;
                unreach = sf.had_unreach;
                int32_t bt = ins[sf.ins_idx].block_type;
                if (bt == -1) vs[vsp++] = WASM_VAL_I32;
                else if (bt == -2) vs[vsp++] = WASM_VAL_I64;
                else if (bt == -3) vs[vsp++] = WASM_VAL_F32;
                else if (bt == -4) vs[vsp++] = WASM_VAL_F64;
            }
        } else if (ci->op == 0x1f) {
            unsafe = 1;
        } else {
            int in_catch = 0;
            for (uint32_t k = 0; k < ssp; ++k) if (sstk[k].in_catch) { in_catch = 1; break; }
            int is_tainted_call = 0;
            if (!unreach && !in_catch) {
                if (ci->op == 0x10 && ci->imm0 < nfuncs && tainted[ci->imm0]) is_tainted_call = 1;
                else if (ci->op == 0x11 && ci->imm0 < ntypes) {
                    const char *sg = types[ci->imm0].sig;
                    for (uint32_t k = 0; k < ntainted_sigs; ++k) {
                        if (strcmp(tainted_sigs[k], sg) == 0) { is_tainted_call = 1; break; }
                    }
                }
            }
            if (is_tainted_call) {
                int is_ind = (ci->op == 0x11);
                if (is_ind) has_indirect_site = 1;
                uint32_t sid = next_site++;
                ci->site_id = sid;
                for (uint32_t k = 0; k < ssp; ++k) {
                    if (sstk[k].in_else) siteset_add(&else_sites[sstk[k].ins_idx], sid);
                    else siteset_add(&block_sites[sstk[k].ins_idx], sid);
                }
                const AType *cft = is_ind ? &types[ci->imm0] : &types[func_tidxs[ci->imm0]];
                uint32_t nargs = cft->nparams + (is_ind ? 1u : 0u);
                uint32_t sc = vsp > nargs ? (vsp - nargs) : 0;
                if (sc > 64) unsafe = 1;
                else {
                    ci->nspills = sc;
                    uint32_t spc[4] = {0};
                    for (uint32_t k = 0; k < sc; ++k) {
                        ci->spill_types[k] = vs[k];
                        if (!is_num_type(vs[k])) unsafe = 1;
                        else spc[vs[k] == WASM_VAL_I32 ? 0 : vs[k] == WASM_VAL_I64 ? 1 : vs[k] == WASM_VAL_F32 ? 2 : 3]++;
                    }
                    for (int t = 0; t < 4; ++t) if (spc[t] > max_sp[t]) max_sp[t] = spc[t];
                    if (sc > 0) {
                        uint32_t ac[4] = {0};
                        for (uint32_t k = 0; k < cft->nparams; ++k) {
                            uint8_t pt = cft->params[k];
                            if (!is_num_type(pt)) unsafe = 1;
                            else ac[pt == WASM_VAL_I32 ? 0 : pt == WASM_VAL_I64 ? 1 : pt == WASM_VAL_F32 ? 2 : 3]++;
                        }
                        if (is_ind) ac[0]++;
                        for (int t = 0; t < 4; ++t) if (ac[t] > max_arg[t]) max_arg[t] = ac[t];
                    }
                }
            }
            if (!unreach) {
                uint32_t eff_imm = ci->imm0;
                if ((ci->op == 0x23 || ci->op == 0x24) && shift_g && eff_imm >= async_gidx) eff_imm++;
                if (apply_stack_effect(ci->op, eff_imm, vs, &vsp, all_locals, n_orig_locals,
                                       global_types, nglobals, types, ntypes, func_tidxs, nfuncs)) {
                    unreach = 1;
                }
            }
        }
    }

    for (uint32_t i = 0; i < nins; ++i) {
        if ((ins[i].op == 0x02 || ins[i].op == 0x03 || ins[i].op == 0x04 || ins[i].op == 0x06) &&
            ins[i].block_type != -64 && (block_sites[i].count > 0 || else_sites[i].count > 0)) {
            unsafe = 1;
        }
    }

    if (next_site == 1 || unsafe) {
        if (shift_g) shift_code_body(buf, bstart, bend, async_gidx, out);
        else wasm_buf_append(out, buf + bstart, bend - bstart);
        free(orig_runs); free(all_locals); free(ins); free(block_sites); free(else_sites);
        return 0;
    }

    // 4. Allocate extra locals in EXACT same order as wasm_stream_instrument.mjs!
    uint32_t saved_cap = n_orig_locals + max_sp[0] + max_sp[1] + max_sp[2] + max_sp[3] + (has_indirect_site ? 1u : 0u);
    uint8_t *saved_types = (uint8_t *)malloc(saved_cap ? saved_cap : 1);
    memcpy(saved_types, all_locals, n_orig_locals);
    uint32_t n_saved = n_orig_locals;
    uint32_t spill_base[4];
    const uint8_t vts[4] = {WASM_VAL_I32, WASM_VAL_I64, WASM_VAL_F32, WASM_VAL_F64};
    for (int t = 0; t < 4; ++t) {
        spill_base[t] = n_saved;
        for (uint32_t k = 0; k < max_sp[t]; ++k) saved_types[n_saved++] = vts[t];
    }
    uint32_t ind_idx_local = 0;
    if (has_indirect_site) { ind_idx_local = n_saved; saved_types[n_saved++] = WASM_VAL_I32; }

    uint32_t nx = n_saved;
    uint32_t site_local = nx++;
    uint32_t sp_local = nx++;
    uint32_t ret_loc[4];
    ret_loc[0] = nx++; ret_loc[1] = nx++; ret_loc[2] = nx++; ret_loc[3] = nx++;
    uint32_t arg_base[4];
    for (int t = 0; t < 4; ++t) { arg_base[t] = nx; nx += max_arg[t]; }

    // Emit local declarations
    uint32_t n_extra_runs = 4; // (3xi32), 1xi64, 1xf32, 1xf64
    for (int t = 0; t < 4; ++t) { if (max_sp[t]) n_extra_runs++; if (max_arg[t]) n_extra_runs++; }
    if (has_indirect_site) n_extra_runs++;
    wasm_buf_uleb(out, nruns + n_extra_runs);
    for (uint32_t i = 0; i < nruns; ++i) { wasm_buf_uleb(out, orig_runs[i].count); wasm_buf_push(out, orig_runs[i].type); }
    for (int t = 0; t < 4; ++t) if (max_sp[t]) { wasm_buf_uleb(out, max_sp[t]); wasm_buf_push(out, vts[t]); }
    if (has_indirect_site) { wasm_buf_uleb(out, 1); wasm_buf_push(out, WASM_VAL_I32); }
    wasm_buf_uleb(out, 3); wasm_buf_push(out, WASM_VAL_I32);
    wasm_buf_uleb(out, 1); wasm_buf_push(out, WASM_VAL_I64);
    wasm_buf_uleb(out, 1); wasm_buf_push(out, WASM_VAL_F32);
    wasm_buf_uleb(out, 1); wasm_buf_push(out, WASM_VAL_F64);
    for (int t = 0; t < 4; ++t) if (max_arg[t]) { wasm_buf_uleb(out, max_arg[t]); wasm_buf_push(out, vts[t]); }

    // Prologue: pop saved frame when REWINDING (asyncBase[0] == 2)
    uint32_t frame_bytes = 4;
    for (uint32_t i = 0; i < n_saved; ++i) frame_bytes += val_size(saved_types[i]);
    emit_global_get(out, async_gidx); emit_load(out, WASM_VAL_I32, 0);
    emit_i32_const(out, 2); wasm_buf_push(out, 0x46);
    wasm_buf_push(out, 0x04); wasm_buf_push(out, 0x40);
    emit_global_get(out, async_gidx); emit_load(out, WASM_VAL_I32, 4);
    emit_i32_const(out, (int32_t)frame_bytes); wasm_buf_push(out, 0x6b); // i32.sub
    emit_local_set(out, sp_local);
    emit_global_get(out, async_gidx); emit_local_get(out, sp_local); emit_store(out, WASM_VAL_I32, 4);
    uint32_t foff = 0;
    for (uint32_t i = 0; i < n_saved; ++i) {
        emit_local_get(out, sp_local); emit_load(out, saved_types[i], foff); emit_local_set(out, i);
        foff += val_size(saved_types[i]);
    }
    emit_local_get(out, sp_local); emit_load(out, WASM_VAL_I32, foff); emit_local_set(out, site_local);
    wasm_buf_push(out, 0x0b);

    // 5. Rewrite body
    CtrlRec cs[256];
    uint32_t csp = 0;
    int top_guard = 0;

    #define OPEN_GUARD() do { \
        if (csp > 0) { if (!cs[csp - 1].guard_open) { emit_local_get(out, site_local); wasm_buf_push(out, 0x45); wasm_buf_push(out, 0x04); wasm_buf_push(out, 0x40); cs[csp - 1].guard_open = 1; } } \
        else if (!top_guard) { emit_local_get(out, site_local); wasm_buf_push(out, 0x45); wasm_buf_push(out, 0x04); wasm_buf_push(out, 0x40); top_guard = 1; } \
    } while (0)
    #define CLOSE_GUARD() do { \
        if (csp > 0) { if (cs[csp - 1].guard_open) { wasm_buf_push(out, 0x0b); cs[csp - 1].guard_open = 0; } } \
        else if (top_guard) { wasm_buf_push(out, 0x0b); top_guard = 0; } \
    } while (0)

    for (uint32_t i = 0; i < nins; ++i) {
        const AInstr *ci = &ins[i];
        int has_sites = (ci->op == 0x02 || ci->op == 0x03 || ci->op == 0x04 || ci->op == 0x06) &&
                        (block_sites[i].count > 0 || else_sites[i].count > 0);
        if (ci->op == 0x04 && has_sites) {
            emit_local_set(out, ret_loc[0]);
            CLOSE_GUARD();
            emit_local_get(out, site_local); wasm_buf_push(out, 0x45);
            wasm_buf_push(out, 0x04); wasm_buf_push(out, WASM_VAL_I32);
            emit_local_get(out, ret_loc[0]);
            wasm_buf_push(out, 0x05);
            emit_site_in_set(out, site_local, &block_sites[i]);
            wasm_buf_push(out, 0x0b);
            wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
            cs[csp++] = (CtrlRec){0x04, 1, 0, 0};
            continue;
        }
        if ((ci->op == 0x02 || ci->op == 0x03 || ci->op == 0x06) && has_sites) {
            CLOSE_GUARD();
            wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
            cs[csp++] = (CtrlRec){ci->op, 1, 0, 0};
            continue;
        }
        if (ci->op == 0x02 || ci->op == 0x03 || ci->op == 0x04 || ci->op == 0x06) {
            int in_pure = 0;
            for (uint32_t k = 0; k < csp; ++k) if (!cs[k].has_sites || cs[k].in_catch) { in_pure = 1; break; }
            if (!in_pure) OPEN_GUARD();
            wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
            cs[csp++] = (CtrlRec){ci->op, 0, 0, 0};
            continue;
        }
        if (ci->op == 0x05) {
            if (csp > 0 && cs[csp - 1].has_sites) CLOSE_GUARD();
            wasm_buf_push(out, 0x05);
            continue;
        }
        if (ci->op == 0x07 || ci->op == 0x19) {
            if (csp > 0 && cs[csp - 1].has_sites) CLOSE_GUARD();
            if (csp > 0) cs[csp - 1].in_catch = 1;
            wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
            continue;
        }
        if (ci->op == 0x0b) {
            if (csp > 0 && cs[csp - 1].has_sites) CLOSE_GUARD();
            wasm_buf_push(out, 0x0b);
            if (csp > 0) csp--;
            continue;
        }
        if (ci->op == 0x18) {
            if (csp > 0 && cs[csp - 1].has_sites) CLOSE_GUARD();
            if (csp > 0) csp--;
            size_t q = ci->start + 1;
            uint32_t d = wasm_read_uleb32(buf, ci->end, &q);
            wasm_buf_push(out, 0x18);
            wasm_buf_uleb(out, adjust_depth(cs, csp, top_guard, d));
            continue;
        }
        if (ci->site_id) {
            OPEN_GUARD();
            int is_ind = (ci->op == 0x11);
            const AType *cft = is_ind ? &types[ci->imm0] : &types[func_tidxs[ci->imm0]];
            int has_ret = (cft->nresults == 1);
            uint8_t rt = has_ret ? cft->results[0] : 0;
            uint32_t rt_idx = rt == WASM_VAL_I32 ? 0 : rt == WASM_VAL_I64 ? 1 : rt == WASM_VAL_F32 ? 2 : 3;

            uint32_t sp_assign[64];
            if (ci->nspills > 0) {
                uint32_t su[4] = {0}, au[4] = {0};
                uint32_t a_assign[64], n_aa = 0;
                for (uint32_t k = 0; k < ci->nspills; ++k) {
                    int ti = ci->spill_types[k] == WASM_VAL_I32 ? 0 : ci->spill_types[k] == WASM_VAL_I64 ? 1 : ci->spill_types[k] == WASM_VAL_F32 ? 2 : 3;
                    sp_assign[k] = spill_base[ti] + su[ti]++;
                }
                for (uint32_t k = 0; k < cft->nparams; ++k) {
                    int ti = cft->params[k] == WASM_VAL_I32 ? 0 : cft->params[k] == WASM_VAL_I64 ? 1 : cft->params[k] == WASM_VAL_F32 ? 2 : 3;
                    a_assign[n_aa++] = arg_base[ti] + au[ti]++;
                }
                if (is_ind) a_assign[n_aa++] = arg_base[0] + au[0]++;
                for (int k = (int)n_aa - 1; k >= 0; --k) emit_local_set(out, a_assign[k]);
                for (int k = (int)ci->nspills - 1; k >= 0; --k) emit_local_set(out, sp_assign[k]);
                for (uint32_t k = 0; k < n_aa; ++k) emit_local_get(out, a_assign[k]);
            }
            if (is_ind) { wasm_buf_push(out, 0x22); wasm_buf_uleb(out, ind_idx_local); }
            wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
            if (has_ret) emit_local_set(out, ret_loc[rt_idx]);
            CLOSE_GUARD();

            // Rewind path
            emit_local_get(out, site_local);
            emit_i32_const(out, (int32_t)ci->site_id);
            wasm_buf_push(out, 0x46);
            wasm_buf_push(out, 0x04); wasm_buf_push(out, 0x40);
            if (!is_ind && (int32_t)ci->imm0 == syscall_fidx) {
                emit_global_get(out, async_gidx); emit_i32_const(out, 0); emit_store(out, WASM_VAL_I32, 0);
                emit_i32_const(out, 0); emit_local_set(out, site_local);
                if (has_ret) {
                    emit_global_get(out, async_gidx); emit_load(out, rt, 8); emit_local_set(out, ret_loc[rt_idx]);
                }
                emit_global_get(out, async_gidx); emit_load(out, WASM_VAL_I32, 16);
                wasm_buf_push(out, 0x04); wasm_buf_push(out, 0x40);
                emit_global_get(out, async_gidx); emit_i32_const(out, 0); emit_store(out, WASM_VAL_I32, 16);
                wasm_buf_push(out, 0x42); wasm_buf_sleb(out, 0x564d0004);
                if (has_ret && rt == WASM_VAL_I64) emit_local_get(out, ret_loc[1]);
                else emit_const_zero(out, WASM_VAL_I64);
                for (int z = 0; z < 5; ++z) emit_const_zero(out, WASM_VAL_I64);
                wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
                if (has_ret) emit_local_set(out, ret_loc[rt_idx]);
                wasm_buf_push(out, 0x0b);
            } else {
                emit_i32_const(out, 0); emit_local_set(out, site_local);
                for (uint32_t k = 0; k < cft->nparams; ++k) emit_const_zero(out, cft->params[k]);
                if (is_ind) emit_local_get(out, ind_idx_local);
                wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
                if (has_ret) emit_local_set(out, ret_loc[rt_idx]);
            }
            wasm_buf_push(out, 0x0b);

            // Unwind return
            emit_global_get(out, async_gidx); emit_load(out, WASM_VAL_I32, 0);
            emit_i32_const(out, 1); wasm_buf_push(out, 0x46);
            wasm_buf_push(out, 0x04); wasm_buf_push(out, 0x40);
            emit_global_get(out, async_gidx); emit_load(out, WASM_VAL_I32, 4); emit_local_set(out, sp_local);
            uint32_t uoff = 0;
            for (uint32_t k = 0; k < n_saved; ++k) {
                emit_local_get(out, sp_local); emit_local_get(out, k); emit_store(out, saved_types[k], uoff);
                uoff += val_size(saved_types[k]);
            }
            emit_local_get(out, sp_local); emit_i32_const(out, (int32_t)ci->site_id); emit_store(out, WASM_VAL_I32, uoff);
            uoff += 4;
            emit_global_get(out, async_gidx); emit_local_get(out, sp_local); emit_i32_const(out, (int32_t)uoff);
            wasm_buf_push(out, 0x6a); emit_store(out, WASM_VAL_I32, 4);
            for (uint32_t k = 0; k < ft->nresults; ++k) emit_const_zero(out, ft->results[k]);
            wasm_buf_push(out, 0x0f); // return
            wasm_buf_push(out, 0x0b);

            OPEN_GUARD();
            for (uint32_t k = 0; k < ci->nspills; ++k) emit_local_get(out, sp_assign[k]);
            if (has_ret) emit_local_get(out, ret_loc[rt_idx]);
            continue;
        }

        int in_pure = 0;
        for (uint32_t k = 0; k < csp; ++k) if (!cs[k].has_sites || cs[k].in_catch) { in_pure = 1; break; }
        if (!in_pure) OPEN_GUARD();
        if (ci->op == 0x09 || ci->op == 0x0c || ci->op == 0x0d) {
            size_t q = ci->start + 1;
            uint32_t d = wasm_read_uleb32(buf, ci->end, &q);
            wasm_buf_push(out, ci->op);
            wasm_buf_uleb(out, adjust_depth(cs, csp, top_guard, d));
        } else if (ci->op == 0x0e) {
            size_t q = ci->start + 1;
            uint32_t cnt = wasm_read_uleb32(buf, ci->end, &q);
            wasm_buf_push(out, 0x0e);
            wasm_buf_uleb(out, cnt);
            for (uint32_t k = 0; k <= cnt; ++k) {
                uint32_t d = wasm_read_uleb32(buf, ci->end, &q);
                wasm_buf_uleb(out, adjust_depth(cs, csp, top_guard, d));
            }
        } else if ((ci->op == 0x23 || ci->op == 0x24) && shift_g) {
            wasm_buf_push(out, ci->op);
            wasm_buf_uleb(out, ci->imm0 >= async_gidx ? ci->imm0 + 1 : ci->imm0);
        } else {
            wasm_buf_append(out, buf + ci->start, ci->end - ci->start);
        }
    }
    if (top_guard && ft->nresults > 0) wasm_buf_push(out, 0x0f); // return fallthrough value inside guard
    CLOSE_GUARD();
    if (ft->nresults > 0) {
        for (uint32_t k = 0; k < ft->nresults; ++k) emit_const_zero(out, ft->results[k]);
    }
    wasm_buf_push(out, 0x0b);

    #undef OPEN_GUARD
    #undef CLOSE_GUARD
    free(saved_types); free(orig_runs); free(all_locals); free(ins); free(block_sites); free(else_sites);
    return 1;
}

int wasm32_asyncify_instrument(const uint8_t *raw, size_t raw_size, Wasm32AsyncifyResult *out) {
    if (!wasm32_is_magic(raw, raw_size) || !out) return -1;
    memset(out, 0, sizeof(*out));

    // Parse top-level sections
    SecInfo secs[64];
    uint32_t nsecs = 0;
    size_t pos = 8;
    while (pos < raw_size && nsecs < 64) {
        size_t s = pos;
        uint8_t id = raw[pos++];
        uint32_t slen = wasm_read_uleb32(raw, raw_size, &pos);
        if (pos + slen > raw_size) break;
        secs[nsecs++] = (SecInfo){id, s, pos, pos + slen, pos + slen};
        pos += slen;
    }

    AType *types = NULL; uint32_t ntypes = 0;
    uint32_t *func_tidxs = NULL; uint32_t nfuncs = 0, num_imp_funcs = 0, num_imp_globals = 0;
    uint8_t *global_types = NULL; uint32_t nglobals = 0;
    int32_t syscall_fidx = -1;
    int has_dylink = 0;
    int has_import_sec = 0, has_code_sec = 0;
    SecInfo import_sec = {0}, code_sec = {0};

    for (uint32_t si = 0; si < nsecs; ++si) {
        SecInfo sc = secs[si];
        size_t p = sc.data_start;
        if (sc.id == 0) {
            uint32_t nl = wasm_read_uleb32(raw, sc.data_end, &p);
            if (p + nl <= sc.data_end && nl == 8 && memcmp(raw + p, "dylink.0", 8) == 0) has_dylink = 1;
        } else if (sc.id == 1 && !types) {
            ntypes = wasm_read_uleb32(raw, sc.data_end, &p);
            types = (AType *)calloc(ntypes ? ntypes : 1, sizeof(AType));
            for (uint32_t i = 0; i < ntypes && p < sc.data_end; ++i) {
                p++;
                types[i].nparams = wasm_read_uleb32(raw, sc.data_end, &p);
                if (types[i].nparams) {
                    types[i].params = (uint8_t *)malloc(types[i].nparams);
                    memcpy(types[i].params, raw + p, types[i].nparams);
                    p += types[i].nparams;
                }
                types[i].nresults = wasm_read_uleb32(raw, sc.data_end, &p);
                if (types[i].nresults) {
                    types[i].results = (uint8_t *)malloc(types[i].nresults);
                    memcpy(types[i].results, raw + p, types[i].nresults);
                    p += types[i].nresults;
                }
                make_sig(&types[i]);
            }
        } else if (sc.id == 2) {
            has_import_sec = 1; import_sec = sc;
            uint32_t cnt = wasm_read_uleb32(raw, sc.data_end, &p);
            for (uint32_t i = 0; i < cnt && p < sc.data_end; ++i) {
                uint32_t ml = wasm_read_uleb32(raw, sc.data_end, &p);
                const uint8_t *mp = raw + p; p += ml;
                uint32_t nl = wasm_read_uleb32(raw, sc.data_end, &p);
                const uint8_t *np = raw + p; p += nl;
                uint8_t kind = raw[p++];
                if (kind == 0) {
                    uint32_t tidx = wasm_read_uleb32(raw, sc.data_end, &p);
                    if (ml == 4 && memcmp(mp, "vmia", 4) == 0 && nl == 7 && memcmp(np, "syscall", 7) == 0) {
                        syscall_fidx = (int32_t)num_imp_funcs;
                    }
                    uint32_t *nt = (uint32_t *)realloc(func_tidxs, sizeof(uint32_t) * (nfuncs + 1));
                    if (!nt) break;
                    func_tidxs = nt;
                    func_tidxs[nfuncs++] = tidx;
                    num_imp_funcs++;
                } else if (kind == 1) {
                    p++; uint8_t fl = raw[p++]; (void)wasm_read_uleb32(raw, sc.data_end, &p);
                    if (fl & 1) (void)wasm_read_uleb32(raw, sc.data_end, &p);
                } else if (kind == 2) {
                    uint8_t fl = raw[p++]; (void)wasm_read_uleb32(raw, sc.data_end, &p);
                    if (fl & 1) (void)wasm_read_uleb32(raw, sc.data_end, &p);
                } else if (kind == 3) {
                    uint8_t vt = raw[p++]; p++;
                    uint8_t *ng = (uint8_t *)realloc(global_types, nglobals + 1);
                    if (!ng) break;
                    global_types = ng;
                    global_types[nglobals++] = vt;
                    num_imp_globals++;
                } else if (kind == 4) {
                    p++; (void)wasm_read_uleb32(raw, sc.data_end, &p);
                }
            }
        } else if (sc.id == 3) {
            uint32_t cnt = wasm_read_uleb32(raw, sc.data_end, &p);
            uint32_t *nt = (uint32_t *)realloc(func_tidxs, sizeof(uint32_t) * (nfuncs + cnt));
            if (nt) {
                func_tidxs = nt;
                for (uint32_t i = 0; i < cnt; ++i) func_tidxs[nfuncs++] = wasm_read_uleb32(raw, sc.data_end, &p);
            }
        } else if (sc.id == 6) {
            uint32_t cnt = wasm_read_uleb32(raw, sc.data_end, &p);
            uint8_t *ng = (uint8_t *)realloc(global_types, nglobals + cnt);
            if (ng) {
                global_types = ng;
                for (uint32_t i = 0; i < cnt && p < sc.data_end; ++i) {
                    global_types[nglobals++] = raw[p++]; p++;
                    while (p < sc.data_end && raw[p] != 0x0b) p = wasm32_step_instr(raw, sc.data_end, p);
                    if (p < sc.data_end) p++;
                }
            }
        } else if (sc.id == 10) {
            has_code_sec = 1; code_sec = sc;
        }
    }

    if (!has_import_sec || !has_code_sec || (syscall_fidx < 0 && (!has_dylink || num_imp_funcs == 0))) {
        uint8_t *copy = (uint8_t *)malloc(raw_size);
        if (copy) memcpy(copy, raw, raw_size);
        out->bytes = copy; out->size = raw_size; out->instrumented = 0;
        for (uint32_t i = 0; i < ntypes; ++i) { free(types[i].params); free(types[i].results); }
        free(types); free(func_tidxs); free(global_types);
        return copy ? 0 : -1;
    }

    // Parse code bodies
    uint32_t num_def = nfuncs - num_imp_funcs;
    typedef struct { size_t bstart, bend; } BodySpan;
    BodySpan *bodies = (BodySpan *)calloc(num_def ? num_def : 1, sizeof(BodySpan));
    {
        size_t p = code_sec.data_start;
        uint32_t n = wasm_read_uleb32(raw, code_sec.data_end, &p);
        for (uint32_t i = 0; i < n && i < num_def; ++i) {
            uint32_t sz = wasm_read_uleb32(raw, code_sec.data_end, &p);
            bodies[i].bstart = p; bodies[i].bend = p + sz;
            p += sz;
        }
    }

    // Fixed-point taint propagation (same semantics as wasm_stream_instrument.mjs)
    uint8_t *tainted = (uint8_t *)calloc(nfuncs ? nfuncs : 1, 1);
    const char **tsigs = (const char **)calloc(ntypes ? ntypes : 1, sizeof(char *));
    uint32_t ntsigs = 0;
    #define ADD_TSIG(sg) do { \
        int _ex = 0; for (uint32_t _k = 0; _k < ntsigs; ++_k) if (strcmp(tsigs[_k], (sg)) == 0) { _ex = 1; break; } \
        if (!_ex && ntsigs < ntypes) tsigs[ntsigs++] = (sg); \
    } while (0)

    if (syscall_fidx >= 0) {
        tainted[syscall_fidx] = 1;
        ADD_TSIG(types[func_tidxs[syscall_fidx]].sig);
    }
    if (has_dylink) {
        for (uint32_t i = 0; i < num_imp_funcs; ++i) {
            tainted[i] = 1;
            ADD_TSIG(types[func_tidxs[i]].sig);
        }
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < num_def; ++i) {
            uint32_t fidx = num_imp_funcs + i;
            if (tainted[fidx]) continue;
            size_t p = bodies[i].bstart;
            uint32_t lc = wasm_read_uleb32(raw, bodies[i].bend, &p);
            for (uint32_t k = 0; k < lc; ++k) { (void)wasm_read_uleb32(raw, bodies[i].bend, &p); p++; }
            size_t end = bodies[i].bend > p ? bodies[i].bend - 1 : p;
            int hit = 0;
            while (p < end) {
                uint8_t op = raw[p];
                size_t nxt = wasm32_step_instr(raw, end, p);
                if (op == 0x10) {
                    size_t q = p + 1;
                    uint32_t cal = wasm_read_uleb32(raw, end, &q);
                    if (cal < nfuncs && tainted[cal]) { hit = 1; break; }
                } else if (op == 0x11) {
                    size_t q = p + 1;
                    uint32_t tidx = wasm_read_uleb32(raw, end, &q);
                    if (tidx < ntypes) {
                        for (uint32_t k = 0; k < ntsigs; ++k) {
                            if (strcmp(tsigs[k], types[tidx].sig) == 0) { hit = 1; break; }
                        }
                        if (hit) break;
                    }
                }
                p = nxt;
            }
            if (hit) {
                tainted[fidx] = 1;
                ADD_TSIG(types[func_tidxs[fidx]].sig);
                changed = 1;
            }
        }
    }
    #undef ADD_TSIG

    // Build updated global types array (with vmia.__async_base inserted at async_gidx)
    uint32_t async_gidx = num_imp_globals;
    int need_shift = (nglobals > num_imp_globals);
    uint8_t *shifted_gtypes = (uint8_t *)malloc(nglobals + 1);
    if (num_imp_globals) memcpy(shifted_gtypes, global_types, num_imp_globals);
    shifted_gtypes[async_gidx] = WASM_VAL_I32;
    if (nglobals > num_imp_globals) {
        memcpy(shifted_gtypes + async_gidx + 1, global_types + num_imp_globals, nglobals - num_imp_globals);
    }

    // Rewrite code section
    WasmBuf new_code_pay = {0};
    wasm_buf_uleb(&new_code_pay, num_def);
    int any_rewritten = 0;
    for (uint32_t i = 0; i < num_def; ++i) {
        uint32_t fidx = num_imp_funcs + i;
        WasmBuf body = {0};
        if (tainted[fidx]) {
            if (rewrite_func_body(raw, bodies[i].bstart, bodies[i].bend, &types[func_tidxs[fidx]],
                                  types, ntypes, func_tidxs, nfuncs, shifted_gtypes, nglobals + 1,
                                  tainted, tsigs, ntsigs, syscall_fidx, async_gidx, need_shift, &body)) {
                any_rewritten = 1;
            }
        } else if (need_shift) {
            shift_code_body(raw, bodies[i].bstart, bodies[i].bend, async_gidx, &body);
        } else {
            wasm_buf_append(&body, raw + bodies[i].bstart, bodies[i].bend - bodies[i].bstart);
        }
        wasm_buf_uleb(&new_code_pay, (uint32_t)body.len);
        wasm_buf_append(&new_code_pay, body.data, body.len);
        free(body.data);
    }

    // Append vmia.__async_base to Import section
    WasmBuf new_imp_pay = {0};
    {
        size_t p = import_sec.data_start;
        uint32_t cnt = wasm_read_uleb32(raw, import_sec.data_end, &p);
        wasm_buf_uleb(&new_imp_pay, cnt + 1);
        wasm_buf_append(&new_imp_pay, raw + p, import_sec.data_end - p);
        const uint8_t entry[] = {
            4, 'v', 'm', 'i', 'a',
            12, '_', '_', 'a', 's', 'y', 'n', 'c', '_', 'b', 'a', 's', 'e',
            0x03, 0x7f, 0x01
        };
        wasm_buf_append(&new_imp_pay, entry, sizeof(entry));
    }

    // Reassemble final Wasm binary
    WasmBuf final_buf = {0};
    wasm_buf_append(&final_buf, raw, 8);
    for (uint32_t si = 0; si < nsecs; ++si) {
        SecInfo sc = secs[si];
        if (sc.id == 2) emit_section(&final_buf, 2, new_imp_pay.data, new_imp_pay.len);
        else if (sc.id == 6 && need_shift) shift_global_sec(raw, sc, async_gidx, &final_buf);
        else if (sc.id == 7 && need_shift) shift_export_sec(raw, sc, async_gidx, &final_buf);
        else if (sc.id == 9 && need_shift) shift_elem_sec(raw, sc, async_gidx, &final_buf);
        else if (sc.id == 10) emit_section(&final_buf, 10, new_code_pay.data, new_code_pay.len);
        else if (sc.id == 11 && need_shift) shift_data_sec(raw, sc, async_gidx, &final_buf);
        else wasm_buf_append(&final_buf, raw + sc.start, sc.end - sc.start);
    }

    out->bytes = final_buf.data;
    out->size = final_buf.len;
    out->dynamic_async_base = 1;
    out->async_base = 0;
    out->instrumented = any_rewritten;

    free(new_code_pay.data); free(new_imp_pay.data);
    free(shifted_gtypes); free(bodies); free(tainted); free(tsigs);
    for (uint32_t i = 0; i < ntypes; ++i) { free(types[i].params); free(types[i].results); }
    free(types); free(func_tidxs); free(global_types);
    return 0;
}
