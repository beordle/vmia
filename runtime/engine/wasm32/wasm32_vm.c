#include "wasm32_internal.h"
#include "wasm32_jit_bridge.h"
#include "engine/wasm_jit/atomic_helpers.h"
#include "engine/wasm_jit/instrument.h"

#include <limits.h>

#define WASM_PAGE_SIZE 65536u
#define WASM_VSTACK_CAP 65536u
#define WASM_LSTACK_CAP 8192u
#define WASM_FSTACK_CAP 2048u
#define WASM_EHSTACK_CAP 1024u

typedef struct WasmLabel {
    uint32_t target_pc;
    uint32_t end_pc;
    uint32_t stack_height;
    uint32_t arity;
    uint8_t  op;
    uint32_t frame_depth;
} WasmLabel;

typedef struct WasmEhClause {
    uint8_t  kind;     // 0=catch, 1=catch_ref, 2=catch_all, 3=catch_all_ref, 4=legacy_catch, 5=legacy_catch_all
    uint32_t tag_id;
    uint32_t target_label; // index in vm->labels[] (for try_table), or catch_pc (for legacy try)
} WasmEhClause;

typedef struct WasmEhEntry {
    uint32_t frame_depth;
    uint32_t label_depth; // label index of the try_table itself
    WasmEhClause clauses[8];
    uint32_t nclauses;
} WasmEhEntry;

typedef struct WasmFrame {
    WasmInstance *inst;
    const WasmCodeFunc *fn;
    uint32_t pc;
    uint32_t local_base;   // index in vm->vstack[]
    uint32_t stack_base;   // operand stack base in vm->vstack[]
    uint32_t label_base;   // index in vm->labels[]
    uint32_t eh_base;      // index in vm->eh_stack[]
    uint32_t nresults;
    uint32_t prev_dlsym_caller;
} WasmFrame;

typedef struct {
    char *name;
    const Wasm32AotModule *aot;
} Wasm32AotEntry;

struct Wasm32Vm {
    Wasm32HostOps ops;

    // Shared linear memory & indirect function table
    uint8_t *mem;
    size_t mem_bytes;
    size_t mem_cap;
    size_t mem_guard_reserved; // >= 8 GiB when host provides guard-page linear memory
    int in_jit_guard;

    WasmFuncRef *table;
    uint32_t table_len;
    uint32_t table_cap;

    WasmGlobalSlot stack_pointer;
    WasmGlobalSlot async_global;
    uint32_t async_base;
    int dynamic_async_base;
    int instrumented;

    // Tags: 1 = __cpp_exception, 2 = __c_longjmp, >=3 = private
    uint32_t next_tag_id;

    // Main + loaded .so instances
    uint8_t *raw_main;
    size_t raw_main_size;
    WasmInstance *main_inst;
    int is_pic_main;
    char *main_path;

    WasmInstance **libs;
    uint32_t nlibs;
    uint32_t libs_cap;
    uint32_t next_handle;
    uint32_t current_dlsym_caller;

    // Global symbols & GOTs
    WasmSymEntry *symbols;
    uint32_t nsymbols;
    uint32_t symbols_cap;

    WasmGotEntry **got_mem;
    uint32_t ngot_mem;
    uint32_t got_mem_cap;

    WasmGotEntry **got_func;
    uint32_t ngot_func;
    uint32_t got_func_cap;

    char **search_paths;
    uint32_t nsearch_paths;
    int env_paths_loaded;

    // Execution stacks
    WasmVal *vstack;
    uint32_t vsp;
    WasmLabel *labels;
    uint32_t lsp;
    WasmFrame *frames;
    uint32_t fsp;
    WasmEhEntry *eh_stack;
    uint32_t ehsp;

    // Unified native Wasm32 JIT / AOT state (shared operand stack & code arena cursor)
    uint64_t *jit_stack;
    uint64_t *jit_sp;
    size_t jit_stack_slots;
    size_t jit_code_used;
    Wasm32AotEntry *aot_mods;
    uint32_t naot_mods;

    // Control / trap / exception / snapshot state
    int exited;
    int exit_code;
    int trapped;
    char trap_msg[256];
    int thrown;
    uint32_t thrown_tag;
    WasmVal thrown_val;
    int snap_captured;
    int snap_exit;

    // Multi-core pthread support: root_vm == NULL on main thread, points to root on spawned threads.
    struct Wasm32Vm *root_vm;
    uint32_t tid;
    uint32_t next_tid;
    uint32_t active_threads;
    int32_t sp_gidx;
    int32_t tls_gidx;
    WasmGlobalSlot tls_base;
    uint64_t **thr_jit_gptrs;
    // VMIAWASM v4 multi-core Stop-The-World (STW) snapshot & restore state
    int stw_state;          // 0=RUNNING, 1=STW_REQUESTED, 2=STW_RESUME, 3=STW_EXIT
    uint32_t stw_parked;
    struct Wasm32Vm *child_list;
    struct Wasm32Vm *next_child;
    uint32_t entry_fn_idx;
    uint32_t entry_arg;
    uint32_t entry_tls_tp;
    uint32_t entry_ctid;
    uint32_t entry_tls_base;
    int restoring;
    int is_parked;
};

static _Thread_local Wasm32Vm *g_tls_vm = NULL;

static inline Wasm32Vm *vm_root(Wasm32Vm *vm) {
    return vm->root_vm ? vm->root_vm : vm;
}

static inline void vm_lock(Wasm32Vm *vm) {
    Wasm32Vm *r = vm_root(vm);
    if (r->ops.lock_vm) r->ops.lock_vm(r->ops.ctx);
}

static inline void vm_unlock(Wasm32Vm *vm) {
    Wasm32Vm *r = vm_root(vm);
    if (r->ops.unlock_vm) r->ops.unlock_vm(r->ops.ctx);
}

static uint32_t align_up_u32(uint32_t val, uint32_t align_pow2) {
    uint32_t a = 1u << (align_pow2 > 16u ? 16u : align_pow2);
    return (val + a - 1u) & ~(a - 1u);
}

static int vm_mem_grow(Wasm32Vm *vm, uint32_t add_pages) {
    Wasm32Vm *r = vm_root(vm);
    vm_lock(r);
    uint32_t cur_pages = (uint32_t)(r->mem_bytes / WASM_PAGE_SIZE);
    if (add_pages == 0) { vm_unlock(r); return (int)cur_pages; }
    if (cur_pages + add_pages > 65536u) { vm_unlock(r); return -1; }
    size_t new_bytes = (size_t)(cur_pages + add_pages) * WASM_PAGE_SIZE;
    if (r->mem_guard_reserved > 0) {
        if (new_bytes > r->mem_guard_reserved) { vm_unlock(r); return -1; }
        if (r->ops.mem_commit(r->ops.ctx, r->mem, r->mem_bytes, new_bytes) != 0) { vm_unlock(r); return -1; }
    } else if (new_bytes > r->mem_cap) {
        size_t new_cap = r->mem_cap ? r->mem_cap * 2 : (size_t)32 * WASM_PAGE_SIZE;
        while (new_cap < new_bytes) new_cap *= 2;
        uint8_t *nm = (uint8_t *)realloc(r->mem, new_cap);
        if (!nm) { vm_unlock(r); return -1; }
        r->mem = nm;
        r->mem_cap = new_cap;
    }
    memset(r->mem + r->mem_bytes, 0, new_bytes - r->mem_bytes);
    __atomic_store_n(&r->mem_bytes, new_bytes, __ATOMIC_RELEASE);
    vm->mem = r->mem;
    vm->mem_bytes = new_bytes;
    vm_unlock(r);
    return (int)cur_pages;
}

static uint32_t vm_alloc_pages(Wasm32Vm *vm, uint32_t byte_size, uint32_t align_pow2) {
    uint32_t sz = align_up_u32(byte_size, align_pow2);
    if (sz < 64u) sz = 64u;
    uint32_t pages = (sz + WASM_PAGE_SIZE - 1u) / WASM_PAGE_SIZE;
    if (pages == 0) pages = 1;
    int prev = vm_mem_grow(vm, pages);
    return prev < 0 ? 0u : ((uint32_t)prev * WASM_PAGE_SIZE);
}

static int vm_table_grow(Wasm32Vm *vm, uint32_t add_slots) {
    uint32_t old_len = vm->table_len;
    if (add_slots == 0) return (int)old_len;
    uint32_t new_len = old_len + add_slots;
    if (new_len > vm->table_cap) {
        uint32_t new_cap = vm->table_cap ? vm->table_cap * 2 : 128;
        while (new_cap < new_len) new_cap *= 2;
        WasmFuncRef *nt = (WasmFuncRef *)realloc(vm->table, sizeof(WasmFuncRef) * new_cap);
        if (!nt) return -1;
        vm->table = nt;
        vm->table_cap = new_cap;
    }
    memset(vm->table + old_len, 0, sizeof(WasmFuncRef) * add_slots);
    vm->table_len = new_len;
    return (int)old_len;
}

static uint32_t vm_alloc_table(Wasm32Vm *vm, uint32_t size) {
    if (vm->table_len < 16u) vm_table_grow(vm, 16u - vm->table_len);
    uint32_t base = vm->table_len;
    if (size > 0) vm_table_grow(vm, size);
    return base;
}

static uint32_t vm_ensure_table_slot(Wasm32Vm *vm, WasmSymEntry *sym) {
    if (sym->table_idx >= 16u) return sym->table_idx;
    if (vm->table_len < 16u) vm_table_grow(vm, 16u - vm->table_len);
    uint32_t idx = vm->table_len;
    if (vm_table_grow(vm, 1u) < 0) return 0u;
    vm->table[idx] = sym->fn;
    sym->table_idx = idx;
    return idx;
}

static WasmSymEntry *vm_find_symbol(Wasm32Vm *vm, const char *name) {
    for (uint32_t i = 0; i < vm->nsymbols; ++i) {
        if (strcmp(vm->symbols[i].name, name) == 0) return &vm->symbols[i];
    }
    return NULL;
}

static WasmGlobalSlot *vm_get_got_mem(Wasm32Vm *vm, const char *name) {
    for (uint32_t i = 0; i < vm->ngot_mem; ++i) {
        if (strcmp(vm->got_mem[i]->name, name) == 0) return &vm->got_mem[i]->slot;
    }
    if (vm->ngot_mem >= vm->got_mem_cap) {
        uint32_t ncap = vm->got_mem_cap ? vm->got_mem_cap * 2 : 64;
        WasmGotEntry **ng = (WasmGotEntry **)realloc(vm->got_mem, sizeof(WasmGotEntry *) * ncap);
        if (!ng) return NULL;
        vm->got_mem = ng;
        vm->got_mem_cap = ncap;
    }
    WasmGotEntry *e = (WasmGotEntry *)calloc(1, sizeof(WasmGotEntry));
    if (!e) return NULL;
    e->name = wasm_strdup(name);
    e->slot.valtype = WASM_VAL_I32;
    e->slot.mutability = 1;
    WasmSymEntry *sym = vm_find_symbol(vm, name);
    e->slot.val.u32 = (sym && sym->kind == 1) ? sym->addr : 0u;
    vm->got_mem[vm->ngot_mem++] = e;
    return &e->slot;
}

static WasmGlobalSlot *vm_get_got_func(Wasm32Vm *vm, const char *name) {
    for (uint32_t i = 0; i < vm->ngot_func; ++i) {
        if (strcmp(vm->got_func[i]->name, name) == 0) return &vm->got_func[i]->slot;
    }
    if (vm->ngot_func >= vm->got_func_cap) {
        uint32_t ncap = vm->got_func_cap ? vm->got_func_cap * 2 : 64;
        WasmGotEntry **ng = (WasmGotEntry **)realloc(vm->got_func, sizeof(WasmGotEntry *) * ncap);
        if (!ng) return NULL;
        vm->got_func = ng;
        vm->got_func_cap = ncap;
    }
    WasmGotEntry *e = (WasmGotEntry *)calloc(1, sizeof(WasmGotEntry));
    if (!e) return NULL;
    e->name = wasm_strdup(name);
    e->slot.valtype = WASM_VAL_I32;
    e->slot.mutability = 1;
    WasmSymEntry *sym = vm_find_symbol(vm, name);
    e->slot.val.u32 = (sym && sym->kind == 0) ? vm_ensure_table_slot(vm, sym) : 0u;
    vm->got_func[vm->ngot_func++] = e;
    return &e->slot;
}

static void vm_add_global_symbol(Wasm32Vm *vm, const WasmSymEntry *src) {
    if (vm_find_symbol(vm, src->name)) return;
    if (vm->nsymbols >= vm->symbols_cap) {
        uint32_t ncap = vm->symbols_cap ? vm->symbols_cap * 2 : 128;
        WasmSymEntry *ns = (WasmSymEntry *)realloc(vm->symbols, sizeof(WasmSymEntry) * ncap);
        if (!ns) return;
        vm->symbols = ns;
        vm->symbols_cap = ncap;
    }
    WasmSymEntry *dst = &vm->symbols[vm->nsymbols++];
    *dst = *src;
    dst->name = wasm_strdup(src->name);
    if (dst->kind == 0) {
        for (uint32_t i = 0; i < vm->ngot_func; ++i) {
            if (strcmp(vm->got_func[i]->name, dst->name) == 0) {
                vm->got_func[i]->slot.val.u32 = vm_ensure_table_slot(vm, dst);
            }
        }
    } else {
        for (uint32_t i = 0; i < vm->ngot_mem; ++i) {
            if (strcmp(vm->got_mem[i]->name, dst->name) == 0) {
                vm->got_mem[i]->slot.val.u32 = dst->addr;
            }
        }
    }
}

static WasmVal eval_const_expr(const WasmInstance *inst, const uint8_t *expr, uint32_t len) {
    WasmVal stk[16];
    uint32_t sp = 0;
    size_t pos = 0;
    while (pos < len) {
        uint8_t op = expr[pos++];
        if (op == 0x0bu) break;
        if (op == 0x41u) {
            stk[sp++].i32 = wasm_read_sleb32(expr, len, &pos);
        } else if (op == 0x42u) {
            stk[sp++].i64 = wasm_read_sleb64(expr, len, &pos);
        } else if (op == 0x43u && pos + 4 <= len) {
            uint32_t u = wasm_read_u32_le(expr + pos);
            pos += 4;
            stk[sp++].u32 = u;
        } else if (op == 0x44u && pos + 8 <= len) {
            uint64_t u = wasm_read_u64_le(expr + pos);
            pos += 8;
            stk[sp++].u64 = u;
        } else if (op == 0x23u) { // global.get
            uint32_t gidx = wasm_read_uleb32(expr, len, &pos);
            WasmVal v = {0};
            WasmGlobalSlot *gs = (inst && inst->global_ptrs &&
                                  gidx < inst->mod->num_imp_globals + inst->mod->nglobals)
                ? inst->global_ptrs[gidx] : NULL;
            if (gs) v = gs->val;
            stk[sp++] = v;
        } else if (op == 0x6au && sp >= 2) { // i32.add
            stk[sp - 2].u32 += stk[sp - 1].u32;
            sp--;
        } else if (op == 0x6bu && sp >= 2) { // i32.sub
            stk[sp - 2].u32 -= stk[sp - 1].u32;
            sp--;
        } else if (op == 0x6cu && sp >= 2) { // i32.mul
            stk[sp - 2].u32 *= stk[sp - 1].u32;
            sp--;
        } else if (op == 0xd0u) { // ref.null
            (void)wasm_read_uleb32(expr, len, &pos);
            stk[sp++].u64 = 0;
        } else if (op == 0xd2u) { // ref.func
            stk[sp++].u32 = wasm_read_uleb32(expr, len, &pos);
        } else {
            break;
        }
    }
    return sp > 0 ? stk[sp - 1] : (WasmVal){0};
}

static WasmSymEntry *inst_find_export(WasmInstance *inst, const char *name) {
    if (!inst) return NULL;
    for (uint32_t i = 0; i < inst->nexports; ++i) {
        if (strcmp(inst->exports[i].name, name) == 0) return &inst->exports[i];
    }
    return NULL;
}

static int vm_call_func(Wasm32Vm *vm, WasmFuncRef ref, const WasmVal *args, uint32_t nargs,
                        WasmVal *results, uint32_t max_results);
static WasmGlobalSlot *inst_find_global_export(WasmInstance *inst, const char *export_name);
static void vm_jit_compile_instance(Wasm32Vm *vm, WasmInstance *inst, const uint8_t *wasm_bytes,
                                    size_t wasm_len);

static WasmInstance *vm_instantiate(Wasm32Vm *vm, WasmModule *mod, uint32_t handle,
                                    const char *name, const char *path,
                                    uint32_t mem_base, uint32_t table_base,
                                    int dynamic_async_base, int is_global,
                                    int apply_active_data, char *err, size_t err_cap) {
    WasmInstance *inst = (WasmInstance *)calloc(1, sizeof(WasmInstance));
    if (!inst) return NULL;
    inst->vm = vm;
    inst->handle = handle;
    inst->name = wasm_strdup(name ? name : "");
    inst->path = wasm_strdup(path ? path : "");
    inst->mod = mod;
    inst->mem_base = mem_base;
    inst->mem_size = mod->dylink.present ? mod->dylink.mem_size : 0;
    inst->table_base = table_base;
    inst->table_size = mod->dylink.present ? mod->dylink.table_size : 0;
    inst->is_global = is_global;
    inst->used_local_got = !is_global;
    inst->ref_count = 1;
    inst->dynamic_async_base = dynamic_async_base;

    size_t total_globals = (size_t)mod->num_imp_globals + (size_t)mod->nglobals;
    size_t total_tags = (size_t)mod->num_imp_tags + (size_t)mod->ntags;
    inst->func_imports = (WasmFuncRef *)calloc(mod->num_imp_funcs ? mod->num_imp_funcs : 1, sizeof(WasmFuncRef));
    inst->global_ptrs = (WasmGlobalSlot **)calloc(total_globals ? total_globals : 1, sizeof(WasmGlobalSlot *));
    inst->own_globals = (WasmGlobalSlot *)calloc(mod->nglobals ? mod->nglobals : 1, sizeof(WasmGlobalSlot));
    inst->tag_ids = (uint32_t *)calloc(total_tags ? total_tags : 1, sizeof(uint32_t));
    if (!inst->func_imports || !inst->global_ptrs || !inst->own_globals || !inst->tag_ids) {
        free(inst->func_imports);
        free(inst->global_ptrs);
        free(inst->own_globals);
        free(inst->tag_ids);
        free(inst->name);
        free(inst->path);
        free(inst);
        if (err && err_cap) snprintf(err, err_cap, "oom instantiating wasm module");
        return NULL;
    }

    inst->mem_base_slot.valtype = WASM_VAL_I32; inst->mem_base_slot.val.u32 = mem_base;
    inst->tbl_base_slot.valtype = WASM_VAL_I32; inst->tbl_base_slot.val.u32 = table_base;

    // Track own local GOTs for RTLD_LOCAL
    uint32_t fi = 0, gi = 0, ti = 0;
    for (uint32_t i = 0; i < mod->nimports; ++i) {
        const WasmImport *imp = &mod->imports[i];
        if (imp->kind == 0) { // func
            if (fi >= mod->num_imp_funcs) continue;
            WasmFuncRef *slot = &inst->func_imports[fi++];
            if (strcmp(imp->module, "vmia") == 0 && strcmp(imp->name, "syscall") == 0) {
                slot->is_host = 1;
            } else if (strcmp(imp->module, "env") == 0) {
                if (handle >= 2 && (strcmp(imp->name, "dlsym") == 0 || strcmp(imp->name, "__dlsym_time64") == 0)) {
                    slot->is_host = 2;
                    slot->caller_handle = handle;
                } else {
                    WasmSymEntry *sym = vm_find_symbol(vm, imp->name);
                    if (sym && sym->kind == 0) {
                        *slot = sym->fn;
                    } else {
                        slot->is_host = 3;
                        slot->deferred_name = wasm_strdup(imp->name);
                    }
                }
            }
        } else if (imp->kind == 3) { // global
            if ((size_t)gi >= total_globals) continue;
            WasmGlobalSlot **gp = &inst->global_ptrs[gi++];
            if (strcmp(imp->module, "vmia") == 0 && strcmp(imp->name, "__async_base") == 0) {
                *gp = &vm->async_global;
            } else if (strcmp(imp->module, "env") == 0) {
                if (strcmp(imp->name, "__memory_base") == 0) *gp = &inst->mem_base_slot;
                else if (strcmp(imp->name, "__table_base") == 0) *gp = &inst->tbl_base_slot;
                else if (strcmp(imp->name, "__stack_pointer") == 0) {
                    WasmGlobalSlot *main_sp = inst_find_global_export(vm->main_inst, "__stack_pointer");
                    *gp = main_sp ? main_sp : &vm->stack_pointer;
                }
                else *gp = vm_get_got_mem(vm, imp->name);
            } else if (strcmp(imp->module, "GOT.mem") == 0) {
                *gp = vm_get_got_mem(vm, imp->name);
            } else if (strcmp(imp->module, "GOT.func") == 0) {
                *gp = vm_get_got_func(vm, imp->name);
            }
        } else if (imp->kind == 4) { // tag
            if ((size_t)ti >= total_tags) continue;
            if (strcmp(imp->name, "__cpp_exception") == 0) inst->tag_ids[ti++] = 1;
            else if (strcmp(imp->name, "__c_longjmp") == 0) inst->tag_ids[ti++] = 2;
            else inst->tag_ids[ti++] = vm->next_tag_id++;
        }
    }

    // Defined tags
    for (uint32_t i = 0; i < mod->ntags; ++i) {
        uint32_t id = vm->next_tag_id++;
        for (uint32_t e = 0; e < mod->nexports; ++e) {
            if (mod->exports[e].kind == 4 && mod->exports[e].idx == mod->num_imp_tags + i) {
                if (strcmp(mod->exports[e].name, "__cpp_exception") == 0) id = 1;
                else if (strcmp(mod->exports[e].name, "__c_longjmp") == 0) id = 2;
            }
        }
        size_t tidx = (size_t)mod->num_imp_tags + (size_t)i;
        if (tidx < total_tags) inst->tag_ids[tidx] = id;
    }

    // Defined globals
    for (uint32_t i = 0; i < mod->nglobals; ++i) {
        inst->own_globals[i].valtype = mod->globals[i].valtype;
        inst->own_globals[i].mutability = mod->globals[i].mutability;
        inst->own_globals[i].val = eval_const_expr(inst, mod->globals[i].init_expr, mod->globals[i].init_len);
        size_t gidx = (size_t)mod->num_imp_globals + (size_t)i;
        if (gidx < total_globals) inst->global_ptrs[gidx] = &inst->own_globals[i];
    }

    // Grow memory if module declares or imports initial pages
    if (mod->mem_init_pages > 0) {
        uint32_t cur_pages = (uint32_t)(vm->mem_bytes / WASM_PAGE_SIZE);
        if (mod->mem_init_pages > cur_pages) vm_mem_grow(vm, mod->mem_init_pages - cur_pages);
    }
    if (mod->has_table && mod->table_init_len > vm->table_len) {
        vm_table_grow(vm, mod->table_init_len - vm->table_len);
    }

    // Active element segments
    for (uint32_t i = 0; i < mod->nelems; ++i) {
        WasmElemSeg *es = &mod->elems[i];
        if ((es->flags & 1u) != 0) continue; // passive / declarative
        uint32_t off = eval_const_expr(inst, es->offset_expr, es->offset_len).u32;
        if (off + es->count > vm->table_len) {
            vm_table_grow(vm, (off + es->count) - vm->table_len);
        }
        for (uint32_t k = 0; k < es->count; ++k) {
            uint32_t fidx = es->func_idxs[k];
            if (fidx == UINT32_MAX) {
                memset(&vm->table[off + k], 0, sizeof(WasmFuncRef));
            } else if (fidx < mod->num_imp_funcs) {
                vm->table[off + k] = inst->func_imports[fidx];
            } else {
                vm->table[off + k] = (WasmFuncRef){.inst = inst, .func_idx = fidx - mod->num_imp_funcs};
            }
        }
        es->dropped = 1;
    }

    // Active data segments
    if (apply_active_data) {
        for (uint32_t i = 0; i < mod->ndatas; ++i) {
            WasmDataSeg *ds = &mod->datas[i];
            if ((ds->flags & 1u) != 0) continue; // passive
            uint32_t off = eval_const_expr(inst, ds->offset_expr, ds->offset_len).u32;
            if ((size_t)off + ds->size > vm->mem_bytes) {
                uint32_t need = (uint32_t)(((size_t)off + ds->size + WASM_PAGE_SIZE - 1u) / WASM_PAGE_SIZE);
                uint32_t cur = (uint32_t)(vm->mem_bytes / WASM_PAGE_SIZE);
                if (need > cur) vm_mem_grow(vm, need - cur);
            }
            if ((size_t)off + ds->size <= vm->mem_bytes && ds->size > 0) {
                memcpy(vm->mem + off, ds->bytes, ds->size);
            }
            ds->dropped = 1;
        }
    }

    // Register exports
    inst->exports = (WasmSymEntry *)calloc(mod->nexports ? mod->nexports : 1, sizeof(WasmSymEntry));
    for (uint32_t i = 0; i < mod->nexports; ++i) {
        const WasmExport *ex = &mod->exports[i];
        if (strcmp(ex->name, "memory") == 0 || strcmp(ex->name, "__indirect_function_table") == 0 ||
            strcmp(ex->name, "__wasm_call_ctors") == 0 || strcmp(ex->name, "__wasm_apply_data_relocs") == 0 ||
            strcmp(ex->name, "_start") == 0 || strcmp(ex->name, "__stack_pointer") == 0 ||
            strcmp(ex->name, "__dso_handle") == 0) {
            continue;
        }
        if (ex->kind == 0) { // func
            WasmSymEntry *se = &inst->exports[inst->nexports++];
            se->name = wasm_strdup(ex->name);
            se->kind = 0;
            se->owner_handle = handle;
            if (ex->idx < mod->num_imp_funcs) se->fn = inst->func_imports[ex->idx];
            else se->fn = (WasmFuncRef){.inst = inst, .func_idx = ex->idx - mod->num_imp_funcs};
            if (is_global) vm_add_global_symbol(vm, se);
        } else if (ex->kind == 3) { // global (memory addr)
            WasmGlobalSlot *gs = (inst->global_ptrs && ex->idx < mod->num_imp_globals + mod->nglobals)
                ? inst->global_ptrs[ex->idx] : NULL;
            if (gs) {
                uint32_t gval = gs->val.u32;
                WasmSymEntry *se = &inst->exports[inst->nexports++];
                se->name = wasm_strdup(ex->name);
                se->kind = 1;
                se->owner_handle = handle;
                se->addr = mem_base + gval;
                if (is_global) vm_add_global_symbol(vm, se);
            }
        }
    }

    if (mod->start_func >= 0 && apply_active_data) {
        WasmFuncRef sref = (uint32_t)mod->start_func < mod->num_imp_funcs
            ? inst->func_imports[mod->start_func]
            : (WasmFuncRef){.inst = inst, .func_idx = (uint32_t)mod->start_func - mod->num_imp_funcs};
        vm_call_func(vm, sref, NULL, 0, NULL, 0);
    }

    return inst;
}

