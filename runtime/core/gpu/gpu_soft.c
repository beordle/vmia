#include "core/gpu/air_spirv.h"
#include "core/gpu/gpu.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint64_t fence_seq;
} SoftGpuCtx;

typedef struct {
    uint8_t *data;
    uint64_t length;
    int owned;
} SoftBuffer;

typedef struct {
    uint8_t *pixels;
    uint32_t width, height, depth;
    uint32_t pixel_format;
    uint32_t bytes_per_pixel;
    uint32_t bytes_per_row;
    uint64_t size;
    int owned;
} SoftTexture;

typedef struct {
    _Atomic uint64_t value;
} SoftEvent;

typedef struct {
    uint32_t dummy;
} SoftOpaque;

typedef struct {
    AirMtlb mtlb;
    int has_mtlb;
} SoftLibrary;

typedef struct {
    AirSpirvModule spv;
    int has_spv;
    AirFuncType stage;
} SoftFunction;

static uint32_t soft_bpp(uint32_t mtl_fmt) {
    switch (mtl_fmt) {
    case 1:   // A8Unorm
    case 10:  // R8Unorm
    case 11:  // R8Unorm_sRGB
    case 12:  // R8Snorm
    case 13:  // R8Uint
    case 14:  // R8Sint
        return 1;
    case 20:  // R16Unorm
    case 22:  // R16Snorm
    case 23:  // R16Uint
    case 24:  // R16Sint
    case 25:  // R16Float
    case 30:  // RG8Unorm
    case 31:  // RG8Unorm_sRGB
    case 32:  // RG8Snorm
    case 33:  // RG8Uint
    case 34:  // RG8Sint
    case 40:  // B5G6R5Unorm
    case 41:  // A1BGR5Unorm
    case 42:  // ABGR4Unorm
    case 43:  // BGR5A1Unorm
        return 2;
    case 110: // RG32Uint
    case 111: // RG32Sint
    case 112: // RG32Float
    case 113: // RGBA16Unorm
    case 114: // RGBA16Snorm
    case 115: // RGBA16Uint
    case 116: // RGBA16Sint
    case 117: // RGBA16Float
        return 8;
    case 123: // RGBA32Uint
    case 124: // RGBA32Sint
    case 125: // RGBA32Float
        return 16;
    default:
        return 4; // BGRA8 / RGBA8 / R32Float / RGB10A2 / Depth32Float
    }
}

static uint8_t clamp_u8(double v) {
    if (v <= 0.0) return 0;
    if (v >= 1.0) return 255;
    return (uint8_t)(v * 255.0 + 0.5);
}

static void *soft_context_create(void) {
    SoftGpuCtx *c = calloc(1, sizeof(*c));
    return c;
}

static void soft_context_destroy(void *ctx) {
    free(ctx);
}

static void soft_get_caps(void *ctx, VmiaGpuCaps *caps) {
    (void)ctx;
    if (!caps) return;
    memset(caps, 0, sizeof(*caps));
    caps->protocol_version = VMIA_GPU_PROTOCOL_VERSION;
    caps->flags = 3u; // has_host_backend | unified_memory
    caps->max_buffer_length = 256ull * 1024ull * 1024ull;
    caps->max_texture_dimension_2d = 16384u;
    caps->max_threads_per_threadgroup = 1024u;
    caps->recommended_max_working_set_size = 1024ull * 1024ull * 1024ull;
    caps->registry_id = 0x564D494100000001ull;
    snprintf(caps->name, sizeof(caps->name), "VMIA Software Metal (Portable)");
}

static void *soft_buffer_create(void *ctx, void *shared_host_va, uint64_t length, uint32_t options) {
    (void)ctx;
    (void)options;
    SoftBuffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->length = length;
    if (shared_host_va) {
        b->data = (uint8_t *)shared_host_va;
        b->owned = 0;
    } else if (length > 0 && length <= 256ull * 1024ull * 1024ull) {
        b->data = calloc(1, (size_t)length);
        if (!b->data) {
            free(b);
            return NULL;
        }
        b->owned = 1;
    }
    return b;
}

