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
        if (in_scalar_count < 1 || !out_scalars || max_out_scalars < 1) return -1;
        uint64_t length = in_scalars[0];
        uint32_t options = in_scalar_count >= 2 ? (uint32_t)in_scalars[1] : 0;
        if (!length || length > UINT64_C(256) * 1024 * 1024) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->buffer_create && ctx->backend_ctx)
            bobj = ctx->backend->buffer_create(ctx->backend_ctx, NULL, length, options);
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_BUFFER, length, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_BUFFER, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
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
    case VMIA_GPU_OP_CREATE_TEXTURE:
    case VMIA_GPU_OP_CREATE_LIBRARY:
    case VMIA_GPU_OP_CREATE_RENDER_PIPELINE:
    case VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE:
    case VMIA_GPU_OP_CREATE_SAMPLER:
    case VMIA_GPU_OP_CREATE_DEPTH_STENCIL: {
        if (!out_scalars || max_out_scalars < 1) return -1;
        uint32_t kind = VMIA_GPU_OBJ_TEXTURE;
        if (op == VMIA_GPU_OP_CREATE_LIBRARY) kind = VMIA_GPU_OBJ_LIBRARY;
        else if (op == VMIA_GPU_OP_CREATE_RENDER_PIPELINE) kind = VMIA_GPU_OBJ_RENDER_PIPELINE;
        else if (op == VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE) kind = VMIA_GPU_OBJ_COMPUTE_PIPELINE;
        else if (op == VMIA_GPU_OP_CREATE_SAMPLER) kind = VMIA_GPU_OBJ_SAMPLER;
        else if (op == VMIA_GPU_OP_CREATE_DEPTH_STENCIL) kind = VMIA_GPU_OBJ_DEPTH_STENCIL;
        uint32_t h = alloc_handle(ctx, kind, (uint64_t)in_struct_size, NULL);
        if (!h) return -1;
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_SUBMIT: {
        uint64_t fence = ctx->next_fence++;
        if (ctx->backend && ctx->backend->submit && ctx->backend_ctx) {
            int err = ctx->backend->submit(ctx->backend_ctx, in_struct, in_struct_size, &fence);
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
    default:
        return -1;
    }
}