static int inst_call_export_args(Wasm32Vm *vm, WasmInstance *inst, const char *export_name,
                                 const WasmVal *args, uint32_t nargs, WasmVal *rets, uint32_t nrets) {
    if (!inst) return -1;
    const WasmModule *mod = inst->mod;
    for (uint32_t i = 0; i < mod->nexports; ++i) {
        if (mod->exports[i].kind == 0 && strcmp(mod->exports[i].name, export_name) == 0) {
            uint32_t idx = mod->exports[i].idx;
            WasmFuncRef ref = idx < mod->num_imp_funcs
                ? inst->func_imports[idx]
                : (WasmFuncRef){.inst = inst, .func_idx = idx - mod->num_imp_funcs};
            return vm_call_func(vm, ref, args, nargs, rets, nrets);
        }
    }
    return -1;
}

static int inst_call_void_export(Wasm32Vm *vm, WasmInstance *inst, const char *export_name) {
    if (!inst) return 0;
    const WasmModule *mod = inst->mod;
    for (uint32_t i = 0; i < mod->nexports; ++i) {
        if (mod->exports[i].kind == 0 && strcmp(mod->exports[i].name, export_name) == 0) {
            uint32_t idx = mod->exports[i].idx;
            WasmFuncRef ref = idx < mod->num_imp_funcs
                ? inst->func_imports[idx]
                : (WasmFuncRef){.inst = inst, .func_idx = idx - mod->num_imp_funcs};
            return vm_call_func(vm, ref, NULL, 0, NULL, 0);
        }
    }
    return 0;
}

static int inst_has_func_export(WasmInstance *inst, const char *export_name) {
    if (!inst) return 0;
    const WasmModule *mod = inst->mod;
    for (uint32_t i = 0; i < mod->nexports; ++i) {
        if (mod->exports[i].kind == 0 && strcmp(mod->exports[i].name, export_name) == 0) return 1;
    }
    return 0;
}

static void vm_detect_sp_tls_gidx(Wasm32Vm *vm) {
    if (!vm || !vm->main_inst) return;
    WasmInstance *inst = vm->main_inst;
    const WasmModule *mod = inst->mod;
    uint32_t total_g = mod->num_imp_globals + mod->nglobals;
    vm->sp_gidx = -1;
    vm->tls_gidx = -1;
    for (uint32_t i = 0; i < mod->nexports; ++i) {
        if (mod->exports[i].kind == 3) {
            if (strcmp(mod->exports[i].name, "__stack_pointer") == 0) vm->sp_gidx = (int32_t)mod->exports[i].idx;
            else if (strcmp(mod->exports[i].name, "__tls_base") == 0) vm->tls_gidx = (int32_t)mod->exports[i].idx;
        }
    }
    uint32_t imp_g = 0;
    for (uint32_t i = 0; i < mod->nimports; ++i) {
        if (mod->imports[i].kind == 3) {
            if (vm->sp_gidx < 0 && strcmp(mod->imports[i].name, "__stack_pointer") == 0) vm->sp_gidx = (int32_t)imp_g;
            if (vm->tls_gidx < 0 && strcmp(mod->imports[i].name, "__tls_base") == 0) vm->tls_gidx = (int32_t)imp_g;
            imp_g++;
        }
    }
    if (vm->sp_gidx < 0 && mod->nglobals > 0) {
        uint32_t g0 = mod->num_imp_globals;
        if (g0 < total_g && inst->global_ptrs[g0] &&
            inst->global_ptrs[g0]->valtype == WASM_VAL_I32 && inst->global_ptrs[g0]->mutability) {
            vm->sp_gidx = (int32_t)g0;
        }
    }
    /* If __tls_base is internal (not exported), inspect __wasm_init_tls body for `local.get 0; global.set $idx` */
    if (vm->tls_gidx < 0) {
        for (uint32_t i = 0; i < mod->nexports; ++i) {
            if (mod->exports[i].kind == 0 && strcmp(mod->exports[i].name, "__wasm_init_tls") == 0 &&
                mod->exports[i].idx >= mod->num_imp_funcs) {
                uint32_t li = mod->exports[i].idx - mod->num_imp_funcs;
                if (li < mod->nfuncs && mod->funcs[li].code && mod->funcs[li].code_len >= 4) {
                    const uint8_t *c = mod->funcs[li].code;
                    size_t cl = mod->funcs[li].code_len;
                    for (size_t k = 0; k + 3 < cl && k < 32; ++k) {
                        if (c[k] == 0x20u && c[k + 1] == 0x00u && c[k + 2] == 0x24u) {
                            size_t pos = k + 3;
                            uint32_t gidx = 0;
                            unsigned shift = 0;
                            while (pos < cl) {
                                uint8_t b = c[pos++];
                                gidx |= (uint32_t)(b & 0x7fu) << shift;
                                if (!(b & 0x80u)) break;
                                shift += 7;
                            }
                            if (gidx < total_g) vm->tls_gidx = (int32_t)gidx;
                            break;
                        }
                    }
                }
                break;
            }
        }
    }
}

static void vm_init_main_tls(Wasm32Vm *vm) {
    if (!vm || !vm->main_inst) return;
    if (!inst_has_func_export(vm->main_inst, "__wasm_init_tls")) return;
    WasmGlobalSlot *ts_g = inst_find_global_export(vm->main_inst, "__tls_size");
    uint32_t tls_sz = (ts_g && ts_g->val.u32 > 64u) ? ts_g->val.u32 : 4096u;
    uint32_t tls_base = 0;
    if (vm->is_pic_main) {
        tls_base = vm_alloc_pages(vm, tls_sz, 4u);
    } else {
        uint32_t pages = (tls_sz + WASM_PAGE_SIZE - 1u) / WASM_PAGE_SIZE;
        int prev = vm_mem_grow(vm, pages ? pages : 1u);
        if (prev < 0) return;
        tls_base = (uint32_t)prev * WASM_PAGE_SIZE;
    }
    if (tls_base && (size_t)tls_base + tls_sz <= vm->mem_bytes) {
        memset(vm->mem + tls_base, 0, tls_sz);
        WasmVal a = {.u32 = tls_base};
        inst_call_export_args(vm, vm->main_inst, "__wasm_init_tls", &a, 1, NULL, 0);
    }
}

static WasmGlobalSlot *inst_find_global_export(WasmInstance *inst, const char *export_name) {
    if (!inst) return NULL;
    const WasmModule *mod = inst->mod;
    for (uint32_t i = 0; i < mod->nexports; ++i) {
        if (mod->exports[i].kind == 3 && strcmp(mod->exports[i].name, export_name) == 0) {
            uint32_t idx = mod->exports[i].idx;
            if (idx < mod->num_imp_globals + mod->nglobals) return inst->global_ptrs[idx];
        }
    }
    return NULL;
}

// ---- Dynamic Linker (dlopen / dlsym / dlclose / dladdr / RTLD_NEXT) ----

static const char *const k_default_lib_dirs[] = {
    "/usr/lib/wasm32", "/lib/wasm32", "/lib", "/usr/lib", "/usr/local/lib", "."
};

static int vm_resolve_lib_bytes(Wasm32Vm *vm, const char *name, char *out_path, size_t out_cap,
                                uint8_t **out_bytes, size_t *out_size) {
    if (!vm->ops.read_vfs_file) return -1;
    if (strchr(name, '/')) {
        snprintf(out_path, out_cap, "%s", name);
        return vm->ops.read_vfs_file(vm->ops.ctx, out_path, out_bytes, out_size);
    }
    for (uint32_t i = 0; i < vm->nsearch_paths; ++i) {
        snprintf(out_path, out_cap, "%s/%s", vm->search_paths[i], name);
        if (vm->ops.read_vfs_file(vm->ops.ctx, out_path, out_bytes, out_size) == 0) return 0;
    }
    for (size_t i = 0; i < sizeof(k_default_lib_dirs) / sizeof(k_default_lib_dirs[0]); ++i) {
        if (strcmp(k_default_lib_dirs[i], ".") == 0) snprintf(out_path, out_cap, "%s", name);
        else snprintf(out_path, out_cap, "%s/%s", k_default_lib_dirs[i], name);
        if (vm->ops.read_vfs_file(vm->ops.ctx, out_path, out_bytes, out_size) == 0) return 0;
    }
    return -1;
}

static uint32_t vm_dlopen_impl(Wasm32Vm *vm, const char *name, int flags, int run_ctors,
                               char *err_buf, size_t err_cap) {
    if (!name || !name[0]) return 1u;
    int is_global = (flags & 0x100) != 0;
    for (uint32_t i = 0; i < vm->nlibs; ++i) {
        WasmInstance *lib = vm->libs[i];
        if (strcmp(lib->name, name) == 0 || strcmp(lib->path, name) == 0) {
            lib->ref_count++;
            if (is_global && !lib->is_global) {
                lib->is_global = 1;
                for (uint32_t k = 0; k < lib->nexports; ++k) vm_add_global_symbol(vm, &lib->exports[k]);
            }
            return lib->handle;
        }
    }
    char resolved[512];
    uint8_t *raw = NULL;
    size_t raw_size = 0;
    if (vm_resolve_lib_bytes(vm, name, resolved, sizeof(resolved), &raw, &raw_size) != 0) {
        snprintf(err_buf, err_cap, "dlopen: cannot open '%s'", name);
        return 0;
    }
    for (uint32_t i = 0; i < vm->nlibs; ++i) {
        if (strcmp(vm->libs[i]->path, resolved) == 0) {
            free(raw);
            vm->libs[i]->ref_count++;
            return vm->libs[i]->handle;
        }
    }

    WasmJitInstrumentResult ares = {0};
    const uint8_t *use_bytes = raw;
    size_t use_size = raw_size;
    int dyn_async = 0;
    if (vm->instrumented && wasm_jit_instrument_ex(raw, raw_size, WASM_JIT_INST_DYLINK, &ares) == 0) {
        use_bytes = ares.bytes;
        use_size = ares.len;
        dyn_async = ares.dynamic_async_base;
    }
    WasmModule *mod = wasm32_module_decode(use_bytes, use_size, err_buf, err_cap);
    if (!mod) {
        wasm_jit_instrument_destroy(&ares);
        free(raw);
        return 0;
    }

    // Load transitive NEEDED dependencies first
    for (uint32_t i = 0; i < mod->dylink.nneeded; ++i) {
        if (!vm_dlopen_impl(vm, mod->dylink.needed[i], flags | 0x100, 0, err_buf, err_cap)) {
            wasm_jit_instrument_destroy(&ares);
            free(raw);
            wasm32_module_free(mod);
            return 0;
        }
    }

    uint32_t mem_base = vm_alloc_pages(vm, mod->dylink.mem_size, mod->dylink.mem_align);
    uint32_t table_base = vm_alloc_table(vm, mod->dylink.table_size);
    uint32_t handle = vm->next_handle++;
    WasmInstance *lib = vm_instantiate(vm, mod, handle, name, resolved, mem_base, table_base,
                                       dyn_async, is_global, 1, err_buf, err_cap);
    if (!lib) {
        wasm_jit_instrument_destroy(&ares);
        free(raw);
        wasm32_module_free(mod);
        return 0;
    }
    vm_jit_compile_instance(vm, lib, use_bytes, use_size);
    wasm_jit_instrument_destroy(&ares);
    free(raw);
    if (vm->nlibs >= vm->libs_cap) {
        uint32_t ncap = vm->libs_cap ? vm->libs_cap * 2 : 16;
        WasmInstance **nl = (WasmInstance **)realloc(vm->libs, sizeof(WasmInstance *) * ncap);
        if (!nl) return 0;
        vm->libs = nl;
        vm->libs_cap = ncap;
    }
    vm->libs[vm->nlibs++] = lib;

    if (run_ctors) {
        inst_call_void_export(vm, lib, "__wasm_apply_data_relocs");
        inst_call_void_export(vm, lib, "__wasm_call_ctors");
    }
    return handle;
}

static uint32_t vm_dlsym_impl(Wasm32Vm *vm, uint32_t handle, const char *name,
                              char *err_buf, size_t err_cap) {
    WasmSymEntry *sym = NULL;
    if (handle == 0u || handle == 1u) { // RTLD_DEFAULT / dlopen(NULL)
        sym = vm_find_symbol(vm, name);
    } else if (handle == 0xffffffffu) { // RTLD_NEXT
        uint32_t caller = vm->current_dlsym_caller ? vm->current_dlsym_caller : 1u;
        int passed = (caller == 1u);
        for (uint32_t i = 0; i < vm->nlibs; ++i) {
            WasmInstance *lib = vm->libs[i];
            if (lib->handle == caller) { passed = 1; continue; }
            if (!passed || !lib->is_global) continue;
            WasmSymEntry *cand = inst_find_export(lib, name);
            if (cand) { sym = cand; break; }
        }
    } else {
        for (uint32_t i = 0; i < vm->nlibs; ++i) {
            if (vm->libs[i]->handle == handle) {
                sym = inst_find_export(vm->libs[i], name);
                break;
            }
        }
        if (!sym) {
            snprintf(err_buf, err_cap, "dlsym: undefined symbol '%s'", name);
            return 0;
        }
    }
    if (!sym) {
        snprintf(err_buf, err_cap, "dlsym: undefined symbol '%s'", name);
        return 0;
    }
    return sym->kind == 0 ? vm_ensure_table_slot(vm, sym) : sym->addr;
}

static int64_t vm_dladdr_impl(Wasm32Vm *vm, uint32_t addr, uint32_t out_ptrs_addr,
                              uint32_t fname_addr, uint32_t fname_cap,
                              uint32_t sname_addr, uint32_t sname_cap) {
    if (!addr) return 0;
    const char *fname = NULL;
    const char *sname = NULL;
    uint32_t fbase = 0, saddr = 0;
    int found = 0;

    if (addr < vm->table_len && vm->table[addr].inst != NULL) {
        WasmFuncRef ref = vm->table[addr];
        for (uint32_t i = 0; i < vm->nlibs; ++i) {
            WasmInstance *lib = vm->libs[i];
            for (uint32_t k = 0; k < lib->nexports; ++k) {
                WasmSymEntry *se = &lib->exports[k];
                if (se->kind == 0 && (se->table_idx == addr ||
                    (se->fn.inst == ref.inst && se->fn.func_idx == ref.func_idx))) {
                    fname = lib->path; fbase = lib->mem_base; sname = se->name; saddr = addr; found = 1; break;
                }
            }
            if (found) break;
            if (ref.inst == lib || (lib->table_size > 0 && addr >= lib->table_base && addr < lib->table_base + lib->table_size)) {
                fname = lib->path; fbase = lib->mem_base; found = 1; break;
            }
        }
        if (!found && vm->main_inst) {
            fname = vm->main_path ? vm->main_path : "/proc/self/exe";
            fbase = vm->main_inst->mem_base;
            found = 1;
            for (uint32_t k = 0; k < vm->main_inst->nexports; ++k) {
                WasmSymEntry *se = &vm->main_inst->exports[k];
                if (se->kind == 0 && (se->table_idx == addr ||
                    (se->fn.inst == ref.inst && se->fn.func_idx == ref.func_idx))) {
                    sname = se->name; saddr = addr; break;
                }
            }
        }
    }

    if (!found) {
        for (uint32_t i = 0; i < vm->nlibs; ++i) {
            WasmInstance *lib = vm->libs[i];
            for (uint32_t k = 0; k < lib->nexports; ++k) {
                WasmSymEntry *se = &lib->exports[k];
                if (se->kind == 1 && se->addr == addr) {
                    fname = lib->path; fbase = lib->mem_base; sname = se->name; saddr = se->addr; found = 1; break;
                }
            }
            if (found) break;
            if (lib->mem_size > 0 && addr >= lib->mem_base && addr < lib->mem_base + lib->mem_size) {
                fname = lib->path; fbase = lib->mem_base; found = 1; break;
            }
        }
    }

    if (!found && vm->main_inst) {
        for (uint32_t k = 0; k < vm->main_inst->nexports; ++k) {
            WasmSymEntry *se = &vm->main_inst->exports[k];
            if (se->kind == 1 && se->addr == addr) {
                fname = vm->main_path ? vm->main_path : "/proc/self/exe";
                fbase = vm->main_inst->mem_base; sname = se->name; saddr = se->addr; found = 1; break;
            }
        }
    }

    if (!found) return 0;
    if (out_ptrs_addr && (size_t)out_ptrs_addr + 8 <= vm->mem_bytes) {
        wasm_write_u32_le(vm->mem + out_ptrs_addr, fbase);
        wasm_write_u32_le(vm->mem + out_ptrs_addr + 4, saddr);
    }
    if (fname && fname_addr && fname_cap > 1 && fname_addr < vm->mem_bytes) {
        size_t avail = vm->mem_bytes - fname_addr - 1;
        size_t n = strlen(fname);
        if (n > fname_cap - 1) n = fname_cap - 1;
        if (n > avail) n = avail;
        memcpy(vm->mem + fname_addr, fname, n);
        vm->mem[fname_addr + n] = '\0';
    }
    int64_t mask = 1;
    if (sname && sname_addr && sname_cap > 1 && sname_addr < vm->mem_bytes) {
        size_t avail = vm->mem_bytes - sname_addr - 1;
        size_t n = strlen(sname);
        if (n > sname_cap - 1) n = sname_cap - 1;
        if (n > avail) n = avail;
        memcpy(vm->mem + sname_addr, sname, n);
        vm->mem[sname_addr + n] = '\0';
        mask |= 2;
    }
    return mask;
}

static const char *vm_read_cstr(Wasm32Vm *vm, uint32_t addr, char *buf, size_t cap) {
    if (!addr || addr >= vm->mem_bytes || cap == 0) return NULL;
    size_t n = 0;
    while (addr + n < vm->mem_bytes && n + 1 < cap && vm->mem[addr + n] != 0) {
        buf[n] = (char)vm->mem[addr + n];
        n++;
    }
    buf[n] = '\0';
    return buf;
}