static void *soft_texture_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *desc,
                                 void *shared_pixels_host_va) {
    (void)ctx;
    if (!desc) return NULL;
    uint32_t w = desc->width ? desc->width : 1u;
    uint32_t h = desc->height ? desc->height : 1u;
    uint32_t d = desc->depth ? desc->depth : 1u;
    uint32_t bpp = soft_bpp(desc->pixel_format);
    uint32_t bpr = desc->bytes_per_row ? desc->bytes_per_row : w * bpp;
    uint64_t total = (uint64_t)bpr * (uint64_t)h * (uint64_t)d;
    if (desc->pixels_size > total) total = desc->pixels_size;
    SoftTexture *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->width = w;
    t->height = h;
    t->depth = d;
    t->pixel_format = desc->pixel_format;
    t->bytes_per_pixel = bpp;
    t->bytes_per_row = bpr;
    t->size = total;
    if (shared_pixels_host_va) {
        t->pixels = (uint8_t *)shared_pixels_host_va;
        t->owned = 0;
    } else if (desc->backing_buffer && gctx) {
        SoftBuffer *sb = kernel_gpu_lookup(gctx, desc->backing_buffer, VMIA_GPU_OBJ_BUFFER);
        if (sb && sb->data && desc->buffer_offset + total <= sb->length) {
            t->pixels = sb->data + desc->buffer_offset;
            t->owned = 0;
        }
    } else if (desc->parent_texture && gctx) {
        SoftTexture *pt = kernel_gpu_lookup(gctx, desc->parent_texture, VMIA_GPU_OBJ_TEXTURE);
        if (pt && pt->pixels) {
            t->pixels = pt->pixels;
            t->size = pt->size;
            t->owned = 0;
        }
    }
    if (!t->pixels && total > 0 && total <= 256ull * 1024ull * 1024ull) {
        t->pixels = calloc(1, (size_t)total);
        if (!t->pixels) {
            free(t);
            return NULL;
        }
        t->owned = 1;
    }
    return t;
}

static void *soft_opaque_new(void) {
    return calloc(1, sizeof(SoftOpaque));
}

static void *soft_library_create(void *ctx, const void *data, size_t size, int is_source) {
    (void)ctx;
    SoftLibrary *lib = calloc(1, sizeof(*lib));
    if (!lib) return NULL;
    if (!is_source && data && size >= 0x58) {
        if (air_mtlb_parse(&lib->mtlb, data, size, 1) == 0) {
            lib->has_mtlb = 1;
        }
    }
    return lib;
}

static void *soft_library_create_opts(void *ctx, const void *data, size_t size, int is_source,
                                      uint32_t language_version, uint32_t compile_flags) {
    (void)language_version;
    (void)compile_flags;
    return soft_library_create(ctx, data, size, is_source);
}

static int soft_library_get_functions(void *ctx, void *lib_obj, char *out_buf, size_t out_cap, size_t *out_len) {
    (void)ctx;
    SoftLibrary *lib = (SoftLibrary *)lib_obj;
    if (!lib || !lib->has_mtlb || !out_buf || out_cap == 0) {
        if (out_len) *out_len = 0;
        return 0;
    }
    size_t pos = 0;
    for (size_t i = 0; i < lib->mtlb.func_count; ++i) {
        const char *name = lib->mtlb.funcs[i].name;
        if (!name) continue;
        size_t nlen = strlen(name);
        if (pos + nlen + 1 > out_cap) break;
        memcpy(out_buf + pos, name, nlen + 1);
        pos += nlen + 1;
    }
    if (out_len) *out_len = pos;
    return 0;
}

static uint32_t soft_air_to_mtl_type(AirFuncType t) {
    switch (t) {
    case AIR_FUNC_VERTEX: return 1u;   // MTLFunctionTypeVertex
    case AIR_FUNC_FRAGMENT: return 2u; // MTLFunctionTypeFragment
    case AIR_FUNC_KERNEL: return 3u;   // MTLFunctionTypeKernel
    case AIR_FUNC_VISIBLE: return 5u;  // MTLFunctionTypeVisible
    case AIR_FUNC_INTERSECTION: return 6u;
    case AIR_FUNC_MESH: return 7u;
    case AIR_FUNC_OBJECT: return 8u;
    default: return 1u;
    }
}

static uint32_t soft_get_function_type(void *ctx, void *lib_obj, const char *name) {
    (void)ctx;
    SoftLibrary *lib = (SoftLibrary *)lib_obj;
    if (lib && lib->has_mtlb && name) {
        const AirMtlbFunction *fn = air_mtlb_find(&lib->mtlb, name);
        if (fn) return soft_air_to_mtl_type(fn->type);
    }
    if (!name) return 1u;
    if (strstr(name, "frag") || strstr(name, "Frag") || strstr(name, "fs_")) return 2u; // MTLFunctionTypeFragment
    if (strstr(name, "comp") || strstr(name, "kern") || strstr(name, "cs_")) return 3u; // MTLFunctionTypeKernel
    return 1u; // MTLFunctionTypeVertex
}

