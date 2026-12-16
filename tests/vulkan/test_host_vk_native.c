// ASan+UBSan end-to-end test for host_vk_native.c Vulkan 1.1 Graphics callbacks
// (MRT, full Blend/Cull/Stencil, SPIR-V descriptor reflection, dynamic VP/SC/StencilRef,
//  and single-submit CommandBuffer batching).

#include "host/vulkan/host_vk_native.h"
#include "host/vulkan/vk_proto.h"

#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    int images_created, views_created, samplers_created, rps_created, fbs_created, gfx_pipes_created;
    int rps_destroyed, fbs_destroyed;
    int barriers, copy_b2i, begin_rp, end_rp, set_vp, set_sc, set_stref, bind_vb, bind_ib, bind_ds, draws, draw_idx, submits, desc_updates;
    uint32_t last_rp_atts, last_pipe_blend_atts, last_pipe_cull, last_pipe_ff, last_pipe_stencil, last_stref;
    uint32_t last_draw_inst, last_draw_idx_cnt;
    uint32_t desc_pool_resets;
} MockVkStats;

static uint8_t g_cmd[8192];
static uint32_t g_off = 0;

static uint8_t *push_cmd(uint32_t op, uint32_t plen) {
    uint32_t tot = (8u + plen + 3u) & ~3u;
    memcpy(g_cmd + g_off, &op, 4);
    memcpy(g_cmd + g_off + 4, &tot, 4);
    memset(g_cmd + g_off + 8, 0, tot - 8u);
    uint8_t *p = g_cmd + g_off + 8;
    g_off += tot;
    return p;
}

