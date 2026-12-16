#ifndef VMIA_HOST_DARWIN_GPU_METAL_H
#define VMIA_HOST_DARWIN_GPU_METAL_H

#include "core/gpu/gpu.h"

extern const KernelGpuBackend darwin_host_metal_backend;
int darwin_host_metal_write_buffer(void *buf_obj, const void *data, size_t len);
int darwin_host_metal_read_buffer(void *buf_obj, void *data, size_t len, size_t *out_len);

#endif
