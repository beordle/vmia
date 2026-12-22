#ifndef VMIA_HOST_DARWIN_GPU_IPC_H
#define VMIA_HOST_DARWIN_GPU_IPC_H

#include "core/gpu/gpu.h"
#include <stddef.h>
#include <stdint.h>

enum {
    GPU_IPC_MAGIC = 0x47505531u, // "GPU1"
    GPU_IPC_MAX_PAYLOAD = 256u * 1024u * 1024u,
    // Fire-and-forget request: server executes in FIFO stream order and omits GpuIpcResp.
    GPU_IPC_FLAG_NOREPLY = 1u << 0,
};

enum GpuIpcOp {
    GPU_IPC_GET_CAPS = 1,
    GPU_IPC_CREATE_BUFFER_SHARED = 2,
    GPU_IPC_CREATE_BUFFER_MEM = 3,
    GPU_IPC_CREATE_TEXTURE_SHARED = 4,
    GPU_IPC_CREATE_TEXTURE_MEM = 5,
    GPU_IPC_CREATE_LIBRARY = 6,
    GPU_IPC_GET_FUNCTION_TYPE = 7,
    GPU_IPC_CREATE_RENDER_PIPELINE = 8,
    GPU_IPC_CREATE_COMPUTE_PIPELINE = 9,
    GPU_IPC_CREATE_SAMPLER = 10,
    GPU_IPC_CREATE_DEPTH_STENCIL = 11,
    GPU_IPC_DESTROY_OBJECT = 12,
    GPU_IPC_SUBMIT = 13,
    GPU_IPC_WAIT_FENCE = 14,
    GPU_IPC_CREATE_FUNCTION = 15,
    GPU_IPC_WRITE_BUFFER = 16,
    GPU_IPC_UPLOAD_TEXTURE = 17,
    GPU_IPC_CREATE_FENCE = 18,
    GPU_IPC_READ_TEXTURE = 19,
    GPU_IPC_CREATE_TILE_PIPELINE = 20,
    GPU_IPC_CREATE_EVENT = 21,
    GPU_IPC_EVENT_OP = 22,
    GPU_IPC_GET_LIBRARY_FUNCTIONS = 23,
    GPU_IPC_GET_PIPELINE_INFO = 24,
    GPU_IPC_CREATE_VFT = 25,
    GPU_IPC_GET_FUNC_HANDLE = 26,
    GPU_IPC_SET_VFT_FUNC = 27,
    GPU_IPC_CREATE_ICB = 28,
    GPU_IPC_READ_BUFFER = 29,
    GPU_IPC_CREATE_STITCHED_LIBRARY = 30,
    GPU_IPC_GET_FENCE_PIPE = 31,
};

typedef struct {
    uint64_t completed_fence;
    uint32_t waiters;
    uint32_t reserved;
} GpuFenceShm;

typedef struct {
    uint32_t magic;
    uint32_t op;
    uint32_t payload_len;
    uint32_t flags;
    uint64_t arg0;
    uint64_t arg1;
    uint64_t arg2;
} GpuIpcReq;

typedef struct {
    uint32_t magic;
    int32_t status; // 0 = ok, < 0 = error
    uint32_t payload_len;
    uint32_t flags;
    uint64_t res0;
    uint64_t res1;
} GpuIpcResp;

// Starts a detached GPU service thread in the clean (non-forked) supervisor process
// serving requests over `sock_fd` (takes ownership on success).
int darwin_gpu_server_start(int sock_fd);

// Worker-side KernelGpuBackend: proxies to the clean supervisor GPU server over
// JOB_GPU_CONNECT. In-process Metal is only available without an instance broker.
extern const KernelGpuBackend darwin_host_gpu_proxy_backend;

#endif