static void *soft_function_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuFunctionDesc *desc,
                                  size_t desc_bytes, uint32_t *out_func_type) {
    (void)desc_bytes;
    SoftLibrary *lib = (gctx && desc)
                           ? (SoftLibrary *)kernel_gpu_lookup(gctx, desc->library, VMIA_GPU_OBJ_LIBRARY)
                           : NULL;
    SoftFunction *fn = calloc(1, sizeof(*fn));
    if (!fn) return NULL;
    uint32_t mtl_type = soft_get_function_type(ctx, lib, desc ? desc->name : NULL);
    if (out_func_type) *out_func_type = mtl_type;
    if (lib && lib->has_mtlb && desc && desc->name[0]) {
        if (air_mtlb_translate_to_spirv(&lib->mtlb, desc->name, &fn->spv) == 0) {
            fn->has_spv = 1;
            fn->stage = fn->spv.stage;
        }
    }
    return fn;
}

static void *soft_render_pipeline_create(void *ctx, const KernelGpuContext *gctx,
                                         const VmiaGpuRenderPipelineDesc *desc) {
    (void)ctx;
    (void)gctx;
    (void)desc;
    return soft_opaque_new();
}

static void *soft_tile_pipeline_create(void *ctx, const KernelGpuContext *gctx,
                                       const VmiaGpuTilePipelineDesc *desc, VmiaGpuPipelineInfo *out_info) {
    (void)ctx;
    (void)gctx;
    (void)desc;
    if (out_info) {
        out_info->max_total_threads = 256;
        out_info->thread_execution_width = 32;
        out_info->static_tg_mem_or_imageblock = 0;
        out_info->reserved = 0;
    }
    return soft_opaque_new();
}

static void *soft_compute_pipeline_create(void *ctx, const KernelGpuContext *gctx,
                                          const VmiaGpuComputePipelineDesc *desc) {
    (void)ctx;
    (void)gctx;
    (void)desc;
    return soft_opaque_new();
}

static void soft_pipeline_get_info(void *ctx, uint32_t kind, void *pso_obj, VmiaGpuPipelineInfo *out_info) {
    (void)ctx;
    (void)kind;
    (void)pso_obj;
    if (!out_info) return;
    out_info->max_total_threads = 256;
    out_info->thread_execution_width = 32;
    out_info->static_tg_mem_or_imageblock = 0;
    out_info->reserved = 0;
}

static void *soft_sampler_create(void *ctx, const VmiaGpuSamplerDesc *desc) {
    (void)ctx;
    (void)desc;
    return soft_opaque_new();
}

static void *soft_depth_stencil_create(void *ctx, const VmiaGpuDepthStencilDesc *desc) {
    (void)ctx;
    (void)desc;
    return soft_opaque_new();
}

static void *soft_fence_create(void *ctx) {
    (void)ctx;
    return soft_opaque_new();
}

static void *soft_event_create(void *ctx, int is_shared) {
    (void)ctx;
    (void)is_shared;
    SoftEvent *ev = calloc(1, sizeof(*ev));
    if (ev) atomic_init(&ev->value, 0);
    return ev;
}

static int soft_event_op(void *ctx, void *event_obj, uint32_t op_kind, uint64_t value,
                         uint64_t timeout_ms, uint64_t *out_val) {
    (void)ctx;
    (void)timeout_ms;
    SoftEvent *ev = (SoftEvent *)event_obj;
    if (!ev) return -1;
    if (op_kind == 0) {
        uint64_t cur = atomic_load(&ev->value);
        if (out_val) *out_val = cur;
        return 0;
    }
    if (op_kind == 1) {
        atomic_store(&ev->value, value);
        if (out_val) *out_val = value;
        return 0;
    }
    // Wait: synchronous software execution completes immediately.
    uint64_t cur = atomic_load(&ev->value);
    if (cur < value) atomic_store(&ev->value, value);
    if (out_val) *out_val = atomic_load(&ev->value);
    return 0;
}

static void *soft_vft_create(void *ctx, const KernelGpuContext *gctx, uint32_t pso_handle,
                             uint32_t pso_kind, uint32_t func_count) {
    (void)ctx;
    (void)gctx;
    (void)pso_handle;
    (void)pso_kind;
    (void)func_count;
    return soft_opaque_new();
}

