#include "gpu.h"

#include <stdlib.h>
#include <string.h>

void kernel_gpu_context_init(KernelGpuContext *ctx, const KernelGpuBackend *backend) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->backend = backend;
    ctx->next_fence = 1;
    if (backend && backend->context_create) ctx->backend_ctx = backend->context_create();
}

void kernel_gpu_context_destroy(KernelGpuContext *ctx) {
    if (!ctx) return;
    if (ctx->backend && ctx->backend->wait_fence && ctx->backend_ctx && ctx->next_fence > 1)
        ctx->backend->wait_fence(ctx->backend_ctx, ctx->next_fence - 1);
    if (ctx->objects) {
        if (ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx) {
            for (uint32_t i = 1; i < ctx->capacity; ++i) {
                if (ctx->objects[i].kind != VMIA_GPU_OBJ_NONE && ctx->objects[i].backend_obj)
                    ctx->backend->object_destroy(ctx->backend_ctx, ctx->objects[i].kind, ctx->objects[i].backend_obj);
            }
        }
        free(ctx->objects);
        ctx->objects = NULL;
        ctx->capacity = 0;
    }
    if (ctx->backend && ctx->backend->context_destroy && ctx->backend_ctx) {
        ctx->backend->context_destroy(ctx->backend_ctx);
        ctx->backend_ctx = NULL;
    }
    ctx->backend = NULL;
}

void *kernel_gpu_lookup(const KernelGpuContext *ctx, uint32_t handle, uint32_t expected_kind) {
    if (!ctx || !ctx->objects || handle == 0 || handle >= ctx->capacity) return NULL;
    const KernelGpuObject *obj = &ctx->objects[handle];
    if (obj->kind != expected_kind) return NULL;
    return obj->backend_obj;
}

static uint32_t alloc_handle(KernelGpuContext *ctx, uint32_t kind, uint64_t size, void *backend_obj) {
    if (!ctx->objects) {
        ctx->objects = calloc(VMIA_GPU_MAX_HANDLES, sizeof(KernelGpuObject));
        if (!ctx->objects) return 0;
        ctx->capacity = VMIA_GPU_MAX_HANDLES;
    }
    for (uint32_t i = 1; i < ctx->capacity; ++i) {
        if (ctx->objects[i].kind == VMIA_GPU_OBJ_NONE) {
            ctx->objects[i] = (KernelGpuObject){
                .kind = kind,
                .size = size,
                .backend_obj = backend_obj,
            };
            return i;
        }
    }
    return 0;
}

static void fill_default_caps(const KernelGpuContext *ctx, VmiaGpuCaps *caps) {
    memset(caps, 0, sizeof(*caps));
    caps->protocol_version = VMIA_GPU_PROTOCOL_VERSION;
    caps->flags = 2u; // unified_memory
    caps->max_buffer_length = UINT64_C(256) * 1024 * 1024;
    caps->max_texture_dimension_2d = 16384;
    caps->max_threads_per_threadgroup = 1024;
    caps->recommended_max_working_set_size = UINT64_C(2) * 1024 * 1024 * 1024;
    caps->registry_id = UINT64_C(0x10000000c);
    const char *name = "VMIA Virtual GPU";
    memcpy(caps->name, name, strlen(name) + 1);
    if (ctx->backend && ctx->backend->get_caps && ctx->backend_ctx) {
        caps->flags |= 1u; // has_host_backend
        ctx->backend->get_caps(ctx->backend_ctx, caps);
    }
}