static void vm_write_cstr(Wasm32Vm *vm, uint32_t addr, uint32_t cap, const char *msg) {
    if (!addr || cap < 2 || !msg || addr >= vm->mem_bytes) return;
    size_t n = strlen(msg);
    if (n > cap - 1) n = cap - 1;
    if (addr + n + 1 > vm->mem_bytes) n = vm->mem_bytes - addr - 1;
    memcpy(vm->mem + addr, msg, n);
    vm->mem[addr + n] = '\0';
}

typedef struct Wasm32ThreadLaunch {
    Wasm32Vm *tvm;
    uint32_t fn_idx;
    uint32_t arg;
    uint32_t tls_tp;
    uint32_t ctid;
    uint32_t guest_tls_base;
} Wasm32ThreadLaunch;

static void vm_child_unlink(Wasm32Vm *r, Wasm32Vm *tvm) {
    vm_lock(r);
    Wasm32Vm **pp = &r->child_list;
    while (*pp) {
        if (*pp == tvm) { *pp = tvm->next_child; break; }
        pp = &(*pp)->next_child;
    }
    tvm->next_child = NULL;
    vm_unlock(r);
}

static void vm_thread_trampoline(void *opaque) {
    Wasm32ThreadLaunch *tl = (Wasm32ThreadLaunch *)opaque;
    Wasm32Vm *tvm = tl->tvm;
    Wasm32Vm *r = tvm->root_vm;
    uint32_t fn_idx = tl->fn_idx;
    uint32_t arg = tl->arg;
    uint32_t tls_tp = tl->tls_tp;
    uint32_t ctid = tl->ctid;
    uint32_t guest_tls_base = tl->guest_tls_base;
    free(tl);

    g_tls_vm = tvm;

    if (!tvm->restoring && guest_tls_base && inst_has_func_export(r->main_inst, "__wasm_init_tls")) {
        WasmVal ta = {.u32 = guest_tls_base};
        inst_call_export_args(tvm, r->main_inst, "__wasm_init_tls", &ta, 1, NULL, 0);
    }

    int stw_exiting = 0;
    for (;;) {
        WasmVal entry_args[4];
        entry_args[0].u32 = fn_idx;
        entry_args[1].u32 = arg;
        entry_args[2].u32 = tls_tp;
        entry_args[3].u32 = ctid;
        WasmVal entry_ret = {0};
        inst_call_export_args(tvm, r->main_inst, "__vmia_thread_entry", entry_args, 4, &entry_ret, 1);

        /* Check if this thread unwound for a Stop-The-World VMIAWASM v4 snapshot */
        if (!tvm->exited && !tvm->trapped &&
            __atomic_load_n(&r->stw_state, __ATOMIC_ACQUIRE) == 1) {
            __atomic_store_n(&tvm->is_parked, 1, __ATOMIC_RELEASE);
            __atomic_add_fetch(&r->stw_parked, 1u, __ATOMIC_ACQ_REL);
            while (__atomic_load_n(&r->stw_state, __ATOMIC_ACQUIRE) == 1) {
                /* Wait for main thread to finish encoding snapshot */
            }
            __atomic_store_n(&tvm->is_parked, 0, __ATOMIC_RELEASE);
            if (__atomic_load_n(&r->stw_state, __ATOMIC_ACQUIRE) == 3) {
                stw_exiting = 1;
                break;
            }
            size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
            if (tvm->async_base && (size_t)tvm->async_base + 4u <= mb) {
                wasm_write_u32_le(r->mem + tvm->async_base, 2u); // REWINDING
            }
            continue;
        }
        break;
    }

    vm_child_unlink(r, tvm);

    /* Linux CLONE_CHILD_CLEARTID: clear *ctid = 0 and futex-wake (skip on snapshot --exit) */
    if (!stw_exiting) {
        size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
        if (ctid && (size_t)ctid + 4u <= mb) {
            __atomic_store_n((volatile uint32_t *)(r->mem + ctid), 0u, __ATOMIC_RELEASE);
            if (r->ops.futex_op) {
                r->ops.futex_op(r->ops.ctx, r->mem, mb, ctid, 1 /* FUTEX_WAKE */, 1u, 0u);
            }
        }
    }

    g_tls_vm = NULL;
    free(tvm->thr_jit_gptrs);
    free(tvm->vstack);
    free(tvm->labels);
    free(tvm->frames);
    free(tvm->eh_stack);
    free(tvm->jit_stack);
    free(tvm);
    __atomic_sub_fetch(&r->active_threads, 1, __ATOMIC_ACQ_REL);
}

static int vm_launch_child_vm(Wasm32Vm *r, uint32_t tid, uint32_t fn_idx, uint32_t arg,
                              uint32_t tls_tp, uint32_t ctid_addr, uint32_t sp,
                              uint32_t guest_tls_base, uint32_t thr_async_base, int restoring) {
    size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
    Wasm32Vm *tvm = (Wasm32Vm *)calloc(1, sizeof(Wasm32Vm));
    Wasm32ThreadLaunch *tl = (Wasm32ThreadLaunch *)calloc(1, sizeof(Wasm32ThreadLaunch));
    if (!tvm || !tl) { free(tvm); free(tl); return -12; }

    tvm->ops = r->ops;
    tvm->root_vm = r;
    tvm->tid = tid;
    tvm->sp_gidx = r->sp_gidx;
    tvm->tls_gidx = r->tls_gidx;
    tvm->mem = r->mem;
    tvm->mem_bytes = mb;
    tvm->mem_cap = r->mem_cap;
    tvm->mem_guard_reserved = r->mem_guard_reserved;
    tvm->table = r->table;
    tvm->table_len = r->table_len;
    tvm->table_cap = r->table_cap;
    tvm->main_inst = r->main_inst;
    tvm->is_pic_main = r->is_pic_main;
    tvm->stack_pointer.valtype = WASM_VAL_I32;
    tvm->stack_pointer.mutability = 1;
    tvm->stack_pointer.val.u32 = sp;
    tvm->tls_base.valtype = WASM_VAL_I32;
    tvm->tls_base.mutability = 1;
    tvm->tls_base.val.u32 = guest_tls_base;
    tvm->async_global.valtype = WASM_VAL_I32;
    tvm->async_global.mutability = 1;
    tvm->async_global.val.u32 = thr_async_base;
    tvm->async_base = thr_async_base;
    tvm->entry_fn_idx = fn_idx;
    tvm->entry_arg = arg;
    tvm->entry_tls_tp = tls_tp;
    tvm->entry_ctid = ctid_addr;
    tvm->entry_tls_base = guest_tls_base;
    tvm->restoring = restoring;

    tvm->vstack = (WasmVal *)calloc(WASM_VSTACK_CAP, sizeof(WasmVal));
    tvm->labels = (WasmLabel *)calloc(WASM_LSTACK_CAP, sizeof(WasmLabel));
    tvm->frames = (WasmFrame *)calloc(WASM_FSTACK_CAP, sizeof(WasmFrame));
    tvm->eh_stack = (WasmEhEntry *)calloc(WASM_EHSTACK_CAP, sizeof(WasmEhEntry));
    tvm->jit_stack_slots = 65536u;
    tvm->jit_stack = (uint64_t *)calloc(tvm->jit_stack_slots, sizeof(uint64_t));
    tvm->jit_sp = tvm->jit_stack;

    const WasmModule *mmod = r->main_inst->mod;
    uint32_t total_g = mmod->num_imp_globals + mmod->nglobals;
    if (total_g > 0) {
        tvm->thr_jit_gptrs = (uint64_t **)calloc(total_g, sizeof(uint64_t *));
        if (tvm->thr_jit_gptrs) {
            for (uint32_t i = 0; i < total_g; ++i) {
                WasmGlobalSlot *slot = r->main_inst->global_ptrs[i];
                if (slot == &r->async_global) tvm->thr_jit_gptrs[i] = &tvm->async_global.val.u64;
                else tvm->thr_jit_gptrs[i] = slot ? &slot->val.u64 : NULL;
            }
            if (r->sp_gidx >= 0 && (uint32_t)r->sp_gidx < total_g) {
                tvm->thr_jit_gptrs[r->sp_gidx] = &tvm->stack_pointer.val.u64;
            }
            if (r->tls_gidx >= 0 && (uint32_t)r->tls_gidx < total_g) {
                tvm->thr_jit_gptrs[r->tls_gidx] = &tvm->tls_base.val.u64;
            }
        }
    }

    if (!tvm->vstack || !tvm->labels || !tvm->frames || !tvm->eh_stack || !tvm->jit_stack ||
        (total_g > 0 && !tvm->thr_jit_gptrs)) {
        free(tvm->thr_jit_gptrs); free(tvm->vstack); free(tvm->labels);
        free(tvm->frames); free(tvm->eh_stack); free(tvm->jit_stack);
        free(tvm); free(tl);
        return -12;
    }

    tl->tvm = tvm;
    tl->fn_idx = fn_idx;
    tl->arg = arg;
    tl->tls_tp = tls_tp;
    tl->ctid = ctid_addr;
    tl->guest_tls_base = guest_tls_base;

    vm_lock(r);
    tvm->next_child = r->child_list;
    r->child_list = tvm;
    vm_unlock(r);

    __atomic_add_fetch(&r->active_threads, 1, __ATOMIC_ACQ_REL);
    if (r->ops.spawn_thread(r->ops.ctx, vm_thread_trampoline, tl) != 0) {
        __atomic_sub_fetch(&r->active_threads, 1, __ATOMIC_ACQ_REL);
        vm_child_unlink(r, tvm);
        free(tvm->thr_jit_gptrs); free(tvm->vstack); free(tvm->labels);
        free(tvm->frames); free(tvm->eh_stack); free(tvm->jit_stack);
        free(tvm); free(tl);
        return -11; // -EAGAIN
    }
    return 0;
}

static int64_t vm_spawn_thread_impl(Wasm32Vm *r, uint32_t fn_idx, uint32_t stack_top,
                                    uint32_t arg, uint32_t tls_tp, uint32_t ptid_addr, uint32_t ctid_addr) {
    if (!r || !r->ops.spawn_thread || !r->main_inst) return -38; // -ENOSYS
    if (!inst_has_func_export(r->main_inst, "__vmia_thread_entry")) return -38;

    int32_t tid = __atomic_fetch_add(&r->next_tid, 1, __ATOMIC_ACQ_REL);
    size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
    if (ptid_addr && (size_t)ptid_addr + 4u <= mb) {
        __atomic_store_n((volatile uint32_t *)(r->mem + ptid_addr), (uint32_t)tid, __ATOMIC_RELEASE);
    }
    /* Do NOT write *ctid here: musl passes ctid = &__thread_list_lock with CLONE_CHILD_CLEARTID
     * (without CLONE_CHILD_SETTID), so ctid must only be cleared + futex-woken on thread exit! */

    /* Carve isolated 4 KiB async_base (for VMIAWASM v4 per-thread unwind) + guest TLS block from stack top */
    WasmGlobalSlot *ts_g = inst_find_global_export(r->main_inst, "__tls_size");
    uint32_t tls_sz = (ts_g && ts_g->val.u32 > 64u) ? ts_g->val.u32 : 64u;
    uint32_t aligned_tls = (tls_sz + 15u) & ~15u;
    uint32_t sp = stack_top & ~15u;
    if (sp < 4096u + aligned_tls + 256u || (size_t)sp > mb) return -12; // -ENOMEM
    sp -= 4096u;
    uint32_t thr_async_base = sp;
    memset(r->mem + thr_async_base, 0, 4096u);
    sp -= aligned_tls;
    uint32_t guest_tls_base = sp;
    memset(r->mem + guest_tls_base, 0, aligned_tls);

    int rc = vm_launch_child_vm(r, (uint32_t)tid, fn_idx, arg, tls_tp, ctid_addr,
                                sp, guest_tls_base, thr_async_base, 0);
    return rc == 0 ? (int64_t)tid : (int64_t)rc;
}

static int64_t vm_dispatch_syscall(Wasm32Vm *vm, int64_t nr, int64_t a0, int64_t a1,
                                   int64_t a2, int64_t a3, int64_t a4, int64_t a5) {
    Wasm32Vm *r = vm_root(vm);
    uint32_t nr32 = (uint32_t)nr;
    if (nr32 == 0x564d0006u) { // VNR_VMIA_THREAD_SPAWN
        return vm_spawn_thread_impl(r, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2,
                                    (uint32_t)a3, (uint32_t)a4, (uint32_t)a5);
    }
    if (nr == 98 /* VNR_FUTEX */ && r->ops.futex_op) {
        size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
        int64_t fr = r->ops.futex_op(r->ops.ctx, r->mem, mb, (uint32_t)a0, (int)a1, (uint32_t)a2, (uint32_t)a3);
        if (vm->root_vm != NULL && r->instrumented &&
            __atomic_load_n(&r->stw_state, __ATOMIC_ACQUIRE) == 1) {
            uint32_t ab = vm->async_base;
            size_t mb2 = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
            if (ab && (size_t)ab + 24u <= mb2) {
                wasm_write_u32_le(r->mem + ab, 1u); // UNWINDING
                wasm_write_u32_le(r->mem + ab + 4u, ab + 24u);
                wasm_write_u64_le(r->mem + ab + 8u, (uint64_t)fr);
            }
            return 0;
        }
        return fr;
    }
    if (nr == 178 /* VNR_GETTID */) {
        return (int64_t)(vm->tid ? vm->tid : 1u);
    }
    if (nr == 93 /* VNR_EXIT */ && vm->root_vm != NULL) {
        vm->exited = 1;
        vm->exit_code = (int)(a0 & 0xff);
        return 0;
    }
    if (nr32 == 0x564d0001u) { // dlopen
        if (a0 == 0) return 1;
        char name[512], err[256] = {0};
        if (!vm_read_cstr(r, (uint32_t)a0, name, sizeof(name))) return -1;
        vm_lock(r);
        uint32_t h = vm_dlopen_impl(r, name, (int)a1, 1, err, sizeof(err));
        vm_unlock(r);
        if (!h) { vm_write_cstr(r, (uint32_t)a2, (uint32_t)a3, err); return -1; }
        return (int64_t)h;
    }
    if (nr32 == 0x564d0002u) { // dlsym
        char sym[512], err[256] = {0};
        if (!vm_read_cstr(r, (uint32_t)a1, sym, sizeof(sym))) return 0;
        vm_lock(r);
        uint32_t addr = vm_dlsym_impl(r, (uint32_t)a0, sym, err, sizeof(err));
        vm_unlock(r);
        if (!addr && err[0]) vm_write_cstr(r, (uint32_t)a2, (uint32_t)a3, err);
        return (int64_t)addr;
    }
    if (nr32 == 0x564d0003u) { // dlclose
        uint32_t h = (uint32_t)a0;
        if (h == 1u) return 0;
        vm_lock(r);
        for (uint32_t i = 0; i < r->nlibs; ++i) {
            if (r->libs[i]->handle == h) {
                if (r->libs[i]->ref_count > 0) r->libs[i]->ref_count--;
                vm_unlock(r);
                return 0;
            }
        }
        vm_unlock(r);
        return -1;
    }
    if (nr32 == 0x564d0007u) { // dladdr
        return vm_dladdr_impl(r, (uint32_t)a0, (uint32_t)a1, (uint32_t)a2,
                              (uint32_t)a3, (uint32_t)a4, (uint32_t)a5);
    }

    int exited = 0, exit_code = 0;
    vm_lock(r);
    int64_t ret = r->ops.syscall
        ? r->ops.syscall(r->ops.ctx, r, nr, a0, a1, a2, a3, a4, a5, &exited, &exit_code)
        : -38;
    vm_unlock(r);
    if (exited) {
        __atomic_store_n(&r->exited, 1, __ATOMIC_RELEASE);
        r->exit_code = exit_code & 0xff;
        vm->exited = 1;
        vm->exit_code = exit_code & 0xff;
        return 0;
    }
    if (vm->root_vm != NULL && r->instrumented &&
        __atomic_load_n(&r->stw_state, __ATOMIC_ACQUIRE) == 1) {
        uint32_t ab = vm->async_base;
        size_t mb2 = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
        if (ab && (size_t)ab + 24u <= mb2) {
            wasm_write_u32_le(r->mem + ab, 1u); // UNWINDING
            wasm_write_u32_le(r->mem + ab + 4u, ab + 24u);
            wasm_write_u64_le(r->mem + ab + 8u, (uint64_t)ret);
        }
        return 0;
    }
    if (r->instrumented && r->ops.check_snapshot && vm->root_vm == NULL) {
        int exit_after = 0;
        if (r->ops.check_snapshot(r->ops.ctx, &exit_after)) {
            r->snap_captured = 1;
            r->snap_exit = exit_after;
            /* Trigger Stop-The-World safepoint for all active worker threads */
            __atomic_store_n(&r->stw_parked, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&r->stw_state, 1, __ATOMIC_RELEASE);
            if (r->ops.futex_op) {
                size_t mb2 = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
                (void)r->ops.futex_op(r->ops.ctx, r->mem, mb2, 0u, 0x201 /* WAKE_ALL */, 0u, 0u);
            }
            uint32_t ab = r->async_base;
            if ((size_t)ab + 24 <= r->mem_bytes) {
                wasm_write_u32_le(r->mem + ab, 1u); // UNWINDING
                wasm_write_u32_le(r->mem + ab + 4, ab + 24u);
                wasm_write_u64_le(r->mem + ab + 8, (uint64_t)ret);
            }
            return 0;
        }
    }
    return ret;
}

// ---- Numeric helpers (UB-free C11) ----

static inline uint32_t rotl32(uint32_t x, uint32_t r) { r &= 31u; return r ? (x << r) | (x >> (32u - r)) : x; }
static inline uint32_t rotr32(uint32_t x, uint32_t r) { r &= 31u; return r ? (x >> r) | (x << (32u - r)) : x; }
static inline uint64_t rotl64(uint64_t x, uint64_t r) { r &= 63u; return r ? (x << r) | (x >> (64u - r)) : x; }
static inline uint64_t rotr64(uint64_t x, uint64_t r) { r &= 63u; return r ? (x >> r) | (x << (64u - r)) : x; }

static inline uint32_t clz32(uint32_t x) { return x ? (uint32_t)__builtin_clz(x) : 32u; }
static inline uint32_t ctz32(uint32_t x) { return x ? (uint32_t)__builtin_ctz(x) : 32u; }
static inline uint32_t popcnt32(uint32_t x) { return (uint32_t)__builtin_popcount(x); }
static inline uint64_t clz64(uint64_t x) { return x ? (uint64_t)__builtin_clzll(x) : 64u; }
static inline uint64_t ctz64(uint64_t x) { return x ? (uint64_t)__builtin_ctzll(x) : 64u; }
static inline uint64_t popcnt64(uint64_t x) { return (uint64_t)__builtin_popcountll(x); }

static inline float wasm_f32_min(float a, float b) {
    if (isnan(a) || isnan(b)) return NAN;
    if (a == 0.0f && b == 0.0f) return signbit(a) ? a : b;
    return a < b ? a : b;
}
static inline float wasm_f32_max(float a, float b) {
    if (isnan(a) || isnan(b)) return NAN;
    if (a == 0.0f && b == 0.0f) return signbit(a) ? b : a;
    return a > b ? a : b;
}
static inline double wasm_f64_min(double a, double b) {
    if (isnan(a) || isnan(b)) return NAN;
    if (a == 0.0 && b == 0.0) return signbit(a) ? a : b;
    return a < b ? a : b;
}
static inline double wasm_f64_max(double a, double b) {
    if (isnan(a) || isnan(b)) return NAN;
    if (a == 0.0 && b == 0.0) return signbit(a) ? b : a;
    return a > b ? a : b;
}

static int vm_trap(Wasm32Vm *vm, const char *msg) {
    vm->trapped = 1;
    snprintf(vm->trap_msg, sizeof(vm->trap_msg), "%s", msg);
    return -1;
}

// ---- Unified Native Wasm32 JIT Callbacks ----

static int jit_ext_call_cb(void *ctx, uint32_t func_idx, uint64_t *args_res, uint64_t *caller_sp) {
    WasmInstance *inst = (WasmInstance *)ctx;
    Wasm32Vm *vm = g_tls_vm ? g_tls_vm : inst->vm;
    Wasm32Vm *r = vm_root(vm);
    const WasmModule *mod = inst->mod;
    size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);

    // Fast path: intra-module JIT -> JIT direct call
    if (func_idx >= mod->num_imp_funcs) {
        uint32_t df = func_idx - mod->num_imp_funcs;
        if (inst->jit && wasm32_jit_can_call(inst->jit, df)) {
            uint64_t **gptrs = (inst == r->main_inst) ? vm->thr_jit_gptrs : NULL;
            return wasm32_jit_call_def(inst->jit, df, r->mem, mb,
                                       vm->jit_stack, vm->jit_stack + vm->jit_stack_slots,
                                       caller_sp, gptrs, args_res);
        }
    }

    WasmFuncRef target;
    uint32_t nparams = 0, nresults = 0;
    if (func_idx < mod->num_imp_funcs) {
        target = inst->func_imports[func_idx];
        uint32_t seen = 0, tidx = 0;
        for (uint32_t i = 0; i < mod->nimports; ++i) {
            if (mod->imports[i].kind == 0) {
                if (seen == func_idx) { tidx = mod->imports[i].type_idx; break; }
                seen++;
            }
        }
        nparams = mod->types[tidx].nparams;
        nresults = mod->types[tidx].nresults;
    } else {
        uint32_t df = func_idx - mod->num_imp_funcs;
        target = (WasmFuncRef){.inst = inst, .func_idx = df};
        uint32_t tidx = mod->funcs[df].type_idx;
        nparams = mod->types[tidx].nparams;
        nresults = mod->types[tidx].nresults;
    }

    // Fast path: cross-module JIT -> JIT direct call (e.g. .so <-> main)
    if (target.is_host == 0 && target.inst && target.inst->jit &&
        wasm32_jit_can_call(target.inst->jit, target.func_idx)) {
        uint64_t **gptrs = (target.inst == r->main_inst) ? vm->thr_jit_gptrs : NULL;
        return wasm32_jit_call_def(target.inst->jit, target.func_idx, r->mem, mb,
                                   vm->jit_stack, vm->jit_stack + vm->jit_stack_slots,
                                   caller_sp, gptrs, args_res);
    }

    // General path: host import (vmia.syscall / dlsym / deferred) or interpreter function (EH/SIMD)
    WasmVal args_buf[64], res_buf[16];
    WasmVal *av = nparams <= 64 ? args_buf : (WasmVal *)malloc(sizeof(WasmVal) * nparams);
    WasmVal *rv = nresults <= 16 ? res_buf : (WasmVal *)malloc(sizeof(WasmVal) * (nresults ? nresults : 1));
    if (!av || !rv) {
        if (av && av != args_buf) free(av);
        if (rv && rv != res_buf) free(rv);
        return WASM32_JIT_TRAP_ABORT;
    }
    for (uint32_t i = 0; i < nparams; ++i) av[i].u64 = args_res[i];

    uint64_t *prev_sp = vm->jit_sp;
    vm->jit_sp = caller_sp;
    int rc = vm_call_func(vm, target, av, nparams, rv, nresults);
    vm->jit_sp = prev_sp;

    if (rc == 0 && !vm->exited && !vm->trapped && !vm->thrown) {
        for (uint32_t i = 0; i < nresults; ++i) args_res[i] = rv[i].u64;
    }
    if (av != args_buf) free(av);
    if (rv != res_buf) free(rv);

    if (vm->thrown || rc > 0) return WASM32_JIT_TRAP_EXCEPTION;
    if (vm->exited || __atomic_load_n(&r->exited, __ATOMIC_ACQUIRE) || vm->trapped || rc < 0)
        return WASM32_JIT_TRAP_ABORT;
    return 0;
}

