// Host-independent Vulkan command-stream decoder (host/vulkan/host_vk.h).

#include "host/vulkan/host_vk.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t id;
    unsigned char *backing;
    uint64_t size;
} VkBacking;

typedef struct {
    uint32_t id;
    uint32_t reply_res;
} VkContext;

struct HostVk {
    HostVkApi api;
    int has_fallback;
    HostGpu fallback;
    HostGpu gpu;

    VkBacking *backings;
    uint32_t backing_count;
    VkContext *contexts;
    uint32_t context_count;
    uint64_t last_fence;
};

static uint32_t r32(const unsigned char *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint64_t r64(const unsigned char *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static void w32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }

static VkBacking *find_backing(HostVk *vk, uint32_t res_id) {
    for (uint32_t i = 0; i < vk->backing_count; ++i)
        if (vk->backings[i].id == res_id) return &vk->backings[i];
    return NULL;
}

static VkContext *find_context(HostVk *vk, uint32_t ctx_id) {
    for (uint32_t i = 0; i < vk->context_count; ++i)
        if (vk->contexts[i].id == ctx_id) return &vk->contexts[i];
    return NULL;
}

static int vk_capset_info(void *ctx, uint32_t index, uint32_t *id, uint32_t *version, uint32_t *size) {
    HostVk *vk = ctx;
    if (index == 0) {
        *id = HOST_GPU_CAPSET_VULKAN;
        *version = VK_PROTO_VERSION;
        *size = sizeof(VkWireDeviceInfo);
        return 0;
    }
    if (vk->has_fallback && vk->fallback.capset_info)
        return vk->fallback.capset_info(vk->fallback.ctx, index - 1, id, version, size);
    return -LINUX_EINVAL;
}

static int vk_capset(void *ctx, uint32_t id, uint32_t version, void *out, uint32_t size) {
    HostVk *vk = ctx;
    if (id == HOST_GPU_CAPSET_VULKAN) {
        (void)version;
        VkWireDeviceInfo info;
        memset(&info, 0, sizeof(info));
        if (vk->api.get_device_info) vk->api.get_device_info(vk->api.ctx, &info);
        memset(out, 0, size);
        size_t copy = size < sizeof(info) ? size : sizeof(info);
        if (copy) memcpy(out, &info, copy);
        return 0;
    }
    if (vk->has_fallback && vk->fallback.capset)
        return vk->fallback.capset(vk->fallback.ctx, id, version, out, size);
    return -LINUX_EINVAL;
}

static int vk_context_create(void *ctx, uint32_t context, uint32_t capset, const char *name) {
    HostVk *vk = ctx;
    if (capset != HOST_GPU_CAPSET_VULKAN) {
        if (vk->has_fallback && vk->fallback.context_create)
            return vk->fallback.context_create(vk->fallback.ctx, context, capset, name);
        return -LINUX_EINVAL;
    }
    VkContext *grown = realloc(vk->contexts, (vk->context_count + 1) * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    vk->contexts = grown;
    vk->contexts[vk->context_count++] = (VkContext){.id = context, .reply_res = 0};
    return 0;
}

static void vk_context_destroy(void *ctx, uint32_t context) {
    HostVk *vk = ctx;
    for (uint32_t i = 0; i < vk->context_count; ++i) {
        if (vk->contexts[i].id == context) {
            vk->contexts[i] = vk->contexts[--vk->context_count];
            return;
        }
    }
    if (vk->has_fallback && vk->fallback.context_destroy)
        vk->fallback.context_destroy(vk->fallback.ctx, context);
}

static int backing_add(HostVk *vk, uint32_t resource, void *backing, uint64_t size) {
    VkBacking *grown = realloc(vk->backings, (vk->backing_count + 1) * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    vk->backings = grown;
    vk->backings[vk->backing_count++] = (VkBacking){.id = resource, .backing = backing, .size = size};
    return 0;
}

static int vk_resource_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    HostVk *vk = ctx;
    int error = backing_add(vk, resource, backing, size);
    if (error) return error;
    if (vk->has_fallback && vk->fallback.resource_create)
        return vk->fallback.resource_create(vk->fallback.ctx, resource, info, backing, size);
    return 0;
}

// Only a context of the fallback's makes one: the forwarded commands have none that names a blob.
static int vk_blob_create(void *ctx, uint32_t context, uint32_t resource, const void *commands, uint32_t commands_size,
                          uint64_t blob, void *backing, uint64_t size) {
    HostVk *vk = ctx;
    if (find_context(vk, context)) return -LINUX_EINVAL;
    int error = vk->fallback.blob_create(vk->fallback.ctx, context, resource, commands, commands_size, blob, backing, size);
    if (error) return error;
    if ((error = backing_add(vk, resource, backing, size)) && vk->fallback.resource_destroy)
        vk->fallback.resource_destroy(vk->fallback.ctx, resource);
    return error;
}

static void vk_resource_destroy(void *ctx, uint32_t resource) {
    HostVk *vk = ctx;
    for (uint32_t i = 0; i < vk->backing_count; ++i) {
        if (vk->backings[i].id == resource) {
            vk->backings[i] = vk->backings[--vk->backing_count];
            break;
        }
    }
    if (vk->has_fallback && vk->fallback.resource_destroy)
        vk->fallback.resource_destroy(vk->fallback.ctx, resource);
}

static void vk_context_attach(void *ctx, uint32_t context, uint32_t resource) {
    HostVk *vk = ctx;
    if (!find_context(vk, context) && vk->has_fallback && vk->fallback.context_attach)
        vk->fallback.context_attach(vk->fallback.ctx, context, resource);
}

static void vk_context_detach(void *ctx, uint32_t context, uint32_t resource) {
    HostVk *vk = ctx;
    if (!find_context(vk, context) && vk->has_fallback && vk->fallback.context_detach)
        vk->fallback.context_detach(vk->fallback.ctx, context, resource);
}

static int vk_transfer(void *ctx, uint32_t context, uint32_t resource, int to_host, uint32_t level,
                       const HostGpuBox *box, uint64_t offset, uint32_t stride, uint32_t layer_stride) {
    HostVk *vk = ctx;
    if (!find_context(vk, context) && vk->has_fallback && vk->fallback.transfer)
        return vk->fallback.transfer(vk->fallback.ctx, context, resource, to_host, level, box, offset, stride,
                                     layer_stride);
    return 0;
}

static int exec_one(HostVk *vk, VkContext *vc, uint32_t op, const unsigned char *p, uint32_t plen) {
    VkBacking *reply = vc->reply_res ? find_backing(vk, vc->reply_res) : NULL;
    switch ((VkWireOpcode)op) {
    case VK_OP_SET_REPLY_BLOB:
        if (plen < 4) return -LINUX_EINVAL;
        vc->reply_res = r32(p);
        return 0;
    case VK_OP_GET_DEVICE_INFO: {
        VkWireDeviceInfo info;
        memset(&info, 0, sizeof(info));
        if (vk->api.get_device_info) vk->api.get_device_info(vk->api.ctx, &info);
        if (reply && reply->backing && reply->size >= sizeof(info))
            memcpy(reply->backing, &info, sizeof(info));
        return 0;
    }
    case VK_OP_CREATE_BUFFER:
        if (plen < 16) return -LINUX_EINVAL;
        return vk->api.create_buffer ? vk->api.create_buffer(vk->api.ctx, r32(p), r64(p + 8), r32(p + 4)) : 0;
    case VK_OP_DESTROY_BUFFER:
        if (plen < 4) return -LINUX_EINVAL;
        if (vk->api.destroy_buffer) vk->api.destroy_buffer(vk->api.ctx, r32(p));
        return 0;
    case VK_OP_WRITE_BUFFER: {
        if (plen < 16) return -LINUX_EINVAL;
        uint32_t buf_id = r32(p), len = r32(p + 4);
        uint64_t off = r64(p + 8);
        if (16u + len > plen) return -LINUX_EINVAL;
        return vk->api.write_buffer ? vk->api.write_buffer(vk->api.ctx, buf_id, off, p + 16, len) : 0;
    }
    case VK_OP_READ_BUFFER: {
        if (plen < 16) return -LINUX_EINVAL;
        uint32_t buf_id = r32(p), len = r32(p + 4);
        uint64_t off = r64(p + 8);
        if (!reply || !reply->backing || reply->size < 4u + len) return -LINUX_EINVAL;
        int err = vk->api.read_buffer ? vk->api.read_buffer(vk->api.ctx, buf_id, off, reply->backing + 4, len) : 0;
        w32(reply->backing, err ? 0 : len);
        return err;
    }
    case VK_OP_COPY_BUFFER:
        if (plen < 32) return -LINUX_EINVAL;
        return vk->api.copy_buffer ? vk->api.copy_buffer(vk->api.ctx, r32(p), r32(p + 4), r64(p + 8), r64(p + 16),
                                                         r64(p + 24))
                                   : 0;
    case VK_OP_CREATE_SHADER: {
        if (plen < 8) return -LINUX_EINVAL;
        uint32_t sid = r32(p), cbytes = r32(p + 4);
        if (8u + cbytes > plen || (cbytes & 3u)) return -LINUX_EINVAL;
        return vk->api.create_shader ? vk->api.create_shader(vk->api.ctx, sid, (const uint32_t *)(p + 8), cbytes) : 0;
    }
    case VK_OP_DESTROY_SHADER:
        if (plen < 4) return -LINUX_EINVAL;
        if (vk->api.destroy_shader) vk->api.destroy_shader(vk->api.ctx, r32(p));
        return 0;
    case VK_OP_CREATE_COMPUTE_PIPELINE: {
        if (plen < 12) return -LINUX_EINVAL;
        uint32_t pid = r32(p), sid = r32(p + 4), elen = r32(p + 8);
        if (12u + elen > plen || elen >= 128) return -LINUX_EINVAL;
        char entry[128];
        memcpy(entry, p + 12, elen);
        entry[elen] = '\0';
        return vk->api.create_compute_pipeline ? vk->api.create_compute_pipeline(vk->api.ctx, pid, sid, entry) : 0;
    }
    case VK_OP_DESTROY_PIPELINE:
        if (plen < 4) return -LINUX_EINVAL;
        if (vk->api.destroy_pipeline) vk->api.destroy_pipeline(vk->api.ctx, r32(p));
        return 0;
    case VK_OP_DISPATCH: {
        if (plen < 24) return -LINUX_EINVAL;
        uint32_t pid = r32(p), gx = r32(p + 4), gy = r32(p + 8), gz = r32(p + 12);
        uint32_t nbind = r32(p + 16), push_len = r32(p + 20);
        if (nbind > VK_MAX_BINDINGS) return -LINUX_EINVAL;
        uint32_t bbytes = nbind * (uint32_t)sizeof(VkWireBinding);
        if (24u + bbytes + push_len > plen) return -LINUX_EINVAL;
        VkWireBinding bindings[VK_MAX_BINDINGS];
        if (nbind) memcpy(bindings, p + 24, bbytes);
        const void *push = push_len ? (p + 24 + bbytes) : NULL;
        return vk->api.dispatch ? vk->api.dispatch(vk->api.ctx, pid, gx, gy, gz, bindings, nbind, push, push_len) : 0;
    }
    case VK_OP_WAIT_IDLE: {
        int32_t res = vk->api.wait_idle ? vk->api.wait_idle(vk->api.ctx) : 0;
        if (reply && reply->backing && reply->size >= 4) w32(reply->backing, (uint32_t)res);
        return 0;
    }
    case VK_OP_CREATE_IMAGE: {
        if (plen < 20) return -LINUX_EINVAL;
        return vk->api.create_image
            ? vk->api.create_image(vk->api.ctx, r32(p), r32(p + 4), r32(p + 8), r32(p + 12), r32(p + 16))
            : 0;
    }
    case VK_OP_DESTROY_IMAGE: {
        if (plen < 4) return -LINUX_EINVAL;
        if (vk->api.destroy_image) vk->api.destroy_image(vk->api.ctx, r32(p));
        return 0;
    }
    case VK_OP_CREATE_SAMPLER: {
        if (plen < 20) return -LINUX_EINVAL;
        return vk->api.create_sampler
            ? vk->api.create_sampler(vk->api.ctx, r32(p), r32(p + 4), r32(p + 8), r32(p + 12), r32(p + 16))
            : 0;
    }
    case VK_OP_DESTROY_SAMPLER: {
        if (plen < 4) return -LINUX_EINVAL;
        if (vk->api.destroy_sampler) vk->api.destroy_sampler(vk->api.ctx, r32(p));
        return 0;
    }
    case VK_OP_COPY_BUFFER_TO_IMAGE: {
        if (plen < 20) return -LINUX_EINVAL;
        uint32_t dst_x = plen >= 24 ? r32(p + 20) : 0u;
        uint32_t dst_y = plen >= 28 ? r32(p + 24) : 0u;
        uint32_t dst_z = plen >= 32 ? r32(p + 28) : 0u;
        uint32_t mip   = plen >= 36 ? r32(p + 32) : 0u;
        return vk->api.copy_buffer_to_image
            ? vk->api.copy_buffer_to_image(vk->api.ctx, r32(p), r32(p + 4), r32(p + 8), r32(p + 12), r32(p + 16),
                                           dst_x, dst_y, dst_z, mip)
            : 0;
    }
    case VK_OP_CREATE_GRAPHICS_PIPELINE: {
        if (plen < sizeof(VkWireGraphicsPipelineDesc)) return -LINUX_EINVAL;
        VkWireGraphicsPipelineDesc desc;
        memcpy(&desc, p, sizeof(desc));
        return vk->api.create_graphics_pipeline ? vk->api.create_graphics_pipeline(vk->api.ctx, &desc) : 0;
    }
    case VK_OP_BEGIN_RENDER_PASS: {
        if (plen < sizeof(VkWireRenderPassBegin)) return -LINUX_EINVAL;
        VkWireRenderPassBegin rp;
        memcpy(&rp, p, sizeof(rp));
        return vk->api.begin_render_pass ? vk->api.begin_render_pass(vk->api.ctx, &rp) : 0;
    }
    case VK_OP_END_RENDER_PASS: {
        if (vk->api.end_render_pass) vk->api.end_render_pass(vk->api.ctx);
        return 0;
    }
    case VK_OP_DRAW: {
        if (plen < 28) return -LINUX_EINVAL;
        uint32_t pid = r32(p), vcnt = r32(p + 4), icnt = r32(p + 8), first_v = r32(p + 12), first_i = r32(p + 16);
        uint32_t nvbuf = r32(p + 20), nbind = r32(p + 24);
        if (nvbuf > 16 || nbind > VK_MAX_BINDINGS) return -LINUX_EINVAL;
        uint32_t vbytes = nvbuf * 8u, bbytes = nbind * (uint32_t)sizeof(VkWireBinding);
        if (28u + vbytes + bbytes > plen) return -LINUX_EINVAL;
        uint32_t vbufs[32];
        VkWireBinding bindings[VK_MAX_BINDINGS];
        if (nvbuf) memcpy(vbufs, p + 28, vbytes);
        if (nbind) memcpy(bindings, p + 28 + vbytes, bbytes);
        return vk->api.draw ? vk->api.draw(vk->api.ctx, pid, vcnt, icnt, first_v, first_i, vbufs, nvbuf, bindings, nbind) : 0;
    }
    case VK_OP_DRAW_INDEXED: {
        if (plen < 40) return -LINUX_EINVAL;
        uint32_t pid = r32(p), idx_cnt = r32(p + 4), icnt = r32(p + 8), first_idx = r32(p + 12);
        int32_t voff = (int32_t)r32(p + 16);
        uint32_t first_i = r32(p + 20), ibuf_id = r32(p + 24), idx_type = r32(p + 28);
        uint32_t nvbuf = r32(p + 32), nbind = r32(p + 36);
        if (nvbuf > 16 || nbind > VK_MAX_BINDINGS) return -LINUX_EINVAL;
        uint32_t vbytes = nvbuf * 8u, bbytes = nbind * (uint32_t)sizeof(VkWireBinding);
        if (40u + vbytes + bbytes > plen) return -LINUX_EINVAL;
        uint32_t vbufs[32];
        VkWireBinding bindings[VK_MAX_BINDINGS];
        if (nvbuf) memcpy(vbufs, p + 40, vbytes);
        if (nbind) memcpy(bindings, p + 40 + vbytes, bbytes);
        return vk->api.draw_indexed
            ? vk->api.draw_indexed(vk->api.ctx, pid, idx_cnt, icnt, first_idx, voff, first_i, ibuf_id, idx_type, vbufs, nvbuf, bindings, nbind)
            : 0;
    }
    case VK_OP_EXPORT_IMAGE: {
        if (plen < 8) return -LINUX_EINVAL;
        return vk->api.export_image ? vk->api.export_image(vk->api.ctx, r32(p), r32(p + 4)) : 0;
    }
    case VK_OP_SET_VIEWPORT: {
        if (plen < 24) return -LINUX_EINVAL;
        if (vk->api.set_viewport) {
            float vp[6];
            memcpy(vp, p, 24);
            vk->api.set_viewport(vk->api.ctx, vp[0], vp[1], vp[2], vp[3], vp[4], vp[5]);
        }
        return 0;
    }
    case VK_OP_SET_SCISSOR: {
        if (plen < 16) return -LINUX_EINVAL;
        if (vk->api.set_scissor) {
            vk->api.set_scissor(vk->api.ctx, (int32_t)r32(p), (int32_t)r32(p + 4), r32(p + 8), r32(p + 12));
        }
        return 0;
    }
    case VK_OP_SET_STENCIL_REF: {
        if (plen < 4) return -LINUX_EINVAL;
        if (vk->api.set_stencil_ref) vk->api.set_stencil_ref(vk->api.ctx, r32(p));
        return 0;
    }
    case VK_OP_SET_BLEND_CONSTANTS: {
        if (plen < 16) return -LINUX_EINVAL;
        if (vk->api.set_blend_constants) {
            float bc[4];
            memcpy(bc, p, 16);
            vk->api.set_blend_constants(vk->api.ctx, bc[0], bc[1], bc[2], bc[3]);
        }
        return 0;
    }
    case VK_OP_SET_DEPTH_BIAS: {
        if (plen < 12) return -LINUX_EINVAL;
        if (vk->api.set_depth_bias) {
            float db[3];
            memcpy(db, p, 12);
            vk->api.set_depth_bias(vk->api.ctx, db[0], db[1], db[2]);
        }
        return 0;
    }
    case VK_OP_BLIT_IMAGE: {
        if (plen < 44) return -LINUX_EINVAL;
        return vk->api.blit_image
            ? vk->api.blit_image(vk->api.ctx, r32(p + 0), r32(p + 4),
                                 (int32_t)r32(p + 8), (int32_t)r32(p + 12), (int32_t)r32(p + 16), (int32_t)r32(p + 20),
                                 (int32_t)r32(p + 24), (int32_t)r32(p + 28), (int32_t)r32(p + 32), (int32_t)r32(p + 36),
                                 r32(p + 40))
            : 0;
    }
    case VK_OP_RESOLVE_IMAGE: {
        if (plen < 16) return -LINUX_EINVAL;
        return vk->api.resolve_image
            ? vk->api.resolve_image(vk->api.ctx, r32(p + 0), r32(p + 4), r32(p + 8), r32(p + 12))
            : 0;
    }
    case VK_OP_COPY_IMAGE_TO_BUFFER: {
        if (plen < 32) return -LINUX_EINVAL;
        return vk->api.copy_image_to_buffer
            ? vk->api.copy_image_to_buffer(vk->api.ctx, r32(p + 0), r32(p + 4), r32(p + 8), r32(p + 12),
                                           r32(p + 16), r32(p + 20), r32(p + 24), r32(p + 28))
            : 0;
    }
    case VK_OP_DRAW_INDIRECT: {
        if (plen < 32) return -LINUX_EINVAL;
        uint32_t pid = r32(p + 0), ind_buf = r32(p + 4);
        uint64_t ind_off = r64(p + 8);
        uint32_t draw_cnt = r32(p + 16), stride = r32(p + 20);
        uint32_t nvbuf = r32(p + 24), nbind = r32(p + 28);
        if (nvbuf > 8 || nbind > VK_MAX_BINDINGS) return -LINUX_EINVAL;
        uint32_t vbytes = nvbuf * 8u, bbytes = nbind * (uint32_t)sizeof(VkWireBinding);
        if (32u + vbytes + bbytes > plen) return -LINUX_EINVAL;
        uint32_t vbufs[16];
        VkWireBinding bindings[VK_MAX_BINDINGS];
        if (nvbuf) memcpy(vbufs, p + 32, vbytes);
        if (nbind) memcpy(bindings, p + 32 + vbytes, bbytes);
        return vk->api.draw_indirect
            ? vk->api.draw_indirect(vk->api.ctx, pid, ind_buf, ind_off, draw_cnt, stride, vbufs, nvbuf, bindings, nbind)
            : 0;
    }
    case VK_OP_DRAW_INDEXED_INDIRECT: {
        if (plen < 40) return -LINUX_EINVAL;
        uint32_t pid = r32(p + 0), ind_buf = r32(p + 4);
        uint64_t ind_off = r64(p + 8);
        uint32_t draw_cnt = r32(p + 16), stride = r32(p + 20);
        uint32_t ibuf_id = r32(p + 24), idx_type = r32(p + 28);
        uint32_t nvbuf = r32(p + 32), nbind = r32(p + 36);
        if (nvbuf > 8 || nbind > VK_MAX_BINDINGS) return -LINUX_EINVAL;
        uint32_t vbytes = nvbuf * 8u, bbytes = nbind * (uint32_t)sizeof(VkWireBinding);
        if (40u + vbytes + bbytes > plen) return -LINUX_EINVAL;
        uint32_t vbufs[16];
        VkWireBinding bindings[VK_MAX_BINDINGS];
        if (nvbuf) memcpy(vbufs, p + 40, vbytes);
        if (nbind) memcpy(bindings, p + 40 + vbytes, bbytes);
        return vk->api.draw_indexed_indirect
            ? vk->api.draw_indexed_indirect(vk->api.ctx, pid, ind_buf, ind_off, draw_cnt, stride, ibuf_id, idx_type, vbufs, nvbuf, bindings, nbind)
            : 0;
    }
    default:
        return -LINUX_EINVAL;
    }
}

static int vk_submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    HostVk *vk = ctx;
    VkContext *vc = find_context(vk, context);
    if (!vc) {
        if (vk->has_fallback && vk->fallback.submit)
            return vk->fallback.submit(vk->fallback.ctx, context, commands, size, fence);
        return -LINUX_EINVAL;
    }
    const unsigned char *p = commands;
    uint32_t off = 0;
    while (off + VK_CMD_HEADER_BYTES <= size) {
        uint32_t op = r32(p + off);
        uint32_t total = r32(p + off + 4);
        if (total < VK_CMD_HEADER_BYTES || off + total > size) return -LINUX_EINVAL;
        int err = exec_one(vk, vc, op, p + off + VK_CMD_HEADER_BYTES, total - VK_CMD_HEADER_BYTES);
        if (err) return err;
        off += (total + 3u) & ~3u;
    }
    if (fence > vk->last_fence) vk->last_fence = fence;
    return 0;
}

static uint64_t vk_retired(void *ctx) {
    HostVk *vk = ctx;
    int pending = vk->api.async_pending && vk->api.async_pending(vk->api.ctx);
    uint64_t r = pending ? (vk->last_fence > 0 ? vk->last_fence - 1 : 0) : vk->last_fence;
    if (!pending && vk->has_fallback && vk->fallback.retired) {
        uint64_t fr = vk->fallback.retired(vk->fallback.ctx);
        if (fr > r) r = fr;
    }
    return r;
}

// The images of the fallback's resources. What Vulkan's commands name is their backing alone.

static int64_t vk_image_size(void *ctx, uint32_t resource, uint32_t level) {
    HostVk *vk = ctx;
    return vk->fallback.image_size(vk->fallback.ctx, resource, level);
}

static int vk_read(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, void *out, uint64_t size, uint64_t *place) {
    HostVk *vk = ctx;
    return vk->fallback.read(vk->fallback.ctx, resource, level, layer, out, size, place);
}

static int vk_write(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, const void *bytes, uint64_t size,
                    uint64_t place) {
    HostVk *vk = ctx;
    return vk->fallback.write(vk->fallback.ctx, resource, level, layer, bytes, size, place);
}

static int vk_context_failed(void *ctx, uint32_t context) {
    HostVk *vk = ctx;
    return !find_context(vk, context) && vk->fallback.context_failed(vk->fallback.ctx, context);
}

HostVk *host_vk_new(const HostVkApi *api, const HostGpu *fallback) {
    if (!api) return NULL;
    HostVk *vk = calloc(1, sizeof(*vk));
    if (!vk) return NULL;
    vk->api = *api;
    if (fallback) {
        vk->fallback = *fallback;
        vk->has_fallback = 1;
    }
    vk->gpu = (HostGpu){
        .ctx = vk,
        .capset_info = vk_capset_info,
        .capset = vk_capset,
        .context_create = vk_context_create,
        .context_destroy = vk_context_destroy,
        .resource_create = vk_resource_create,
        .blob_create = fallback && fallback->blob_create ? vk_blob_create : NULL,
        .resource_destroy = vk_resource_destroy,
        .context_attach = vk_context_attach,
        .context_detach = vk_context_detach,
        .transfer = vk_transfer,
        .submit = vk_submit,
        .retired = vk_retired,
    };
    if (fallback && fallback->read) {
        vk->gpu.image_size = vk_image_size, vk->gpu.read = vk_read, vk->gpu.write = vk_write;
        vk->gpu.context_failed = vk_context_failed;
    }
    return vk;
}

const HostGpu *host_vk_gpu(HostVk *vk) { return vk ? &vk->gpu : NULL; }

void host_vk_free(HostVk *vk) {
    if (!vk) return;
    if (vk->api.destroy) vk->api.destroy(vk->api.ctx);
    free(vk->backings);
    free(vk->contexts);
    free(vk);
}
