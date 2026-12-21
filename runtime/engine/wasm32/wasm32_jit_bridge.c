#include "wasm32_jit_bridge.h"

#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
#define VMIA_WASM32_JIT_A64 1
#elif defined(__x86_64__) || defined(_M_X64)
#define VMIA_WASM32_JIT_X64 1
#endif

#if defined(VMIA_WASM32_JIT_A64) || defined(VMIA_WASM32_JIT_X64)

#include "engine/wasm_jit/wasm_jit.h"

struct Wasm32JitUnit {
    WasmJitCompiled comp;
    WasmJitInstance inst;
    Wasm32JitExtCallFn ext_call;
    Wasm32JitExtIndirectFn ext_call_indirect;
    Wasm32JitExtMemGrowFn ext_mem_grow;
    Wasm32JitExtAtomicNotifyFn ext_atomic_notify;
    Wasm32JitExtAtomicWaitFn ext_atomic_wait;
    Wasm32JitGetMemFn get_mem;
    void *user_ctx;
    uint64_t **global_ptrs;
};

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} JitRd;

static int jrd_u8(JitRd *r, uint8_t *out) {
    if (r->p >= r->end) return -1;
    *out = *r->p++;
    return 0;
}

static int jrd_bytes(JitRd *r, size_t n, const uint8_t **out) {
    if ((size_t)(r->end - r->p) < n) return -1;
    if (out) *out = r->p;
    r->p += n;
    return 0;
}