static int jit_ext_indirect_cb(void *ctx, uint32_t type_idx, uint32_t elem_idx,
                               uint64_t *args_res, uint64_t *caller_sp) {
    WasmInstance *inst = (WasmInstance *)ctx;
    Wasm32Vm *vm = g_tls_vm ? g_tls_vm : inst->vm;
    Wasm32Vm *r = vm_root(vm);
    if (elem_idx >= r->table_len || (!r->table[elem_idx].inst && !r->table[elem_idx].is_host)) {
        (void)vm_trap(vm, "indirect call to null/oob table slot");
        return WASM32_JIT_TRAP_ABORT;
    }
    WasmFuncRef target = r->table[elem_idx];
    size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);

    // Fast path: indirect call directly to any JIT-compiled function (same or cross .so)
    if (target.is_host == 0 && target.inst && target.inst->jit &&
        wasm32_jit_can_call(target.inst->jit, target.func_idx)) {
        uint64_t **gptrs = (target.inst == r->main_inst) ? vm->thr_jit_gptrs : NULL;
        return wasm32_jit_call_def(target.inst->jit, target.func_idx, r->mem, mb,
                                   vm->jit_stack, vm->jit_stack + vm->jit_stack_slots,
                                   caller_sp, gptrs, args_res);
    }

    uint32_t nparams = inst->mod->types[type_idx].nparams;
    uint32_t nresults = inst->mod->types[type_idx].nresults;
    WasmVal args_buf[64], res_buf[16];
    WasmVal *av = nparams <= 64 ? args_buf : (WasmVal *)malloc(sizeof(WasmVal) * nparams);
    WasmVal *rv = nresults <= 16 ? res_buf : (WasmVal *)malloc(sizeof(WasmVal) * (nresults ? nresults : 1));
    if (!av || !rv) {
        if (av && av != args_buf) free(av);
        if (rv && rv != res_buf) free(rv);
        return WASM32_JIT_TRAP_ABORT;
    }
    for (uint32_t i = 0; i < nparams; ++i) av[i].u64 = args_res[i];

    uint64_t *prev_sp = vm->jit_sp;
    vm->jit_sp = caller_sp;
    int rc = vm_call_func(vm, target, av, nparams, rv, nresults);
    vm->jit_sp = prev_sp;

    if (rc == 0 && !vm->exited && !vm->trapped && !vm->thrown) {
        for (uint32_t i = 0; i < nresults; ++i) args_res[i] = rv[i].u64;
    }
    if (av != args_buf) free(av);
    if (rv != res_buf) free(rv);

    if (vm->thrown || rc > 0) return WASM32_JIT_TRAP_EXCEPTION;
    if (vm->exited || __atomic_load_n(&r->exited, __ATOMIC_ACQUIRE) || vm->trapped || rc < 0)
        return WASM32_JIT_TRAP_ABORT;
    return 0;
}

static uint32_t jit_ext_mem_grow_cb(void *ctx, uint32_t delta_pages) {
    WasmInstance *inst = (WasmInstance *)ctx;
    Wasm32Vm *vm = g_tls_vm ? g_tls_vm : inst->vm;
    int prev = vm_mem_grow(vm, delta_pages);
    return prev < 0 ? UINT32_MAX : (uint32_t)prev;
}

static uint32_t jit_ext_atomic_notify_cb(void *ctx, uint32_t addr, uint32_t count) {
    WasmInstance *inst = (WasmInstance *)ctx;
    Wasm32Vm *r = vm_root(inst->vm);
    if (!r->ops.futex_op) return 0u;
    size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
    int64_t res = r->ops.futex_op(r->ops.ctx, r->mem, mb, addr, 1 /* FUTEX_WAKE */, count, 0u);
    return res > 0 ? (uint32_t)res : 0u;
}

static int32_t jit_ext_atomic_wait_cb(void *ctx, uint32_t addr, uint64_t expected,
                                      int64_t timeout_ns, int is64) {
    WasmInstance *inst = (WasmInstance *)ctx;
    Wasm32Vm *r = vm_root(inst->vm);
    size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
    if (is64) {
        if ((size_t)addr + 8u > mb) return 1;
        if (__atomic_load_n((uint64_t *)(r->mem + addr), __ATOMIC_SEQ_CST) != expected) return 1;
        return 2; // timed-out fallback for 64-bit wait
    }
    if (!r->ops.futex_op) return 1;
    // Note: timeout_ns < 0 means infinite wait (timeout_addr = 0).
    int64_t res = r->ops.futex_op(r->ops.ctx, r->mem, mb, addr,
                                  timeout_ns < 0 ? 0 /* FUTEX_WAIT */ : 0x200 /* WAIT_REL_NS */,
                                  (uint32_t)expected, (uint32_t)(timeout_ns > 0 ? (timeout_ns / 1000000) : 0));
    if (res == -11) return 1;  // not-equal
    if (res == -110) return 2; // timed-out
    return 0;                  // ok (woken)
}

static void jit_get_mem_cb(void *ctx, uint8_t **out_mem, size_t *out_bytes) {
    WasmInstance *inst = (WasmInstance *)ctx;
    Wasm32Vm *r = vm_root(inst->vm);
    *out_mem = r->mem;
    *out_bytes = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
}

static const Wasm32AotModule *vm_find_aot(const Wasm32Vm *vm, const char *name, uint32_t nfuncs,
                                          uint32_t nimp_funcs, int is_main) {
    if (!vm || vm->naot_mods == 0) return NULL;
    // Pass 1: exact name match (for main_inst, also match vm->main_path and "main" alias)
    for (uint32_t i = 0; i < vm->naot_mods; ++i) {
        const Wasm32AotEntry *e = &vm->aot_mods[i];
        if (!e->aot || !e->name) continue;
        int name_ok = (name && strcmp(e->name, name) == 0) ||
                      (is_main && vm->main_path && vm->main_path[0] && strcmp(e->name, vm->main_path) == 0) ||
                      (is_main && strcmp(e->name, "main") == 0);
        if (!name_ok) continue;
        if (nfuncs == 0 || (e->aot->func_count == nfuncs && e->aot->import_func_count == nimp_funcs)) {
            return e->aot;
        }
    }
    // Pass 2: wildcard (name == NULL) signature match
    for (uint32_t i = 0; i < vm->naot_mods; ++i) {
        const Wasm32AotEntry *e = &vm->aot_mods[i];
        if (!e->aot || e->name) continue;
        if (nfuncs == 0 || (e->aot->func_count == nfuncs && e->aot->import_func_count == nimp_funcs)) {
            return e->aot;
        }
    }
    return NULL;
}

static void vm_jit_compile_instance(Wasm32Vm *vm, WasmInstance *inst, const uint8_t *wasm_bytes,
                                    size_t wasm_len) {
    if (!vm || !inst || !vm->jit_stack) return;

    // Fast path: attach pre-compiled AArch64 AOT code (works for main AND dlopen() .so libs, zero JIT).
    const Wasm32AotModule *aot = vm_find_aot(vm, inst->name, inst->mod->nfuncs,
                                             inst->mod->num_imp_funcs, inst == vm->main_inst);
    if (aot) {
        uint32_t total_globals = inst->mod->num_imp_globals + inst->mod->nglobals;
        uint64_t **gptrs = NULL;
        if (total_globals > 0) {
            gptrs = (uint64_t **)malloc(sizeof(uint64_t *) * total_globals);
            if (!gptrs) return;
            for (uint32_t i = 0; i < total_globals; ++i) {
                gptrs[i] = inst->global_ptrs[i] ? &inst->global_ptrs[i]->val.u64 : NULL;
            }
        }
        Wasm32JitAotArgs aargs = {
            .code_base = aot->code_base,
            .code_bytes = aot->code_bytes,
            .func_offsets = aot->func_offsets,
            .import_func_count = aot->import_func_count,
            .func_count = aot->func_count,
            .global_ptrs = gptrs,
            .global_count = total_globals,
            .stack_base = vm->jit_stack,
            .stack_end = vm->jit_stack + vm->jit_stack_slots,
            .ext_call = jit_ext_call_cb,
            .ext_call_indirect = jit_ext_indirect_cb,
            .ext_mem_grow = jit_ext_mem_grow_cb,
            .ext_atomic_notify = jit_ext_atomic_notify_cb,
            .ext_atomic_wait = jit_ext_atomic_wait_cb,
            .get_mem = jit_get_mem_cb,
            .user_ctx = inst,
        };
        uint32_t compiled = 0;
        inst->jit = wasm32_jit_attach_aot(&aargs, &compiled);
        free(gptrs);
        if (inst->jit) {
            inst->jit_compiled_funcs = compiled;
            wasm32_jit_sync_mem(inst->jit, vm->mem, vm->mem_bytes);
            return;
        }
    }

    if (!wasm_bytes || !wasm_len) return;
    if (!vm->ops.jit_code_base || vm->ops.jit_code_cap < 4096) return;
    if (!wasm32_jit_host_supported()) return;

    size_t aligned = (vm->jit_code_used + 15u) & ~(size_t)15u;
    if (aligned >= vm->ops.jit_code_cap) return;
    size_t remain = vm->ops.jit_code_cap - aligned;

    uint32_t total_globals = inst->mod->num_imp_globals + inst->mod->nglobals;
    uint64_t **gptrs = NULL;
    if (total_globals > 0) {
        gptrs = (uint64_t **)malloc(sizeof(uint64_t *) * total_globals);
        if (!gptrs) return;
        for (uint32_t i = 0; i < total_globals; ++i) {
            gptrs[i] = inst->global_ptrs[i] ? &inst->global_ptrs[i]->val.u64 : NULL;
        }
    }

    Wasm32JitCompileArgs cargs = {
        .wasm_bytes = wasm_bytes,
        .wasm_len = wasm_len,
        .code_buf = vm->ops.jit_code_base + aligned,
        .code_cap = remain,
        .write_begin = vm->ops.jit_write_begin,
        .write_end = vm->ops.jit_write_end,
        .host_ctx = vm->ops.ctx,
        .global_ptrs = gptrs,
        .global_count = total_globals,
        .stack_base = vm->jit_stack,
        .stack_end = vm->jit_stack + vm->jit_stack_slots,
        .ext_call = jit_ext_call_cb,
        .ext_call_indirect = jit_ext_indirect_cb,
        .ext_mem_grow = jit_ext_mem_grow_cb,
        .ext_atomic_notify = jit_ext_atomic_notify_cb,
        .ext_atomic_wait = jit_ext_atomic_wait_cb,
        .get_mem = jit_get_mem_cb,
        .user_ctx = inst,
        .use_guard_pages = (vm->mem_guard_reserved > 0) ? 1 : 0,
    };
    size_t used = 0;
    uint32_t compiled = 0;
    inst->jit = wasm32_jit_compile(&cargs, &used, &compiled);
    free(gptrs);
    if (inst->jit) {
        inst->jit_compiled_funcs = compiled;
        vm->jit_code_used = aligned + used;
        wasm32_jit_sync_mem(inst->jit, vm->mem, vm->mem_bytes);
    }
}

static void vm_branch(Wasm32Vm *vm, uint32_t depth, WasmFrame **cur_f) {
    WasmFrame *f = *cur_f;
    uint32_t avail = vm->lsp - f->label_base;
    if (depth >= avail) {
        // Branch out of function (return)
        uint32_t nr = f->nresults;
        uint32_t dst = f->local_base;
        if (nr > 0 && vm->vsp >= nr) {
            memmove(&vm->vstack[dst], &vm->vstack[vm->vsp - nr], sizeof(WasmVal) * nr);
        }
        vm->vsp = dst + nr;
        vm->lsp = f->label_base;
        vm->ehsp = f->eh_base;
        vm->current_dlsym_caller = f->prev_dlsym_caller;
        vm->fsp--;
        *cur_f = vm->fsp > 0 ? &vm->frames[vm->fsp - 1] : NULL;
        return;
    }
    uint32_t lidx = vm->lsp - 1u - depth;
    WasmLabel lbl = vm->labels[lidx];
    uint32_t arity = lbl.arity;
    if (arity > 0 && vm->vsp >= arity) {
        memmove(&vm->vstack[lbl.stack_height], &vm->vstack[vm->vsp - arity], sizeof(WasmVal) * arity);
    }
    vm->vsp = lbl.stack_height + arity;
    if (lbl.op == 0x03u) {
        // Loop: keep loop label on stack and jump back to loop body
        vm->lsp = lidx + 1u;
        while (vm->ehsp > f->eh_base && vm->eh_stack[vm->ehsp - 1].label_depth > lidx) vm->ehsp--;
        f->pc = lbl.target_pc;
    } else {
        // Block / If / TryTable: pop label and jump to end_pc
        vm->lsp = lidx;
        while (vm->ehsp > f->eh_base && vm->eh_stack[vm->ehsp - 1].label_depth >= lidx) vm->ehsp--;
        f->pc = lbl.end_pc;
    }
}

static int vm_unwind_exception(Wasm32Vm *vm, uint32_t base_fsp, WasmFrame **cur_f) {
    while (vm->ehsp > 0) {
        WasmEhEntry eh = vm->eh_stack[vm->ehsp - 1];
        if (eh.frame_depth < base_fsp) break;
        vm->ehsp--;
        for (uint32_t i = 0; i < eh.nclauses; ++i) {
            WasmEhClause c = eh.clauses[i];
            int match = (c.kind == 2 || c.kind == 3 || c.kind == 5) || (c.tag_id == vm->thrown_tag);
            if (!match) continue;
            // Unwind frames down to eh.frame_depth
            while (vm->fsp > eh.frame_depth + 1u) {
                vm->current_dlsym_caller = vm->frames[vm->fsp - 1].prev_dlsym_caller;
                vm->fsp--;
            }
            *cur_f = &vm->frames[vm->fsp - 1];
            WasmFrame *f = *cur_f;
            if (c.kind == 4 || c.kind == 5) {
                // Legacy try/catch: keep the try label on stack, jump to catch_pc!
                WasmLabel lbl = vm->labels[eh.label_depth];
                vm->lsp = eh.label_depth + 1u;
                vm->vsp = lbl.stack_height;
                if (c.kind == 4) vm->vstack[vm->vsp++] = vm->thrown_val;
                vm->thrown = 0;
                f->pc = c.target_label; // catch_pc
                return 0;
            }
            uint32_t target_lidx = c.target_label;
            WasmLabel lbl = vm->labels[target_lidx];
            vm->vsp = lbl.stack_height;
            if (c.kind == 0 || c.kind == 1) vm->vstack[vm->vsp++] = vm->thrown_val;
            if (c.kind == 1 || c.kind == 3) { WasmVal exn = {.u32 = vm->thrown_tag}; vm->vstack[vm->vsp++] = exn; }
            vm->thrown = 0;
            if (lbl.op == 0x03u) {
                vm->lsp = target_lidx + 1u;
                f->pc = lbl.target_pc;
            } else {
                vm->lsp = target_lidx;
                f->pc = lbl.end_pc;
            }
            return 0;
        }
    }
    return -1; // uncaught exception
}

typedef struct {
    Wasm32JitUnit *jit;
    uint32_t func_idx;
    uint8_t *mem;
    size_t mem_bytes;
    uint64_t *stack_base;
    uint64_t *stack_end;
    uint64_t *sp;
    uint64_t **override_global_ptrs;
    uint64_t *ar;
} JitGuardedCall;

static int jit_guarded_trampoline(void *arg) {
    JitGuardedCall *c = (JitGuardedCall *)arg;
    return wasm32_jit_call_def(c->jit, c->func_idx, c->mem, c->mem_bytes,
                               c->stack_base, c->stack_end, c->sp,
                               c->override_global_ptrs, c->ar);
}

static int vm_push_call(Wasm32Vm *vm, WasmFuncRef ref, uint32_t arg_base, uint32_t caller_override) {
    if (ref.is_host == 3) {
        WasmSymEntry *sym = vm_find_symbol(vm, ref.deferred_name);
        if (!sym || sym->kind != 0) {
            char msg[160];
            snprintf(msg, sizeof(msg), "unresolved symbol '%s'", ref.deferred_name ? ref.deferred_name : "?");
            return vm_trap(vm, msg);
        }
        ref = sym->fn;
    }
    if (ref.is_host == 2) {
        WasmSymEntry *sym = vm_find_symbol(vm, "dlsym");
        if (!sym || sym->kind != 0) return vm_trap(vm, "unresolved dlsym");
        caller_override = ref.caller_handle;
        ref = sym->fn;
    }
    if (ref.is_host == 1) { // vmia.syscall(i64 x 7) -> i64
        int64_t r = vm_dispatch_syscall(vm,
            vm->vstack[arg_base + 0].i64, vm->vstack[arg_base + 1].i64,
            vm->vstack[arg_base + 2].i64, vm->vstack[arg_base + 3].i64,
            vm->vstack[arg_base + 4].i64, vm->vstack[arg_base + 5].i64,
            vm->vstack[arg_base + 6].i64);
        vm->vsp = arg_base;
        vm->vstack[vm->vsp++].i64 = r;
        return 0;
    }
    if (!ref.inst || ref.func_idx >= ref.inst->mod->nfuncs) {
        return vm_trap(vm, "invalid function call");
    }

    // Unified Wasm32 JIT fast path: run natively when compiled; seamlessly fall back to
    // interpreter for functions containing Wasm EH (try_table/throw) or unsupported opcodes.
    if (ref.inst->jit && wasm32_jit_can_call(ref.inst->jit, ref.func_idx)) {
        const WasmCodeFunc *fn = &ref.inst->mod->funcs[ref.func_idx];
        const WasmFuncType *ft = &ref.inst->mod->types[fn->type_idx];
        uint32_t np = ft->nparams;
        uint32_t nr = ft->nresults;
        uint32_t slots = np > nr ? np : nr;
        uint64_t ar_buf[64];
        uint64_t *ar = slots <= 64 ? ar_buf : (uint64_t *)malloc(sizeof(uint64_t) * (slots ? slots : 1));
        if (!ar) return vm_trap(vm, "out of memory in jit call");
        for (uint32_t i = 0; i < np; ++i) ar[i] = vm->vstack[arg_base + i].u64;

        uint32_t prev_caller = vm->current_dlsym_caller;
        if (caller_override) vm->current_dlsym_caller = caller_override;
        Wasm32Vm *r = vm_root(vm);
        size_t mb = __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE);
        uint64_t **gptrs = (ref.inst == r->main_inst) ? vm->thr_jit_gptrs : NULL;
        int trap;
        if (r->mem_guard_reserved > 0 && r->ops.jit_call_guarded && !vm->in_jit_guard) {
            JitGuardedCall gc = {
                .jit = ref.inst->jit, .func_idx = ref.func_idx,
                .mem = r->mem, .mem_bytes = mb,
                .stack_base = vm->jit_stack, .stack_end = vm->jit_stack + vm->jit_stack_slots,
                .sp = vm->jit_sp, .override_global_ptrs = gptrs, .ar = ar,
            };
            vm->in_jit_guard = 1;
            trap = r->ops.jit_call_guarded(r->ops.ctx, jit_guarded_trampoline, &gc,
                                           r->mem, r->mem_guard_reserved);
            vm->in_jit_guard = 0;
        } else {
            trap = wasm32_jit_call_def(ref.inst->jit, ref.func_idx, r->mem, mb,
                                       vm->jit_stack, vm->jit_stack + vm->jit_stack_slots,
                                       vm->jit_sp, gptrs, ar);
        }
        vm->current_dlsym_caller = prev_caller;

        if (trap == 0) {
            vm->vsp = arg_base;
            for (uint32_t i = 0; i < nr; ++i) vm->vstack[vm->vsp++].u64 = ar[i];
            if (ar != ar_buf) free(ar);
            return 0;
        }
        if (ar != ar_buf) free(ar);
        if (vm->exited) return 0;
        if (vm->thrown || trap == WASM32_JIT_TRAP_EXCEPTION) return 1;
        if (vm->trapped) return -1;
        return vm_trap(vm, wasm32_jit_trap_name(trap));
    }

    if (vm->fsp >= WASM_FSTACK_CAP) return vm_trap(vm, "call stack overflow");
    const WasmCodeFunc *fn = &ref.inst->mod->funcs[ref.func_idx];
    const WasmFuncType *ft = &ref.inst->mod->types[fn->type_idx];
    uint32_t total_locals = ft->nparams + fn->nlocals;
    if (arg_base + total_locals + 64u >= WASM_VSTACK_CAP) return vm_trap(vm, "value stack overflow");
    // Zero-initialize declared locals right after params
    if (fn->nlocals > 0) {
        memset(&vm->vstack[arg_base + ft->nparams], 0, sizeof(WasmVal) * fn->nlocals);
    }
    WasmFrame *nf = &vm->frames[vm->fsp++];
    nf->inst = ref.inst;
    nf->fn = fn;
    nf->pc = 0;
    nf->local_base = arg_base;
    nf->stack_base = arg_base + total_locals;
    nf->label_base = vm->lsp;
    nf->eh_base = vm->ehsp;
    nf->nresults = ft->nresults;
    nf->prev_dlsym_caller = vm->current_dlsym_caller;
    if (caller_override) vm->current_dlsym_caller = caller_override;
    vm->vsp = nf->stack_base;
    return 0;
}

