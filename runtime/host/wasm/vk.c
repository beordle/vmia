// WebAssembly host bridge for HostVkApi -> JS WebGPUVk (embed/web/webgpu_vk.mjs).

#include "host/wasm/vk.h"
#include "core/linux_errno.h"

#include <string.h>

#define VK_IMPORT(name) __attribute__((import_module("vk"), import_name(#name)))

VK_IMPORT(vk_available) int js_vk_available(void);
VK_IMPORT(vk_get_device_info) int js_vk_get_device_info(VkWireDeviceInfo *out);
VK_IMPORT(vk_create_buffer) int js_vk_create_buffer(uint32_t buf_id, uint32_t size_lo, uint32_t size_hi, uint32_t usage);
VK_IMPORT(vk_destroy_buffer) void js_vk_destroy_buffer(uint32_t buf_id);
VK_IMPORT(vk_write_buffer) int js_vk_write_buffer(uint32_t buf_id, uint32_t off_lo, uint32_t off_hi, const void *data, uint32_t len);
VK_IMPORT(vk_read_buffer) int js_vk_read_buffer(uint32_t buf_id, uint32_t off_lo, uint32_t off_hi, void *out, uint32_t len);
VK_IMPORT(vk_copy_buffer) int js_vk_copy_buffer(uint32_t src_id, uint32_t dst_id, uint32_t src_off, uint32_t dst_off, uint32_t size);
VK_IMPORT(vk_create_shader) int js_vk_create_shader(uint32_t shader_id, const uint32_t *spirv, uint32_t code_bytes);
VK_IMPORT(vk_destroy_shader) void js_vk_destroy_shader(uint32_t shader_id);
VK_IMPORT(vk_create_compute_pipeline) int js_vk_create_compute_pipeline(uint32_t pipe_id, uint32_t shader_id, const char *entry, uint32_t entry_len);
VK_IMPORT(vk_destroy_pipeline) void js_vk_destroy_pipeline(uint32_t pipe_id);
VK_IMPORT(vk_dispatch) int js_vk_dispatch(uint32_t pipe_id, uint32_t gx, uint32_t gy, uint32_t gz,
                                          const VkWireBinding *bindings, uint32_t nbind,
                                          const void *push, uint32_t push_len);
