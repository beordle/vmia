#ifndef VMIA_HOST_DARWIN_GPU_METAL_H
#define VMIA_HOST_DARWIN_GPU_METAL_H

#include "core/gpu/gpu.h"

extern const KernelGpuBackend darwin_host_metal_backend;
int darwin_host_metal_write_buffer(void *buf_obj, const void *data, size_t len);
int darwin_host_metal_is_idle(void *vctx);
// Attaches a shared fence page (GpuFenceShm) and non-blocking wakeup pipe write fd
// to a HostMetalContext; takes ownership of both mappings/fds on success.
void darwin_host_metal_set_fence_shm(void *vctx, void *shm_ptr, size_t shm_size, int notify_wfd);
void darwin_host_metal_signal_fence(void *vctx, uint64_t fence);
int darwin_host_metal_read_buffer(void *buf_obj, void *data, size_t len, size_t *out_len);

#endif
