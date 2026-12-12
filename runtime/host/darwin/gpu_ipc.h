#ifndef VMIA_HOST_DARWIN_GPU_IPC_H
#define VMIA_HOST_DARWIN_GPU_IPC_H

#include "core/gpu/gpu.h"
#include <stddef.h>
#include <stdint.h>

enum {
    GPU_IPC_MAGIC = 0x47505531u, // "GPU1"
    GPU_IPC_MAX_PAYLOAD = 256u * 1024u * 1024u,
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
};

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
// serving requests over `sock_fd` (takes ownership of `sock_fd`).
int darwin_gpu_server_start(int sock_fd);

// Ensures the supervisor's AF_UNIX GPU listener (/tmp/vmia-gpu-<pid>.sock) is running.
// Returns 0 on success, -1 on failure.
int darwin_gpu_server_ensure_listener(void);

// Worker-side KernelGpuBackend: proxies to the clean supervisor GPU server over
// JOB_GPU_CONNECT when running inside boot-darwin, or falls back to in-process
// darwin_host_metal_backend for standalone `vmia run`.
extern const KernelGpuBackend darwin_host_gpu_proxy_backend;

#endif