static int jrd_u32(JitRd *r, uint32_t *out) {
    uint32_t res = 0;
    unsigned shift = 0;
    for (int i = 0; i < 5; ++i) {
        uint8_t b;
        if (jrd_u8(r, &b) != 0) return -1;
        res |= (uint32_t)(b & 0x7fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = res;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static int jrd_skip_str(JitRd *r) {
    uint32_t n;
    if (jrd_u32(r, &n) != 0) return -1;
    return jrd_bytes(r, n, NULL);
}

static int jrd_skip_limits(JitRd *r) {
    uint8_t flags;
    uint32_t v;
    if (jrd_u8(r, &flags) != 0 || jrd_u32(r, &v) != 0) return -1;
    if ((flags & 1u) != 0 && jrd_u32(r, &v) != 0) return -1;
    return 0;
}

// Lightweight parser extracting only the sections needed by wasm_jit_compile_*_partial:
// Type (1), Import (2, incl. Tag kind=4), Function (3), Global count (6), and Code bodies (10).
static int parse_for_jit(WasmJitModule *mod, const uint8_t *bytes, size_t len, uint32_t total_globals) {
    memset(mod, 0, sizeof(*mod));
    mod->start_func = -1;
    mod->use_global_ptrs = 1;
    mod->global_count = total_globals;

    if (!bytes || len < 8 || bytes[0] != 0x00 || bytes[1] != 0x61 || bytes[2] != 0x73 || bytes[3] != 0x6d) {
        return -1;
    }
    JitRd r = {bytes + 8, bytes + len};
    while (r.p < r.end) {
        uint8_t sec_id;
        uint32_t sec_len;
        const uint8_t *sec_bytes;
        if (jrd_u8(&r, &sec_id) != 0 || jrd_u32(&r, &sec_len) != 0 || jrd_bytes(&r, sec_len, &sec_bytes) != 0) {
            goto fail;
        }
        JitRd s = {sec_bytes, sec_bytes + sec_len};
        if (sec_id == 1) { // Type
            uint32_t count;
            if (jrd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->types = (WasmFuncType *)calloc(count ? count : 1, sizeof(*mod->types));
            if (!mod->types) goto fail;
            mod->type_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t form;
                uint32_t np, nr;
                const uint8_t *pb, *rb;
                if (jrd_u8(&s, &form) != 0 || form != 0x60) goto fail;
                if (jrd_u32(&s, &np) != 0 || np > 1024 || jrd_bytes(&s, np, &pb) != 0) goto fail;
                if (jrd_u32(&s, &nr) != 0 || nr > 1024 || jrd_bytes(&s, nr, &rb) != 0) goto fail;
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
        } else if (sec_id == 2) { // Import
            uint32_t count;
            if (jrd_u32(&s, &count) != 0 || count > 65536) goto fail;
            mod->imports = (WasmImport *)calloc(count ? count : 1, sizeof(*mod->imports));
            if (!mod->imports) goto fail;
            mod->import_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                uint8_t kind;
                if (jrd_skip_str(&s) != 0) goto fail;
                if (jrd_skip_str(&s) != 0) goto fail;
                if (jrd_u8(&s, &kind) != 0) goto fail;
                mod->imports[i].kind = kind;
                if (kind == 0) { // func
                    if (jrd_u32(&s, &mod->imports[i].type_idx) != 0) goto fail;
                    mod->import_func_count++;
                } else if (kind == 1) { // table
                    uint8_t et;
                    if (jrd_u8(&s, &et) != 0 || jrd_skip_limits(&s) != 0) goto fail;
                } else if (kind == 2) { // memory
                    if (jrd_skip_limits(&s) != 0) goto fail;
                } else if (kind == 3) { // global
                    uint8_t vt, mut;
                    if (jrd_u8(&s, &vt) != 0 || jrd_u8(&s, &mut) != 0) goto fail;
                    mod->import_global_count++;
                } else if (kind == 4) { // tag (Wasm EH)
                    uint8_t attr;
                    uint32_t tidx;
                    if (jrd_u8(&s, &attr) != 0 || jrd_u32(&s, &tidx) != 0) goto fail;
                } else {
                    goto fail;
                }
            }
        } else if (sec_id == 3) { // Function
            uint32_t count;
            if (jrd_u32(&s, &count) != 0 || count > 131072) goto fail;
            mod->func_type_indices = (uint32_t *)calloc(count ? count : 1, sizeof(uint32_t));
            if (!mod->func_type_indices) goto fail;
            mod->func_count = count;
            for (uint32_t i = 0; i < count; ++i) {
                if (jrd_u32(&s, &mod->func_type_indices[i]) != 0) goto fail;
                if (mod->func_type_indices[i] >= mod->type_count) goto fail;
            }
        } else if (sec_id == 10) { // Code
            uint32_t count;
            if (jrd_u32(&s, &count) != 0 || count != mod->func_count) goto fail;
            mod->funcs = (WasmFuncDef *)calloc(count ? count : 1, sizeof(*mod->funcs));
            if (!mod->funcs) goto fail;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t blen;
                const uint8_t *bbytes;
                if (jrd_u32(&s, &blen) != 0 || jrd_bytes(&s, blen, &bbytes) != 0) goto fail;
                mod->funcs[i].body = bbytes;
                mod->funcs[i].body_len = blen;
                mod->funcs[i].type_idx = mod->func_type_indices[i];
            }
        }
    }
    return 0;

fail:
    wasm_jit_module_destroy(mod);
    return -1;
}

static void bridge_refresh_mem(WasmJitInstance *ji, Wasm32JitUnit *u) {
    if (u->get_mem) {
        uint8_t *m = NULL;
        size_t sz = 0;
        u->get_mem(u->user_ctx, &m, &sz);
        ji->mem = m;
        ji->mem_size = (uint64_t)sz;
    }
}

static int bridge_ext_call(WasmJitInstance *ji, uint32_t func_idx, uint64_t *args_res, void *ctx) {
    Wasm32JitUnit *u = (Wasm32JitUnit *)ctx;
    int r = u->ext_call(u->user_ctx, func_idx, args_res, ji->sp);
    bridge_refresh_mem(ji, u);
    return r;
}

static int bridge_ext_indirect(WasmJitInstance *ji, uint32_t type_idx, uint32_t elem_idx,
                               uint64_t *args_res, void *ctx) {
    Wasm32JitUnit *u = (Wasm32JitUnit *)ctx;
    int r = u->ext_call_indirect(u->user_ctx, type_idx, elem_idx, args_res, ji->sp);
    bridge_refresh_mem(ji, u);
    return r;
}

static uint32_t bridge_ext_mem_grow(WasmJitInstance *ji, uint32_t delta_pages, void *ctx) {
    Wasm32JitUnit *u = (Wasm32JitUnit *)ctx;
    uint32_t prev = u->ext_mem_grow(u->user_ctx, delta_pages);
    bridge_refresh_mem(ji, u);
    return prev;
}

static uint32_t bridge_ext_atomic_notify(WasmJitInstance *ji, uint32_t addr, uint32_t count, void *ctx) {
    (void)ji;
    Wasm32JitUnit *u = (Wasm32JitUnit *)ctx;
    return u->ext_atomic_notify ? u->ext_atomic_notify(u->user_ctx, addr, count) : 0u;
}

static int32_t bridge_ext_atomic_wait(WasmJitInstance *ji, uint32_t addr, uint64_t expected,
                                      int64_t timeout_ns, int is64, void *ctx) {
    (void)ji;
    Wasm32JitUnit *u = (Wasm32JitUnit *)ctx;
    return u->ext_atomic_wait ? u->ext_atomic_wait(u->user_ctx, addr, expected, timeout_ns, is64) : 1;
}

int wasm32_jit_host_supported(void) {
    return 1;
}

Wasm32JitUnit *wasm32_jit_compile(const Wasm32JitCompileArgs *args, size_t *out_code_used,
                                  uint32_t *out_compiled_count) {
    if (out_code_used) *out_code_used = 0;
    if (out_compiled_count) *out_compiled_count = 0;
    if (!args || !args->wasm_bytes || !args->code_buf || args->code_cap < 4096) return NULL;

    WasmJitModule mod;
    if (parse_for_jit(&mod, args->wasm_bytes, args->wasm_len, args->global_count) != 0) {
        return NULL;
    }
    mod.use_guard_pages = args->use_guard_pages;

    Wasm32JitUnit *u = (Wasm32JitUnit *)calloc(1, sizeof(*u));
    if (!u) {
        wasm_jit_module_destroy(&mod);
        return NULL;
    }

    if (args->global_count > 0) {
        u->global_ptrs = (uint64_t **)malloc(sizeof(uint64_t *) * args->global_count);
        if (!u->global_ptrs) {
            free(u);
            wasm_jit_module_destroy(&mod);
            return NULL;
        }
        memcpy(u->global_ptrs, args->global_ptrs, sizeof(uint64_t *) * args->global_count);
    }

    if (args->write_begin) args->write_begin(args->host_ctx);

    uint32_t compiled = 0;
    int rc = -1;
#if defined(VMIA_WASM32_JIT_A64)
    rc = wasm_jit_compile_a64_partial(&mod, (uint32_t *)(void *)args->code_buf, args->code_cap / 4u,
                                      &u->comp, &compiled);
#elif defined(VMIA_WASM32_JIT_X64)
    rc = wasm_jit_compile_x64_partial(&mod, args->code_buf, args->code_cap, &u->comp, &compiled);
#endif

    if (args->write_end) args->write_end(args->host_ctx, args->code_buf, u->comp.code_bytes);

    // Module AST is no longer needed after compilation (ext_call / ext_call_indirect handle all calls).
    uint32_t imp_funcs = mod.import_func_count;
    uint32_t def_funcs = mod.func_count;
    u->comp.module = NULL;
    wasm_jit_module_destroy(&mod);

    if (rc != 0 || compiled == 0) {
        wasm_jit_compiled_destroy(&u->comp);
        free(u->global_ptrs);
        free(u);
        return NULL;
    }

    // Populate fn_ptrs[0..imp_funcs + def_funcs) for direct intra-module JIT -> JIT BLR/CALL fast path.
    uint32_t total_funcs = imp_funcs + def_funcs;
    if (total_funcs > 0) {
        u->inst.fn_ptrs = (uintptr_t *)calloc(total_funcs, sizeof(uintptr_t));
        if (u->inst.fn_ptrs) {
            u->inst.total_funcs = total_funcs;
            for (uint32_t i = 0; i < def_funcs; ++i) {
                if (u->comp.func_offsets[i] != SIZE_MAX) {
                    u->inst.fn_ptrs[imp_funcs + i] = u->comp.code_base + u->comp.func_offsets[i];
                }
            }
        }
    }

    u->ext_call = args->ext_call;
    u->ext_call_indirect = args->ext_call_indirect;
    u->ext_mem_grow = args->ext_mem_grow;
    u->ext_atomic_notify = args->ext_atomic_notify;
    u->ext_atomic_wait = args->ext_atomic_wait;
    u->get_mem = args->get_mem;
    u->user_ctx = args->user_ctx;

    u->inst.compiled = &u->comp;
    u->inst.global_ptrs = u->global_ptrs;
    u->inst.global_count = args->global_count;
    u->inst.stack = args->stack_base;
    u->inst.stack_end = args->stack_end;
    u->inst.sp = args->stack_base;
    u->inst.ext_call = bridge_ext_call;
    u->inst.ext_call_indirect = bridge_ext_indirect;
    u->inst.ext_mem_grow = bridge_ext_mem_grow;
    u->inst.ext_atomic_notify = bridge_ext_atomic_notify;
    u->inst.ext_atomic_wait = bridge_ext_atomic_wait;
    u->inst.import_ctx = u;
#if defined(VMIA_WASM32_JIT_A64)
    u->inst.helpers = wasm_jit_a64_helpers();
#elif defined(VMIA_WASM32_JIT_X64)
    u->inst.helpers = wasm_jit_x64_helpers();
#endif

    if (out_code_used) *out_code_used = u->comp.code_bytes;
    if (out_compiled_count) *out_compiled_count = compiled;
    return u;
}

Wasm32JitUnit *wasm32_jit_attach_aot(const Wasm32JitAotArgs *args, uint32_t *out_compiled_count) {
    if (out_compiled_count) *out_compiled_count = 0;
#if defined(VMIA_WASM32_JIT_A64) || defined(VMIA_WASM32_JIT_X64)
    if (!args || !args->code_base || !args->func_offsets || args->func_count == 0) return NULL;

    Wasm32JitUnit *u = (Wasm32JitUnit *)calloc(1, sizeof(*u));
    if (!u) return NULL;

    u->comp.func_offsets = (size_t *)malloc(sizeof(size_t) * args->func_count);
    if (!u->comp.func_offsets) {
        free(u);
        return NULL;
    }
    memcpy(u->comp.func_offsets, args->func_offsets, sizeof(size_t) * args->func_count);
    u->comp.code_base = (uintptr_t)args->code_base;
    u->comp.code_bytes = args->code_bytes;
    u->comp.func_count = args->func_count;

    if (args->global_count > 0) {
        u->global_ptrs = (uint64_t **)malloc(sizeof(uint64_t *) * args->global_count);
        if (!u->global_ptrs) {
            wasm_jit_compiled_destroy(&u->comp);
            free(u);
            return NULL;
        }
        memcpy(u->global_ptrs, args->global_ptrs, sizeof(uint64_t *) * args->global_count);
    }

    uint32_t compiled = 0;
    uint32_t total_funcs = args->import_func_count + args->func_count;
    if (total_funcs > 0) {
        u->inst.fn_ptrs = (uintptr_t *)calloc(total_funcs, sizeof(uintptr_t));
        if (u->inst.fn_ptrs) {
            u->inst.total_funcs = total_funcs;
            for (uint32_t i = 0; i < args->func_count; ++i) {
                if (u->comp.func_offsets[i] != SIZE_MAX) {
                    u->inst.fn_ptrs[args->import_func_count + i] = u->comp.code_base + u->comp.func_offsets[i];
                    compiled++;
                }
            }
        }
    }
    if (compiled == 0) {
        wasm32_jit_destroy(u);
        return NULL;
    }

    u->ext_call = args->ext_call;
    u->ext_call_indirect = args->ext_call_indirect;
    u->ext_mem_grow = args->ext_mem_grow;
    u->ext_atomic_notify = args->ext_atomic_notify;
    u->ext_atomic_wait = args->ext_atomic_wait;
    u->get_mem = args->get_mem;
    u->user_ctx = args->user_ctx;

    u->inst.compiled = &u->comp;
    u->inst.global_ptrs = u->global_ptrs;
    u->inst.global_count = args->global_count;
    u->inst.stack = args->stack_base;
    u->inst.stack_end = args->stack_end;
    u->inst.sp = args->stack_base;
    u->inst.ext_call = bridge_ext_call;
    u->inst.ext_call_indirect = bridge_ext_indirect;
    u->inst.ext_mem_grow = bridge_ext_mem_grow;
    u->inst.ext_atomic_notify = bridge_ext_atomic_notify;
    u->inst.ext_atomic_wait = bridge_ext_atomic_wait;
    u->inst.import_ctx = u;
#if defined(VMIA_WASM32_JIT_A64)
    u->inst.helpers = wasm_jit_a64_helpers();
#elif defined(VMIA_WASM32_JIT_X64)
    u->inst.helpers = wasm_jit_x64_helpers();
#endif

    if (out_compiled_count) *out_compiled_count = compiled;
    return u;
#else
    (void)args;
    return NULL;
#endif
}

void wasm32_jit_destroy(Wasm32JitUnit *unit) {
    if (!unit) return;
    wasm_jit_compiled_destroy(&unit->comp);
    free(unit->inst.fn_ptrs);
    free(unit->global_ptrs);
    free(unit);
}

int wasm32_jit_can_call(const Wasm32JitUnit *unit, uint32_t def_func_idx) {
    if (!unit || def_func_idx >= unit->comp.func_count) return 0;
    return unit->comp.func_offsets[def_func_idx] != SIZE_MAX;
}

void wasm32_jit_sync_mem(Wasm32JitUnit *unit, uint8_t *mem, size_t mem_bytes) {
    if (!unit) return;
    unit->inst.mem = mem;
    unit->inst.mem_size = (uint64_t)mem_bytes;
}

int wasm32_jit_call_def(Wasm32JitUnit *unit, uint32_t def_func_idx, uint8_t *mem, size_t mem_bytes,
                        uint64_t *stack_base, uint64_t *stack_end, uint64_t *sp,
                        uint64_t **override_global_ptrs, uint64_t *args_res) {
    WasmJitInstance local_inst = unit->inst;
    local_inst.mem = mem;
    local_inst.mem_size = (uint64_t)mem_bytes;
    local_inst.stack = stack_base;
    local_inst.stack_end = stack_end;
    local_inst.sp = sp;
    if (override_global_ptrs) local_inst.global_ptrs = override_global_ptrs;
    local_inst.last_trap = 0;
    uintptr_t addr = unit->comp.code_base + unit->comp.func_offsets[def_func_idx];
    WasmJitEntryFn fn = (WasmJitEntryFn)addr;
    return fn(&local_inst, args_res);
}

const char *wasm32_jit_trap_name(int trap) {
    switch (trap) {
    case WASM_TRAP_UNREACHABLE: return "unreachable";
    case WASM_TRAP_DIV_BY_ZERO: return "integer divide by zero";
    case WASM_TRAP_INT_OVERFLOW: return "integer overflow";
    case WASM_TRAP_MEM_OOB: return "out of bounds memory access";
    case WASM_TRAP_CALL_INDIRECT_OOB: return "indirect call out of bounds";
    case WASM_TRAP_CALL_INDIRECT_NULL: return "indirect call to null";
    case WASM_TRAP_CALL_INDIRECT_TYPE: return "indirect call type mismatch";
    case WASM_TRAP_STACK_OVERFLOW: return "wasm jit stack overflow";
    case WASM_TRAP_IMPORT_MISSING: return "missing import";
    case WASM_TRAP_IMPORT_ABORT: return "host abort";
    case WASM_TRAP_EXCEPTION: return "wasm exception";
    default: return "wasm jit trap";
    }
}

#else

int wasm32_jit_host_supported(void) {
    return 0;
}

Wasm32JitUnit *wasm32_jit_compile(const Wasm32JitCompileArgs *args, size_t *out_code_used,
                                  uint32_t *out_compiled_count) {
    (void)args;
    if (out_code_used) *out_code_used = 0;
    if (out_compiled_count) *out_compiled_count = 0;
    return NULL;
}

Wasm32JitUnit *wasm32_jit_attach_aot(const Wasm32JitAotArgs *args, uint32_t *out_compiled_count) {
    (void)args;
    if (out_compiled_count) *out_compiled_count = 0;
    return NULL;
}

void wasm32_jit_destroy(Wasm32JitUnit *unit) {
    (void)unit;
}

int wasm32_jit_can_call(const Wasm32JitUnit *unit, uint32_t def_func_idx) {
    (void)unit;
    (void)def_func_idx;
    return 0;
}

void wasm32_jit_sync_mem(Wasm32JitUnit *unit, uint8_t *mem, size_t mem_bytes) {
    (void)unit;
    (void)mem;
    (void)mem_bytes;
}

int wasm32_jit_call_def(Wasm32JitUnit *unit, uint32_t def_func_idx, uint8_t *mem, size_t mem_bytes,
                        uint64_t *stack_base, uint64_t *stack_end, uint64_t *sp,
                        uint64_t **override_global_ptrs, uint64_t *args_res) {
    (void)unit;
    (void)def_func_idx;
    (void)mem;
    (void)mem_bytes;
    (void)stack_base;
    (void)stack_end;
    (void)sp;
    (void)override_global_ptrs;
    (void)args_res;
    return WASM32_JIT_TRAP_ABORT;
}

const char *wasm32_jit_trap_name(int trap) {
    (void)trap;
    return "wasm jit unsupported";
}

#endif