#define CHECK_MEM(addr, sz) do { \
    if ((uint64_t)(addr) + (uint64_t)(sz) > (uint64_t)vm->mem_bytes) { \
        char _mbuf[96]; \
        snprintf(_mbuf, sizeof(_mbuf), "out of bounds memory access ea=0x%llx sz=%u mem=0x%zx", \
                 (unsigned long long)(addr), (unsigned)(sz), vm->mem_bytes); \
        return vm_trap(vm, _mbuf); \
    } \
} while (0)

static int vm_unwind_or_propagate(Wasm32Vm *vm, uint32_t base_fsp, uint32_t arg_base, WasmFrame **cur_f) {
    if (vm_unwind_exception(vm, base_fsp, cur_f) == 0) return 0;
    if (base_fsp > 0) {
        while (vm->fsp > base_fsp) {
            vm->current_dlsym_caller = vm->frames[vm->fsp - 1].prev_dlsym_caller;
            vm->lsp = vm->frames[vm->fsp - 1].label_base;
            vm->ehsp = vm->frames[vm->fsp - 1].eh_base;
            vm->fsp--;
        }
        vm->vsp = arg_base;
        return 1;
    }
    return vm_trap(vm, "uncaught wasm exception");
}

static int vm_call_func(Wasm32Vm *vm, WasmFuncRef ref, const WasmVal *args, uint32_t nargs,
                        WasmVal *results, uint32_t max_results) {
    uint32_t base_fsp = vm->fsp;
    uint32_t arg_base = vm->vsp;
    for (uint32_t i = 0; i < nargs; ++i) vm->vstack[vm->vsp++] = args[i];
    int init_rc = vm_push_call(vm, ref, arg_base, 0);
    if (init_rc != 0) {
        if (init_rc > 0) vm->vsp = arg_base;
        return init_rc;
    }

    while (vm->fsp > base_fsp && !vm->exited && !vm->trapped) {
        WasmFrame *f = &vm->frames[vm->fsp - 1];
        const WasmCodeFunc *fn = f->fn;
        const uint8_t *code = fn->code;
        uint32_t len = fn->code_len;
        if (f->pc >= len) {
            vm_branch(vm, UINT32_MAX, &f);
            continue;
        }
        uint32_t pc = f->pc;
        uint8_t op = code[pc++];
        size_t pos = pc;

        switch (op) {
        case 0x00: return vm_trap(vm, "unreachable");
        case 0x01: f->pc = (uint32_t)pos; break;
        case 0x02: case 0x03: { // block / loop
            int32_t cidx = fn->ctrl_map[pc - 1];
            WasmCtrlEntry ce = fn->ctrl[cidx];
            pos = wasm32_step_instr(code, len, pc - 1);
            if (vm->lsp >= WASM_LSTACK_CAP) return vm_trap(vm, "label stack overflow");
            vm->labels[vm->lsp++] = (WasmLabel){
                .target_pc = (uint32_t)pos, .end_pc = ce.end_pc,
                .stack_height = vm->vsp - ce.param_arity, .arity = ce.arity,
                .op = op, .frame_depth = vm->fsp - 1u,
            };
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x04: { // if
            int32_t cidx = fn->ctrl_map[pc - 1];
            WasmCtrlEntry ce = fn->ctrl[cidx];
            pos = wasm32_step_instr(code, len, pc - 1);
            int32_t cond = vm->vstack[--vm->vsp].i32;
            if (cond) {
                vm->labels[vm->lsp++] = (WasmLabel){
                    .target_pc = (uint32_t)pos, .end_pc = ce.end_pc,
                    .stack_height = vm->vsp - ce.param_arity, .arity = ce.arity,
                    .op = op, .frame_depth = vm->fsp - 1u,
                };
                f->pc = (uint32_t)pos;
            } else if (ce.else_pc) {
                vm->labels[vm->lsp++] = (WasmLabel){
                    .target_pc = ce.else_pc, .end_pc = ce.end_pc,
                    .stack_height = vm->vsp - ce.param_arity, .arity = ce.arity,
                    .op = op, .frame_depth = vm->fsp - 1u,
                };
                f->pc = ce.else_pc;
            } else {
                f->pc = ce.end_pc;
            }
            break;
        }
        case 0x05: { // else (reached at end of then-branch)
            WasmLabel lbl = vm->labels[--vm->lsp];
            f->pc = lbl.end_pc;
            break;
        }
        case 0x06: { // legacy try
            int32_t cidx = fn->ctrl_map[pc - 1];
            WasmCtrlEntry ce = fn->ctrl[cidx];
            pos = wasm32_step_instr(code, len, pc - 1);
            if (ce.ncatches > 0) {
                if (vm->ehsp >= WASM_EHSTACK_CAP) return vm_trap(vm, "eh stack overflow");
                WasmEhEntry eh = {.frame_depth = vm->fsp - 1u, .label_depth = vm->lsp, .nclauses = 0};
                for (uint32_t i = 0; i < ce.ncatches && i < 8; ++i) {
                    if (ce.catch_tags[i] == UINT32_MAX) {
                        eh.clauses[eh.nclauses++] = (WasmEhClause){.kind = 5, .tag_id = 0, .target_label = ce.catch_pcs[i]};
                    } else {
                        uint32_t tidx = ce.catch_tags[i];
                        uint32_t tid = (tidx < f->inst->mod->num_imp_tags + f->inst->mod->ntags) ? f->inst->tag_ids[tidx] : 0;
                        eh.clauses[eh.nclauses++] = (WasmEhClause){.kind = 4, .tag_id = tid, .target_label = ce.catch_pcs[i]};
                    }
                }
                vm->eh_stack[vm->ehsp++] = eh;
            }
            if (vm->lsp >= WASM_LSTACK_CAP) return vm_trap(vm, "label stack overflow");
            vm->labels[vm->lsp++] = (WasmLabel){
                .target_pc = (uint32_t)pos, .end_pc = ce.end_pc,
                .stack_height = vm->vsp - ce.param_arity, .arity = ce.arity,
                .op = op, .frame_depth = vm->fsp - 1u,
            };
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x07: case 0x19: { // catch / catch_all reached normally from try body -> jump to end
            uint32_t popped = --vm->lsp;
            while (vm->ehsp > f->eh_base && vm->eh_stack[vm->ehsp - 1].label_depth >= popped) vm->ehsp--;
            f->pc = vm->labels[popped].end_pc;
            break;
        }
        case 0x18: { // delegate reached normally -> pop try label
            (void)wasm_read_uleb32(code, len, &pos);
            if (vm->lsp > f->label_base) {
                uint32_t popped = --vm->lsp;
                while (vm->ehsp > f->eh_base && vm->eh_stack[vm->ehsp - 1].label_depth >= popped) vm->ehsp--;
            }
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x09: { // rethrow depth
            (void)wasm_read_uleb32(code, len, &pos);
            vm->thrown = 1;
            int u = vm_unwind_or_propagate(vm, base_fsp, arg_base, &f);
            if (u != 0) return u;
            break;
        }
        case 0x1f: { // try_table
            int32_t cidx = fn->ctrl_map[pc - 1];
            WasmCtrlEntry ce = fn->ctrl[cidx];
            size_t p2 = pc;
            // skip blocktype
            uint8_t bt = code[p2];
            if (bt == 0x40u || bt == 0x7fu || bt == 0x7eu || bt == 0x7du || bt == 0x7cu ||
                bt == 0x7bu || bt == 0x70u || bt == 0x6fu || bt == 0x69u) p2++;
            else (void)wasm_read_sleb32(code, len, &p2);
            uint32_t nc = wasm_read_uleb32(code, len, &p2);
            WasmEhEntry eh = {.frame_depth = vm->fsp - 1u, .label_depth = vm->lsp, .nclauses = 0};
            for (uint32_t i = 0; i < nc && p2 < len; ++i) {
                uint8_t kind = code[p2++];
                uint32_t tid = 0;
                if (kind == 0 || kind == 1) {
                    uint32_t tidx = wasm_read_uleb32(code, len, &p2);
                    tid = (tidx < f->inst->mod->num_imp_tags + f->inst->mod->ntags) ? f->inst->tag_ids[tidx] : 0;
                }
                uint32_t rel_lbl = wasm_read_uleb32(code, len, &p2);
                if (eh.nclauses < 8 && rel_lbl < vm->lsp - f->label_base) {
                    eh.clauses[eh.nclauses++] = (WasmEhClause){
                        .kind = kind, .tag_id = tid, .target_label = vm->lsp - 1u - rel_lbl,
                    };
                }
            }
            if (vm->ehsp >= WASM_EHSTACK_CAP) return vm_trap(vm, "eh stack overflow");
            vm->eh_stack[vm->ehsp++] = eh;
            vm->labels[vm->lsp++] = (WasmLabel){
                .target_pc = (uint32_t)p2, .end_pc = ce.end_pc,
                .stack_height = vm->vsp - ce.param_arity, .arity = ce.arity,
                .op = op, .frame_depth = vm->fsp - 1u,
            };
            f->pc = (uint32_t)p2;
            break;
        }
        case 0x08: { // throw tag_idx
            uint32_t tidx = wasm_read_uleb32(code, len, &pos);
            uint32_t tid = (tidx < f->inst->mod->num_imp_tags + f->inst->mod->ntags) ? f->inst->tag_ids[tidx] : 0;
            vm->thrown = 1;
            vm->thrown_tag = tid;
            vm->thrown_val = vm->vsp > f->stack_base ? vm->vstack[--vm->vsp] : (WasmVal){0};
            int u = vm_unwind_or_propagate(vm, base_fsp, arg_base, &f);
            if (u != 0) return u;
            break;
        }
        case 0x0a: { // throw_ref
            WasmVal exn = vm->vstack[--vm->vsp];
            vm->thrown = 1;
            vm->thrown_tag = exn.u32;
            int u = vm_unwind_or_propagate(vm, base_fsp, arg_base, &f);
            if (u != 0) return u;
            break;
        }
        case 0x0b: { // end
            if (vm->lsp > f->label_base) {
                uint32_t popped = --vm->lsp;
                while (vm->ehsp > f->eh_base && vm->eh_stack[vm->ehsp - 1].label_depth >= popped) vm->ehsp--;
                f->pc = (uint32_t)pos;
            } else {
                vm_branch(vm, UINT32_MAX, &f);
            }
            break;
        }
        case 0x0c: { // br
            uint32_t depth = wasm_read_uleb32(code, len, &pos);
            vm_branch(vm, depth, &f);
            break;
        }
        case 0x0d: { // br_if
            uint32_t depth = wasm_read_uleb32(code, len, &pos);
            f->pc = (uint32_t)pos;
            if (vm->vstack[--vm->vsp].i32 != 0) vm_branch(vm, depth, &f);
            break;
        }
        case 0x0e: { // br_table
            uint32_t cnt = wasm_read_uleb32(code, len, &pos);
            uint32_t idx = vm->vstack[--vm->vsp].u32;
            uint32_t chosen = 0;
            for (uint32_t i = 0; i <= cnt; ++i) {
                uint32_t d = wasm_read_uleb32(code, len, &pos);
                if (i == idx || (idx >= cnt && i == cnt)) chosen = d;
            }
            vm_branch(vm, chosen, &f);
            break;
        }
        case 0x0f: // return
            vm_branch(vm, UINT32_MAX, &f);
            break;
        case 0x10: { // call
            uint32_t fidx = wasm_read_uleb32(code, len, &pos);
            f->pc = (uint32_t)pos;
            WasmInstance *inst = f->inst;
            WasmFuncRef target;
            uint32_t nparams;
            if (fidx < inst->mod->num_imp_funcs) {
                target = inst->func_imports[fidx];
                uint32_t fi_seen = 0;
                uint32_t tidx = 0;
                for (uint32_t i = 0; i < inst->mod->nimports; ++i) {
                    if (inst->mod->imports[i].kind == 0) {
                        if (fi_seen == fidx) { tidx = inst->mod->imports[i].type_idx; break; }
                        fi_seen++;
                    }
                }
                nparams = inst->mod->types[tidx].nparams;
            } else {
                uint32_t df = fidx - inst->mod->num_imp_funcs;
                target = (WasmFuncRef){.inst = inst, .func_idx = df};
                nparams = inst->mod->types[inst->mod->funcs[df].type_idx].nparams;
            }
            int pc_rc = vm_push_call(vm, target, vm->vsp - nparams, 0);
            if (pc_rc < 0) return -1;
            if (pc_rc > 0) {
                int u = vm_unwind_or_propagate(vm, base_fsp, arg_base, &f);
                if (u != 0) return u;
            }
            break;
        }
        case 0x11: { // call_indirect
            uint32_t tidx = wasm_read_uleb32(code, len, &pos);
            (void)wasm_read_uleb32(code, len, &pos); // table_idx
            f->pc = (uint32_t)pos;
            uint32_t elem_idx = vm->vstack[--vm->vsp].u32;
            if (elem_idx >= vm->table_len || (!vm->table[elem_idx].inst && !vm->table[elem_idx].is_host)) {
                return vm_trap(vm, "indirect call to null/oob table slot");
            }
            uint32_t nparams = f->inst->mod->types[tidx].nparams;
            int pc_rc = vm_push_call(vm, vm->table[elem_idx], vm->vsp - nparams, 0);
            if (pc_rc < 0) return -1;
            if (pc_rc > 0) {
                int u = vm_unwind_or_propagate(vm, base_fsp, arg_base, &f);
                if (u != 0) return u;
            }
            break;
        }
        case 0x1a: vm->vsp--; f->pc = (uint32_t)pos; break; // drop
        case 0x1b: { // select
            int32_t c = vm->vstack[--vm->vsp].i32;
            WasmVal b = vm->vstack[--vm->vsp];
            WasmVal a = vm->vstack[--vm->vsp];
            vm->vstack[vm->vsp++] = c ? a : b;
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x1c: { // select t*
            uint32_t cnt = wasm_read_uleb32(code, len, &pos);
            pos += cnt;
            int32_t c = vm->vstack[--vm->vsp].i32;
            WasmVal b = vm->vstack[--vm->vsp];
            WasmVal a = vm->vstack[--vm->vsp];
            vm->vstack[vm->vsp++] = c ? a : b;
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x20: { uint32_t i = wasm_read_uleb32(code, len, &pos); vm->vstack[vm->vsp++] = vm->vstack[f->local_base + i]; f->pc = (uint32_t)pos; break; }
        case 0x21: { uint32_t i = wasm_read_uleb32(code, len, &pos); vm->vstack[f->local_base + i] = vm->vstack[--vm->vsp]; f->pc = (uint32_t)pos; break; }
        case 0x22: { uint32_t i = wasm_read_uleb32(code, len, &pos); vm->vstack[f->local_base + i] = vm->vstack[vm->vsp - 1]; f->pc = (uint32_t)pos; break; }
        case 0x23: {
            uint32_t i = wasm_read_uleb32(code, len, &pos);
            Wasm32Vm *r = vm_root(vm);
            if (vm->root_vm && f->inst == r->main_inst && (int32_t)i == r->sp_gidx) {
                vm->vstack[vm->vsp++] = vm->stack_pointer.val;
            } else if (vm->root_vm && f->inst == r->main_inst && (int32_t)i == r->tls_gidx) {
                vm->vstack[vm->vsp++] = vm->tls_base.val;
            } else {
                vm->vstack[vm->vsp++] = f->inst->global_ptrs[i]->val;
            }
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x24: {
            uint32_t i = wasm_read_uleb32(code, len, &pos);
            Wasm32Vm *r = vm_root(vm);
            if (vm->root_vm && f->inst == r->main_inst && (int32_t)i == r->sp_gidx) {
                vm->stack_pointer.val = vm->vstack[--vm->vsp];
            } else if (vm->root_vm && f->inst == r->main_inst && (int32_t)i == r->tls_gidx) {
                vm->tls_base.val = vm->vstack[--vm->vsp];
            } else {
                f->inst->global_ptrs[i]->val = vm->vstack[--vm->vsp];
            }
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x25: { // table.get
            (void)wasm_read_uleb32(code, len, &pos);
            uint32_t idx = vm->vstack[--vm->vsp].u32;
            vm->vstack[vm->vsp++].u32 = idx < vm->table_len ? idx : 0u;
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x26: { // table.set
            (void)wasm_read_uleb32(code, len, &pos);
            (void)vm->vstack[--vm->vsp]; (void)vm->vstack[--vm->vsp];
            f->pc = (uint32_t)pos;
            break;
        }
        // Memory loads & stores (0x28..0x3e)
        case 0x28: case 0x29: case 0x2a: case 0x2b: case 0x2c: case 0x2d: case 0x2e: case 0x2f:
        case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: {
            (void)wasm_read_uleb32(code, len, &pos);
            uint32_t off = wasm_read_uleb32(code, len, &pos);
            uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + (uint64_t)off;
            WasmVal v = {0};
            switch (op) {
            case 0x28: CHECK_MEM(ea, 4); v.u32 = wasm_read_u32_le(vm->mem + ea); break;
            case 0x29: CHECK_MEM(ea, 8); v.u64 = wasm_read_u64_le(vm->mem + ea); break;
            case 0x2a: CHECK_MEM(ea, 4); v.u32 = wasm_read_u32_le(vm->mem + ea); break;
            case 0x2b: CHECK_MEM(ea, 8); v.u64 = wasm_read_u64_le(vm->mem + ea); break;
            case 0x2c: CHECK_MEM(ea, 1); v.i32 = (int8_t)vm->mem[ea]; break;
            case 0x2d: CHECK_MEM(ea, 1); v.u32 = vm->mem[ea]; break;
            case 0x2e: CHECK_MEM(ea, 2); v.i32 = (int16_t)(vm->mem[ea] | (vm->mem[ea + 1] << 8)); break;
            case 0x2f: CHECK_MEM(ea, 2); v.u32 = (uint16_t)(vm->mem[ea] | (vm->mem[ea + 1] << 8)); break;
            case 0x30: CHECK_MEM(ea, 1); v.i64 = (int8_t)vm->mem[ea]; break;
            case 0x31: CHECK_MEM(ea, 1); v.u64 = vm->mem[ea]; break;
            case 0x32: CHECK_MEM(ea, 2); v.i64 = (int16_t)(vm->mem[ea] | (vm->mem[ea + 1] << 8)); break;
            case 0x33: CHECK_MEM(ea, 2); v.u64 = (uint16_t)(vm->mem[ea] | (vm->mem[ea + 1] << 8)); break;
            case 0x34: CHECK_MEM(ea, 4); v.i64 = (int32_t)wasm_read_u32_le(vm->mem + ea); break;
            case 0x35: CHECK_MEM(ea, 4); v.u64 = wasm_read_u32_le(vm->mem + ea); break;
            }
            vm->vstack[vm->vsp++] = v;
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x36: case 0x37: case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: case 0x3d: case 0x3e: {
            (void)wasm_read_uleb32(code, len, &pos);
            uint32_t off = wasm_read_uleb32(code, len, &pos);
            WasmVal v = vm->vstack[--vm->vsp];
            uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + (uint64_t)off;
            switch (op) {
            case 0x36: case 0x38: CHECK_MEM(ea, 4); wasm_write_u32_le(vm->mem + ea, v.u32); break;
            case 0x37: case 0x39: CHECK_MEM(ea, 8); wasm_write_u64_le(vm->mem + ea, v.u64); break;
            case 0x3a: case 0x3c: CHECK_MEM(ea, 1); vm->mem[ea] = (uint8_t)v.u32; break;
            case 0x3b: case 0x3d: CHECK_MEM(ea, 2); vm->mem[ea] = (uint8_t)v.u32; vm->mem[ea + 1] = (uint8_t)(v.u32 >> 8); break;
            case 0x3e: CHECK_MEM(ea, 4); wasm_write_u32_le(vm->mem + ea, (uint32_t)v.u64); break;
            }
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x3f: (void)wasm_read_uleb32(code, len, &pos); vm->vstack[vm->vsp++].u32 = (uint32_t)(vm->mem_bytes / WASM_PAGE_SIZE); f->pc = (uint32_t)pos; break;
        case 0x40: {
            (void)wasm_read_uleb32(code, len, &pos);
            uint32_t delta = vm->vstack[--vm->vsp].u32;
            vm->vstack[vm->vsp++].i32 = (int32_t)vm_mem_grow(vm, delta);
            f->pc = (uint32_t)pos;
            break;
        }
        case 0x41: vm->vstack[vm->vsp++].i32 = wasm_read_sleb32(code, len, &pos); f->pc = (uint32_t)pos; break;
        case 0x42: vm->vstack[vm->vsp++].i64 = wasm_read_sleb64(code, len, &pos); f->pc = (uint32_t)pos; break;
        case 0x43: vm->vstack[vm->vsp++].u32 = wasm_read_u32_le(code + pos); pos += 4; f->pc = (uint32_t)pos; break;
        case 0x44: vm->vstack[vm->vsp++].u64 = wasm_read_u64_le(code + pos); pos += 8; f->pc = (uint32_t)pos; break;

        // i32 comparisons
        case 0x45: vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u32 == 0); f->pc = (uint32_t)pos; break;
        case 0x46: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u32 == b); f->pc = (uint32_t)pos; break; }
        case 0x47: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u32 != b); f->pc = (uint32_t)pos; break; }
        case 0x48: { int32_t b = vm->vstack[--vm->vsp].i32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i32 < b); f->pc = (uint32_t)pos; break; }
        case 0x49: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u32 < b); f->pc = (uint32_t)pos; break; }
        case 0x4a: { int32_t b = vm->vstack[--vm->vsp].i32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i32 > b); f->pc = (uint32_t)pos; break; }
        case 0x4b: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u32 > b); f->pc = (uint32_t)pos; break; }
        case 0x4c: { int32_t b = vm->vstack[--vm->vsp].i32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i32 <= b); f->pc = (uint32_t)pos; break; }
        case 0x4d: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u32 <= b); f->pc = (uint32_t)pos; break; }
        case 0x4e: { int32_t b = vm->vstack[--vm->vsp].i32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i32 >= b); f->pc = (uint32_t)pos; break; }
        case 0x4f: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u32 >= b); f->pc = (uint32_t)pos; break; }
        // i64 comparisons
        case 0x50: vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 == 0); f->pc = (uint32_t)pos; break;
        case 0x51: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 == b); f->pc = (uint32_t)pos; break; }
        case 0x52: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 != b); f->pc = (uint32_t)pos; break; }
        case 0x53: { int64_t b = vm->vstack[--vm->vsp].i64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i64 < b); f->pc = (uint32_t)pos; break; }
        case 0x54: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 < b); f->pc = (uint32_t)pos; break; }
        case 0x55: { int64_t b = vm->vstack[--vm->vsp].i64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i64 > b); f->pc = (uint32_t)pos; break; }
        case 0x56: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 > b); f->pc = (uint32_t)pos; break; }
        case 0x57: { int64_t b = vm->vstack[--vm->vsp].i64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i64 <= b); f->pc = (uint32_t)pos; break; }
        case 0x58: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 <= b); f->pc = (uint32_t)pos; break; }
        case 0x59: { int64_t b = vm->vstack[--vm->vsp].i64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].i64 >= b); f->pc = (uint32_t)pos; break; }
        case 0x5a: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 >= b); f->pc = (uint32_t)pos; break; }
        // f32 comparisons
        case 0x5b: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f32 == b); f->pc = (uint32_t)pos; break; }
        case 0x5c: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f32 != b); f->pc = (uint32_t)pos; break; }
        case 0x5d: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f32 < b); f->pc = (uint32_t)pos; break; }
        case 0x5e: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f32 > b); f->pc = (uint32_t)pos; break; }
        case 0x5f: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f32 <= b); f->pc = (uint32_t)pos; break; }
        case 0x60: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f32 >= b); f->pc = (uint32_t)pos; break; }
        // f64 comparisons
        case 0x61: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f64 == b); f->pc = (uint32_t)pos; break; }
        case 0x62: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f64 != b); f->pc = (uint32_t)pos; break; }
        case 0x63: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f64 < b); f->pc = (uint32_t)pos; break; }
        case 0x64: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f64 > b); f->pc = (uint32_t)pos; break; }
        case 0x65: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f64 <= b); f->pc = (uint32_t)pos; break; }
        case 0x66: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].f64 >= b); f->pc = (uint32_t)pos; break; }

        // i32 arithmetic & bitwise
        case 0x67: vm->vstack[vm->vsp - 1].u32 = clz32(vm->vstack[vm->vsp - 1].u32); f->pc = (uint32_t)pos; break;
        case 0x68: vm->vstack[vm->vsp - 1].u32 = ctz32(vm->vstack[vm->vsp - 1].u32); f->pc = (uint32_t)pos; break;
        case 0x69: vm->vstack[vm->vsp - 1].u32 = popcnt32(vm->vstack[vm->vsp - 1].u32); f->pc = (uint32_t)pos; break;
        case 0x6a: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 += b; f->pc = (uint32_t)pos; break; }
        case 0x6b: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 -= b; f->pc = (uint32_t)pos; break; }
        case 0x6c: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 *= b; f->pc = (uint32_t)pos; break; }
        case 0x6d: { int32_t b = vm->vstack[--vm->vsp].i32, a = vm->vstack[vm->vsp - 1].i32; if (!b || (a == INT32_MIN && b == -1)) return vm_trap(vm, "i32 div"); vm->vstack[vm->vsp - 1].i32 = a / b; f->pc = (uint32_t)pos; break; }
        case 0x6e: { uint32_t b = vm->vstack[--vm->vsp].u32; if (!b) return vm_trap(vm, "i32 div0"); vm->vstack[vm->vsp - 1].u32 /= b; f->pc = (uint32_t)pos; break; }
        case 0x6f: { int32_t b = vm->vstack[--vm->vsp].i32, a = vm->vstack[vm->vsp - 1].i32; if (!b) return vm_trap(vm, "i32 rem0"); vm->vstack[vm->vsp - 1].i32 = (a == INT32_MIN && b == -1) ? 0 : (a % b); f->pc = (uint32_t)pos; break; }
        case 0x70: { uint32_t b = vm->vstack[--vm->vsp].u32; if (!b) return vm_trap(vm, "i32 rem0"); vm->vstack[vm->vsp - 1].u32 %= b; f->pc = (uint32_t)pos; break; }
        case 0x71: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 &= b; f->pc = (uint32_t)pos; break; }
        case 0x72: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 |= b; f->pc = (uint32_t)pos; break; }
        case 0x73: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 ^= b; f->pc = (uint32_t)pos; break; }
        case 0x74: { uint32_t b = vm->vstack[--vm->vsp].u32 & 31u; vm->vstack[vm->vsp - 1].u32 <<= b; f->pc = (uint32_t)pos; break; }
        case 0x75: { uint32_t b = vm->vstack[--vm->vsp].u32 & 31u; vm->vstack[vm->vsp - 1].i32 >>= b; f->pc = (uint32_t)pos; break; }
        case 0x76: { uint32_t b = vm->vstack[--vm->vsp].u32 & 31u; vm->vstack[vm->vsp - 1].u32 >>= b; f->pc = (uint32_t)pos; break; }
        case 0x77: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 = rotl32(vm->vstack[vm->vsp - 1].u32, b); f->pc = (uint32_t)pos; break; }
        case 0x78: { uint32_t b = vm->vstack[--vm->vsp].u32; vm->vstack[vm->vsp - 1].u32 = rotr32(vm->vstack[vm->vsp - 1].u32, b); f->pc = (uint32_t)pos; break; }

        // i64 arithmetic & bitwise
        case 0x79: vm->vstack[vm->vsp - 1].u64 = clz64(vm->vstack[vm->vsp - 1].u64); f->pc = (uint32_t)pos; break;
        case 0x7a: vm->vstack[vm->vsp - 1].u64 = ctz64(vm->vstack[vm->vsp - 1].u64); f->pc = (uint32_t)pos; break;
        case 0x7b: vm->vstack[vm->vsp - 1].u64 = popcnt64(vm->vstack[vm->vsp - 1].u64); f->pc = (uint32_t)pos; break;
        case 0x7c: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 += b; f->pc = (uint32_t)pos; break; }
        case 0x7d: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 -= b; f->pc = (uint32_t)pos; break; }
        case 0x7e: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 *= b; f->pc = (uint32_t)pos; break; }
        case 0x7f: { int64_t b = vm->vstack[--vm->vsp].i64, a = vm->vstack[vm->vsp - 1].i64; if (!b || (a == INT64_MIN && b == -1)) return vm_trap(vm, "i64 div"); vm->vstack[vm->vsp - 1].i64 = a / b; f->pc = (uint32_t)pos; break; }
        case 0x80: { uint64_t b = vm->vstack[--vm->vsp].u64; if (!b) return vm_trap(vm, "i64 div0"); vm->vstack[vm->vsp - 1].u64 /= b; f->pc = (uint32_t)pos; break; }
        case 0x81: { int64_t b = vm->vstack[--vm->vsp].i64, a = vm->vstack[vm->vsp - 1].i64; if (!b) return vm_trap(vm, "i64 rem0"); vm->vstack[vm->vsp - 1].i64 = (a == INT64_MIN && b == -1) ? 0 : (a % b); f->pc = (uint32_t)pos; break; }
        case 0x82: { uint64_t b = vm->vstack[--vm->vsp].u64; if (!b) return vm_trap(vm, "i64 rem0"); vm->vstack[vm->vsp - 1].u64 %= b; f->pc = (uint32_t)pos; break; }
        case 0x83: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 &= b; f->pc = (uint32_t)pos; break; }
        case 0x84: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 |= b; f->pc = (uint32_t)pos; break; }
        case 0x85: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 ^= b; f->pc = (uint32_t)pos; break; }
        case 0x86: { uint64_t b = vm->vstack[--vm->vsp].u64 & 63u; vm->vstack[vm->vsp - 1].u64 <<= b; f->pc = (uint32_t)pos; break; }
        case 0x87: { uint64_t b = vm->vstack[--vm->vsp].u64 & 63u; vm->vstack[vm->vsp - 1].i64 >>= b; f->pc = (uint32_t)pos; break; }
        case 0x88: { uint64_t b = vm->vstack[--vm->vsp].u64 & 63u; vm->vstack[vm->vsp - 1].u64 >>= b; f->pc = (uint32_t)pos; break; }
        case 0x89: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 = rotl64(vm->vstack[vm->vsp - 1].u64, b); f->pc = (uint32_t)pos; break; }
        case 0x8a: { uint64_t b = vm->vstack[--vm->vsp].u64; vm->vstack[vm->vsp - 1].u64 = rotr64(vm->vstack[vm->vsp - 1].u64, b); f->pc = (uint32_t)pos; break; }

        // f32 arithmetic
        case 0x8b: vm->vstack[vm->vsp - 1].f32 = fabsf(vm->vstack[vm->vsp - 1].f32); f->pc = (uint32_t)pos; break;
        case 0x8c: vm->vstack[vm->vsp - 1].f32 = -vm->vstack[vm->vsp - 1].f32; f->pc = (uint32_t)pos; break;
        case 0x8d: vm->vstack[vm->vsp - 1].f32 = ceilf(vm->vstack[vm->vsp - 1].f32); f->pc = (uint32_t)pos; break;
        case 0x8e: vm->vstack[vm->vsp - 1].f32 = floorf(vm->vstack[vm->vsp - 1].f32); f->pc = (uint32_t)pos; break;
        case 0x8f: vm->vstack[vm->vsp - 1].f32 = truncf(vm->vstack[vm->vsp - 1].f32); f->pc = (uint32_t)pos; break;
        case 0x90: vm->vstack[vm->vsp - 1].f32 = rintf(vm->vstack[vm->vsp - 1].f32); f->pc = (uint32_t)pos; break;
        case 0x91: vm->vstack[vm->vsp - 1].f32 = sqrtf(vm->vstack[vm->vsp - 1].f32); f->pc = (uint32_t)pos; break;
        case 0x92: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].f32 += b; f->pc = (uint32_t)pos; break; }
        case 0x93: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].f32 -= b; f->pc = (uint32_t)pos; break; }
        case 0x94: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].f32 *= b; f->pc = (uint32_t)pos; break; }
        case 0x95: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].f32 /= b; f->pc = (uint32_t)pos; break; }
        case 0x96: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].f32 = wasm_f32_min(vm->vstack[vm->vsp - 1].f32, b); f->pc = (uint32_t)pos; break; }
        case 0x97: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].f32 = wasm_f32_max(vm->vstack[vm->vsp - 1].f32, b); f->pc = (uint32_t)pos; break; }
        case 0x98: { float b = vm->vstack[--vm->vsp].f32; vm->vstack[vm->vsp - 1].f32 = copysignf(vm->vstack[vm->vsp - 1].f32, b); f->pc = (uint32_t)pos; break; }

        // f64 arithmetic
        case 0x99: vm->vstack[vm->vsp - 1].f64 = fabs(vm->vstack[vm->vsp - 1].f64); f->pc = (uint32_t)pos; break;
        case 0x9a: vm->vstack[vm->vsp - 1].f64 = -vm->vstack[vm->vsp - 1].f64; f->pc = (uint32_t)pos; break;
        case 0x9b: vm->vstack[vm->vsp - 1].f64 = ceil(vm->vstack[vm->vsp - 1].f64); f->pc = (uint32_t)pos; break;
        case 0x9c: vm->vstack[vm->vsp - 1].f64 = floor(vm->vstack[vm->vsp - 1].f64); f->pc = (uint32_t)pos; break;
        case 0x9d: vm->vstack[vm->vsp - 1].f64 = trunc(vm->vstack[vm->vsp - 1].f64); f->pc = (uint32_t)pos; break;
        case 0x9e: vm->vstack[vm->vsp - 1].f64 = rint(vm->vstack[vm->vsp - 1].f64); f->pc = (uint32_t)pos; break;
        case 0x9f: vm->vstack[vm->vsp - 1].f64 = sqrt(vm->vstack[vm->vsp - 1].f64); f->pc = (uint32_t)pos; break;
        case 0xa0: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].f64 += b; f->pc = (uint32_t)pos; break; }
        case 0xa1: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].f64 -= b; f->pc = (uint32_t)pos; break; }
        case 0xa2: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].f64 *= b; f->pc = (uint32_t)pos; break; }
        case 0xa3: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].f64 /= b; f->pc = (uint32_t)pos; break; }
        case 0xa4: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].f64 = wasm_f64_min(vm->vstack[vm->vsp - 1].f64, b); f->pc = (uint32_t)pos; break; }
        case 0xa5: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].f64 = wasm_f64_max(vm->vstack[vm->vsp - 1].f64, b); f->pc = (uint32_t)pos; break; }
        case 0xa6: { double b = vm->vstack[--vm->vsp].f64; vm->vstack[vm->vsp - 1].f64 = copysign(vm->vstack[vm->vsp - 1].f64, b); f->pc = (uint32_t)pos; break; }

        // Conversions & sign-ext
        case 0xa7: vm->vstack[vm->vsp - 1].u32 = (uint32_t)vm->vstack[vm->vsp - 1].u64; f->pc = (uint32_t)pos; break;
        case 0xa8: { float x = vm->vstack[vm->vsp - 1].f32; if (isnan(x) || x < -2147483648.0f || x >= 2147483648.0f) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].i32 = (int32_t)x; f->pc = (uint32_t)pos; break; }
        case 0xa9: { float x = vm->vstack[vm->vsp - 1].f32; if (isnan(x) || x <= -1.0f || x >= 4294967296.0f) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].u32 = (uint32_t)x; f->pc = (uint32_t)pos; break; }
        case 0xaa: { double x = vm->vstack[vm->vsp - 1].f64; if (isnan(x) || x <= -2147483649.0 || x >= 2147483648.0) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].i32 = (int32_t)x; f->pc = (uint32_t)pos; break; }
        case 0xab: { double x = vm->vstack[vm->vsp - 1].f64; if (isnan(x) || x <= -1.0 || x >= 4294967296.0) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].u32 = (uint32_t)x; f->pc = (uint32_t)pos; break; }
        case 0xac: vm->vstack[vm->vsp - 1].i64 = (int64_t)vm->vstack[vm->vsp - 1].i32; f->pc = (uint32_t)pos; break;
        case 0xad: vm->vstack[vm->vsp - 1].u64 = (uint64_t)vm->vstack[vm->vsp - 1].u32; f->pc = (uint32_t)pos; break;
        case 0xae: { float x = vm->vstack[vm->vsp - 1].f32; if (isnan(x) || x < -9223372036854775808.0f || x >= 9223372036854775808.0f) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].i64 = (int64_t)x; f->pc = (uint32_t)pos; break; }
        case 0xaf: { float x = vm->vstack[vm->vsp - 1].f32; if (isnan(x) || x <= -1.0f || x >= 18446744073709551616.0f) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].u64 = (uint64_t)x; f->pc = (uint32_t)pos; break; }
        case 0xb0: { double x = vm->vstack[vm->vsp - 1].f64; if (isnan(x) || x < -9223372036854775808.0 || x >= 9223372036854775808.0) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].i64 = (int64_t)x; f->pc = (uint32_t)pos; break; }
        case 0xb1: { double x = vm->vstack[vm->vsp - 1].f64; if (isnan(x) || x <= -1.0 || x >= 18446744073709551616.0) return vm_trap(vm, "trunc"); vm->vstack[vm->vsp - 1].u64 = (uint64_t)x; f->pc = (uint32_t)pos; break; }
        case 0xb2: vm->vstack[vm->vsp - 1].f32 = (float)vm->vstack[vm->vsp - 1].i32; f->pc = (uint32_t)pos; break;
        case 0xb3: vm->vstack[vm->vsp - 1].f32 = (float)vm->vstack[vm->vsp - 1].u32; f->pc = (uint32_t)pos; break;
        case 0xb4: vm->vstack[vm->vsp - 1].f32 = (float)vm->vstack[vm->vsp - 1].i64; f->pc = (uint32_t)pos; break;
        case 0xb5: vm->vstack[vm->vsp - 1].f32 = (float)vm->vstack[vm->vsp - 1].u64; f->pc = (uint32_t)pos; break;
        case 0xb6: vm->vstack[vm->vsp - 1].f32 = (float)vm->vstack[vm->vsp - 1].f64; f->pc = (uint32_t)pos; break;
        case 0xb7: vm->vstack[vm->vsp - 1].f64 = (double)vm->vstack[vm->vsp - 1].i32; f->pc = (uint32_t)pos; break;
        case 0xb8: vm->vstack[vm->vsp - 1].f64 = (double)vm->vstack[vm->vsp - 1].u32; f->pc = (uint32_t)pos; break;
        case 0xb9: vm->vstack[vm->vsp - 1].f64 = (double)vm->vstack[vm->vsp - 1].i64; f->pc = (uint32_t)pos; break;
        case 0xba: vm->vstack[vm->vsp - 1].f64 = (double)vm->vstack[vm->vsp - 1].u64; f->pc = (uint32_t)pos; break;
        case 0xbb: vm->vstack[vm->vsp - 1].f64 = (double)vm->vstack[vm->vsp - 1].f32; f->pc = (uint32_t)pos; break;
        case 0xbc: case 0xbd: case 0xbe: case 0xbf: f->pc = (uint32_t)pos; break; // reinterpret (same union storage!)
        case 0xc0: vm->vstack[vm->vsp - 1].i32 = (int8_t)vm->vstack[vm->vsp - 1].u32; f->pc = (uint32_t)pos; break;
        case 0xc1: vm->vstack[vm->vsp - 1].i32 = (int16_t)vm->vstack[vm->vsp - 1].u32; f->pc = (uint32_t)pos; break;
        case 0xc2: vm->vstack[vm->vsp - 1].i64 = (int8_t)vm->vstack[vm->vsp - 1].u64; f->pc = (uint32_t)pos; break;
        case 0xc3: vm->vstack[vm->vsp - 1].i64 = (int16_t)vm->vstack[vm->vsp - 1].u64; f->pc = (uint32_t)pos; break;
        case 0xc4: vm->vstack[vm->vsp - 1].i64 = (int32_t)vm->vstack[vm->vsp - 1].u64; f->pc = (uint32_t)pos; break;

        case 0xd0: (void)wasm_read_uleb32(code, len, &pos); vm->vstack[vm->vsp++].u64 = 0; f->pc = (uint32_t)pos; break;
        case 0xd1: vm->vstack[vm->vsp - 1].i32 = (vm->vstack[vm->vsp - 1].u64 == 0); f->pc = (uint32_t)pos; break;
        case 0xd2: vm->vstack[vm->vsp++].u32 = wasm_read_uleb32(code, len, &pos); f->pc = (uint32_t)pos; break;

        case 0xfc: { // sat trunc + bulk memory + table ops
            uint32_t sub = wasm_read_uleb32(code, len, &pos);
            if (sub == 0) { float x = vm->vstack[vm->vsp - 1].f32; vm->vstack[vm->vsp - 1].i32 = isnan(x) ? 0 : (x >= 2147483648.0f ? INT32_MAX : (x <= -2147483648.0f ? INT32_MIN : (int32_t)x)); }
            else if (sub == 1) { float x = vm->vstack[vm->vsp - 1].f32; vm->vstack[vm->vsp - 1].u32 = (isnan(x) || x <= 0.0f) ? 0u : (x >= 4294967296.0f ? UINT32_MAX : (uint32_t)x); }
            else if (sub == 2) { double x = vm->vstack[vm->vsp - 1].f64; vm->vstack[vm->vsp - 1].i32 = isnan(x) ? 0 : (x >= 2147483648.0 ? INT32_MAX : (x <= -2147483648.0 ? INT32_MIN : (int32_t)x)); }
            else if (sub == 3) { double x = vm->vstack[vm->vsp - 1].f64; vm->vstack[vm->vsp - 1].u32 = (isnan(x) || x <= 0.0) ? 0u : (x >= 4294967296.0 ? UINT32_MAX : (uint32_t)x); }
            else if (sub == 4) { float x = vm->vstack[vm->vsp - 1].f32; vm->vstack[vm->vsp - 1].i64 = isnan(x) ? 0 : (x >= 9223372036854775808.0f ? INT64_MAX : (x <= -9223372036854775808.0f ? INT64_MIN : (int64_t)x)); }
            else if (sub == 5) { float x = vm->vstack[vm->vsp - 1].f32; vm->vstack[vm->vsp - 1].u64 = (isnan(x) || x <= 0.0f) ? 0u : (x >= 18446744073709551616.0f ? UINT64_MAX : (uint64_t)x); }
            else if (sub == 6) { double x = vm->vstack[vm->vsp - 1].f64; vm->vstack[vm->vsp - 1].i64 = isnan(x) ? 0 : (x >= 9223372036854775808.0 ? INT64_MAX : (x <= -9223372036854775808.0 ? INT64_MIN : (int64_t)x)); }
            else if (sub == 7) { double x = vm->vstack[vm->vsp - 1].f64; vm->vstack[vm->vsp - 1].u64 = (isnan(x) || x <= 0.0) ? 0u : (x >= 18446744073709551616.0 ? UINT64_MAX : (uint64_t)x); }
            else if (sub == 8) { // memory.init
                uint32_t didx = wasm_read_uleb32(code, len, &pos);
                (void)wasm_read_uleb32(code, len, &pos);
                uint32_t n = vm->vstack[--vm->vsp].u32, s = vm->vstack[--vm->vsp].u32, d = vm->vstack[--vm->vsp].u32;
                if (didx >= f->inst->mod->ndatas) return vm_trap(vm, "memory.init oob");
                const WasmDataSeg *ds = &f->inst->mod->datas[didx];
                if ((uint64_t)s + n > ds->size) return vm_trap(vm, "memory.init src oob");
                CHECK_MEM(d, n);
                if (n > 0) memcpy(vm->mem + d, ds->bytes + s, n);
            } else if (sub == 9) { // data.drop
                uint32_t didx = wasm_read_uleb32(code, len, &pos);
                if (didx < f->inst->mod->ndatas) f->inst->mod->datas[didx].dropped = 1;
            } else if (sub == 10) { // memory.copy
                (void)wasm_read_uleb32(code, len, &pos);
                (void)wasm_read_uleb32(code, len, &pos);
                uint32_t n = vm->vstack[--vm->vsp].u32, s = vm->vstack[--vm->vsp].u32, d = vm->vstack[--vm->vsp].u32;
                CHECK_MEM(s, n); CHECK_MEM(d, n);
                if (n > 0) memmove(vm->mem + d, vm->mem + s, n);
            } else if (sub == 11) { // memory.fill
                (void)wasm_read_uleb32(code, len, &pos);
                uint32_t n = vm->vstack[--vm->vsp].u32, v = vm->vstack[--vm->vsp].u32, d = vm->vstack[--vm->vsp].u32;
                CHECK_MEM(d, n);
                if (n > 0) memset(vm->mem + d, (int)(v & 0xffu), n);
            } else if (sub == 16) { // table.size
                (void)wasm_read_uleb32(code, len, &pos);
                vm->vstack[vm->vsp++].u32 = vm->table_len;
            } else {
                return vm_trap(vm, "unsupported 0xfc sub-opcode");
            }
            f->pc = (uint32_t)pos;
            break;
        }
        case 0xfe: { // Hardware-backed WebAssembly Threads / Atomics
            uint32_t sub = wasm_read_uleb32(code, len, &pos);
            if (sub == 0x03) { wasm_atomic_fence_impl(); if (pos < len) pos++; f->pc = (uint32_t)pos; break; }
            (void)wasm_read_uleb32(code, len, &pos);
            uint32_t off = wasm_read_uleb32(code, len, &pos);
            Wasm32Vm *r = vm_root(vm);
            uint32_t w = wasm_atomic_width(sub);
            if (w == 0) return vm_trap(vm, "unsupported atomic opcode");
            if (sub == 0x00) { // notify
                uint32_t cnt = vm->vstack[--vm->vsp].u32;
                uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + off;
                CHECK_MEM(ea, 4);
                uint32_t woke = 0;
                if (r->ops.futex_op) {
                    int64_t fr = r->ops.futex_op(r->ops.ctx, r->mem, __atomic_load_n(&r->mem_bytes, __ATOMIC_ACQUIRE),
                                                 (uint32_t)ea, 1, cnt, 0);
                    if (fr > 0) woke = (uint32_t)fr;
                }
                vm->vstack[vm->vsp++].u32 = woke;
            } else if (sub == 0x01 || sub == 0x02) { // wait32/wait64
                int64_t tns = vm->vstack[--vm->vsp].i64;
                uint64_t exp = (sub == 0x02) ? vm->vstack[--vm->vsp].u64 : (uint64_t)vm->vstack[--vm->vsp].u32;
                uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + off;
                CHECK_MEM(ea, w);
                int32_t wr = jit_ext_atomic_wait_cb(f->inst, (uint32_t)ea, exp, tns, sub == 0x02);
                vm->vstack[vm->vsp++].i32 = wr;
            } else if (sub >= 0x10 && sub <= 0x16) {
                uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + off;
                CHECK_MEM(ea, w);
                vm->vstack[vm->vsp++].u64 = wasm_atomic_load_impl(r->mem, ea, sub);
            } else if (sub >= 0x17 && sub <= 0x1d) {
                uint64_t val = vm->vstack[--vm->vsp].u64;
                uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + off;
                CHECK_MEM(ea, w);
                wasm_atomic_store_impl(r->mem, ea, sub, val);
            } else if (sub >= 0x1e && sub <= 0x47) {
                uint64_t val = vm->vstack[--vm->vsp].u64;
                uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + off;
                CHECK_MEM(ea, w);
                vm->vstack[vm->vsp++].u64 = wasm_atomic_rmw_impl(r->mem, ea, sub, val);
            } else if (sub >= 0x48 && sub <= 0x4e) {
                uint64_t rep = vm->vstack[--vm->vsp].u64;
                uint64_t exp = vm->vstack[--vm->vsp].u64;
                uint64_t ea = (uint64_t)vm->vstack[--vm->vsp].u32 + off;
                CHECK_MEM(ea, w);
                vm->vstack[vm->vsp++].u64 = wasm_atomic_cmpxchg_impl(r->mem, ea, sub, exp, rep);
            } else {
                return vm_trap(vm, "unsupported atomic opcode");
            }
            f->pc = (uint32_t)pos;
            break;
        }
        default: {
            char msg[64];
            snprintf(msg, sizeof(msg), "unsupported wasm opcode 0x%02x", op);
            return vm_trap(vm, msg);
        }
        }
    }

    if (vm->trapped) return -1;
    uint32_t produced = vm->vsp > arg_base ? (vm->vsp - arg_base) : 0;
    for (uint32_t i = 0; i < produced && i < max_results; ++i) {
        results[i] = vm->vstack[arg_base + i];
    }
    vm->vsp = arg_base;
    return 0;
}

