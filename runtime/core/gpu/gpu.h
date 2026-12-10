#ifndef VMIA_CORE_GPU_H
#define VMIA_CORE_GPU_H

#include <stddef.h>
#include <stdint.h>

enum {
    VMIA_GPU_PROTOCOL_VERSION = 1,
    VMIA_GPU_MAX_HANDLES = 4096,
};

// Standardized high-level virtual GPU opcodes (shared across Darwin VMIAMetal and future Linux guests).
enum VmiaGpuOp {
    VMIA_GPU_OP_GET_CAPS = 1,
    VMIA_GPU_OP_CREATE_BUFFER = 2,
    VMIA_GPU_OP_DESTROY_OBJECT = 3,
    VMIA_GPU_OP_CREATE_TEXTURE = 4,
    VMIA_GPU_OP_CREATE_LIBRARY = 5,
    VMIA_GPU_OP_CREATE_RENDER_PIPELINE = 6,
    VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE = 7,
    VMIA_GPU_OP_CREATE_SAMPLER = 8,
    VMIA_GPU_OP_CREATE_DEPTH_STENCIL = 9,
    VMIA_GPU_OP_SUBMIT = 10,
    VMIA_GPU_OP_WAIT_FENCE = 11,
};

enum VmiaGpuObjectKind {
    VMIA_GPU_OBJ_NONE = 0,
    VMIA_GPU_OBJ_BUFFER = 1,
    VMIA_GPU_OBJ_TEXTURE = 2,
    VMIA_GPU_OBJ_LIBRARY = 3,
    VMIA_GPU_OBJ_RENDER_PIPELINE = 4,
    VMIA_GPU_OBJ_COMPUTE_PIPELINE = 5,
    VMIA_GPU_OBJ_SAMPLER = 6,
    VMIA_GPU_OBJ_DEPTH_STENCIL = 7,
};

// Fixed-width wire structure returned by VMIA_GPU_OP_GET_CAPS.
typedef struct {
    uint32_t protocol_version;
    uint32_t flags; // bit 0: has_host_backend, bit 1: unified_memory
    uint64_t max_buffer_length;
    uint32_t max_texture_dimension_2d;
    uint32_t max_threads_per_threadgroup;
    uint64_t recommended_max_working_set_size;
    uint64_t registry_id;
    char name[64];
} VmiaGpuCaps;

typedef struct {
    uint32_t kind;
    uint32_t flags;
    uint64_t size;
    void *backend_obj;
} KernelGpuObject;

typedef struct KernelGpuBackend {
    const char *name;
    void *(*context_create)(void);
    void (*context_destroy)(void *ctx);
    void (*get_caps)(void *ctx, VmiaGpuCaps *caps);
    void *(*buffer_create)(void *ctx, void *shared_host_va, uint64_t length, uint32_t options);
    void (*object_destroy)(void *ctx, uint32_t kind, void *backend_obj);
    int (*submit)(void *ctx, const void *cmd_bytes, size_t cmd_len, uint64_t *fence_out);
    int (*wait_fence)(void *ctx, uint64_t fence);
} KernelGpuBackend;

typedef struct {
    const KernelGpuBackend *backend;
    void *backend_ctx;
    KernelGpuObject *objects;
    uint32_t capacity;
    uint64_t next_fence;
    uint64_t completed_fence;
} KernelGpuContext;

void kernel_gpu_context_init(KernelGpuContext *ctx, const KernelGpuBackend *backend);
void kernel_gpu_context_destroy(KernelGpuContext *ctx);
int kernel_gpu_dispatch(KernelGpuContext *ctx, uint32_t op,
                        const uint64_t *in_scalars, uint32_t in_scalar_count,
                        const void *in_struct, size_t in_struct_size,
                        uint64_t *out_scalars, uint32_t *out_scalar_count,
                        void *out_struct, size_t *out_struct_size);

#endif