static void *soft_func_handle_get(void *ctx, const KernelGpuContext *gctx, uint32_t pso_handle,
                                  uint32_t pso_kind, uint32_t fn_handle) {
    (void)ctx;
    (void)gctx;
    (void)pso_handle;
    (void)pso_kind;
    (void)fn_handle;
    return soft_opaque_new();
}

static int soft_vft_set_func(void *ctx, const KernelGpuContext *gctx, uint32_t vft_handle,
                             uint32_t fh_handle, uint32_t index) {
    (void)ctx;
    (void)gctx;
    (void)vft_handle;
    (void)fh_handle;
    (void)index;
    return 0;
}

static void *soft_icb_create(void *ctx, const VmiaGpuIcbDesc *desc) {
    (void)ctx;
    (void)desc;
    return soft_opaque_new();
}

static void soft_object_destroy(void *ctx, uint32_t kind, void *backend_obj) {
    (void)ctx;
    if (!backend_obj) return;
    if (kind == VMIA_GPU_OBJ_BUFFER) {
        SoftBuffer *b = (SoftBuffer *)backend_obj;
        if (b->owned) free(b->data);
        free(b);
    } else if (kind == VMIA_GPU_OBJ_TEXTURE) {
        SoftTexture *t = (SoftTexture *)backend_obj;
        if (t->owned) free(t->pixels);
        free(t);
    } else if (kind == VMIA_GPU_OBJ_LIBRARY) {
        SoftLibrary *lib = (SoftLibrary *)backend_obj;
        if (lib->has_mtlb) air_mtlb_destroy(&lib->mtlb);
        free(lib);
    } else if (kind == VMIA_GPU_OBJ_FUNCTION) {
        SoftFunction *fn = (SoftFunction *)backend_obj;
        if (fn->has_spv) air_spirv_destroy(&fn->spv);
        free(fn);
    } else {
        free(backend_obj);
    }
}

static void soft_clear_texture(SoftTexture *t, double r, double g, double b, double a) {
    if (!t || !t->pixels || !t->width || !t->height) return;
    uint8_t cr = clamp_u8(r), cg = clamp_u8(g), cb = clamp_u8(b), ca = clamp_u8(a);
    if (t->bytes_per_pixel == 4) {
        uint8_t px[4];
        // MTLPixelFormatBGRA8Unorm = 80, BGRA8Unorm_sRGB = 81
        if (t->pixel_format == 80u || t->pixel_format == 81u) {
            px[0] = cb; px[1] = cg; px[2] = cr; px[3] = ca;
        } else {
            px[0] = cr; px[1] = cg; px[2] = cb; px[3] = ca;
        }
        for (uint32_t y = 0; y < t->height; ++y) {
            uint64_t row_off = (uint64_t)y * t->bytes_per_row;
            if (row_off + (uint64_t)t->width * 4u > t->size) break;
            uint8_t *dst = t->pixels + row_off;
            for (uint32_t x = 0; x < t->width; ++x) memcpy(dst + (size_t)x * 4u, px, 4u);
        }
    } else if (t->bytes_per_pixel == 1) {
        for (uint32_t y = 0; y < t->height; ++y) {
            uint64_t row_off = (uint64_t)y * t->bytes_per_row;
            if (row_off + t->width > t->size) break;
            memset(t->pixels + row_off, ca, t->width);
        }
    }
}