// ---- VMIAWASM v3 Snapshot Encode / Decode ----

static void json_append_str(WasmBuf *b, const char *s) {
    wasm_buf_push(b, '"');
    for (; s && *s; ++s) {
        if (*s == '"' || *s == '\\') wasm_buf_push(b, '\\');
        wasm_buf_push(b, (uint8_t)*s);
    }
    wasm_buf_push(b, '"');
}

static void json_append_fmt(WasmBuf *b, const char *s) {
    wasm_buf_append(b, s, strlen(s));
}

static void json_append_u32(WasmBuf *b, uint32_t v) {
    char tmp[16];
    snprintf(tmp, sizeof(tmp), "%u", v);
    json_append_fmt(b, tmp);
}

static int vm_encode_snapshot(Wasm32Vm *vm, uint8_t **out_bytes, size_t *out_size) {
    uint32_t num_pages = (uint32_t)(vm->mem_bytes / WASM_PAGE_SIZE);
    uint32_t *nz = (uint32_t *)malloc(sizeof(uint32_t) * (num_pages ? num_pages : 1));
    if (!nz) return -1;
    uint32_t nz_cnt = 0;
    for (uint32_t i = 0; i < num_pages; ++i) {
        const uint8_t *pg = vm->mem + (size_t)i * WASM_PAGE_SIZE;
        int non_zero = 0;
        for (uint32_t k = 0; k < WASM_PAGE_SIZE; ++k) { if (pg[k] != 0) { non_zero = 1; break; } }
        if (non_zero) nz[nz_cnt++] = i;
    }

    WasmBuf meta = {0};
    int has_children = 0;
    vm_lock(vm);
    for (Wasm32Vm *c = vm->child_list; c != NULL; c = c->next_child) {
        if (__atomic_load_n(&c->is_parked, __ATOMIC_ACQUIRE) && c->async_base &&
            (size_t)c->async_base + 4u <= vm->mem_bytes &&
            wasm_read_u32_le(vm->mem + c->async_base) == 1u) {
            has_children = 1;
            break;
        }
    }
    vm_unlock(vm);
    WasmGlobalSlot *tls_g = inst_find_global_export(vm->main_inst, "__tls_base");
    uint32_t tls_base = tls_g ? tls_g->val.u32 : 0u;
    int has_dylink = (vm->is_pic_main || vm->nlibs > 0);
    if (has_dylink || has_children || tls_base != 0u) {
        json_append_fmt(&meta, "{\"mainMemBase\":"); json_append_u32(&meta, vm->main_inst ? vm->main_inst->mem_base : 0u);
        json_append_fmt(&meta, ",\"mainMemSize\":"); json_append_u32(&meta, vm->main_inst ? vm->main_inst->mem_size : 0u);
        json_append_fmt(&meta, ",\"mainTableBase\":"); json_append_u32(&meta, vm->main_inst ? vm->main_inst->table_base : 0u);
        json_append_fmt(&meta, ",\"mainTableSize\":"); json_append_u32(&meta, vm->main_inst ? vm->main_inst->table_size : 0u);
        json_append_fmt(&meta, ",\"mainPath\":");
        if (vm->main_path) json_append_str(&meta, vm->main_path); else json_append_fmt(&meta, "null");
        json_append_fmt(&meta, ",\"tableLength\":"); json_append_u32(&meta, vm->table_len);
        json_append_fmt(&meta, ",\"nextHandle\":"); json_append_u32(&meta, vm->next_handle);
        json_append_fmt(&meta, ",\"tlsBase\":"); json_append_u32(&meta, tls_base);
        json_append_fmt(&meta, ",\"nextTid\":"); json_append_u32(&meta, vm->next_tid);
        json_append_fmt(&meta, ",\"seedSearchPaths\":[],\"extraSearchPaths\":null,\"libs\":[");
        for (uint32_t i = 0; i < vm->nlibs; ++i) {
            WasmInstance *lib = vm->libs[i];
            if (i > 0) wasm_buf_push(&meta, ',');
            json_append_fmt(&meta, "{\"handle\":"); json_append_u32(&meta, lib->handle);
            json_append_fmt(&meta, ",\"name\":"); json_append_str(&meta, lib->name);
            json_append_fmt(&meta, ",\"path\":"); json_append_str(&meta, lib->path);
            json_append_fmt(&meta, ",\"memBase\":"); json_append_u32(&meta, lib->mem_base);
            json_append_fmt(&meta, ",\"memSize\":"); json_append_u32(&meta, lib->mem_size);
            json_append_fmt(&meta, ",\"tableBase\":"); json_append_u32(&meta, lib->table_base);
            json_append_fmt(&meta, ",\"tableSize\":"); json_append_u32(&meta, lib->table_size);
            json_append_fmt(&meta, ",\"refCount\":"); json_append_u32(&meta, (uint32_t)lib->ref_count);
            json_append_fmt(&meta, ",\"isGlobal\":"); json_append_fmt(&meta, lib->is_global ? "true" : "false");
            json_append_fmt(&meta, ",\"usedLocalGot\":"); json_append_fmt(&meta, lib->used_local_got ? "true" : "false");
            json_append_fmt(&meta, ",\"depHandles\":[],\"aliases\":["); json_append_str(&meta, lib->name);
            json_append_fmt(&meta, "],\"symTableSlots\":[");
            int first_s = 1;
            for (uint32_t k = 0; k < lib->nexports; ++k) {
                if (lib->exports[k].kind == 0 && lib->exports[k].table_idx >= 16u) {
                    if (!first_s) wasm_buf_push(&meta, ',');
                    first_s = 0;
                    wasm_buf_push(&meta, '['); json_append_str(&meta, lib->exports[k].name);
                    wasm_buf_push(&meta, ','); json_append_u32(&meta, lib->exports[k].table_idx);
                    wasm_buf_push(&meta, ']');
                }
            }
            json_append_fmt(&meta, "]}");
        }
        json_append_fmt(&meta, "],\"mainSymTableSlots\":[");
        if (vm->main_inst) {
            int first_s = 1;
            for (uint32_t k = 0; k < vm->main_inst->nexports; ++k) {
                if (vm->main_inst->exports[k].kind == 0 && vm->main_inst->exports[k].table_idx >= 16u) {
                    if (!first_s) wasm_buf_push(&meta, ',');
                    first_s = 0;
                    wasm_buf_push(&meta, '['); json_append_str(&meta, vm->main_inst->exports[k].name);
                    wasm_buf_push(&meta, ','); json_append_u32(&meta, vm->main_inst->exports[k].table_idx);
                    wasm_buf_push(&meta, ']');
                }
            }
        }
        json_append_fmt(&meta, "],\"globalSymbols\":[");
        for (uint32_t i = 0; i < vm->nsymbols; ++i) {
            if (i > 0) wasm_buf_push(&meta, ',');
            wasm_buf_push(&meta, '['); json_append_str(&meta, vm->symbols[i].name);
            wasm_buf_push(&meta, ','); json_append_u32(&meta, vm->symbols[i].owner_handle);
            wasm_buf_push(&meta, ']');
        }
        json_append_fmt(&meta, "]");
        if (has_children) {
            json_append_fmt(&meta, ",\"threads\":[");
            int first_t = 1;
            vm_lock(vm);
            for (Wasm32Vm *c = vm->child_list; c != NULL; c = c->next_child) {
                if (!__atomic_load_n(&c->is_parked, __ATOMIC_ACQUIRE) || !c->async_base ||
                    (size_t)c->async_base + 4u > vm->mem_bytes ||
                    wasm_read_u32_le(vm->mem + c->async_base) != 1u) {
                    continue;
                }
                if (!first_t) wasm_buf_push(&meta, ',');
                first_t = 0;
                json_append_fmt(&meta, "{\"tid\":"); json_append_u32(&meta, c->tid);
                json_append_fmt(&meta, ",\"fnIdx\":"); json_append_u32(&meta, c->entry_fn_idx);
                json_append_fmt(&meta, ",\"arg\":"); json_append_u32(&meta, c->entry_arg);
                json_append_fmt(&meta, ",\"tlsTp\":"); json_append_u32(&meta, c->entry_tls_tp);
                json_append_fmt(&meta, ",\"ctid\":"); json_append_u32(&meta, c->entry_ctid);
                json_append_fmt(&meta, ",\"tlsBase\":"); json_append_u32(&meta, c->tls_base.val.u32);
                json_append_fmt(&meta, ",\"sp\":"); json_append_u32(&meta, c->stack_pointer.val.u32);
                json_append_fmt(&meta, ",\"asyncBase\":"); json_append_u32(&meta, c->async_base);
                json_append_fmt(&meta, "}");
            }
            vm_unlock(vm);
            json_append_fmt(&meta, "]");
        }
        json_append_fmt(&meta, "}");
    }

    WasmGlobalSlot *sp_g = inst_find_global_export(vm->main_inst, "__stack_pointer");
    if (!sp_g && vm->sp_gidx >= 0 && vm->main_inst && vm->main_inst->global_ptrs)
        sp_g = vm->main_inst->global_ptrs[vm->sp_gidx];
    uint32_t sp_val = sp_g ? sp_g->val.u32 : vm->stack_pointer.val.u32;
    uint32_t flags = (vm->is_pic_main ? 1u : 0u) | (meta.len > 0 ? 2u : 0u) | (has_children ? 4u : 0u);
    uint32_t version = has_children ? 4u : 3u;
    size_t total = 40u + vm->raw_main_size + (size_t)nz_cnt * (4u + WASM_PAGE_SIZE) + meta.len;
    uint8_t *out = (uint8_t *)malloc(total);
    if (!out) { free(nz); free(meta.data); return -1; }
    memcpy(out, "VMIAWASM", 8);
    wasm_write_u32_le(out + 8, version);
    wasm_write_u32_le(out + 12, vm->async_base);
    wasm_write_u32_le(out + 16, (uint32_t)vm->mem_bytes);
    wasm_write_u32_le(out + 20, (uint32_t)vm->raw_main_size);
    wasm_write_u32_le(out + 24, nz_cnt);
    wasm_write_u32_le(out + 28, sp_val);
    wasm_write_u32_le(out + 32, flags);
    wasm_write_u32_le(out + 36, (uint32_t)meta.len);
    size_t at = 40;
    memcpy(out + at, vm->raw_main, vm->raw_main_size);
    at += vm->raw_main_size;
    for (uint32_t i = 0; i < nz_cnt; ++i) {
        wasm_write_u32_le(out + at, nz[i]);
        at += 4;
        memcpy(out + at, vm->mem + (size_t)nz[i] * WASM_PAGE_SIZE, WASM_PAGE_SIZE);
        at += WASM_PAGE_SIZE;
    }
    if (meta.len > 0) memcpy(out + at, meta.data, meta.len);
    free(nz);
    free(meta.data);
    *out_bytes = out;
    *out_size = total;
    return 0;
}

