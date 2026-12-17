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
    // Optional Vulkan 1.1 Graphics callbacks (NULL on compute-only backends)
    int (*create_image)(void *ctx, uint32_t img_id, uint32_t width, uint32_t height, uint32_t vk_format, uint32_t usage);
    void (*destroy_image)(void *ctx, uint32_t img_id);
    int (*create_sampler)(void *ctx, uint32_t samp_id, uint32_t mag, uint32_t min, uint32_t addr_u, uint32_t addr_v);
    void (*destroy_sampler)(void *ctx, uint32_t samp_id);
    int (*copy_buffer_to_image)(void *ctx, uint32_t buf_id, uint32_t img_id, uint32_t width, uint32_t height,
                                uint32_t bytes_per_row, uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
                                uint32_t mip_level);
    int (*create_graphics_pipeline)(void *ctx, const VkWireGraphicsPipelineDesc *desc);
    int (*begin_render_pass)(void *ctx, const VkWireRenderPassBegin *rp);
    void (*end_render_pass)(void *ctx);
    int (*draw)(void *ctx, uint32_t pipe_id, uint32_t vcnt, uint32_t icnt, uint32_t first_v, uint32_t first_i,
                const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
    int (*draw_indexed)(void *ctx, uint32_t pipe_id, uint32_t idx_cnt, uint32_t icnt, uint32_t first_idx, int32_t voff,
                        uint32_t first_i, uint32_t ibuf_id, uint32_t idx_type,
                        const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
    int (*export_image)(void *ctx, uint32_t img_id, uint32_t gpu_res_id);
    void (*set_viewport)(void *ctx, float x, float y, float w, float h, float min_d, float max_d);
    void (*set_scissor)(void *ctx, int32_t x, int32_t y, uint32_t w, uint32_t h);
    void (*set_stencil_ref)(void *ctx, uint32_t ref);
    void (*set_blend_constants)(void *ctx, float r, float g, float b, float a);
    void (*set_depth_bias)(void *ctx, float constant_factor, float clamp, float slope_factor);
    int (*blit_image)(void *ctx, uint32_t src_id, uint32_t dst_id,
                      int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                      int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1, uint32_t filter);
    int (*resolve_image)(void *ctx, uint32_t src_id, uint32_t dst_id, uint32_t width, uint32_t height);
    int (*copy_image_to_buffer)(void *ctx, uint32_t img_id, uint32_t buf_id, uint32_t x, uint32_t y,
                                uint32_t width, uint32_t height, uint32_t bytes_per_row, uint32_t dst_off);
    int (*draw_indirect)(void *ctx, uint32_t pipe_id, uint32_t ind_buf_id, uint64_t ind_off,
                         uint32_t draw_cnt, uint32_t stride,
                         const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
    int (*draw_indexed_indirect)(void *ctx, uint32_t pipe_id, uint32_t ind_buf_id, uint64_t ind_off,
                                 uint32_t draw_cnt, uint32_t stride, uint32_t ibuf_id, uint32_t idx_type,
                                 const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
    int (*async_pending)(void *ctx);
    void (*destroy)(void *ctx);
} HostVkApi;

typedef struct HostVk HostVk;

// Creates a HostGpu wrapper serving HOST_GPU_CAPSET_VULKAN via `api` and forwarding all other
// capsets (e.g. HOST_GPU_CAPSET_GLES, virgl) to `fallback` (may be NULL).
HostVk *host_vk_new(const HostVkApi *api, const HostGpu *fallback);
const HostGpu *host_vk_gpu(HostVk *vk);
void host_vk_free(HostVk *vk);

#endif
