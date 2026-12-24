#ifndef ELF_RUNTIME_HOST_GLES_HOST_GLES_H
#define ELF_RUNTIME_HOST_GLES_HOST_GLES_H

// Host-independent GLES 3.0 command-stream decoder & HostGpu adapter (refactor/42-gles.md).
// Decodes GLES_CAPSET_ID (HOST_GPU_CAPSET_GLES) EXECBUFFER streams onto a host-supplied
// HostGlesApi table (WebGL2 or WebGPU on Wasm, ANGLE/EGL on native hosts, or a mock in tests).

#include "core/host_gpu.h"

#include <stddef.h>
#include <stdint.h>

typedef struct HostGlesApi {
    void *ctx;
    uintptr_t (*context_create)(void *ctx, int major, int minor, int shared);
    void (*context_destroy)(void *ctx, uintptr_t handle);
    int (*make_current)(void *ctx, uintptr_t handle);

    const char *(*get_string)(void *ctx, uint32_t name);
    uint32_t (*get_error)(void *ctx);
    void (*get_integerv)(void *ctx, uint32_t pname, int32_t *out);
    void (*flush)(void *ctx);
    void (*finish)(void *ctx);

    void (*viewport)(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h);
    void (*scissor)(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h);
    void (*enable)(void *ctx, uint32_t cap);
    void (*disable)(void *ctx, uint32_t cap);
    void (*clear_color)(void *ctx, float r, float g, float b, float a);
    void (*clear_depthf)(void *ctx, float d);
    void (*clear_stencil)(void *ctx, int32_t s);
    void (*clear)(void *ctx, uint32_t mask);
    void (*blend_func)(void *ctx, uint32_t sfactor, uint32_t dfactor);
    void (*depth_func)(void *ctx, uint32_t func);
    void (*cull_face)(void *ctx, uint32_t mode);

    void (*gen_renderbuffers)(void *ctx, int32_t n, uint32_t *ids);
    void (*delete_renderbuffers)(void *ctx, int32_t n, const uint32_t *ids);
    void (*bind_renderbuffer)(void *ctx, uint32_t target, uint32_t id);
    void (*renderbuffer_storage)(void *ctx, uint32_t target, uint32_t format, int32_t w, int32_t h);

    void (*gen_framebuffers)(void *ctx, int32_t n, uint32_t *ids);
    void (*delete_framebuffers)(void *ctx, int32_t n, const uint32_t *ids);
    void (*bind_framebuffer)(void *ctx, uint32_t target, uint32_t id);
    void (*framebuffer_renderbuffer)(void *ctx, uint32_t target, uint32_t attachment, uint32_t rbtarget, uint32_t rb);
    void (*framebuffer_texture_2d)(void *ctx, uint32_t target, uint32_t attachment, uint32_t textarget, uint32_t tex, int32_t level);
    uint32_t (*check_framebuffer_status)(void *ctx, uint32_t target);

    uint32_t (*create_shader)(void *ctx, uint32_t type);
    void (*delete_shader)(void *ctx, uint32_t shader);
    void (*shader_source)(void *ctx, uint32_t shader, const char *src, int32_t len);
    void (*compile_shader)(void *ctx, uint32_t shader);
    void (*get_shaderiv)(void *ctx, uint32_t shader, uint32_t pname, int32_t *val);
    void (*get_shader_info_log)(void *ctx, uint32_t shader, int32_t max_len, int32_t *len, char *log);

    uint32_t (*create_program)(void *ctx);
    void (*delete_program)(void *ctx, uint32_t program);
    void (*attach_shader)(void *ctx, uint32_t program, uint32_t shader);
    void (*detach_shader)(void *ctx, uint32_t program, uint32_t shader);
    void (*link_program)(void *ctx, uint32_t program);
    void (*get_programiv)(void *ctx, uint32_t program, uint32_t pname, int32_t *val);
    void (*get_program_info_log)(void *ctx, uint32_t program, int32_t max_len, int32_t *len, char *log);
    void (*use_program)(void *ctx, uint32_t program);
    int32_t (*get_uniform_location)(void *ctx, uint32_t program, const char *name);
    int32_t (*get_attrib_location)(void *ctx, uint32_t program, const char *name);
    void (*uniform1i)(void *ctx, int32_t loc, int32_t v0);
    void (*uniform1f)(void *ctx, int32_t loc, float v0);
    void (*uniform2f)(void *ctx, int32_t loc, float v0, float v1);
    void (*uniform3f)(void *ctx, int32_t loc, float v0, float v1, float v2);
    void (*uniform4f)(void *ctx, int32_t loc, float v0, float v1, float v2, float v3);
    void (*uniform_matrix4fv)(void *ctx, int32_t loc, int32_t count, uint8_t transpose, const float *val);
    void (*uniform_matrix3fv)(void *ctx, int32_t loc, int32_t count, uint8_t transpose, const float *val);
    void (*depth_mask)(void *ctx, uint8_t flag);
    void (*color_mask)(void *ctx, uint8_t r, uint8_t g, uint8_t b, uint8_t a);
    void (*vertex_attrib_divisor)(void *ctx, uint32_t index, uint32_t divisor);
    void (*draw_elements_instanced)(void *ctx, uint32_t mode, int32_t count, uint32_t type, uint64_t offset, int32_t primcount);

    void (*gen_buffers)(void *ctx, int32_t n, uint32_t *ids);
    void (*delete_buffers)(void *ctx, int32_t n, const uint32_t *ids);
    void (*bind_buffer)(void *ctx, uint32_t target, uint32_t id);
    void (*buffer_data)(void *ctx, uint32_t target, intptr_t size, const void *data, uint32_t usage);
    void (*buffer_sub_data)(void *ctx, uint32_t target, intptr_t offset, intptr_t size, const void *data);

    void (*gen_vertex_arrays)(void *ctx, int32_t n, uint32_t *ids);
    void (*delete_vertex_arrays)(void *ctx, int32_t n, const uint32_t *ids);
    void (*bind_vertex_array)(void *ctx, uint32_t id);
    void (*enable_vertex_attrib_array)(void *ctx, uint32_t index);
    void (*disable_vertex_attrib_array)(void *ctx, uint32_t index);
    void (*vertex_attrib_pointer)(void *ctx, uint32_t index, int32_t size, uint32_t type, uint8_t normalized, int32_t stride, uint64_t offset);

    void (*gen_textures)(void *ctx, int32_t n, uint32_t *ids);
    void (*delete_textures)(void *ctx, int32_t n, const uint32_t *ids);
    void (*bind_texture)(void *ctx, uint32_t target, uint32_t id);
    void (*active_texture)(void *ctx, uint32_t texture);
    void (*tex_parameteri)(void *ctx, uint32_t target, uint32_t pname, int32_t param);
    void (*tex_image_2d)(void *ctx, uint32_t target, int32_t level, int32_t internalfmt, int32_t w, int32_t h, int32_t border, uint32_t fmt, uint32_t type, const void *pixels);
    void (*tex_sub_image_2d)(void *ctx, uint32_t target, int32_t level, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t fmt, uint32_t type, const void *pixels);

    void (*draw_arrays)(void *ctx, uint32_t mode, int32_t first, int32_t count);
    void (*draw_elements)(void *ctx, uint32_t mode, int32_t count, uint32_t type, uint64_t offset);
    void (*read_pixels)(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t fmt, uint32_t type, void *pixels);
    // Optional: returns nonzero while an asynchronous operation (e.g. WebGPU mapAsync readback)
    // is still in flight; gpu_retired() holds back the latest fence until this returns 0.
    int (*async_pending)(void *ctx);
    // Optional: associates a host renderbuffer with a virtio-gpu resource id for zero-copy Wayland dmabuf presentation.
    void (*export_renderbuffer)(void *ctx, uint32_t host_rb_id, uint32_t gpu_res_id);
    // Optional: sets a constant generic vertex attribute value for disabled vertex attrib arrays.
    void (*vertex_attrib4f)(void *ctx, uint32_t index, float x, float y, float z, float w);
    // Optional: copies a block of pixels from the read framebuffer to the draw framebuffer.
    void (*blit_framebuffer)(void *ctx, int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                             int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1,
                             uint32_t mask, uint32_t filter);
    // Optional: GLES 3.0 uniform buffer object (UBO) bindings.
    uint32_t (*get_uniform_block_index)(void *ctx, uint32_t prog, const char *name);
    void (*uniform_block_binding)(void *ctx, uint32_t prog, uint32_t block_index, uint32_t binding_point);
    void (*bind_buffer_range)(void *ctx, uint32_t target, uint32_t index, uint32_t buf, uint64_t offset, uint64_t size);
    void (*copy_buffer_sub_data)(void *ctx, uint32_t read_target, uint32_t write_target,
                                 uint64_t read_off, uint64_t write_off, uint64_t size);
    // Optional: backend-native live state snapshot (e.g. WebGPUGl async readback + live object table).
    // Both callbacks are required for host_gles_snapshot_save/restore once a GLES context
    // is live (-LINUX_ENOTSUP otherwise); without one there is no state of the backend's to save.
    int (*snapshot_save)(void *ctx, uint8_t **out_buf, size_t *out_len);
    int (*snapshot_restore)(void *ctx, const uint8_t *buf, size_t len);
} HostGlesApi;

typedef struct HostGles HostGles;

// Creates a HostGpu backed by `api` for HOST_GPU_CAPSET_GLES. If `fallback` is non-NULL,
// non-GLES capsets (e.g. legacy virgl) are delegated to `fallback`.
HostGles *host_gles_new(const HostGlesApi *api, const HostGpu *fallback);
void host_gles_free(HostGles *gles);
const HostGpu *host_gles_gpu(HostGles *gles);
// Serializes / restores live GLES 3.0 state (context name maps + backend state blob) into a
// caller-freed byte buffer so any host worker can wrap it as a `display.gpu` KernelSnapshotDevice.
int host_gles_snapshot_save(HostGles *gles, uint8_t **out_buf, size_t *out_len);
int host_gles_snapshot_restore(HostGles *gles, const uint8_t *buf, size_t len);

#endif
