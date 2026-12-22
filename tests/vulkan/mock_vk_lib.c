// Mock Vulkan 1.1 shared library (libMoltenVK.dylib / libvulkan.so.1) for ASan+UBSan
// verification of runtime/host/vulkan/host_vk_native.c without requiring a physical Vulkan driver.

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint64_t VkHandle;

static uint64_t g_next_h = 100;

typedef struct {
    int images_created, views_created, samplers_created, rps_created, fbs_created, gfx_pipes_created;
    int rps_destroyed, fbs_destroyed;
    int barriers, copy_b2i, begin_rp, end_rp, set_vp, set_sc, set_stref, bind_vb, bind_ib, bind_ds, draws, draw_idx, submits, desc_updates;
    uint32_t last_rp_atts, last_pipe_blend_atts, last_pipe_cull, last_pipe_ff, last_pipe_stencil, last_stref;
    uint32_t last_draw_inst, last_draw_idx_cnt;
    uint32_t desc_pool_resets;
} MockVkStats;

static MockVkStats g_stats;

__attribute__((visibility("default"))) const MockVkStats *mock_vk_stats(void) {
    return &g_stats;
}

static VkResult m_CreateInstance(const void *ci, const void *a, void **out) { (void)ci; (void)a; *out = (void *)0x1111; return 0; }
static void m_DestroyInstance(void *i, const void *a) { (void)i; (void)a; }
static VkResult m_EnumPhys(void *i, uint32_t *cnt, void **out) { (void)i; if (!out) { *cnt = 1; return 0; } out[0] = (void *)0x2222; *cnt = 1; return 0; }
static void m_GetProps(void *pd, void *out) {
    (void)pd;
    memset(out, 0, 512);
    uint32_t v = (1u << 22) | (1u << 12);
    memcpy(out, &v, 4);
    memcpy((char *)out + 20, "MockNativeVulkan11", 19);
}
static void m_GetMemProps(void *pd, void *out) {
    (void)pd;
    memset(out, 0, 512);
    uint32_t *u = out;
    u[0] = 1;
    u[1] = 0x7; // DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT
    u[2] = 0;
    u[65] = 1;
    uint64_t sz = 256ull * 1024 * 1024;
    memcpy((char *)out + 4 + 32 * 8 + 4, &sz, 8);
}
static void m_GetQF(void *pd, uint32_t *cnt, void *out) {
    (void)pd;
    if (!out) { *cnt = 1; return; }
    uint32_t *u = out;
    u[0] = 0x3; // GRAPHICS | COMPUTE
    u[1] = 1;
    *cnt = 1;
}
static VkResult m_CreateDevice(void *pd, const void *ci, const void *a, void **out) { (void)pd; (void)ci; (void)a; *out = (void *)0x3333; return 0; }
static void m_DestroyDevice(void *d, const void *a) { (void)d; (void)a; }
static void m_GetQueue(void *d, uint32_t f, uint32_t idx, void **out) { (void)d; (void)f; (void)idx; *out = (void *)0x4444; }
static VkResult m_CreateBuf(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; *out = g_next_h++; return 0; }
static void m_DestroyBuf(void *d, VkHandle b, const void *a) { (void)d; (void)b; (void)a; }
static void m_GetMemReq(void *d, VkHandle b, uint64_t *req) { (void)d; (void)b; req[0] = 4096; req[1] = 16; ((uint32_t *)&req[2])[0] = 1; }
static VkResult m_AllocMem(void *d, const void *ai, const void *a, VkHandle *out) {
    (void)d; (void)a;
    uint64_t sz = 4096;
    memcpy(&sz, (const char *)ai + 16, 8);
    void *p = calloc(1, sz ? (size_t)sz : 4096u);
    *out = (VkHandle)(uintptr_t)p;
    return p ? 0 : -2;
}
static void m_FreeMem(void *d, VkHandle m, const void *a) { (void)d; (void)a; free((void *)(uintptr_t)m); }
static VkResult m_BindMem(void *d, VkHandle o, VkHandle m, uint64_t off) { (void)d; (void)o; (void)m; (void)off; return 0; }
static VkResult m_MapMem(void *d, VkHandle m, uint64_t o, uint64_t s, VkFlags f, void **pp) { (void)d; (void)o; (void)s; (void)f; *pp = (void *)(uintptr_t)m; return 0; }
static void m_UnmapMem(void *d, VkHandle m) { (void)d; (void)m; }
static VkResult m_CreateShader(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; *out = g_next_h++; return 0; }
static void m_DestroyShader(void *d, VkHandle s, const void *a) { (void)d; (void)s; (void)a; }
static VkResult m_CreateDSL(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; *out = g_next_h++; return 0; }
static void m_DestroyDSL(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_CreatePL(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; *out = g_next_h++; return 0; }
static void m_DestroyPL(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_CreateCP(void *d, VkHandle c, uint32_t n, const void *ci, const void *a, VkHandle *out) { (void)d; (void)c; (void)n; (void)ci; (void)a; *out = g_next_h++; return 0; }
static void m_DestroyPipe(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_CreateDP(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; *out = g_next_h++; return 0; }
static void m_DestroyDP(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_ResetDP(void *d, VkHandle h, VkFlags f) { (void)d; (void)h; (void)f; g_stats.desc_pool_resets++; return 0; }
static VkResult m_AllocDS(void *d, const void *ai, VkHandle *out) { (void)d; (void)ai; *out = g_next_h++; return 0; }
static void m_UpdateDS(void *d, uint32_t nw, const void *w, uint32_t nc, const void *c) { (void)d; (void)w; (void)nc; (void)c; g_stats.desc_updates += (int)nw; }
static VkResult m_CreateCmdPool(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; *out = g_next_h++; return 0; }
static void m_DestroyCmdPool(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_AllocCB(void *d, const void *ai, void **out) { (void)d; (void)ai; *out = (void *)(uintptr_t)(g_next_h++); return 0; }
static VkResult m_ResetCB(void *cb, VkFlags f) { (void)cb; (void)f; return 0; }
static VkResult m_BeginCB(void *cb, const void *bi) { (void)cb; (void)bi; return 0; }
static VkResult m_EndCB(void *cb) { (void)cb; return 0; }
static void m_BindPipe(void *cb, uint32_t bp, VkHandle p) { (void)cb; (void)bp; (void)p; }
static void m_BindDS(void *cb, uint32_t bp, VkHandle pl, uint32_t fs, uint32_t cnt, const VkHandle *ds, uint32_t dc, const uint32_t *doff) {
    (void)cb; (void)bp; (void)pl; (void)fs; (void)cnt; (void)ds; (void)dc; (void)doff;
    g_stats.bind_ds++;
}
static void m_PushC(void *cb, VkHandle pl, VkFlags st, uint32_t o, uint32_t s, const void *v) { (void)cb; (void)pl; (void)st; (void)o; (void)s; (void)v; }
static void m_Dispatch(void *cb, uint32_t x, uint32_t y, uint32_t z) { (void)cb; (void)x; (void)y; (void)z; }
static VkResult m_Submit(void *q, uint32_t n, const void *si, VkHandle f) { (void)q; (void)n; (void)si; (void)f; g_stats.submits++; return 0; }
static VkResult m_WaitIdle(void *q) { (void)q; return 0; }

static VkResult m_CreateImage(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; g_stats.images_created++; *out = g_next_h++; return 0; }
static void m_DestroyImage(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_CreateIV(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; g_stats.views_created++; *out = g_next_h++; return 0; }
static void m_DestroyIV(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_CreateSampler(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; g_stats.samplers_created++; *out = g_next_h++; return 0; }
static void m_DestroySampler(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; }
static VkResult m_CreateRP(void *d, const void *ci, const void *a, VkHandle *out) {
    (void)d; (void)a;
    g_stats.rps_created++;
    size_t off_ac = sizeof(void *) == 4 ? 12 : 20;
    memcpy(&g_stats.last_rp_atts, (const char *)ci + off_ac, 4);
    *out = g_next_h++;
    return 0;
}
static void m_DestroyRP(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; g_stats.rps_destroyed++; }
static VkResult m_CreateFB(void *d, const void *ci, const void *a, VkHandle *out) { (void)d; (void)ci; (void)a; g_stats.fbs_created++; *out = g_next_h++; return 0; }
static void m_DestroyFB(void *d, VkHandle h, const void *a) { (void)d; (void)h; (void)a; g_stats.fbs_destroyed++; }
static VkResult m_CreateGP(void *d, VkHandle c, uint32_t n, const void *ci, const void *a, VkHandle *out) {
    (void)d; (void)c; (void)n; (void)a;
    g_stats.gfx_pipes_created++;
    const char *rs = NULL, *ds = NULL, *cb = NULL;
    size_t off_rs = sizeof(void *) == 4 ? 36 : 64;
    size_t off_ds = sizeof(void *) == 4 ? 44 : 80;
    size_t off_cb = sizeof(void *) == 4 ? 48 : 88;
    memcpy(&rs, (const char *)ci + off_rs, sizeof(rs));
    memcpy(&ds, (const char *)ci + off_ds, sizeof(ds));
    memcpy(&cb, (const char *)ci + off_cb, sizeof(cb));
    if (rs) {
        size_t o = sizeof(void *) == 4 ? 24 : 32;
        memcpy(&g_stats.last_pipe_cull, rs + o, 4);
        memcpy(&g_stats.last_pipe_ff, rs + o + 4, 4);
    }
    if (ds) {
        size_t o = sizeof(void *) == 4 ? 28 : 36;
        memcpy(&g_stats.last_pipe_stencil, ds + o, 4);
    }
    if (cb) {
        size_t o = sizeof(void *) == 4 ? 20 : 28;
        memcpy(&g_stats.last_pipe_blend_atts, cb + o, 4);
    }
    *out = g_next_h++;
    return 0;
}
static void m_BeginRP(void *cb, const void *bi, uint32_t c) { (void)cb; (void)bi; (void)c; g_stats.begin_rp++; }
static void m_EndRP(void *cb) { (void)cb; g_stats.end_rp++; }
static void m_BindVB(void *cb, uint32_t f, uint32_t c, const VkHandle *b, const uint64_t *o) { (void)cb; (void)f; (void)c; (void)b; (void)o; g_stats.bind_vb++; }
static void m_BindIB(void *cb, VkHandle b, uint64_t o, uint32_t t) { (void)cb; (void)b; (void)o; (void)t; g_stats.bind_ib++; }
static void m_SetVP(void *cb, uint32_t f, uint32_t c, const void *vp) { (void)cb; (void)f; (void)c; (void)vp; g_stats.set_vp++; }
static void m_SetSC(void *cb, uint32_t f, uint32_t c, const void *sc) { (void)cb; (void)f; (void)c; (void)sc; g_stats.set_sc++; }
static void m_SetStRef(void *cb, uint32_t fm, uint32_t r) { (void)cb; (void)fm; g_stats.set_stref++; g_stats.last_stref = r; }
static void m_Draw(void *cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) { (void)cb; (void)vc; (void)fv; (void)fi; g_stats.draws++; g_stats.last_draw_inst = ic; }
static void m_DrawIdx(void *cb, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t finst) { (void)cb; (void)inst; (void)fi; (void)vo; (void)finst; g_stats.draw_idx++; g_stats.last_draw_idx_cnt = ic; }
static void m_CopyB2I(void *cb, VkHandle b, VkHandle im, uint32_t l, uint32_t n, const void *r) { (void)cb; (void)b; (void)im; (void)l; (void)n; (void)r; g_stats.copy_b2i++; }
static void m_Barrier(void *cb, VkFlags s, VkFlags d, VkFlags f, uint32_t a, const void *b, uint32_t c, const void *e, uint32_t n, const void *im) {
    (void)cb; (void)s; (void)d; (void)f; (void)a; (void)b; (void)c; (void)e; (void)n; (void)im;
    g_stats.barriers++;
}

static void *lookup(const char *n) {
    static const struct { const char *k; void *v; } tbl[] = {
        {"vkCreateInstance", (void *)m_CreateInstance},
        {"vkDestroyInstance", (void *)m_DestroyInstance},
        {"vkEnumeratePhysicalDevices", (void *)m_EnumPhys},
        {"vkGetPhysicalDeviceProperties", (void *)m_GetProps},
        {"vkGetPhysicalDeviceMemoryProperties", (void *)m_GetMemProps},
        {"vkGetPhysicalDeviceQueueFamilyProperties", (void *)m_GetQF},
        {"vkCreateDevice", (void *)m_CreateDevice},
        {"vkDestroyDevice", (void *)m_DestroyDevice},
        {"vkGetDeviceQueue", (void *)m_GetQueue},
        {"vkCreateBuffer", (void *)m_CreateBuf},
        {"vkDestroyBuffer", (void *)m_DestroyBuf},
        {"vkGetBufferMemoryRequirements", (void *)m_GetMemReq},
        {"vkAllocateMemory", (void *)m_AllocMem},
        {"vkFreeMemory", (void *)m_FreeMem},
        {"vkBindBufferMemory", (void *)m_BindMem},
        {"vkMapMemory", (void *)m_MapMem},
        {"vkUnmapMemory", (void *)m_UnmapMem},
        {"vkCreateShaderModule", (void *)m_CreateShader},
        {"vkDestroyShaderModule", (void *)m_DestroyShader},
        {"vkCreateDescriptorSetLayout", (void *)m_CreateDSL},
        {"vkDestroyDescriptorSetLayout", (void *)m_DestroyDSL},
        {"vkCreatePipelineLayout", (void *)m_CreatePL},
        {"vkDestroyPipelineLayout", (void *)m_DestroyPL},
        {"vkCreateComputePipelines", (void *)m_CreateCP},
        {"vkDestroyPipeline", (void *)m_DestroyPipe},
        {"vkCreateDescriptorPool", (void *)m_CreateDP},
        {"vkDestroyDescriptorPool", (void *)m_DestroyDP},
        {"vkResetDescriptorPool", (void *)m_ResetDP},
        {"vkAllocateDescriptorSets", (void *)m_AllocDS},
        {"vkUpdateDescriptorSets", (void *)m_UpdateDS},
        {"vkCreateCommandPool", (void *)m_CreateCmdPool},
        {"vkDestroyCommandPool", (void *)m_DestroyCmdPool},
        {"vkAllocateCommandBuffers", (void *)m_AllocCB},
        {"vkResetCommandBuffer", (void *)m_ResetCB},
        {"vkBeginCommandBuffer", (void *)m_BeginCB},
        {"vkEndCommandBuffer", (void *)m_EndCB},
        {"vkCmdBindPipeline", (void *)m_BindPipe},
        {"vkCmdBindDescriptorSets", (void *)m_BindDS},
        {"vkCmdPushConstants", (void *)m_PushC},
        {"vkCmdDispatch", (void *)m_Dispatch},
        {"vkQueueSubmit", (void *)m_Submit},
        {"vkQueueWaitIdle", (void *)m_WaitIdle},
        {"vkCreateImage", (void *)m_CreateImage},
        {"vkDestroyImage", (void *)m_DestroyImage},
        {"vkGetImageMemoryRequirements", (void *)m_GetMemReq},
        {"vkBindImageMemory", (void *)m_BindMem},
        {"vkCreateImageView", (void *)m_CreateIV},
        {"vkDestroyImageView", (void *)m_DestroyIV},
        {"vkCreateSampler", (void *)m_CreateSampler},
        {"vkDestroySampler", (void *)m_DestroySampler},
        {"vkCreateRenderPass", (void *)m_CreateRP},
        {"vkDestroyRenderPass", (void *)m_DestroyRP},
        {"vkCreateFramebuffer", (void *)m_CreateFB},
        {"vkDestroyFramebuffer", (void *)m_DestroyFB},
        {"vkCreateGraphicsPipelines", (void *)m_CreateGP},
        {"vkCmdBeginRenderPass", (void *)m_BeginRP},
        {"vkCmdEndRenderPass", (void *)m_EndRP},
        {"vkCmdBindVertexBuffers", (void *)m_BindVB},
        {"vkCmdBindIndexBuffer", (void *)m_BindIB},
        {"vkCmdSetViewport", (void *)m_SetVP},
        {"vkCmdSetScissor", (void *)m_SetSC},
        {"vkCmdSetStencilReference", (void *)m_SetStRef},
        {"vkCmdDraw", (void *)m_Draw},
        {"vkCmdDrawIndexed", (void *)m_DrawIdx},
        {"vkCmdCopyBufferToImage", (void *)m_CopyB2I},
        {"vkCmdPipelineBarrier", (void *)m_Barrier},
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); ++i) {
        if (strcmp(tbl[i].k, n) == 0) return tbl[i].v;
    }
    return NULL;
}

__attribute__((visibility("default"))) void *vkGetDeviceProcAddr(void *d, const char *n) {
    (void)d;
    return lookup(n);
}

__attribute__((visibility("default"))) void *vkGetInstanceProcAddr(void *i, const char *n) {
    (void)i;
    return strcmp(n, "vkGetDeviceProcAddr") == 0 ? (void *)vkGetDeviceProcAddr : lookup(n);
}