VK_IMPORT(vk_wait_idle) int32_t js_vk_wait_idle(void);
VK_IMPORT(vk_create_image) int js_vk_create_image(uint32_t img_id, uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage);
VK_IMPORT(vk_destroy_image) void js_vk_destroy_image(uint32_t img_id);
VK_IMPORT(vk_create_sampler) int js_vk_create_sampler(uint32_t samp_id, uint32_t mag, uint32_t min, uint32_t au, uint32_t av);
VK_IMPORT(vk_destroy_sampler) void js_vk_destroy_sampler(uint32_t samp_id);
VK_IMPORT(vk_copy_buffer_to_image) int js_vk_copy_buffer_to_image(uint32_t buf_id, uint32_t img_id, uint32_t w, uint32_t h, uint32_t bpr, uint32_t dst_x, uint32_t dst_y, uint32_t dst_z, uint32_t mip);
VK_IMPORT(vk_create_graphics_pipeline) int js_vk_create_graphics_pipeline(const VkWireGraphicsPipelineDesc *desc);
VK_IMPORT(vk_begin_render_pass) int js_vk_begin_render_pass(const VkWireRenderPassBegin *rp);
VK_IMPORT(vk_end_render_pass) void js_vk_end_render_pass(void);
VK_IMPORT(vk_draw) int js_vk_draw(uint32_t pid, uint32_t vcnt, uint32_t icnt, uint32_t fv, uint32_t fi,
                                  const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
VK_IMPORT(vk_draw_indexed) int js_vk_draw_indexed(uint32_t pid, uint32_t ic, uint32_t inst, uint32_t fi, int32_t voff,
                                                  uint32_t finst, uint32_t ibuf, uint32_t itype,
                                                  const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
VK_IMPORT(vk_export_image) int js_vk_export_image(uint32_t img_id, uint32_t res_id);
VK_IMPORT(vk_set_viewport) void js_vk_set_viewport(float x, float y, float w, float h, float min_d, float max_d);
VK_IMPORT(vk_set_scissor) void js_vk_set_scissor(int32_t x, int32_t y, uint32_t w, uint32_t h);
VK_IMPORT(vk_set_stencil_ref) void js_vk_set_stencil_ref(uint32_t ref);
VK_IMPORT(vk_set_blend_constants) void js_vk_set_blend_constants(float r, float g, float b, float a);
VK_IMPORT(vk_set_depth_bias) void js_vk_set_depth_bias(float c, float clamp, float slope);
VK_IMPORT(vk_blit_image) int js_vk_blit_image(uint32_t src_id, uint32_t dst_id,
                                              int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                                              int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1, uint32_t filter);
VK_IMPORT(vk_resolve_image) int js_vk_resolve_image(uint32_t src_id, uint32_t dst_id, uint32_t w, uint32_t h);
VK_IMPORT(vk_copy_image_to_buffer) int js_vk_copy_image_to_buffer(uint32_t img_id, uint32_t buf_id,
                                                                  uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                                                  uint32_t bpr, uint32_t dst_off);
VK_IMPORT(vk_draw_indirect) int js_vk_draw_indirect(uint32_t pid, uint32_t ind_buf, uint32_t off_lo, uint32_t off_hi,
                                                    uint32_t cnt, uint32_t stride,
                                                    const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
VK_IMPORT(vk_draw_indexed_indirect) int js_vk_draw_indexed_indirect(uint32_t pid, uint32_t ind_buf, uint32_t off_lo, uint32_t off_hi,
                                                                    uint32_t cnt, uint32_t stride, uint32_t ibuf, uint32_t itype,
                                                                    const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind);
VK_IMPORT(vk_async_pending) int js_vk_async_pending(void);

static void w_get_device_info(void *ctx, VkWireDeviceInfo *out) {
    (void)ctx;
    memset(out, 0, sizeof(*out));
    if (!js_vk_get_device_info(out)) {
        out->api_version = (1u << 22) | (1u << 12);
        out->vendor_id = 0x1af4;
        out->device_id = 0x1050;
        out->device_type = 3;
        out->max_workgroup_count[0] = 65535;
        out->max_workgroup_count[1] = 65535;
        out->max_workgroup_count[2] = 65535;
        out->max_workgroup_size[0] = 256;
        out->max_workgroup_size[1] = 256;
        out->max_workgroup_size[2] = 64;
        out->max_workgroup_invocations = 256;
        out->max_push_constant_size = 256;
        out->memory_heap_size = 256ull * 1024ull * 1024ull;
        memcpy(out->device_name, "VMIA WebGPU Vulkan", 19);
    }
}

static int w_create_buffer(void *ctx, uint32_t buf_id, uint64_t size, uint32_t usage) {
    (void)ctx;
    return js_vk_create_buffer(buf_id, (uint32_t)size, (uint32_t)(size >> 32), usage);
}

static void w_destroy_buffer(void *ctx, uint32_t buf_id) {
    (void)ctx;
    js_vk_destroy_buffer(buf_id);
}

static int w_write_buffer(void *ctx, uint32_t buf_id, uint64_t offset, const void *data, uint32_t len) {
    (void)ctx;
    return js_vk_write_buffer(buf_id, (uint32_t)offset, (uint32_t)(offset >> 32), data, len);
}

static int w_read_buffer(void *ctx, uint32_t buf_id, uint64_t offset, void *out, uint32_t len) {
    (void)ctx;
    return js_vk_read_buffer(buf_id, (uint32_t)offset, (uint32_t)(offset >> 32), out, len);
}

static int w_copy_buffer(void *ctx, uint32_t src_id, uint32_t dst_id, uint64_t src_off, uint64_t dst_off,
                         uint64_t size) {
    (void)ctx;
    return js_vk_copy_buffer(src_id, dst_id, (uint32_t)src_off, (uint32_t)dst_off, (uint32_t)size);
}

static int w_create_shader(void *ctx, uint32_t shader_id, const uint32_t *spirv, uint32_t code_bytes) {
    (void)ctx;
    return js_vk_create_shader(shader_id, spirv, code_bytes);
}

static void w_destroy_shader(void *ctx, uint32_t shader_id) {
    (void)ctx;
    js_vk_destroy_shader(shader_id);
}

static int w_create_compute_pipeline(void *ctx, uint32_t pipe_id, uint32_t shader_id, const char *entry) {
    (void)ctx;
    const char *ep = (entry && entry[0]) ? entry : "main";
    return js_vk_create_compute_pipeline(pipe_id, shader_id, ep, (uint32_t)strlen(ep));
}

static void w_destroy_pipeline(void *ctx, uint32_t pipe_id) {
    (void)ctx;
    js_vk_destroy_pipeline(pipe_id);
}

static int w_dispatch(void *ctx, uint32_t pipe_id, uint32_t gx, uint32_t gy, uint32_t gz,
                      const VkWireBinding *bindings, uint32_t nbind, const void *push, uint32_t push_len) {
    (void)ctx;
    return js_vk_dispatch(pipe_id, gx, gy, gz, bindings, nbind, push, push_len);
}

static int32_t w_wait_idle(void *ctx) {
    (void)ctx;
    return js_vk_wait_idle();
}

static int w_create_image(void *ctx, uint32_t id, uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage) {
    (void)ctx;
    return js_vk_create_image(id, w, h, fmt, usage);
}
static void w_destroy_image(void *ctx, uint32_t id) { (void)ctx; js_vk_destroy_image(id); }
static int w_create_sampler(void *ctx, uint32_t id, uint32_t mag, uint32_t min, uint32_t au, uint32_t av) {
    (void)ctx;
    return js_vk_create_sampler(id, mag, min, au, av);
}
static void w_destroy_sampler(void *ctx, uint32_t id) { (void)ctx; js_vk_destroy_sampler(id); }
static int w_copy_buffer_to_image(void *ctx, uint32_t bid, uint32_t iid, uint32_t w, uint32_t h, uint32_t bpr,
                                  uint32_t dst_x, uint32_t dst_y, uint32_t dst_z, uint32_t mip) {
    (void)ctx;
    return js_vk_copy_buffer_to_image(bid, iid, w, h, bpr, dst_x, dst_y, dst_z, mip);
}
static int w_create_graphics_pipeline(void *ctx, const VkWireGraphicsPipelineDesc *desc) {
    (void)ctx;
    return js_vk_create_graphics_pipeline(desc);
}
static int w_begin_render_pass(void *ctx, const VkWireRenderPassBegin *rp) {
    (void)ctx;
    return js_vk_begin_render_pass(rp);
}
static void w_end_render_pass(void *ctx) { (void)ctx; js_vk_end_render_pass(); }
static int w_draw(void *ctx, uint32_t pid, uint32_t vcnt, uint32_t icnt, uint32_t fv, uint32_t fi,
                  const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind) {
    (void)ctx;
    return js_vk_draw(pid, vcnt, icnt, fv, fi, vbufs, nvbuf, bindings, nbind);
}
static int w_draw_indexed(void *ctx, uint32_t pid, uint32_t ic, uint32_t inst, uint32_t fi, int32_t voff,
                          uint32_t finst, uint32_t ibuf, uint32_t itype,
                          const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind) {
    (void)ctx;
    return js_vk_draw_indexed(pid, ic, inst, fi, voff, finst, ibuf, itype, vbufs, nvbuf, bindings, nbind);
}
static int w_export_image(void *ctx, uint32_t iid, uint32_t rid) {
    (void)ctx;
    return js_vk_export_image(iid, rid);
}
static void w_set_viewport(void *ctx, float x, float y, float w, float h, float min_d, float max_d) {
    (void)ctx;
    js_vk_set_viewport(x, y, w, h, min_d, max_d);
}
static void w_set_scissor(void *ctx, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    (void)ctx;
    js_vk_set_scissor(x, y, w, h);
}
static void w_set_stencil_ref(void *ctx, uint32_t ref) {
    (void)ctx;
    js_vk_set_stencil_ref(ref);
}
static void w_set_blend_constants(void *ctx, float r, float g, float b, float a) {
    (void)ctx;
    js_vk_set_blend_constants(r, g, b, a);
}
static void w_set_depth_bias(void *ctx, float c, float clamp, float slope) {
    (void)ctx;
    js_vk_set_depth_bias(c, clamp, slope);
}
static int w_blit_image(void *ctx, uint32_t src_id, uint32_t dst_id,
                        int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                        int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1, uint32_t filter) {
    (void)ctx;
    return js_vk_blit_image(src_id, dst_id, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, filter);
}
static int w_resolve_image(void *ctx, uint32_t src_id, uint32_t dst_id, uint32_t w, uint32_t h) {
    (void)ctx;
    return js_vk_resolve_image(src_id, dst_id, w, h);
}
static int w_copy_image_to_buffer(void *ctx, uint32_t img_id, uint32_t buf_id, uint32_t x, uint32_t y,
                                  uint32_t w, uint32_t h, uint32_t bpr, uint32_t dst_off) {
    (void)ctx;
    return js_vk_copy_image_to_buffer(img_id, buf_id, x, y, w, h, bpr, dst_off);
}
static int w_draw_indirect(void *ctx, uint32_t pid, uint32_t ind_buf, uint64_t ind_off,
                           uint32_t cnt, uint32_t stride,
                           const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind) {
    (void)ctx;
    return js_vk_draw_indirect(pid, ind_buf, (uint32_t)ind_off, (uint32_t)(ind_off >> 32), cnt, stride, vbufs, nvbuf, bindings, nbind);
}
static int w_draw_indexed_indirect(void *ctx, uint32_t pid, uint32_t ind_buf, uint64_t ind_off,
                                   uint32_t cnt, uint32_t stride, uint32_t ibuf, uint32_t itype,
                                   const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind) {
    (void)ctx;
    return js_vk_draw_indexed_indirect(pid, ind_buf, (uint32_t)ind_off, (uint32_t)(ind_off >> 32), cnt, stride, ibuf, itype, vbufs, nvbuf, bindings, nbind);
}
static int w_async_pending(void *ctx) {
    (void)ctx;
    return js_vk_async_pending();
}

const HostVkApi *wasm_vk_api(void) {
    static const HostVkApi api = {
        .get_device_info = w_get_device_info,
        .create_buffer = w_create_buffer,
        .destroy_buffer = w_destroy_buffer,
        .write_buffer = w_write_buffer,
        .read_buffer = w_read_buffer,
        .copy_buffer = w_copy_buffer,
        .create_shader = w_create_shader,
        .destroy_shader = w_destroy_shader,
        .create_compute_pipeline = w_create_compute_pipeline,
        .destroy_pipeline = w_destroy_pipeline,
        .dispatch = w_dispatch,
        .wait_idle = w_wait_idle,
        .create_image = w_create_image,
        .destroy_image = w_destroy_image,
        .create_sampler = w_create_sampler,
        .destroy_sampler = w_destroy_sampler,
        .copy_buffer_to_image = w_copy_buffer_to_image,
        .create_graphics_pipeline = w_create_graphics_pipeline,
        .begin_render_pass = w_begin_render_pass,
        .end_render_pass = w_end_render_pass,
        .draw = w_draw,
        .draw_indexed = w_draw_indexed,
        .export_image = w_export_image,
        .set_viewport = w_set_viewport,
        .set_scissor = w_set_scissor,
        .set_stencil_ref = w_set_stencil_ref,
        .set_blend_constants = w_set_blend_constants,
        .set_depth_bias = w_set_depth_bias,
        .blit_image = w_blit_image,
        .resolve_image = w_resolve_image,
        .copy_image_to_buffer = w_copy_image_to_buffer,
        .draw_indirect = w_draw_indirect,
        .draw_indexed_indirect = w_draw_indexed_indirect,
        .async_pending = w_async_pending,
    };
    return &api;
}

int wasm_vk_available(void) {
    return js_vk_available() != 0;
}
