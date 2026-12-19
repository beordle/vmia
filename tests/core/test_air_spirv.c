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
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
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

int main(void) {
    test_malformed_inputs();
    test_synthetic_air_to_spirv();
    test_system_metallib(
        "QuartzCore (CARenderer)",
        "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib",
        100);
    test_system_metallib(
        "SceneKit (Chess)",
        "/System/Library/Frameworks/SceneKit.framework/Versions/A/Resources/default.metallib",
        200);
    return check_result();
}
