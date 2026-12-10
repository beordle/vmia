#ifndef ELF_RUNTIME_HOST_VULKAN_HOST_VK_H
#define ELF_RUNTIME_HOST_VULKAN_HOST_VK_H

// Host-independent Vulkan command-stream decoder for virtio-gpu (HOST_GPU_CAPSET_VULKAN = 26).
// Chains cleanly with HostGles / virgl fallback so a single /dev/dri/renderD128 exposes both
// GLES 3.0 and Vulkan simultaneously across native (Vulkan/MoltenVK) and browser (WebGPU) hosts.

#include "core/host_gpu.h"
#include "host/vulkan/vk_proto.h"

#include <stddef.h>
#include <stdint.h>

typedef struct HostVkApi {
    void *ctx;
    void (*get_device_info)(void *ctx, VkWireDeviceInfo *out);
    int (*create_buffer)(void *ctx, uint32_t buf_id, uint64_t size, uint32_t usage);
    void (*destroy_buffer)(void *ctx, uint32_t buf_id);
    int (*write_buffer)(void *ctx, uint32_t buf_id, uint64_t offset, const void *data, uint32_t len);
    int (*read_buffer)(void *ctx, uint32_t buf_id, uint64_t offset, void *out, uint32_t len);
    int (*copy_buffer)(void *ctx, uint32_t src_id, uint32_t dst_id, uint64_t src_off, uint64_t dst_off, uint64_t size);
    int (*create_shader)(void *ctx, uint32_t shader_id, const uint32_t *spirv, uint32_t code_bytes);
    void (*destroy_shader)(void *ctx, uint32_t shader_id);
    int (*create_compute_pipeline)(void *ctx, uint32_t pipe_id, uint32_t shader_id, const char *entry);
    void (*destroy_pipeline)(void *ctx, uint32_t pipe_id);
    int (*dispatch)(void *ctx, uint32_t pipe_id, uint32_t gx, uint32_t gy, uint32_t gz,
                    const VkWireBinding *bindings, uint32_t nbind, const void *push, uint32_t push_len);
    int32_t (*wait_idle)(void *ctx);
    void (*destroy)(void *ctx);
} HostVkApi;

typedef struct HostVk HostVk;

// Creates a HostGpu wrapper serving HOST_GPU_CAPSET_VULKAN via `api` and forwarding all other
// capsets (e.g. HOST_GPU_CAPSET_GLES, virgl) to `fallback` (may be NULL).
HostVk *host_vk_new(const HostVkApi *api, const HostGpu *fallback);
const HostGpu *host_vk_gpu(HostVk *vk);
void host_vk_free(HostVk *vk);

#endif