// Minimal JSON field extractors for VMIAWASM v3 dylinkMeta
static const char *json_find_key(const char *start, const char *end, const char *key) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    size_t plen = strlen(pat);
    for (const char *p = start; p + plen <= end; ++p) {
        if (memcmp(p, pat, plen) == 0) return p + plen;
    }
    return NULL;
}

static uint32_t json_get_u32(const char *start, const char *end, const char *key, uint32_t def) {
    const char *p = json_find_key(start, end, key);
    if (!p) return def;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    return (uint32_t)strtoul(p, NULL, 10);
}

static int json_get_str(const char *start, const char *end, const char *key, char *out, size_t cap) {
    const char *p = json_find_key(start, end, key);
    if (!p) return -1;
    while (p < end && *p != '"' && *p != ',' && *p != '}') p++;
    if (p >= end || *p != '"') return -1;
    p++;
    size_t n = 0;
    while (p < end && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p + 1 < end) p++;
        out[n++] = *p++;
    }
    out[n] = '\0';
    return 0;
}

static void json_restore_sym_slots(Wasm32Vm *vm, WasmInstance *inst, const char *start, const char *end, const char *key) {
    const char *p = json_find_key(start, end, key);
    if (!p) return;
    while (p < end && *p != '[') p++;
    if (p >= end) return;
    p++; // enter outer [
    while (p < end && *p != ']') {
        while (p < end && *p != '[' && *p != ']') p++;
        if (p >= end || *p == ']') break;
        p++; // inner [
        while (p < end && *p != '"') p++;
        if (p >= end) break;
        p++;
        char sname[256];
        size_t n = 0;
        while (p < end && *p != '"' && n + 1 < sizeof(sname)) sname[n++] = *p++;
        sname[n] = '\0';
        while (p < end && *p != ',') p++;
        if (p >= end) break;
        p++;
        uint32_t slot = (uint32_t)strtoul(p, NULL, 10);
        WasmSymEntry *se = inst_find_export(inst, sname);
        if (se && se->kind == 0 && slot >= 16u) {
            if (vm->table_len <= slot) vm_table_grow(vm, slot - vm->table_len + 1u);
            vm->table[slot] = se->fn;
            se->table_idx = slot;
        }
        while (p < end && *p != ']') p++;
        if (p < end) p++;
    }
}

// ---- Public API ----

Wasm32Vm *wasm32_vm_create(const Wasm32HostOps *ops) {
    Wasm32Vm *vm = (Wasm32Vm *)calloc(1, sizeof(Wasm32Vm));
    if (!vm) return NULL;
    if (ops) vm->ops = *ops;
    vm->next_tag_id = 3;
    vm->next_handle = 2;
    vm->current_dlsym_caller = 1;
    vm->tid = 1;
    vm->next_tid = 2;
    vm->active_threads = 1;
    vm->sp_gidx = -1;
    vm->tls_gidx = -1;
    vm->stack_pointer.valtype = WASM_VAL_I32;
    vm->stack_pointer.mutability = 1;
    vm->async_global.valtype = WASM_VAL_I32;
    vm->async_global.mutability = 1;
    vm->vstack = (WasmVal *)calloc(WASM_VSTACK_CAP, sizeof(WasmVal));
    vm->labels = (WasmLabel *)calloc(WASM_LSTACK_CAP, sizeof(WasmLabel));
    vm->frames = (WasmFrame *)calloc(WASM_FSTACK_CAP, sizeof(WasmFrame));
    vm->eh_stack = (WasmEhEntry *)calloc(WASM_EHSTACK_CAP, sizeof(WasmEhEntry));
    vm->jit_stack_slots = 65536u;
    vm->jit_stack = (uint64_t *)calloc(vm->jit_stack_slots, sizeof(uint64_t));
    vm->jit_sp = vm->jit_stack;
    if (!vm->vstack || !vm->labels || !vm->frames || !vm->eh_stack || !vm->jit_stack) {
        wasm32_vm_destroy(vm);
        return NULL;
    }
    if (vm->ops.mem_reserve && vm->ops.mem_commit && vm->ops.mem_release && vm->ops.jit_call_guarded) {
        size_t res = 0;
        uint8_t *base = vm->ops.mem_reserve(vm->ops.ctx, &res);
        if (base && res >= ((size_t)1u << 33)) {
            vm->mem = base;
            vm->mem_guard_reserved = res;
            vm->mem_cap = res;
        } else if (base && res > 0) {
            vm->ops.mem_release(vm->ops.ctx, base, res);
        }
    }
    return vm;
}

static void free_instance(WasmInstance *inst) {
    if (!inst) return;
    wasm32_jit_destroy(inst->jit);
    free(inst->name);
    free(inst->path);
    for (uint32_t i = 0; i < inst->mod->num_imp_funcs; ++i) free(inst->func_imports[i].deferred_name);
    free(inst->func_imports);
    free(inst->global_ptrs);
    free(inst->own_globals);
    free(inst->tag_ids);
    for (uint32_t i = 0; i < inst->nexports; ++i) free(inst->exports[i].name);
    free(inst->exports);
    free(inst->dep_handles);
    wasm32_module_free(inst->mod);
    free(inst);
}

void wasm32_vm_destroy(Wasm32Vm *vm) {
    if (!vm) return;
    free_instance(vm->main_inst);
    for (uint32_t i = 0; i < vm->nlibs; ++i) free_instance(vm->libs[i]);
    free(vm->libs);
    for (uint32_t i = 0; i < vm->nsymbols; ++i) free(vm->symbols[i].name);
    free(vm->symbols);
    for (uint32_t i = 0; i < vm->ngot_mem; ++i) {
        free(vm->got_mem[i]->name);
        free(vm->got_mem[i]);
    }
    free(vm->got_mem);
    for (uint32_t i = 0; i < vm->ngot_func; ++i) {
        free(vm->got_func[i]->name);
        free(vm->got_func[i]);
    }
    free(vm->got_func);
    for (uint32_t i = 0; i < vm->nsearch_paths; ++i) free(vm->search_paths[i]);
    free(vm->search_paths);
    free(vm->raw_main);
    free(vm->main_path);
    if (vm->mem_guard_reserved > 0 && vm->ops.mem_release) {
        vm->ops.mem_release(vm->ops.ctx, vm->mem, vm->mem_guard_reserved);
    } else {
        free(vm->mem);
    }
    free(vm->table);
    free(vm->vstack);
    free(vm->labels);
    free(vm->frames);
    free(vm->eh_stack);
    free(vm->jit_stack);
    free(vm->thr_jit_gptrs);
    for (uint32_t i = 0; i < vm->naot_mods; ++i) free(vm->aot_mods[i].name);
    free(vm->aot_mods);
    free(vm);
}

void wasm32_vm_set_ld_library_path(Wasm32Vm *vm, const char *ld_path) {
    if (!vm || !ld_path || !ld_path[0]) return;
    const char *p = ld_path;
    while (*p) {
        const char *col = strchr(p, ':');
        size_t n = col ? (size_t)(col - p) : strlen(p);
        if (n > 0) {
            char **ns = (char **)realloc(vm->search_paths, sizeof(char *) * (vm->nsearch_paths + 1));
            if (ns) {
                vm->search_paths = ns;
                vm->search_paths[vm->nsearch_paths++] = wasm_strndup(p, n);
            }
        }
        if (!col) break;
        p = col + 1;
    }
}

void wasm32_vm_set_main_path(Wasm32Vm *vm, const char *main_path) {
    if (!vm) return;
    free(vm->main_path);
    vm->main_path = wasm_strdup(main_path);
}

uint8_t *wasm32_vm_memory(Wasm32Vm *vm, size_t *out_bytes) {
    if (out_bytes) *out_bytes = vm ? vm->mem_bytes : 0;
    return vm ? vm->mem : NULL;
}