static int soft_submit(void *ctx, const KernelGpuContext *gctx, const void *cmd_bytes,
                       size_t cmd_len, uint64_t *fence_out) {
    SoftGpuCtx *sc = (SoftGpuCtx *)ctx;
    const uint8_t *p = (const uint8_t *)cmd_bytes;
    size_t off = 0;
    while (p && off + sizeof(VmiaGpuCmdHeader) <= cmd_len) {
        VmiaGpuCmdHeader hdr;
        memcpy(&hdr, p + off, sizeof(hdr));
        if (hdr.size < sizeof(VmiaGpuCmdHeader) || off + hdr.size > cmd_len) break;
        if (hdr.op == VMIA_GPU_CMD_BEGIN_RENDER_PASS && hdr.size >= sizeof(VmiaGpuCmdBeginRenderPass)) {
            VmiaGpuCmdBeginRenderPass rp;
            memcpy(&rp, p + off, sizeof(rp));
            uint32_t cnt = rp.color_count < VMIA_GPU_MAX_COLOR_ATTACHMENTS ? rp.color_count : VMIA_GPU_MAX_COLOR_ATTACHMENTS;
            for (uint32_t i = 0; i < cnt; ++i) {
                if (rp.colors[i].load_action == 2u /* MTLLoadActionClear */ && rp.colors[i].texture) {
                    SoftTexture *t = kernel_gpu_lookup(gctx, rp.colors[i].texture, VMIA_GPU_OBJ_TEXTURE);
                    soft_clear_texture(t, rp.colors[i].clear_r, rp.colors[i].clear_g,
                                       rp.colors[i].clear_b, rp.colors[i].clear_a);
                }
            }
        } else if (hdr.op == VMIA_GPU_CMD_BLIT_FILL_BUF && hdr.size >= sizeof(VmiaGpuCmdBlitFillBuf)) {
            VmiaGpuCmdBlitFillBuf cmd;
            memcpy(&cmd, p + off, sizeof(cmd));
            SoftBuffer *b = kernel_gpu_lookup(gctx, cmd.buffer, VMIA_GPU_OBJ_BUFFER);
            if (b && b->data && cmd.offset <= b->length && cmd.length <= b->length - cmd.offset)
                memset(b->data + cmd.offset, (int)(cmd.value & 0xffu), (size_t)cmd.length);
        } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_BUF && hdr.size >= sizeof(VmiaGpuCmdBlitCopyBuf)) {
            VmiaGpuCmdBlitCopyBuf cmd;
            memcpy(&cmd, p + off, sizeof(cmd));
            SoftBuffer *src = kernel_gpu_lookup(gctx, cmd.src_buffer, VMIA_GPU_OBJ_BUFFER);
            SoftBuffer *dst = kernel_gpu_lookup(gctx, cmd.dst_buffer, VMIA_GPU_OBJ_BUFFER);
            if (src && dst && src->data && dst->data &&
                cmd.src_offset <= src->length && cmd.size <= src->length - cmd.src_offset &&
                cmd.dst_offset <= dst->length && cmd.size <= dst->length - cmd.dst_offset) {
                memmove(dst->data + cmd.dst_offset, src->data + cmd.src_offset, (size_t)cmd.size);
            }
        } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX && hdr.size >= sizeof(VmiaGpuCmdBlitCopyTex)) {
            VmiaGpuCmdBlitCopyTex cmd;
            memcpy(&cmd, p + off, sizeof(cmd));
            SoftTexture *src = kernel_gpu_lookup(gctx, cmd.src_texture, VMIA_GPU_OBJ_TEXTURE);
            SoftTexture *dst = kernel_gpu_lookup(gctx, cmd.dst_texture, VMIA_GPU_OBJ_TEXTURE);
            if (src && dst && src->pixels && dst->pixels && src->bytes_per_pixel == dst->bytes_per_pixel) {
                uint32_t w = cmd.width ? cmd.width : (src->width < dst->width ? src->width : dst->width);
                uint32_t h = cmd.height ? cmd.height : (src->height < dst->height ? src->height : dst->height);
                uint32_t bpp = src->bytes_per_pixel;
                for (uint32_t y = 0; y < h; ++y) {
                    if (cmd.src_y + y >= src->height || cmd.dst_y + y >= dst->height) break;
                    uint64_t so = (uint64_t)(cmd.src_y + y) * src->bytes_per_row + (uint64_t)cmd.src_x * bpp;
                    uint64_t doff = (uint64_t)(cmd.dst_y + y) * dst->bytes_per_row + (uint64_t)cmd.dst_x * bpp;
                    uint64_t row_bytes = (uint64_t)w * bpp;
                    if (so + row_bytes <= src->size && doff + row_bytes <= dst->size)
                        memcpy(dst->pixels + doff, src->pixels + so, (size_t)row_bytes);
                }
            }
        } else if ((hdr.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX || hdr.op == VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF) &&
                   hdr.size >= sizeof(VmiaGpuCmdBlitBufTex)) {
            VmiaGpuCmdBlitBufTex cmd;
            memcpy(&cmd, p + off, sizeof(cmd));
            SoftBuffer *b = kernel_gpu_lookup(gctx, cmd.buffer, VMIA_GPU_OBJ_BUFFER);
            SoftTexture *t = kernel_gpu_lookup(gctx, cmd.texture, VMIA_GPU_OBJ_TEXTURE);
            if (b && t && b->data && t->pixels) {
                uint32_t bpp = t->bytes_per_pixel;
                uint32_t sbpr = cmd.bytes_per_row ? cmd.bytes_per_row : cmd.width * bpp;
                uint64_t row_bytes = (uint64_t)cmd.width * bpp;
                for (uint32_t y = 0; y < cmd.height; ++y) {
                    if (cmd.y + y >= t->height) break;
                    uint64_t bo = cmd.buffer_offset + (uint64_t)y * sbpr;
                    uint64_t to = (uint64_t)(cmd.y + y) * t->bytes_per_row + (uint64_t)cmd.x * bpp;
                    if (bo + row_bytes <= b->length && to + row_bytes <= t->size) {
                        if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX)
                            memcpy(t->pixels + to, b->data + bo, (size_t)row_bytes);
                        else
                            memcpy(b->data + bo, t->pixels + to, (size_t)row_bytes);
                    }
                }
            }
        }
        off += hdr.size;
    }
    if (fence_out) *fence_out = sc ? ++sc->fence_seq : 1u;
    return 0;
}

