#include "check.h"
#include "core/gpu/air_spirv.h"
#include "core/gpu/gpu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t *read_whole_file(const char *path, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        (void)fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        (void)fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) {
        (void)fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    (void)fclose(f);
    if (n != (size_t)sz) {
        free(buf);
        return NULL;
    }
    *out_size = n;
    return buf;
}

static void test_malformed_inputs(void) {
    AirMtlb lib;
    uint8_t junk[128];
    memset(junk, 0xAA, sizeof(junk));
    CHECK(air_mtlb_parse(&lib, junk, sizeof(junk), 0) < 0);
    CHECK(air_mtlb_parse(&lib, "MTLB", 4, 0) < 0);

    // Truncated Fat header
    uint8_t fat[16] = {0xCA, 0xFE, 0xBA, 0xBE, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(air_mtlb_parse(&lib, fat, sizeof(fat), 0) < 0);

    // Truncated bitcode
    AirBcModule bc;
    CHECK(air_bc_parse(&bc, "BC\xc0\xde", 4) < 0);
    CHECK(air_bc_parse(&bc, junk, sizeof(junk)) < 0);

    // Invalid SPIR-V
    uint32_t bad_spv[6] = {0xDEADBEEFu, 0, 0, 10, 0, 0};
    CHECK(air_spirv_validate_basic(bad_spv, 6) < 0);
}

static void test_synthetic_air_to_spirv(void) {
    // Build a synthetic decoded AIR module with CARenderer/SceneKit intrinsics and verify SPIR-V output.
    AirBcModule mod;
    memset(&mod, 0, sizeof(mod));
    mod.entry_func_idx = 0;

    mod.type_count = 3;
    mod.types = calloc(mod.type_count, sizeof(AirType));
    mod.types[0].kind = AIR_TY_STRUCT;
    mod.types[0].name = strdup("struct._texture_2d_t");
    mod.types[1].kind = AIR_TY_STRUCT;
    mod.types[1].name = strdup("struct._sampler_t");
    mod.types[2].kind = AIR_TY_PTR;
    mod.types[2].bits = 1; // device buffer

    mod.func_count = 6;
    mod.funcs = calloc(mod.func_count, sizeof(AirBcFuncDecl));
    mod.funcs[0].name = strdup("ca_frag_main");
    mod.funcs[0].is_proto = 0;
    mod.funcs[1].name = strdup("air.sample_texture_2d.v4f32");
    mod.funcs[1].is_proto = 1;
    mod.funcs[2].name = strdup("air.fast_saturate.f32");
    mod.funcs[2].is_proto = 1;
    mod.funcs[3].name = strdup("air.mix.f32");
    mod.funcs[3].is_proto = 1;
    mod.funcs[4].name = strdup("air.dot.v4f32");
    mod.funcs[4].is_proto = 1;
    mod.funcs[5].name = strdup("air.fma.f32");
    mod.funcs[5].is_proto = 1;

    mod.inst_count = 6;
    mod.insts = calloc(mod.inst_count, sizeof(AirInst));
    mod.insts[0].op = AIR_OP_BINOP;
    mod.insts[0].subop = 2; // fmul
    mod.insts[1].op = AIR_OP_CALL;
    mod.insts[1].callee_func_idx = 1; // sample_texture_2d
    mod.insts[2].op = AIR_OP_CALL;
    mod.insts[2].callee_func_idx = 2; // fast_saturate
    mod.insts[3].op = AIR_OP_CALL;
    mod.insts[3].callee_func_idx = 3; // mix
    mod.insts[4].op = AIR_OP_CALL;
    mod.insts[4].callee_func_idx = 4; // dot
    mod.insts[5].op = AIR_OP_CALL;
    mod.insts[5].callee_func_idx = 5; // fma

    AirSpirvModule spv;
    CHECK_EQ(air_spirv_emit(&spv, &mod, AIR_FUNC_FRAGMENT, "ca_frag_main"), 0);
    CHECK_EQ(air_spirv_validate_basic(spv.words, spv.word_count), 0);
    CHECK(spv.word_count >= 40);
    CHECK_EQ(spv.binding_count, 3u);
    CHECK(spv.lowered_intrinsics >= 5u);
    CHECK_EQ(spv.fallback_intrinsics, 0u);
    air_spirv_destroy(&spv);

    // Also test Vertex and Compute stages
    CHECK_EQ(air_spirv_emit(&spv, &mod, AIR_FUNC_VERTEX, "ca_vert_main"), 0);
    CHECK_EQ(air_spirv_validate_basic(spv.words, spv.word_count), 0);
    air_spirv_destroy(&spv);

    CHECK_EQ(air_spirv_emit(&spv, &mod, AIR_FUNC_KERNEL, "scn_comp_main"), 0);
    CHECK_EQ(air_spirv_validate_basic(spv.words, spv.word_count), 0);
    air_spirv_destroy(&spv);

    air_bc_destroy(&mod);
}

static void test_cfg_ssbo_and_vector_lowering(void) {
    AirBcModule mod;
    memset(&mod, 0, sizeof(mod));
    mod.entry_func_idx = 0;
    mod.num_bbs = 3;
    mod.binding_count = 1;
    mod.bindings[0] = (AirBindingDesc){.kind = AIR_BIND_BUFFER, .arg_index = 0, .location_index = 0};

    mod.inst_count = 9;
    mod.insts = calloc(mod.inst_count, sizeof(AirInst));
    mod.insts[0] = (AirInst){.op = AIR_OP_GEP, .bb_idx = 0, .ssa_id = 0, .op_count = 2, .ops = {0, 1}};
    mod.insts[1] = (AirInst){.op = AIR_OP_LOAD, .bb_idx = 0, .ssa_id = 1, .op_count = 1, .ops = {0}};
    mod.insts[2] = (AirInst){.op = AIR_OP_EXTRACTELT, .bb_idx = 0, .ssa_id = 2, .op_count = 2, .ops = {0, 2}};
    mod.insts[3] = (AirInst){.op = AIR_OP_INSERTELT, .bb_idx = 0, .ssa_id = 3, .op_count = 3, .ops = {0, 1, 3}};
    mod.insts[4] = (AirInst){.op = AIR_OP_SHUFFLEVEC, .bb_idx = 0, .ssa_id = 4, .op_count = 3, .ops = {0, 1, 2}};
    mod.insts[5] = (AirInst){.op = AIR_OP_CMP, .bb_idx = 0, .ssa_id = 5, .subop = 4, .op_count = 2, .ops = {0, 1}};
    mod.insts[6] = (AirInst){.op = AIR_OP_BR, .bb_idx = 0, .ssa_id = 6, .op_count = 3, .ops = {1, 2, 5}};
    mod.insts[7] = (AirInst){.op = AIR_OP_PHI, .bb_idx = 2, .ssa_id = 7, .op_count = 4, .ops = {1, 0, 2, 1}};
    mod.insts[8] = (AirInst){.op = AIR_OP_STORE, .bb_idx = 2, .ssa_id = 8, .op_count = 2, .ops = {0, 7}};

    AirSpirvModule spv;
    CHECK_EQ(air_spirv_emit(&spv, &mod, AIR_FUNC_KERNEL, "cfg_ssbo_vec_kernel"), 0);
    CHECK_EQ(air_spirv_validate_basic(spv.words, spv.word_count), 0);

    // Verify OpAccessChain (65), OpVectorShuffle (79), OpCompositeInsert (82),
    // OpLoopMerge (246), OpSelectionMerge (247), OpSwitch (251), OpSelect (169)
    int has_ac = 0, has_shuf = 0, has_ins = 0, has_loop = 0, has_merge = 0, has_sw = 0, has_sel = 0;
    for (size_t i = 5; i < spv.word_count;) {
        uint32_t wc = spv.words[i] >> 16;
        uint32_t op = spv.words[i] & 0xFFFFu;
        if (op == 65) has_ac = 1;
        else if (op == 79) has_shuf = 1;
        else if (op == 82) has_ins = 1;
        else if (op == 246) has_loop = 1;
        else if (op == 247) has_merge = 1;
        else if (op == 251) has_sw = 1;
        else if (op == 169) has_sel = 1;
        i += wc;
    }
    // Pure DAG CFG (bb 0 -> 1/2, bb 1 -> 2) lowers to loop-free OpSelectionMerge blocks (no OpLoopMerge/OpSwitch).
    CHECK(has_ac && has_shuf && has_ins && !has_loop && has_merge && !has_sw && has_sel);
    air_spirv_destroy(&spv);
    air_bc_destroy(&mod);
}

static void test_system_metallib(const char *label, const char *path, size_t min_funcs) {
    size_t sz = 0;
    uint8_t *buf = read_whole_file(path, &sz);
    if (!buf) return; // Non-macOS Linux/Windows host: skip gracefully

    AirMtlb lib;
    CHECK_EQ(air_mtlb_parse(&lib, buf, sz, 0), 0);
    CHECK(lib.func_count >= min_funcs);

    size_t translated = 0;
    uint64_t total_lowered = 0, total_fallback = 0, total_words = 0, total_bindings = 0;
    for (size_t i = 0; i < lib.func_count; ++i) {
        if (!lib.funcs[i].name) continue;
        AirSpirvModule spv;
        int rc = air_mtlb_translate_to_spirv(&lib, lib.funcs[i].name, &spv);
        CHECK_EQ(rc, 0);
        if (rc == 0) {
            CHECK_EQ(air_spirv_validate_basic(spv.words, spv.word_count), 0);
            translated++;
            total_lowered += spv.lowered_intrinsics;
            total_fallback += spv.fallback_intrinsics;
            total_words += spv.word_count;
            total_bindings += spv.binding_count;
            air_spirv_destroy(&spv);
        }
    }
    CHECK_EQ(translated, lib.func_count);
    CHECK(total_lowered > 0);
    CHECK(total_bindings > 100);
    fprintf(stderr,
            "  [AIR->SPIR-V] %s: %zu/%zu shaders -> valid SPIR-V (%llu words, bindings=%llu, lowered=%llu, fallback=%llu)\n",
            label, translated, lib.func_count,
            (unsigned long long)total_words,
            (unsigned long long)total_bindings,
            (unsigned long long)total_lowered,
            (unsigned long long)total_fallback);

    // Also test end-to-end through kernel_gpu_soft_backend (library_create -> get_functions -> function_create)
    KernelGpuContext gctx;
    kernel_gpu_context_init(&gctx, &kernel_gpu_soft_backend);
    void *lib_obj = kernel_gpu_soft_backend.library_create(gctx.backend_ctx, buf, sz, 0);
    CHECK(lib_obj != NULL);
    char names[4096];
    size_t names_len = 0;
    CHECK_EQ(kernel_gpu_soft_backend.library_get_functions(gctx.backend_ctx, lib_obj, names, sizeof(names), &names_len), 0);
    CHECK(names_len > 0);
    uint32_t ftype = kernel_gpu_soft_backend.get_function_type(gctx.backend_ctx, lib_obj, lib.funcs[0].name);
    CHECK(ftype >= 1u && ftype <= 8u);
    kernel_gpu_soft_backend.object_destroy(gctx.backend_ctx, VMIA_GPU_OBJ_LIBRARY, lib_obj);
    kernel_gpu_context_destroy(&gctx);

    air_mtlb_destroy(&lib);
    free(buf);
}

// ---- random acyclic control flow: the SPIR-V run by a small interpreter against the AIR itself ----

enum { CFG_MAX_BBS = 14, CFG_MAX_CASES = 6, CFG_CONSTS = 40, CFG_ARG = CFG_CONSTS };
static uint64_t cfg_rng;
static uint32_t cfg_rand(uint32_t n) {
    cfg_rng = cfg_rng * UINT64_C(6364136223846793005) + UINT64_C(1442695040888963407);
    return (uint32_t)(cfg_rng >> 33) % n;
}

typedef struct {
    uint32_t bbs;
    uint32_t succ[CFG_MAX_BBS][CFG_MAX_CASES + 1]; // the default (or the taken branch) first
    uint32_t succs[CFG_MAX_BBS];
    uint32_t vals[CFG_MAX_BBS][CFG_MAX_CASES];
    int is_switch[CFG_MAX_BBS];
    uint32_t dom[CFG_MAX_BBS], pred[CFG_MAX_BBS]; // sets of blocks
} CfgGraph;

static AirInst *cfg_add(AirBcModule *mod, AirOpcode op, uint32_t subop, uint32_t type, uint32_t bb) {
    AirInst *ins = &mod->insts[mod->inst_count];
    *ins = (AirInst){.op = op, .subop = subop, .type_idx = type, .bb_idx = bb,
                     .ssa_id = CFG_ARG + 1u + (uint32_t)mod->inst_count};
    ++mod->inst_count;
    return ins;
}
static void cfg_ops(AirInst *ins, uint32_t n, uint32_t a, uint32_t b, uint32_t c) {
    ins->op_count = n;
    ins->ops[0] = a;
    ins->ops[1] = b;
    ins->ops[2] = c;
}

// A value of a block that dominates `b`, or (rarely) a constant.
static uint32_t cfg_pick(const CfgGraph *g, const uint32_t *value, uint32_t b) {
    uint32_t d = cfg_rand(b + 1u);
    while (d == b || !(g->dom[b] >> d & 1u)) {
        if (d == 0) return cfg_rand(CFG_CONSTS);
        --d;
    }
    return value[d];
}

static void cfg_random_graph(CfgGraph *g) {
    memset(g, 0, sizeof *g);
    g->bbs = 2u + cfg_rand(CFG_MAX_BBS - 1u);
    uint32_t near = 1u + cfg_rand(6);
    g->dom[0] = 1u;
    for (uint32_t b = 0; b < g->bbs; ++b) {
        if (b) {
            g->dom[b] = g->pred[b] ? UINT32_MAX : 0u;
            for (uint32_t p = 0; p < b; ++p)
                if (g->pred[b] >> p & 1u) g->dom[b] &= g->dom[p];
            if (g->pred[b]) g->dom[b] |= 1u << b;
        }
        if (b + 1u == g->bbs) return;
        uint32_t kind = cfg_rand(5);
        g->is_switch[b] = kind == 4u;
        g->succs[b] = kind < 1u ? 1u : kind < 4u ? 2u : 2u + cfg_rand(CFG_MAX_CASES);
        for (uint32_t k = 0; k < g->succs[b]; ++k) {
            uint32_t s = b + 1u + cfg_rand(near);
            g->succ[b][k] = s < g->bbs ? s : g->bbs - 1u;
            if (k && g->is_switch[b]) g->vals[b][k - 1u] = k - 1u;
        }
        if (!g->pred[b] && b) continue; // nothing reaches it
        for (uint32_t k = 0; k < g->succs[b]; ++k) g->pred[g->succ[b][k]] |= 1u << b;
    }
}

// Each block computes a value from its phi or from what dominates it; the last one stores its own.
static void cfg_module(AirBcModule *mod, const CfgGraph *g) {
    memset(mod, 0, sizeof *mod);
    mod->type_count = 4;
    mod->types = calloc(mod->type_count, sizeof *mod->types);
    mod->types[0].kind = AIR_TY_FLOAT;
    mod->types[1] = (AirType){.kind = AIR_TY_INT, .bits = 32};
    mod->types[2] = (AirType){.kind = AIR_TY_INT, .bits = 1};
    mod->types[3] = (AirType){.kind = AIR_TY_PTR, .bits = 1};
    mod->const_count = CFG_CONSTS;
    mod->consts = calloc(CFG_CONSTS, sizeof *mod->consts);
    for (uint32_t c = 0; c < CFG_CONSTS; ++c) mod->consts[c] = (AirConst){.type_idx = 1, .bits = c};
    mod->func_arg_count = 1;
    mod->param_types[0] = 3;
    mod->num_bbs = g->bbs;
    // No bindings: a kernel that lists them does not store (refactor/90-known-defects.md).
    mod->insts = calloc((size_t)g->bbs * 10u, sizeof *mod->insts);
    uint32_t value[CFG_MAX_BBS] = {0};
    for (uint32_t b = 0; b < g->bbs; ++b) {
        uint32_t in;
        AirInst *ins;
        if (b == 0) {
            ins = cfg_add(mod, AIR_OP_GEP, 0, 3, b);
            cfg_ops(ins, 2, CFG_ARG, 1, 0);
            ins = cfg_add(mod, AIR_OP_LOAD, 0, 0, b);
            cfg_ops(ins, 1, ins->ssa_id - 1u, 0, 0);
            ins = cfg_add(mod, AIR_OP_CAST, 3, 1, b);
            cfg_ops(ins, 1, ins->ssa_id - 1u, 0, 0);
            in = ins->ssa_id;
        } else if (g->pred[b] & (g->pred[b] - 1u)) {
            ins = cfg_add(mod, AIR_OP_PHI, 0, 1, b);
            ins->phi_vals = calloc(CFG_MAX_BBS, sizeof(uint32_t));
            ins->phi_bbs = calloc(CFG_MAX_BBS, sizeof(uint32_t));
            for (uint32_t p = 0; p < b; ++p) {
                if (!(g->pred[b] >> p & 1u)) continue;
                ins->phi_vals[ins->phi_count] = cfg_rand(4) ? value[p] : cfg_pick(g, value, p);
                ins->phi_bbs[ins->phi_count++] = p;
            }
            in = ins->ssa_id;
        } else {
            in = cfg_pick(g, value, b);
        }
        uint32_t with = cfg_pick(g, value, b);
        ins = cfg_add(mod, AIR_OP_BINOP, 2, 1, b); // * 3 + 7 + another value, below 2^16
        cfg_ops(ins, 2, in, 3, 0);
        ins = cfg_add(mod, AIR_OP_BINOP, 0, 1, b);
        cfg_ops(ins, 2, ins->ssa_id - 1u, with, 0);
        ins = cfg_add(mod, AIR_OP_BINOP, 0, 1, b);
        cfg_ops(ins, 2, ins->ssa_id - 1u, 7u + b, 0);
        ins = cfg_add(mod, AIR_OP_BINOP, 5, 1, b);
        cfg_ops(ins, 2, ins->ssa_id - 1u, 37, 0);
        value[b] = ins->ssa_id;
        if (b + 1u == g->bbs) {
            ins = cfg_add(mod, AIR_OP_CAST, 5, 0, b);
            cfg_ops(ins, 1, value[b], 0, 0);
            ins = cfg_add(mod, AIR_OP_GEP, 0, 3, b);
            cfg_ops(ins, 2, CFG_ARG, 2, 0);
            ins = cfg_add(mod, AIR_OP_STORE, 0, 0, b);
            cfg_ops(ins, 2, ins->ssa_id - 1u, ins->ssa_id - 2u, 0);
            cfg_add(mod, AIR_OP_RET, 0, 0, b);
        } else if (g->is_switch[b]) {
            uint32_t cases = g->succs[b] - 1u;
            ins = cfg_add(mod, AIR_OP_BINOP, 5, 1, b);
            cfg_ops(ins, 2, value[b], cases + 1u, 0);
            ins = cfg_add(mod, AIR_OP_SWITCH, 0, 1, b);
            cfg_ops(ins, 2, ins->ssa_id - 1u, g->succ[b][0], 0);
            ins->switch_count = cases;
            ins->switch_vals = calloc(cases, sizeof(uint32_t));
            ins->switch_bbs = calloc(cases, sizeof(uint32_t));
            memcpy(ins->switch_vals, g->vals[b], cases * sizeof(uint32_t));
            memcpy(ins->switch_bbs, &g->succ[b][1], cases * sizeof(uint32_t));
        } else if (g->succs[b] == 2u) {
            ins = cfg_add(mod, AIR_OP_CMP, 36, 2, b); // unsigned <
            cfg_ops(ins, 2, value[b], 10u + cfg_rand(16), 0);
            ins = cfg_add(mod, AIR_OP_BR, 0, 0, b);
            cfg_ops(ins, 3, g->succ[b][0], g->succ[b][1], ins->ssa_id - 1u);
        } else {
            ins = cfg_add(mod, AIR_OP_BR, 0, 0, b);
            cfg_ops(ins, 1, g->succ[b][0], 0, 0);
        }
    }
}

// What the module stores, read from the AIR.
static float cfg_run_air(const AirBcModule *mod, float input) {
    uint32_t *v = calloc(CFG_ARG + 1u + mod->inst_count, sizeof *v);
    for (uint32_t c = 0; c < CFG_CONSTS; ++c) v[c] = c;
    uint32_t bb = 0, from = 0;
    float result = -1.0f;
    for (size_t i = 0; i < mod->inst_count; ++i) {
        const AirInst *ins = &mod->insts[i];
        if (ins->bb_idx != bb) continue;
        uint32_t to = UINT32_MAX, a = ins->ops[0], b = ins->ops[1];
        switch (ins->op) {
        case AIR_OP_CAST: v[ins->ssa_id] = ins->subop == 3 ? (uint32_t)input : v[a]; break;
        case AIR_OP_BINOP:
            v[ins->ssa_id] = ins->subop == 2 ? v[a] * v[b] : ins->subop == 5 ? v[a] % v[b] : v[a] + v[b];
            break;
        case AIR_OP_CMP: v[ins->ssa_id] = v[a] < v[b]; break;
        case AIR_OP_PHI:
            for (uint32_t k = 0; k < ins->phi_count; ++k)
                if (ins->phi_bbs[k] == from) v[ins->ssa_id] = v[ins->phi_vals[k]];
            break;
        case AIR_OP_STORE: result = (float)v[b]; break;
        case AIR_OP_BR: to = ins->op_count == 1 || v[ins->ops[2]] ? a : b; break;
        case AIR_OP_SWITCH:
            to = b;
            for (uint32_t k = 0; k < ins->switch_count; ++k)
                if (ins->switch_vals[k] == v[a]) to = ins->switch_bbs[k];
            break;
        default: break;
        }
        if (to != UINT32_MAX) {
            from = bb;
            bb = to;
        }
    }
    free(v);
    return result;
}

// An id of the module, below its bound.
static uint32_t spv_id(uint32_t id, uint32_t bound) {
    if (id >= bound) {
        printf("  the module names id %u of %u\n", id, bound);
        exit(1);
    }
    return id;
}

static uint32_t spv_use(const uint32_t *v, const uint8_t *have, uint32_t id, int *bad) {
    if (!have[id]) *bad = 1;
    return v[id];
}

// What the SPIR-V stores into the buffer. A value read before it was made fails, as does an
// instruction this does not know that a value depends on.
static int cfg_run_spirv(const AirSpirvModule *spv, float input, float *result) {
    const uint32_t *w = spv->words;
    uint32_t bound = w[3];
    uint32_t *v = calloc(bound, sizeof *v), *mem = calloc(bound, sizeof *mem);
    size_t *label = calloc(bound, sizeof *label);
    uint8_t *have = calloc(bound, 1), *buffer = calloc(bound, 1); // have: 1 a value, 2 a pointer of a function
    int bad = 0;
    unsigned steps = 0;
    size_t i = 5, entry = 0;
    for (; i < spv->word_count; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffffu;
        if (op == 43 || op == 50) { v[spv_id(w[i + 2], bound)] = w[i + 3]; have[spv_id(w[i + 2], bound)] = 1; }
        else if (op == 41 || op == 42 || op == 48 || op == 49) { v[spv_id(w[i + 2], bound)] = op == 41 || op == 48; have[spv_id(w[i + 2], bound)] = 1; }
        else if (op == 44 || op == 46 || op == 51) have[spv_id(w[i + 2], bound)] = 1;
        else if (op == 59 && !entry) buffer[spv_id(w[i + 2], bound)] = w[i + 3] == 12 || w[i + 3] == 2; // StorageBuffer, Uniform
        else if (op == 54 && !entry) entry = i;
        else if (op == 248) label[spv_id(w[i + 1], bound)] = i;
    }
    for (i = entry; !bad;) {
        const uint32_t *o = &w[i];
        uint32_t op = o[0] & 0xffffu;
        size_t next = i + (o[0] >> 16);
#define ID(n) spv_id(o[n], bound)
#define USE(n) spv_use(v, have, ID(n), &bad)
#define DEF(x) do { uint32_t made = (x); v[ID(2)] = made; have[ID(2)] = 1; } while (0)
        float f;
        if (++steps > 100000u) { bad = 1; break; }
        switch (op) {
        case 59: have[ID(2)] = 2; break;
        case 65: have[ID(2)] = 1; buffer[ID(2)] = buffer[ID(3)]; break;
        case 61:
            if (buffer[ID(3)]) { memcpy(&v[ID(2)], &input, 4); have[ID(2)] = 1; }
            else if (have[ID(3)] == 2) DEF(mem[ID(3)]);
            else { v[ID(2)] = 0; have[ID(2)] = 1; } // a built-in or the push constants, all zero
            break;
        case 62:
            if (buffer[ID(1)]) { uint32_t x = USE(2); memcpy(result, &x, 4); }
            else mem[ID(1)] = USE(2);
            break;
        case 109: { uint32_t x = USE(3); memcpy(&f, &x, 4); DEF((uint32_t)f); break; }
        case 112: { f = (float)USE(3); uint32_t x; memcpy(&x, &f, 4); DEF(x); break; }
        case 124: DEF(USE(3)); break;
        case 128: DEF(USE(3) + USE(4)); break;
        case 132: DEF(USE(3) * USE(4)); break;
        case 137: { uint32_t y = USE(4); DEF(y ? USE(3) % y : 0u); break; }
        case 169: { uint32_t c = USE(3), x = USE(4), y = USE(5); DEF(c ? x : y); break; }
        case 170: DEF(USE(3) == USE(4)); break;
        case 171: DEF(USE(3) != USE(4)); break;
        case 176: DEF(USE(3) < USE(4)); break;
        case 194: DEF(USE(3) >> (USE(4) & 31u)); break;
        case 199: DEF(USE(3) & USE(4)); break;
        case 249: next = label[ID(1)]; break;
        case 250: next = label[USE(1) ? ID(2) : ID(3)]; break;
        case 251: {
            uint32_t x = USE(1);
            next = label[ID(2)];
            for (uint32_t k = 3; k + 1u < o[0] >> 16; k += 2)
                if (o[k] == x) next = label[ID(k + 1u)];
            break;
        }
        case 253: goto done;
        default: break;
        }
#undef ID
#undef USE
#undef DEF
        if (!next) bad = 1;
        i = next;
    }
done:
    free(v); free(mem); free(label); free(have); free(buffer);
    return bad;
}

// SPIR-V's rules for the cases of a switch (2.11.1, "Structured Control-flow Rules"): one branches to at
// most one other, at most one branches to it, and it comes right after in the list of targets. And of
// selections in general: a block that is neither a merge block nor a case is entered from one place.
static int cfg_structure_rules(const AirSpirvModule *spv) {
    const uint32_t *w = spv->words;
    uint32_t bound = w[3];
    size_t *label = calloc(bound, sizeof *label);
    uint32_t *stack = malloc((bound + 1u) * sizeof *stack);
    uint32_t *seen = calloc(bound, sizeof *seen);
    uint32_t *entries = calloc(bound, sizeof *entries);
    uint8_t *shared = calloc(bound, 1); // a merge block or a case
    uint32_t round = 0, merge = 0;
    int bad = 0;
    for (size_t i = 5; i < spv->word_count; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffffu;
        if (op == 248) label[w[i + 1]] = i;
        else if (op == 247) shared[w[i + 1]] = 1;
        else if (op == 249) ++entries[w[i + 1]];
        else if (op == 250) { ++entries[w[i + 2]]; ++entries[w[i + 3]]; }
        else if (op == 251)
            for (uint32_t k = 2; k < w[i] >> 16; k += 2) shared[w[i + k]] = 1;
    }
    for (uint32_t id = 0; id < bound; ++id)
        if (label[id] && !shared[id] && entries[id] > 1u) bad = 1;
    for (size_t i = 5; i < spv->word_count; i += w[i] >> 16) {
        uint32_t op = w[i] & 0xffffu;
        if (op == 247) merge = w[i + 1];
        if (op != 251) continue;
        uint32_t cases[CFG_MAX_BBS * CFG_MAX_BBS + 1], n = 0, into[CFG_MAX_BBS * CFG_MAX_BBS + 1] = {0};
        for (uint32_t k = 2; k < w[i] >> 16; k += 2) { // the default, then the targets, each once
            uint32_t at = 0;
            while (at < n && cases[at] != w[i + k]) ++at;
            if (at == n && n < CFG_MAX_BBS * CFG_MAX_BBS) cases[n++] = w[i + k];
        }
        for (uint32_t c = 0; c < n; ++c) {
            uint32_t depth = 0, falls = UINT32_MAX;
            if (cases[c] == merge) continue;
            ++round;
            stack[depth++] = cases[c];
            seen[cases[c]] = round;
            while (depth) {
                size_t at = label[stack[--depth]];
                for (;; at += w[at] >> 16) {
                    uint32_t t = w[at] & 0xffffu, first = t == 249 ? 1u : 2u, step = t == 251 ? 2u : 1u;
                    if (t < 249 || t > 253) continue;
                    if (t <= 251)
                        for (uint32_t k = first; k < w[at] >> 16; k += step) {
                            uint32_t to = w[at + k], other = 0;
                            while (other < n && cases[other] != to) ++other;
                            if (to == merge || seen[to] == round) continue;
                            seen[to] = round;
                            if (other == n) stack[depth++] = to;
                            else if (falls != UINT32_MAX) bad = 1; // two others
                            else falls = other;
                        }
                    break;
                }
            }
            if (falls == UINT32_MAX) continue;
            if (into[falls]++) bad = 1;
            // The default (0) may stand anywhere; two targets must be neighbours.
            if (c && falls && falls != c + 1u) bad = 1;
        }
    }
    free(label); free(stack); free(seen); free(entries); free(shared);
    return bad;
}

static void test_random_cfg(unsigned rounds, uint64_t seed, const char *keep) {
    unsigned structured = 0, wrong = 0, invalid = 0;
    for (unsigned r = 0; r < rounds; ++r) {
        CfgGraph g;
        AirBcModule mod;
        AirSpirvModule spv;
        cfg_rng = seed + r * UINT64_C(0x9e3779b97f4a7c15);
        cfg_random_graph(&g);
        cfg_module(&mod, &g);
        CHECK_EQ(air_spirv_emit(&spv, &mod, AIR_FUNC_KERNEL, "random_cfg"), 0);
        CHECK_EQ(air_spirv_validate_basic(spv.words, spv.word_count), 0);
        for (uint32_t in = 0; in < 12; ++in) {
            float want = cfg_run_air(&mod, (float)in), got = -2.0f;
            if (cfg_run_spirv(&spv, (float)in, &got) || got != want) {
                if (!wrong++) printf("  random cfg %u: input %u gives %g, not %g\n", r, in, (double)got, (double)want);
                break;
            }
        }
        if (cfg_structure_rules(&spv) && !invalid++) printf("  random cfg %u: breaks SPIR-V's rules of structure\n", r);
        // The dispatch on a variable tests it before each block: the structured form has no such test.
        size_t selections = 0, blocks = 0;
        for (size_t i = 5; i < spv.word_count; i += spv.words[i] >> 16) {
            uint32_t op = spv.words[i] & 0xffffu;
            selections += op == 247;
            blocks += g.succs[blocks < g.bbs ? blocks : 0] > 0 && op == 248;
        }
        structured += selections < g.bbs;
        if (keep) {
            char path[512];
            snprintf(path, sizeof path, "%s/%u.spv", keep, r);
            FILE *f = fopen(path, "wb");
            if (f) {
                (void)fwrite(spv.words, 4, spv.word_count, f);
                (void)fclose(f);
            }
        }
        air_spirv_destroy(&spv);
        air_bc_destroy(&mod);
    }
    printf("  random cfg: %u graphs, %u structured, %u wrong, %u with an invalid structure\n", rounds, structured, wrong, invalid);
    CHECK(structured > rounds / 2u);
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(invalid, 0u);
}

int main(int argc, char **argv) {
    test_malformed_inputs();
    test_synthetic_air_to_spirv();
    test_cfg_ssbo_and_vector_lowering();
    // Arguments: how many graphs, the seed, a directory for their SPIR-V (for spirv-val).
    test_random_cfg(argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 20000u, argc > 2 ? strtoull(argv[2], NULL, 0) : 1u,
                    argc > 3 ? argv[3] : NULL);
    test_system_metallib(
        "QuartzCore (CARenderer)",
        "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib",
        100);
    test_system_metallib(
        "RenderBox (SwiftUI)",
        "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib",
        50);
    test_system_metallib(
        "SceneKit (Chess)",
        "/System/Library/Frameworks/SceneKit.framework/Versions/A/Resources/default.metallib",
        200);
    return check_result();
}