int kernel_gpu_dispatch(KernelGpuContext *ctx, uint32_t op,
                        const KernelGpuResolveOps *resolve,
                        const uint64_t *in_scalars, uint32_t in_scalar_count,
                        const void *in_struct, size_t in_struct_size,
                        uint64_t *out_scalars, uint32_t *out_scalar_count,
                        void *out_struct, size_t *out_struct_size) {
    if (!ctx) return -1;
    uint32_t max_out_scalars = out_scalar_count ? *out_scalar_count : 0;
    size_t max_out_struct = out_struct_size ? *out_struct_size : 0;
    if (out_scalar_count) *out_scalar_count = 0;
    if (out_struct_size) *out_struct_size = 0;

    switch (op) {
    case VMIA_GPU_OP_GET_CAPS: {
        if (!out_struct || max_out_struct < sizeof(VmiaGpuCaps)) return -1;
        VmiaGpuCaps caps;
        fill_default_caps(ctx, &caps);
        memcpy(out_struct, &caps, sizeof(caps));
        *out_struct_size = sizeof(caps);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_BUFFER: {
        // scalars: [length, options, optional guest_addr]
        // Returns [handle] or [handle, mapped_guest_addr] when guest_addr == 0 and shared fd is used.
        if (in_scalar_count < 1 || !out_scalars || max_out_scalars < 1) return -1;
        uint64_t length = in_scalars[0];
        uint32_t options = in_scalar_count >= 2 ? (uint32_t)in_scalars[1] : 0;
        uint64_t guest_addr = in_scalar_count >= 3 ? in_scalars[2] : 0;
        if (!length || length > UINT64_C(256) * 1024 * 1024) return -1;
        void *bobj = NULL;
        uint64_t mapped_guest_addr = 0;
        if (!guest_addr && ctx->backend && ctx->backend->buffer_create_shared && ctx->backend_ctx &&
            resolve && resolve->map_shared_fd) {
            int fd = -1;
            uint64_t mapped_size = 0;
            if (ctx->backend->buffer_create_shared(ctx->backend_ctx, length, options, &bobj, &fd, &mapped_size) != 0)
                return -1;
            if (fd >= 0) {
                mapped_guest_addr = resolve->map_shared_fd(resolve->ctx, fd, mapped_size);
                if (resolve->close_fd) resolve->close_fd(resolve->ctx, fd);
                if (!mapped_guest_addr) {
                    if (bobj && ctx->backend->object_destroy)
                        ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_BUFFER, bobj);
                    return -1;
                }
            }
        } else {
            void *host_va = NULL;
            if (guest_addr && resolve && resolve->resolve_guest) {
                host_va = resolve->resolve_guest(resolve->ctx, guest_addr, (size_t)length);
                if (!host_va) return -1;
            }
            if (ctx->backend && ctx->backend->buffer_create && ctx->backend_ctx) {
                bobj = ctx->backend->buffer_create(ctx->backend_ctx, host_va, length, options);
                if (!bobj) return -1;
            }
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_BUFFER, length, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_BUFFER, bobj);
            return -1;
        }
        out_scalars[0] = h;
        if (mapped_guest_addr && max_out_scalars >= 2) {
            out_scalars[1] = mapped_guest_addr;
            *out_scalar_count = 2;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_DESTROY_OBJECT: {
        if (in_scalar_count < 1) return -1;
        uint64_t h = in_scalars[0];
        if (!ctx->objects || h == 0 || h >= ctx->capacity) return 0;
        KernelGpuObject *obj = &ctx->objects[h];
        if (obj->kind != VMIA_GPU_OBJ_NONE) {
            if (obj->backend_obj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, obj->kind, obj->backend_obj);
            *obj = (KernelGpuObject){0};
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_TEXTURE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuTextureDesc))
            return -1;
        VmiaGpuTextureDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        if (!desc.width || !desc.height || desc.width > 16384 || desc.height > 16384) return -1;
        void *bobj = NULL;
        int used_shared = 0;
        if (desc.guest_pixels_addr && ctx->backend && ctx->backend->texture_create_shared && ctx->backend_ctx &&
            resolve && resolve->resolve_surface_fd) {
            int sfd = -1;
            uint64_t soff = 0, stotal = 0;
            if (resolve->resolve_surface_fd(resolve->ctx, desc.guest_pixels_addr, &sfd, &soff, &stotal) == 0 &&
                sfd >= 0) {
                bobj = ctx->backend->texture_create_shared(ctx->backend_ctx, ctx, &desc, sfd, soff, stotal);
                if (resolve->close_fd) resolve->close_fd(resolve->ctx, sfd);
                if (!bobj) return -1;
                used_shared = 1;
            }
        }
        if (!used_shared) {
            void *pixels_va = NULL;
            if (desc.guest_pixels_addr && desc.pixels_size && resolve && resolve->resolve_guest) {
                pixels_va = resolve->resolve_guest(resolve->ctx, desc.guest_pixels_addr, (size_t)desc.pixels_size);
                if (!pixels_va) return -1;
            }
            if (ctx->backend && ctx->backend->texture_create && ctx->backend_ctx) {
                bobj = ctx->backend->texture_create(ctx->backend_ctx, ctx, &desc, pixels_va);
                if (!bobj) return -1;
            }
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_TEXTURE, desc.pixels_size, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_TEXTURE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_LIBRARY: {
        // scalars: [guest_data_addr, data_size, is_source, optional lang_version, optional compile_flags]
        if (in_scalar_count < 3 || !out_scalars || max_out_scalars < 1) return -1;
        uint64_t data_addr = in_scalars[0];
        uint64_t data_size = in_scalars[1];
        int is_source = in_scalars[2] != 0;
        uint32_t lang_ver = in_scalar_count >= 4 ? (uint32_t)in_scalars[3] : 0;
        uint32_t cflags = in_scalar_count >= 5 ? (uint32_t)in_scalars[4] : 0;
        if (!data_addr || !data_size || data_size > UINT64_C(256) * 1024 * 1024 ||
            !resolve || !resolve->resolve_guest) return -1;
        const void *host_data = resolve->resolve_guest(resolve->ctx, data_addr, (size_t)data_size);
        if (!host_data) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend_ctx) {
            if (ctx->backend->library_create_opts)
                bobj = ctx->backend->library_create_opts(ctx->backend_ctx, host_data, (size_t)data_size, is_source, lang_ver, cflags);
            else if (ctx->backend->library_create)
                bobj = ctx->backend->library_create(ctx->backend_ctx, host_data, (size_t)data_size, is_source);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_LIBRARY, data_size, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_LIBRARY, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_RENDER_PIPELINE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuRenderPipelineDesc))
            return -1;
        VmiaGpuRenderPipelineDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        desc.vertex_function[VMIA_GPU_NAME_MAX - 1] = '\0';
        desc.fragment_function[VMIA_GPU_NAME_MAX - 1] = '\0';
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->render_pipeline_create && ctx->backend_ctx) {
            bobj = ctx->backend->render_pipeline_create(ctx->backend_ctx, ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        if (max_out_scalars >= 4 && ctx->backend && ctx->backend->pipeline_get_info && ctx->backend_ctx && bobj) {
            VmiaGpuPipelineInfo pi = {0};
            ctx->backend->pipeline_get_info(ctx->backend_ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj, &pi);
            out_scalars[1] = pi.max_total_threads;
            out_scalars[2] = pi.thread_execution_width;
            out_scalars[3] = pi.static_tg_mem_or_imageblock;
            *out_scalar_count = 4;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuComputePipelineDesc))
            return -1;
        VmiaGpuComputePipelineDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        desc.function_name[VMIA_GPU_NAME_MAX - 1] = '\0';
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->compute_pipeline_create && ctx->backend_ctx) {
            bobj = ctx->backend->compute_pipeline_create(ctx->backend_ctx, ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        if (max_out_scalars >= 4 && ctx->backend && ctx->backend->pipeline_get_info && ctx->backend_ctx && bobj) {
            VmiaGpuPipelineInfo pi = {0};
            ctx->backend->pipeline_get_info(ctx->backend_ctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, bobj, &pi);
            out_scalars[1] = pi.max_total_threads;
            out_scalars[2] = pi.thread_execution_width;
            out_scalars[3] = pi.static_tg_mem_or_imageblock;
            *out_scalar_count = 4;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_SAMPLER: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuSamplerDesc))
            return -1;
        VmiaGpuSamplerDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->sampler_create && ctx->backend_ctx) {
            bobj = ctx->backend->sampler_create(ctx->backend_ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_SAMPLER, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_SAMPLER, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_DEPTH_STENCIL: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuDepthStencilDesc))
            return -1;
        VmiaGpuDepthStencilDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->depth_stencil_create && ctx->backend_ctx) {
            bobj = ctx->backend->depth_stencil_create(ctx->backend_ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_DEPTH_STENCIL, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_DEPTH_STENCIL, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_SUBMIT: {
        // Optional scalars: [cmd_guest_addr, cmd_len] (for large zero-copy command buffers),
        // or small command buffers passed directly via in_struct.
        const void *cmd_bytes = in_struct;
        size_t cmd_len = in_struct_size;
        if (in_scalar_count >= 2 && in_scalars[0] && in_scalars[1]) {
            if (!resolve || !resolve->resolve_guest || in_scalars[1] > UINT64_C(16) * 1024 * 1024) return -1;
            cmd_bytes = resolve->resolve_guest(resolve->ctx, in_scalars[0], (size_t)in_scalars[1]);
            if (!cmd_bytes) return -1;
            cmd_len = (size_t)in_scalars[1];
        }
        uint64_t fence = ctx->next_fence++;
        if (ctx->backend && ctx->backend->submit && ctx->backend_ctx) {
            int err = ctx->backend->submit(ctx->backend_ctx, ctx, cmd_bytes, cmd_len, &fence);
            if (err) return err;
        } else {
            ctx->completed_fence = fence;
        }
        if (out_scalars && max_out_scalars >= 1) {
            out_scalars[0] = fence;
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_WAIT_FENCE: {
        if (in_scalar_count < 1) return -1;
        uint64_t fence = in_scalars[0];
        if (ctx->backend && ctx->backend->wait_fence && ctx->backend_ctx)
            return ctx->backend->wait_fence(ctx->backend_ctx, fence);
        if (fence > ctx->completed_fence) ctx->completed_fence = fence;
        return 0;
    }
    case VMIA_GPU_OP_GET_FUNCTION_TYPE: {
        // scalars: [library_handle], in_struct: NUL-terminated function name
        if (in_scalar_count < 1 || !in_struct || !in_struct_size || !out_scalars || max_out_scalars < 1) return -1;
        void *lib_obj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_LIBRARY);
        if (!lib_obj) return -1;
        char name[VMIA_GPU_NAME_MAX];
        size_t n = in_struct_size < sizeof(name) - 1 ? in_struct_size : sizeof(name) - 1;
        memcpy(name, in_struct, n);
        name[n] = '\0';
        uint32_t ftype = 0;
        if (ctx->backend && ctx->backend->get_function_type && ctx->backend_ctx)
            ftype = ctx->backend->get_function_type(ctx->backend_ctx, lib_obj, name);
        out_scalars[0] = ftype;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_FUNCTION: {
        // scalars: [guest_desc_addr, desc_bytes_len] -> out_scalars: [func_handle, func_type]
        if (in_scalar_count < 2 || !out_scalars || max_out_scalars < 1) return -1;
        uint64_t addr = in_scalars[0];
        uint64_t len = in_scalars[1];
        if (!addr || len < sizeof(VmiaGpuFunctionDesc) || len > UINT64_C(4) * 1024 * 1024 ||
            !resolve || !resolve->resolve_guest) return -1;
        const void *raw = resolve->resolve_guest(resolve->ctx, addr, (size_t)len);
        if (!raw) return -1;
        VmiaGpuFunctionDesc hdr;
        memcpy(&hdr, raw, sizeof(hdr));
        if (hdr.const_count > 4096 ||
            sizeof(VmiaGpuFunctionDesc) + (uint64_t)hdr.const_count * sizeof(VmiaGpuFuncConst) > len)
            return -1;
        uint32_t ftype = 0;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->function_create && ctx->backend_ctx) {
            bobj = ctx->backend->function_create(ctx->backend_ctx, ctx, (const VmiaGpuFunctionDesc *)raw,
                                                 (size_t)len, &ftype);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_FUNCTION, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_FUNCTION, bobj);
            return -1;
        }
        out_scalars[0] = h;
        if (max_out_scalars >= 2) {
            out_scalars[1] = ftype;
            *out_scalar_count = 2;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_UPLOAD_TEXTURE: {
        if (!in_struct || in_struct_size < sizeof(VmiaGpuTexUploadDesc)) return -1;
        VmiaGpuTexUploadDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        if (!desc.texture || !desc.width || !desc.height || !desc.guest_pixels_addr || !desc.pixels_size ||
            desc.pixels_size > UINT64_C(64) * 1024 * 1024 || !resolve || !resolve->resolve_guest)
            return -1;
        void *tex_obj = kernel_gpu_lookup(ctx, desc.texture, VMIA_GPU_OBJ_TEXTURE);
        if (!tex_obj) return -1;
        const void *pixels = resolve->resolve_guest(resolve->ctx, desc.guest_pixels_addr, (size_t)desc.pixels_size);
        if (!pixels) return -1;
        if (ctx->backend && ctx->backend->texture_upload && ctx->backend_ctx)
            return ctx->backend->texture_upload(ctx->backend_ctx, tex_obj, &desc, pixels);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_FENCE: {
        if (!out_scalars || max_out_scalars < 1) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->fence_create && ctx->backend_ctx) {
            bobj = ctx->backend->fence_create(ctx->backend_ctx);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_FENCE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_FENCE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_READ_TEXTURE: {
        if (!in_struct || in_struct_size < sizeof(VmiaGpuTexUploadDesc)) return -1;
        VmiaGpuTexUploadDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        if (!desc.texture || !desc.width || !desc.height || !desc.guest_pixels_addr || !desc.pixels_size ||
            desc.pixels_size > UINT64_C(64) * 1024 * 1024 || !resolve || !resolve->resolve_guest)
            return -1;
        void *tex_obj = kernel_gpu_lookup(ctx, desc.texture, VMIA_GPU_OBJ_TEXTURE);
        if (!tex_obj) return -1;
        void *out_pixels = resolve->resolve_guest(resolve->ctx, desc.guest_pixels_addr, (size_t)desc.pixels_size);
        if (!out_pixels) return -1;
        if (ctx->backend && ctx->backend->texture_read && ctx->backend_ctx)
            return ctx->backend->texture_read(ctx->backend_ctx, tex_obj, &desc, out_pixels);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_TILE_PIPELINE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuTilePipelineDesc))
            return -1;
        VmiaGpuTilePipelineDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        desc.tile_function[VMIA_GPU_NAME_MAX - 1] = '\0';
        VmiaGpuPipelineInfo pi = {0};
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->tile_pipeline_create && ctx->backend_ctx) {
            bobj = ctx->backend->tile_pipeline_create(ctx->backend_ctx, ctx, &desc, &pi);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        if (max_out_scalars >= 4) {
            out_scalars[1] = pi.max_total_threads;
            out_scalars[2] = pi.thread_execution_width;
            out_scalars[3] = pi.static_tg_mem_or_imageblock;
            *out_scalar_count = 4;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_EVENT: {
        if (!out_scalars || max_out_scalars < 1) return -1;
        int is_shared = (in_scalar_count >= 1 && in_scalars[0] != 0) ? 1 : 0;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->event_create && ctx->backend_ctx) {
            bobj = ctx->backend->event_create(ctx->backend_ctx, is_shared);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_EVENT, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_EVENT, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_EVENT_OP: {
        if (in_scalar_count < 2) return -1;
        void *eobj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_EVENT);
        if (!eobj) return -1;
        uint32_t op_kind = (uint32_t)in_scalars[1];
        uint64_t val = in_scalar_count >= 3 ? in_scalars[2] : 0;
        uint64_t timeout_ms = in_scalar_count >= 4 ? in_scalars[3] : 0;
        uint64_t out_val = 0;
        int err = 0;
        if (ctx->backend && ctx->backend->event_op && ctx->backend_ctx)
            err = ctx->backend->event_op(ctx->backend_ctx, eobj, op_kind, val, timeout_ms, &out_val);
        if (err) return err;
        if (out_scalars && max_out_scalars >= 1) {
            out_scalars[0] = out_val;
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS: {
        if (in_scalar_count < 1 || !out_struct || !max_out_struct) return -1;
        void *lobj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_LIBRARY);
        if (!lobj) return -1;
        size_t written = 0;
        if (ctx->backend && ctx->backend->library_get_functions && ctx->backend_ctx) {
            if (ctx->backend->library_get_functions(ctx->backend_ctx, lobj, (char *)out_struct, max_out_struct, &written) != 0)
                return -1;
        }
        *out_struct_size = written;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_VISIBLE_FUNC_TABLE: {
        // scalars: [pso_handle, pso_kind, func_count]
        if (in_scalar_count < 3 || !out_scalars || max_out_scalars < 1) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->vft_create && ctx->backend_ctx) {
            bobj = ctx->backend->vft_create(ctx->backend_ctx, ctx, (uint32_t)in_scalars[0],
                                            (uint32_t)in_scalars[1], (uint32_t)in_scalars[2]);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_GET_FUNC_HANDLE: {
        // scalars: [pso_handle, pso_kind, fn_handle]
        if (in_scalar_count < 3 || !out_scalars || max_out_scalars < 1) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->func_handle_get && ctx->backend_ctx) {
            bobj = ctx->backend->func_handle_get(ctx->backend_ctx, ctx, (uint32_t)in_scalars[0],
                                                 (uint32_t)in_scalars[1], (uint32_t)in_scalars[2]);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_FUNC_HANDLE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_FUNC_HANDLE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_SET_VISIBLE_FUNC: {
        // scalars: [vft_handle, fh_handle, index]
        if (in_scalar_count < 3) return -1;
        if (ctx->backend && ctx->backend->vft_set_func && ctx->backend_ctx)
            return ctx->backend->vft_set_func(ctx->backend_ctx, ctx, (uint32_t)in_scalars[0],
                                              (uint32_t)in_scalars[1], (uint32_t)in_scalars[2]);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_ICB: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuIcbDesc))
            return -1;
        VmiaGpuIcbDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->icb_create && ctx->backend_ctx) {
            bobj = ctx->backend->icb_create(ctx->backend_ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_ICB, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_ICB, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    default:
        return -1;
    }
}