static int vm_run_start_loop(Wasm32Vm *vm, char *err_buf, size_t err_cap) {
    for (;;) {
        vm->snap_captured = 0;
        if (inst_call_void_export(vm, vm->main_inst, "_start") != 0 && !vm->exited) {
            if (err_buf && err_cap) snprintf(err_buf, err_cap, "%s", vm->trap_msg[0] ? vm->trap_msg : "wasm32 trap");
            return 125;
        }
        if (vm->exited) return vm->exit_code;
        if (vm->snap_captured) {
            /* Wait for all active child worker threads to unwind and park at STW safepoint */
            uint32_t spins = 0;
            while (__atomic_load_n(&vm->stw_parked, __ATOMIC_ACQUIRE) + 1u <
                   __atomic_load_n(&vm->active_threads, __ATOMIC_ACQUIRE)) {
                if ((++spins & 0x3ffu) == 0 && vm->ops.futex_op) {
                    size_t mb = __atomic_load_n(&vm->mem_bytes, __ATOMIC_ACQUIRE);
                    (void)vm->ops.futex_op(vm->ops.ctx, vm->mem, mb, 0u, 0x201 /* WAKE_ALL */, 0u, 0u);
                }
            }
            uint8_t *snap = NULL;
            size_t snap_len = 0;
            if (vm_encode_snapshot(vm, &snap, &snap_len) == 0) {
                if (vm->ops.on_snapshot) vm->ops.on_snapshot(vm->ops.ctx, snap, snap_len);
                free(snap);
                if (vm->snap_exit) {
                    __atomic_store_n(&vm->stw_state, 3 /* STW_EXIT */, __ATOMIC_RELEASE);
                    while (__atomic_load_n(&vm->active_threads, __ATOMIC_ACQUIRE) > 1u) {
                        /* Drain parked child threads cleanly before returning */
                    }
                    return 0;
                }
            }
            __atomic_store_n(&vm->stw_parked, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&vm->stw_state, 0 /* RUNNING */, __ATOMIC_RELEASE);
            if ((size_t)vm->async_base + 4 <= vm->mem_bytes) {
                wasm_write_u32_le(vm->mem + vm->async_base, 2u); // REWINDING
            }
            continue;
        }
        return 0;
    }
}

int wasm32_vm_register_aot_named(Wasm32Vm *vm, const char *name, const Wasm32AotModule *aot) {
    if (!vm || !aot) return -1;
    for (uint32_t i = 0; i < vm->naot_mods; ++i) {
        int same = (!name && !vm->aot_mods[i].name) ||
                   (name && vm->aot_mods[i].name && strcmp(name, vm->aot_mods[i].name) == 0);
        if (same) {
            vm->aot_mods[i].aot = aot;
            return 0;
        }
    }
    Wasm32AotEntry *nv = (Wasm32AotEntry *)realloc(vm->aot_mods, sizeof(*nv) * (vm->naot_mods + 1u));
    if (!nv) return -1;
    vm->aot_mods = nv;
    char *dup = NULL;
    if (name) {
        size_t nl = strlen(name) + 1u;
        dup = (char *)malloc(nl);
        if (!dup) return -1;
        memcpy(dup, name, nl);
    }
    vm->aot_mods[vm->naot_mods].name = dup;
    vm->aot_mods[vm->naot_mods].aot = aot;
    vm->naot_mods++;
    return 0;
}

void wasm32_vm_register_aot(Wasm32Vm *vm, const Wasm32AotModule *aot) {
    (void)wasm32_vm_register_aot_named(vm, "main", aot);
}

int wasm32_vm_register_aot_bundle(Wasm32Vm *vm, const Wasm32AotBundle *bundle) {
    if (!vm || !bundle) return -1;
    for (uint32_t i = 0; i < bundle->count; ++i) {
        const Wasm32AotBundleEntry *ent = &bundle->entries[i];
        if (!ent->path || !ent->module) continue;
        if (wasm32_vm_register_aot_named(vm, ent->path, ent->module) != 0) return -1;
        const char *slash = strrchr(ent->path, '/');
        if (slash && slash[1] != '\0') {
            if (wasm32_vm_register_aot_named(vm, slash + 1, ent->module) != 0) return -1;
        }
    }
    return 0;
}

int wasm32_vm_run(Wasm32Vm *vm, const uint8_t *raw_wasm, size_t raw_size,
                  int enable_asyncify, char *err_buf, size_t err_cap) {
    if (raw_wasm && raw_size > 0) {
        vm->raw_main = (uint8_t *)malloc(raw_size);
        if (!vm->raw_main) return 125;
        memcpy(vm->raw_main, raw_wasm, raw_size);
        vm->raw_main_size = raw_size;
    }

    WasmJitInstrumentResult ares = {0};
    const uint8_t *use_bytes = raw_wasm;
    size_t use_size = raw_size;
    const Wasm32AotModule *main_aot = vm_find_aot(vm, (vm->main_path && vm->main_path[0]) ? vm->main_path : "main", 0, 0, 1);
    if (main_aot && main_aot->inst_wasm && main_aot->inst_wasm_size > 0) {
        use_bytes = main_aot->inst_wasm;
        use_size = main_aot->inst_wasm_size;
        vm->dynamic_async_base = main_aot->dynamic_async_base;
        vm->instrumented = main_aot->instrumented;
    } else if (enable_asyncify && raw_wasm && raw_size > 0 &&
               wasm_jit_instrument_ex(raw_wasm, raw_size, WASM_JIT_INST_DYLINK, &ares) == 0) {
        use_bytes = ares.bytes;
        use_size = ares.len;
        vm->dynamic_async_base = ares.dynamic_async_base;
        vm->async_base = ares.async_base;
        vm->instrumented = ares.instrumented;
    }

    WasmModule *mod = wasm32_module_decode(use_bytes, use_size, err_buf, err_cap);
    if (!mod) {
        wasm_jit_instrument_destroy(&ares);
        return 125;
    }

    if (mod->dylink.present) {
        vm->is_pic_main = 1;
        uint32_t stack_pages = 4;
        uint32_t init_pages = 1 + stack_pages + ((mod->dylink.mem_size + WASM_PAGE_SIZE - 1u) / WASM_PAGE_SIZE);
        if (init_pages < 16) init_pages = 16;
        vm_mem_grow(vm, init_pages);
        vm_table_grow(vm, mod->dylink.table_size + 64u);
        vm->stack_pointer.val.u32 = WASM_PAGE_SIZE + stack_pages * WASM_PAGE_SIZE;

        if (vm->dynamic_async_base) {
            int prev = vm_mem_grow(vm, 1);
            vm->async_base = (uint32_t)prev * WASM_PAGE_SIZE;
            vm->async_global.val.u32 = vm->async_base;
        }
        if (vm->stack_pointer.val.u32 == 0) {
            WasmGlobalSlot *sp_g = inst_find_global_export(vm->main_inst, "__stack_pointer");
            if (sp_g) vm->stack_pointer.val.u32 = sp_g->val.u32;
            else vm->stack_pointer.val.u32 = vm_alloc_pages(vm, WASM_PAGE_SIZE, 4u) + WASM_PAGE_SIZE;
        }

        // Load NEEDED .so dependencies before instantiating PIC main
        for (uint32_t i = 0; i < mod->dylink.nneeded; ++i) {
            if (!vm_dlopen_impl(vm, mod->dylink.needed[i], 0x102, 0, err_buf, err_cap)) {
                wasm_jit_instrument_destroy(&ares);
                wasm32_module_free(mod);
                return 125;
            }
        }
        uint32_t main_mem_base = vm_alloc_pages(vm, mod->dylink.mem_size ? mod->dylink.mem_size : 64u, mod->dylink.mem_align);
        uint32_t main_tbl_base = vm_alloc_table(vm, mod->dylink.table_size);
        vm->main_inst = vm_instantiate(vm, mod, 1u, "main", vm->main_path ? vm->main_path : "/proc/self/exe",
                                       main_mem_base, main_tbl_base, vm->dynamic_async_base, 1, 1, err_buf, err_cap);
        if (!vm->main_inst) {
            wasm_jit_instrument_destroy(&ares);
            wasm32_module_free(mod);
            return 125;
        }
        vm_jit_compile_instance(vm, vm->main_inst, use_bytes, use_size);
        wasm_jit_instrument_destroy(&ares);
        vm_detect_sp_tls_gidx(vm);
        vm_init_main_tls(vm);

        // Pass 1: data relocs across all libs & main
        for (uint32_t i = 0; i < vm->nlibs; ++i) inst_call_void_export(vm, vm->libs[i], "__wasm_apply_data_relocs");
        inst_call_void_export(vm, vm->main_inst, "__wasm_apply_data_relocs");
        // Init libc before any ctors
        inst_call_void_export(vm, vm->main_inst, "__vmia_init_libc_once");
        // Pass 2: ctors for all libs, then main
        for (uint32_t i = 0; i < vm->nlibs; ++i) inst_call_void_export(vm, vm->libs[i], "__wasm_call_ctors");
        inst_call_void_export(vm, vm->main_inst, "__wasm_call_ctors");
    } else {
        vm->is_pic_main = 0;
        vm->main_inst = vm_instantiate(vm, mod, 1u, "main", vm->main_path ? vm->main_path : "/proc/self/exe",
                                       0u, 0u, vm->dynamic_async_base, 1, 1, err_buf, err_cap);
        if (!vm->main_inst) {
            wasm_jit_instrument_destroy(&ares);
            wasm32_module_free(mod);
            return 125;
        }
        vm_jit_compile_instance(vm, vm->main_inst, use_bytes, use_size);
        wasm_jit_instrument_destroy(&ares);
        vm_detect_sp_tls_gidx(vm);
        if (vm->dynamic_async_base) {
            int prev = vm_mem_grow(vm, 1);
            vm->async_base = (uint32_t)prev * WASM_PAGE_SIZE;
            vm->async_global.val.u32 = vm->async_base;
        }
        vm_init_main_tls(vm);
        if (vm->stack_pointer.val.u32 == 0) {
            WasmGlobalSlot *sp_g = inst_find_global_export(vm->main_inst, "__stack_pointer");
            if (sp_g) vm->stack_pointer.val.u32 = sp_g->val.u32;
            else vm->stack_pointer.val.u32 = vm_alloc_pages(vm, WASM_PAGE_SIZE, 4u) + WASM_PAGE_SIZE;
        }
    }

    Wasm32Vm *prev_tls = g_tls_vm;
    g_tls_vm = vm;
    int rc = vm_run_start_loop(vm, err_buf, err_cap);
    g_tls_vm = prev_tls;
    return rc;
}

int wasm32_vm_restore_and_run(Wasm32Vm *vm, const uint8_t *snap_bytes, size_t snap_size,
                              char *err_buf, size_t err_cap) {
    if (!wasm32_is_snapshot_magic(snap_bytes, snap_size) || snap_size < 28) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "bad VMIAWASM snapshot");
        return 125;
    }
    uint32_t version = wasm_read_u32_le(snap_bytes + 8);
    if (version < 1 || version > 4) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "unsupported VMIAWASM version %u", version);
        return 125;
    }
    size_t hdr_size = (version >= 3) ? 40u : ((version == 2) ? 32u : 28u);
    if (snap_size < hdr_size) return 125;

    uint32_t async_base = wasm_read_u32_le(snap_bytes + 12);
    uint32_t mem_bytes = wasm_read_u32_le(snap_bytes + 16);
    uint32_t raw_len = wasm_read_u32_le(snap_bytes + 20);
    uint32_t page_count = wasm_read_u32_le(snap_bytes + 24);
    uint32_t sp_val = version >= 2 ? wasm_read_u32_le(snap_bytes + 28) : 0u;
    uint32_t flags = version >= 3 ? wasm_read_u32_le(snap_bytes + 32) : 0u;
    uint32_t meta_len = version >= 3 ? wasm_read_u32_le(snap_bytes + 36) : 0u;

    size_t pages_off = hdr_size + raw_len;
    size_t meta_off = pages_off + (size_t)page_count * (4u + WASM_PAGE_SIZE);
    if (meta_off + meta_len > snap_size) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "truncated VMIAWASM snapshot");
        return 125;
    }

    if (raw_len > 0) {
        vm->raw_main = (uint8_t *)malloc(raw_len);
        if (!vm->raw_main) return 125;
        memcpy(vm->raw_main, snap_bytes + hdr_size, raw_len);
        vm->raw_main_size = raw_len;
    }

    WasmJitInstrumentResult ares = {0};
    const uint8_t *use_bytes = NULL;
    size_t use_size = 0;
    const Wasm32AotModule *main_aot = vm_find_aot(vm, (vm->main_path && vm->main_path[0]) ? vm->main_path : "main", 0, 0, 1);
    if (main_aot && main_aot->inst_wasm && main_aot->inst_wasm_size > 0) {
        use_bytes = main_aot->inst_wasm;
        use_size = main_aot->inst_wasm_size;
        vm->dynamic_async_base = main_aot->dynamic_async_base;
        vm->instrumented = main_aot->instrumented;
    } else if (raw_len > 0 && wasm_jit_instrument_ex(vm->raw_main, raw_len, WASM_JIT_INST_DYLINK, &ares) == 0) {
        use_bytes = ares.bytes;
        use_size = ares.len;
        vm->dynamic_async_base = ares.dynamic_async_base;
        vm->instrumented = ares.instrumented;
    } else {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "asyncify instrument failed on restore");
        return 125;
    }
    WasmModule *main_mod = wasm32_module_decode(use_bytes, use_size, err_buf, err_cap);
    if (!main_mod) {
        wasm_jit_instrument_destroy(&ares);
        return 125;
    }

    vm->is_pic_main = (flags & 1u) != 0 || main_mod->dylink.present;
    uint32_t target_pages = mem_bytes / WASM_PAGE_SIZE;
    vm_mem_grow(vm, target_pages);

    const char *mstart = meta_len ? (const char *)(snap_bytes + meta_off) : NULL;
    const char *mend = mstart ? mstart + meta_len : NULL;
    uint32_t main_mem_base = mstart ? json_get_u32(mstart, mend, "mainMemBase", 0) : 0u;
    uint32_t main_tbl_base = mstart ? json_get_u32(mstart, mend, "mainTableBase", 0) : 0u;
    uint32_t tbl_len = mstart ? json_get_u32(mstart, mend, "tableLength", 64) : 64u;
    uint32_t tls_base = mstart ? json_get_u32(mstart, mend, "tlsBase", 0) : 0u;
    if (mstart) {
        vm->next_handle = json_get_u32(mstart, mend, "nextHandle", 2);
        char mp[512];
        if (json_get_str(mstart, mend, "mainPath", mp, sizeof(mp)) == 0 && mp[0]) {
            wasm32_vm_set_main_path(vm, mp);
        }
    }
    if (tbl_len > vm->table_len) vm_table_grow(vm, tbl_len - vm->table_len);

    // Instantiate main WITHOUT applying active data (snapshot pages will restore exact memory)
    vm->main_inst = vm_instantiate(vm, main_mod, 1u, "main", vm->main_path ? vm->main_path : "/proc/self/exe",
                                   main_mem_base, main_tbl_base, vm->dynamic_async_base, 1, 0, err_buf, err_cap);
    if (!vm->main_inst) {
        wasm_jit_instrument_destroy(&ares);
        wasm32_module_free(main_mod);
        return 125;
    }
    vm_jit_compile_instance(vm, vm->main_inst, ares.bytes, ares.len);
    wasm_jit_instrument_destroy(&ares);
    vm_detect_sp_tls_gidx(vm);

    // Restore loaded .so libraries from dylinkMeta JSON
    if (mstart) {
        const char *lp = json_find_key(mstart, mend, "libs");
        if (lp) {
            while (lp < mend && *lp != '[') lp++;
            if (lp < mend) lp++;
            while (lp < mend && *lp != ']') {
                while (lp < mend && *lp != '{' && *lp != ']') lp++;
                if (lp >= mend || *lp == ']') break;
                const char *obj_start = lp;
                int depth = 0;
                while (lp < mend) {
                    if (*lp == '{') depth++;
                    else if (*lp == '}') { depth--; if (depth == 0) { lp++; break; } }
                    lp++;
                }
                const char *obj_end = lp;
                uint32_t lhandle = json_get_u32(obj_start, obj_end, "handle", vm->next_handle++);
                uint32_t lmem = json_get_u32(obj_start, obj_end, "memBase", 0);
                uint32_t ltbl = json_get_u32(obj_start, obj_end, "tableBase", 0);
                char lname[256] = {0}, lpath[512] = {0};
                json_get_str(obj_start, obj_end, "name", lname, sizeof(lname));
                json_get_str(obj_start, obj_end, "path", lpath, sizeof(lpath));

                uint8_t *lraw = NULL;
                size_t lraw_sz = 0;
                char resolved[512];
                if (!vm->ops.read_vfs_file || vm->ops.read_vfs_file(vm->ops.ctx, lpath, &lraw, &lraw_sz) != 0) {
                    if (vm_resolve_lib_bytes(vm, lname, resolved, sizeof(resolved), &lraw, &lraw_sz) != 0) {
                        if (err_buf && err_cap) snprintf(err_buf, err_cap, "snapshot restore: missing .so '%s'", lpath);
                        return 125;
                    }
                }
                WasmJitInstrumentResult la = {0};
                const uint8_t *lu = lraw;
                size_t lusz = lraw_sz;
                int ldyn = 0;
                if (wasm_jit_instrument_ex(lraw, lraw_sz, WASM_JIT_INST_DYLINK, &la) == 0) {
                    lu = la.bytes; lusz = la.len; ldyn = la.dynamic_async_base;
                }
                WasmModule *lmod = wasm32_module_decode(lu, lusz, err_buf, err_cap);
                if (!lmod) {
                    wasm_jit_instrument_destroy(&la);
                    free(lraw);
                    return 125;
                }
                WasmInstance *lib = vm_instantiate(vm, lmod, lhandle, lname, lpath, lmem, ltbl,
                                                   ldyn, 1, 0, err_buf, err_cap);
                if (!lib) {
                    wasm_jit_instrument_destroy(&la);
                    free(lraw);
                    wasm32_module_free(lmod);
                    return 125;
                }
                vm_jit_compile_instance(vm, lib, lu, lusz);
                wasm_jit_instrument_destroy(&la);
                free(lraw);
                json_restore_sym_slots(vm, lib, obj_start, obj_end, "symTableSlots");
                if (vm->nlibs >= vm->libs_cap) {
                    uint32_t ncap = vm->libs_cap ? vm->libs_cap * 2 : 16;
                    WasmInstance **nl = (WasmInstance **)realloc(vm->libs, sizeof(WasmInstance *) * ncap);
                    if (!nl) return 125;
                    vm->libs = nl;
                    vm->libs_cap = ncap;
                }
                vm->libs[vm->nlibs++] = lib;
            }
        }
        json_restore_sym_slots(vm, vm->main_inst, mstart, mend, "mainSymTableSlots");
    }

    // Restore exact snapshot linear memory pages
    memset(vm->mem, 0, mem_bytes);
    size_t p_at = pages_off;
    for (uint32_t i = 0; i < page_count; ++i) {
        uint32_t pidx = wasm_read_u32_le(snap_bytes + p_at);
        p_at += 4;
        if ((size_t)(pidx + 1u) * WASM_PAGE_SIZE <= mem_bytes) {
            memcpy(vm->mem + (size_t)pidx * WASM_PAGE_SIZE, snap_bytes + p_at, WASM_PAGE_SIZE);
        }
        p_at += WASM_PAGE_SIZE;
    }

    vm->async_base = async_base;
    vm->async_global.val.u32 = async_base;
    if (sp_val) {
        vm->stack_pointer.val.u32 = sp_val;
        WasmGlobalSlot *sp_g = inst_find_global_export(vm->main_inst, "__stack_pointer");
        if (!sp_g && vm->sp_gidx >= 0 && vm->main_inst && vm->main_inst->global_ptrs)
            sp_g = vm->main_inst->global_ptrs[vm->sp_gidx];
        if (sp_g) sp_g->val.u32 = sp_val;
    }
    if (tls_base) {
        WasmGlobalSlot *tls_g = inst_find_global_export(vm->main_inst, "__tls_base");
        if (!tls_g && vm->tls_gidx >= 0 && vm->main_inst && vm->main_inst->global_ptrs)
            tls_g = vm->main_inst->global_ptrs[vm->tls_gidx];
        if (tls_g) tls_g->val.u32 = tls_base;
    }
    if ((size_t)async_base + 4 <= vm->mem_bytes) {
        wasm_write_u32_le(vm->mem + async_base, 2u); // REWINDING
    }

    /* VMIAWASM v4: restore & resume all saved child worker threads in parallel! */
    if (mstart && version >= 4) {
        uint32_t saved_next_tid = json_get_u32(mstart, mend, "nextTid", 2u);
        if (saved_next_tid > vm->next_tid) vm->next_tid = saved_next_tid;
        const char *tp = json_find_key(mstart, mend, "threads");
        if (tp) {
            while (tp < mend && *tp != '[') tp++;
            if (tp < mend) tp++;
            while (tp < mend && *tp != ']') {
                while (tp < mend && *tp != '{' && *tp != ']') tp++;
                if (tp >= mend || *tp == ']') break;
                const char *os = tp;
                int depth = 0;
                while (tp < mend) {
                    if (*tp == '{') depth++;
                    else if (*tp == '}') { depth--; if (depth == 0) { tp++; break; } }
                    tp++;
                }
                const char *oe = tp;
                uint32_t c_tid = json_get_u32(os, oe, "tid", vm->next_tid++);
                uint32_t c_fn = json_get_u32(os, oe, "fnIdx", 0);
                uint32_t c_arg = json_get_u32(os, oe, "arg", 0);
                uint32_t c_tp = json_get_u32(os, oe, "tlsTp", 0);
                uint32_t c_ctid = json_get_u32(os, oe, "ctid", 0);
                uint32_t c_tls = json_get_u32(os, oe, "tlsBase", 0);
                uint32_t c_sp = json_get_u32(os, oe, "sp", 0);
                uint32_t c_ab = json_get_u32(os, oe, "asyncBase", 0);
                if (c_ab && (size_t)c_ab + 4u <= vm->mem_bytes) {
                    wasm_write_u32_le(vm->mem + c_ab, 2u); // REWINDING
                }
                (void)vm_launch_child_vm(vm, c_tid, c_fn, c_arg, c_tp, c_ctid, c_sp, c_tls, c_ab, 1);
            }
        }
    }

    Wasm32Vm *prev_tls = g_tls_vm;
    g_tls_vm = vm;
    int rc = vm_run_start_loop(vm, err_buf, err_cap);
    g_tls_vm = prev_tls;
    return rc;
}
