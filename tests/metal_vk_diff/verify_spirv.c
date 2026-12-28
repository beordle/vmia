#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/gpu/air_spirv.h"
#include "host/vulkan/air_llvm.h"

static const char *stage_name(AirFuncType t) {
    if (t == AIR_FUNC_VERTEX) return "vert";
    if (t == AIR_FUNC_FRAGMENT) return "frag";
    if (t == AIR_FUNC_KERNEL) return "comp";
    return "other";
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <shaders.metallib> <out_dir> [--route a|b]\n", argv[0]);
        return 2;
    }
    const char *mtlb_path = argv[1];
    const char *out_dir = argv[2];
    int route = 0; // 0 = auto (b if libLLVM available else a), 1 = route_a, 2 = route_b
    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--route") == 0 && i + 1 < argc) {
            ++i;
            if (strcmp(argv[i], "a") == 0) route = 1;
            else if (strcmp(argv[i], "b") == 0) route = 2;
        }
    }
    if (route == 0) route = air_llvm_available() ? 2 : 1;
    if (route == 2 && !air_llvm_available()) {
        fprintf(stderr, "verify_spirv: --route b requested but host libLLVM is unavailable\n");
        return 3;
    }

    FILE *f = fopen(mtlb_path, "rb");
    if (!f) {
        perror("fopen metallib");
        return 1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        (void)fclose(f);
        return 1;
    }
    long flen = ftell(f);
    if (flen <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        (void)fclose(f);
        return 1;
    }
    size_t len = (size_t)flen;
    uint8_t *buf = malloc(len);
    if (!buf || fread(buf, 1, len, f) != len) {
        free(buf);
        (void)fclose(f);
        return 1;
    }
    (void)fclose(f);

    AirMtlb lib;
    if (air_mtlb_parse(&lib, buf, len, 0) != 0) {
        fprintf(stderr, "verify_spirv: failed to parse metallib %s\n", mtlb_path);
        free(buf);
        return 1;
    }

    size_t ok = 0, fail = 0, val_fail = 0, fb_fail = 0;
    printf("ROUTE\t%s\n", route == 2 ? "route_b" : "route_a");
    for (size_t i = 0; i < lib.func_count; ++i) {
        const AirMtlbFunction *fn = &lib.funcs[i];
        if (!fn->name || (fn->type != AIR_FUNC_VERTEX && fn->type != AIR_FUNC_FRAGMENT &&
                          fn->type != AIR_FUNC_KERNEL)) {
            continue;
        }
        AirSpirvModule spv;
        memset(&spv, 0, sizeof(spv));
        int rc = (route == 2)
                     ? air_llvm_mtlb_translate_to_spirv_linked(&lib, fn->name, NULL, NULL, NULL, 0, NULL, 0, &spv)
                     : air_mtlb_translate_to_spirv(&lib, fn->name, &spv);
        if (rc != 0 || !spv.words || spv.word_count == 0) {
            fprintf(stderr, "FAIL translate: %s (rc=%d)\n", fn->name, rc);
            fail++;
            air_spirv_destroy(&spv);
            continue;
        }
        int vrc = air_spirv_validate_basic(spv.words, spv.word_count);
        if (vrc != 0) {
            fprintf(stderr, "FAIL validate_basic: %s (rc=%d)\n", fn->name, vrc);
            val_fail++;
        }
        if (spv.fallback_intrinsics != 0) {
            fprintf(stderr, "FAIL fallback_intrinsics: %s (count=%u)\n", fn->name, spv.fallback_intrinsics);
            fb_fail++;
        }
        char path[512];
        if (snprintf(path, sizeof(path), "%s/%s.spv", out_dir, fn->name) < (int)sizeof(path)) {
            FILE *of = fopen(path, "wb");
            if (of) {
                (void)fwrite(spv.words, sizeof(uint32_t), spv.word_count, of);
                (void)fclose(of);
            }
        }
        printf("FN\t%s\t%s\t%zu\t%u\t%u\n", fn->name, stage_name(fn->type),
               spv.word_count, spv.lowered_intrinsics, spv.fallback_intrinsics);
        ok++;
        air_spirv_destroy(&spv);
    }

    air_mtlb_destroy(&lib);
    free(buf);
    fprintf(stderr, "verify_spirv (%s): ok=%zu fail=%zu val_fail=%zu fb_fail=%zu\n",
            route == 2 ? "route_b" : "route_a", ok, fail, val_fail, fb_fail);
    return (fail || val_fail || fb_fail) ? 1 : 0;
}