static int soft_wait_fence(void *ctx, uint64_t fence) {
    (void)ctx;
    (void)fence;
    return 0;
}

static int soft_texture_upload(void *ctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, const void *pixels) {
    (void)ctx;
    SoftTexture *t = (SoftTexture *)tex_obj;
    if (!t || !t->pixels || !desc || !pixels) return -1;
    uint32_t bpp = t->bytes_per_pixel;
    uint32_t src_bpr = desc->bytes_per_row ? desc->bytes_per_row : desc->width * bpp;
    uint64_t row_bytes = (uint64_t)desc->width * bpp;
    for (uint32_t y = 0; y < desc->height; ++y) {
        if (desc->y + y >= t->height) break;
        uint64_t so = (uint64_t)y * src_bpr;
        uint64_t doff = (uint64_t)(desc->y + y) * t->bytes_per_row + (uint64_t)desc->x * bpp;
        if (so + row_bytes <= desc->pixels_size && doff + row_bytes <= t->size)
            memcpy(t->pixels + doff, (const uint8_t *)pixels + so, (size_t)row_bytes);
    }
    return 0;
}

static int soft_texture_read(void *ctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, void *out_pixels) {
    (void)ctx;
    SoftTexture *t = (SoftTexture *)tex_obj;
    if (!t || !t->pixels || !desc || !out_pixels) return -1;
    uint32_t bpp = t->bytes_per_pixel;
    uint32_t dst_bpr = desc->bytes_per_row ? desc->bytes_per_row : desc->width * bpp;
    uint64_t row_bytes = (uint64_t)desc->width * bpp;
    for (uint32_t y = 0; y < desc->height; ++y) {
        if (desc->y + y >= t->height) break;
        uint64_t so = (uint64_t)(desc->y + y) * t->bytes_per_row + (uint64_t)desc->x * bpp;
        uint64_t doff = (uint64_t)y * dst_bpr;
        if (so + row_bytes <= t->size && doff + row_bytes <= desc->pixels_size)
            memcpy((uint8_t *)out_pixels + doff, t->pixels + so, (size_t)row_bytes);
    }
    return 0;
}

const KernelGpuBackend kernel_gpu_soft_backend = {
    .name = "vmia-soft-metal",
    .context_create = soft_context_create,
    .context_destroy = soft_context_destroy,
    .get_caps = soft_get_caps,
    .buffer_create = soft_buffer_create,
    .texture_create = soft_texture_create,
    .library_create = soft_library_create,
    .library_create_opts = soft_library_create_opts,
    .library_get_functions = soft_library_get_functions,
    .get_function_type = soft_get_function_type,
    .function_create = soft_function_create,
    .render_pipeline_create = soft_render_pipeline_create,
    .tile_pipeline_create = soft_tile_pipeline_create,
    .compute_pipeline_create = soft_compute_pipeline_create,
    .pipeline_get_info = soft_pipeline_get_info,
    .sampler_create = soft_sampler_create,
    .depth_stencil_create = soft_depth_stencil_create,
    .fence_create = soft_fence_create,
    .event_create = soft_event_create,
    .event_op = soft_event_op,
    .vft_create = soft_vft_create,
    .func_handle_get = soft_func_handle_get,
    .vft_set_func = soft_vft_set_func,
    .icb_create = soft_icb_create,
    .object_destroy = soft_object_destroy,
    .submit = soft_submit,
    .wait_fence = soft_wait_fence,
    .texture_upload = soft_texture_upload,
    .texture_read = soft_texture_read,
};