int main(int argc, char **argv) {
    const char *mock_path = (argc > 1 && argv[1][0]) ? argv[1] : "libMoltenVK.dylib";
    HostVkNative *vk = host_vk_native_new(NULL);
    assert(vk != NULL);
    const HostGpu *gpu = host_vk_native_gpu(vk);
    assert(gpu != NULL);
    assert(gpu->context_create(gpu->ctx, 1, VK_CAPSET_ID, "test") == 0);

    // 1. Create VBO(1), IBO(2), UBO(3), Staging(4), 2 MRT color images(10,11), D24S8(12), Sampler(20)
    for (uint32_t id = 1; id <= 4; ++id) {
        uint8_t *p = push_cmd(VK_OP_CREATE_BUFFER, 16);
        uint32_t u = 0xFF;
        uint64_t sz = 1024;
        memcpy(p, &id, 4);
        memcpy(p + 4, &u, 4);
        memcpy(p + 8, &sz, 8);
    }
    uint32_t imgs[3][4] = { {10, 128, 128, 37}, {11, 128, 128, 97}, {12, 128, 128, 129} };
    for (int i = 0; i < 3; ++i) {
        uint8_t *p = push_cmd(VK_OP_CREATE_IMAGE, 20);
        uint32_t u = 0;
        memcpy(p + 0, &imgs[i][0], 4);
        memcpy(p + 4, &imgs[i][1], 4);
        memcpy(p + 8, &imgs[i][2], 4);
        memcpy(p + 12, &imgs[i][3], 4);
        memcpy(p + 16, &u, 4);
    }
    {
        uint8_t *p = push_cmd(VK_OP_CREATE_SAMPLER, 20);
        uint32_t s[5] = {20, 1, 1, 0, 0};
        memcpy(p, s, 20);
    }
    {
        uint8_t *p = push_cmd(VK_OP_COPY_BUFFER_TO_IMAGE, 20);
        uint32_t c[5] = {4, 10, 128, 128, 512};
        memcpy(p, c, 20);
    }

    // 2. Create VS(30) with UBO at set=0 binding=0, FS(31) with CombinedImageSampler at set=1 binding=0
    uint32_t vs_spv[] = {
        0x07230203u, 0x00010000u, 0u, 10u, 0u,
        (4u << 16) | 71u, 5u, 34u, 0u, // OpDecorate %5 DescriptorSet 0
        (4u << 16) | 71u, 5u, 33u, 0u, // OpDecorate %5 Binding 0
        (4u << 16) | 32u, 4u, 2u, 3u,  // OpTypePointer %4 Uniform %3
        (4u << 16) | 59u, 4u, 5u, 2u,  // OpVariable %4 %5 Uniform
    };
    uint32_t fs_spv[] = {
        0x07230203u, 0x00010000u, 0u, 10u, 0u,
        (4u << 16) | 71u, 6u, 34u, 1u, // OpDecorate %6 DescriptorSet 1
        (4u << 16) | 71u, 6u, 33u, 0u, // OpDecorate %6 Binding 0
        (3u << 16) | 27u, 3u, 2u,      // OpTypeSampledImage %3 %2
        (4u << 16) | 32u, 5u, 0u, 3u,  // OpTypePointer %5 UniformConstant %3
        (4u << 16) | 59u, 5u, 6u, 0u,  // OpVariable %5 %6 UniformConstant
    };
    {
        uint8_t *p = push_cmd(VK_OP_CREATE_SHADER, 8u + (uint32_t)sizeof(vs_spv));
        uint32_t id = 30, cb = (uint32_t)sizeof(vs_spv);
        memcpy(p, &id, 4);
        memcpy(p + 4, &cb, 4);
        memcpy(p + 8, vs_spv, cb);
    }
    {
        uint8_t *p = push_cmd(VK_OP_CREATE_SHADER, 8u + (uint32_t)sizeof(fs_spv));
        uint32_t id = 31, cb = (uint32_t)sizeof(fs_spv);
        memcpy(p, &id, 4);
        memcpy(p + 4, &cb, 4);
        memcpy(p + 8, fs_spv, cb);
    }

    // 3. Create 2-target MRT Graphics Pipeline with full Blend + Back-Cull + CW + Stencil
    {
        VkWireGraphicsPipelineDesc d;
        memset(&d, 0, sizeof(d));
        d.pipe_id = 40;
        d.vs_shader_id = 30;
        d.fs_shader_id = 31;
        d.color_format = 37;
        d.depth_format = 129;
        d.topology = 3;
        d.cull_mode = 2;
        d.front_face = 1;
        d.flags = 1 | 2 | 4;
        d.depth_compare_op = 1;
        d.color_count = 2;
        d.color_formats[0] = 37;
        d.color_formats[1] = 97;
        d.blend_states[0] = (VkWireBlendState){1, 6, 7, 0, 1, 7, 0, 0xF};
        d.blend_states[1] = (VkWireBlendState){0, 1, 0, 0, 1, 0, 0, 0xF};
        d.stencil_enable = 1;
        d.stencil_read_mask = 0xFF;
        d.stencil_write_mask = 0x0F;
        d.stencil_front = (VkWireStencilFace){0, 2, 0, 7};
        d.stencil_back = (VkWireStencilFace){0, 0, 0, 7};
        memcpy(push_cmd(VK_OP_CREATE_GRAPHICS_PIPELINE, (uint32_t)sizeof(d)), &d, sizeof(d));
    }

    // 4. Begin MRT RenderPass, dynamic VP/SC/StencilRef, Draw + DrawIndexed, EndRP, Export, WaitIdle
    {
        VkWireRenderPassBegin rp;
        memset(&rp, 0, sizeof(rp));
        rp.color_img_id = 10;
        rp.depth_img_id = 12;
        rp.flags = 1 | 2 | 4;
        rp.clear_depth = 1.0f;
        rp.color_count = 2;
        rp.extra_color_img_ids[0] = 11;
        rp.color_clear_mask = 3;
        rp.clear_stencil = 5;
        memcpy(push_cmd(VK_OP_BEGIN_RENDER_PASS, (uint32_t)sizeof(rp)), &rp, sizeof(rp));
    }
    { float vp[6] = {0, 0, 128, 128, 0, 1}; memcpy(push_cmd(VK_OP_SET_VIEWPORT, 24), vp, 24); }
    { int32_t sc[4] = {0, 0, 128, 128}; memcpy(push_cmd(VK_OP_SET_SCISSOR, 16), sc, 16); }
    { uint32_t r = 7; memcpy(push_cmd(VK_OP_SET_STENCIL_REF, 4), &r, 4); }
    {
        uint32_t vbufs[2] = {1, 0};
        VkWireBinding b[2] = {
            { .binding = 0, .buf_id = 3, .offset = 0, .range = 64 },
            { .binding = 0x80000000u | (1u << 16) | 0u, .buf_id = 0, .offset = 10, .range = 20 },
        };
        uint8_t *p = push_cmd(VK_OP_DRAW, 28u + 8u + (uint32_t)sizeof(b));
        uint32_t hdr[7] = {40, 36, 16, 0, 0, 1, 2};
        memcpy(p, hdr, 28);
        memcpy(p + 28, vbufs, 8);
        memcpy(p + 36, b, sizeof(b));
    }
    {
        uint32_t vbufs[2] = {1, 0};
        uint8_t *p = push_cmd(VK_OP_DRAW_INDEXED, 40u + 8u);
        uint32_t hdr[10] = {40, 1080, 1, 0, 0, 0, 2, 1, 1, 0};
        memcpy(p, hdr, 40);
        memcpy(p + 40, vbufs, 8);
    }
    push_cmd(VK_OP_END_RENDER_PASS, 0);
    { uint32_t ex[2] = {10, 99}; memcpy(push_cmd(VK_OP_EXPORT_IMAGE, 8), ex, 8); }
    push_cmd(VK_OP_WAIT_IDLE, 0);

    assert(gpu->submit(gpu->ctx, 1, g_cmd, g_off, 0) == 0);

    void *lib = dlopen(mock_path, RTLD_NOLOAD | RTLD_LAZY);
    assert(lib != NULL);
    const MockVkStats *(*get_stats)(void) = (const MockVkStats *(*)(void))dlsym(lib, "mock_vk_stats");
    assert(get_stats != NULL);
    const MockVkStats *st = get_stats();
    assert(st->images_created == 3);
    assert(st->views_created == 3);
    assert(st->samplers_created == 1);
    assert(st->barriers == 2);
    assert(st->copy_b2i == 1);
    assert(st->gfx_pipes_created == 1);
    assert(st->last_pipe_blend_atts == 2);
    assert(st->last_pipe_cull == 2);
    assert(st->last_pipe_ff == 1);
    assert(st->last_pipe_stencil == 1);
    assert(st->last_rp_atts == 3);
    assert(st->begin_rp == 1 && st->end_rp == 1);
    assert(st->set_vp >= 2 && st->set_sc >= 2 && st->set_stref >= 1 && st->last_stref == 7);
    assert(st->bind_vb == 2 && st->bind_ib == 1);
    assert(st->bind_ds == 2 && st->desc_updates == 2);
    assert(st->draws == 1 && st->last_draw_inst == 16);
    assert(st->draw_idx == 1 && st->last_draw_idx_cnt == 1080);
    assert(st->submits == 1);
    assert(st->desc_pool_resets == 1);
    assert(st->fbs_destroyed == st->fbs_created);

    gpu->context_destroy(gpu->ctx, 1);
    host_vk_native_free(vk);
    printf("host_vk_native: Vulkan 1.1 Graphics (MRT + Blend/Cull/Stencil + SPIR-V reflect + Dynamic VP/SC/Stencil + Batched Submit) ok\n");
    return 0;
}
