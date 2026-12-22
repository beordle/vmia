// Guest Vulkan 1.1 ICD (libvulkan_vmia.so) forwarding over virtio-gpu (HOST_GPU_CAPSET_VULKAN = 26).
// Zero libc dependency: uses raw Linux syscalls (guest/gles/sys_linux.h) so it works on both
// musl and glibc guests across x86-64 and AArch64. Maps -ENODEV from hot-unplug or live migration
// to standard VK_ERROR_DEVICE_LOST (-4).

#include "guest/gles/sys_linux.h"
#include "host/vulkan/vk_proto.h"

#include <stddef.h>
#include <stdint.h>

#define VK_EXPORT __attribute__((visibility("default")))

// Minimal Vulkan 1.1 ABI types & constants (Khronos vulkan_core.h).
typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;
// Non-dispatchable Vulkan handles are ALWAYS 64-bit (uint64_t) on both 32-bit and 64-bit ABIs!
typedef uint64_t VkHandle64;
static inline VkHandle64 ptr_to_h64(void *p) { return (VkHandle64)(uintptr_t)p; }
static inline void *h64_to_ptr(VkHandle64 h) { return (void *)(uintptr_t)h; }

enum {
    VK_SUCCESS = 0,
    VK_NOT_READY = 1,
    VK_ERROR_OUT_OF_HOST_MEMORY = -1,
    VK_ERROR_INITIALIZATION_FAILED = -3,
    VK_ERROR_DEVICE_LOST = -4,
    VK_ERROR_EXTENSION_NOT_PRESENT = -7,
    VK_ICD_LOADER_MAGIC = 0x01CDC0DE,
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x1,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x2,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x4,
    VK_QUEUE_GRAPHICS_BIT = 0x1,
    VK_QUEUE_COMPUTE_BIT = 0x2,
    VK_QUEUE_TRANSFER_BIT = 0x4,
};

// DRM virtio-gpu ioctls (include/uapi/drm/virtgpu_drm.h).
#define DRM_IOC(dir, nr, sz) (((unsigned long)(dir) << 30) | ((unsigned long)(sz) << 16) | (0x64ul << 8) | (unsigned long)(nr))
#define IOCTL_VIRTGPU_MAP DRM_IOC(3, 0x41, 16)
#define IOCTL_VIRTGPU_EXECBUFFER DRM_IOC(1, 0x42, 48)
#define IOCTL_VIRTGPU_WAIT DRM_IOC(3, 0x48, 8)
#define IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB DRM_IOC(3, 0x4a, 48)
#define IOCTL_VIRTGPU_CONTEXT_INIT DRM_IOC(3, 0x4b, 16)

static void vk_memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = dst;
    const unsigned char *s = src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

static void vk_memset(void *dst, int c, size_t n) {
    unsigned char *d = dst;
    for (size_t i = 0; i < n; ++i) d[i] = (unsigned char)c;
}

static size_t vk_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

static int vk_streq(const char *a, const char *b) {
    while (*a && *b && *a == *b) ++a, ++b;
    return *a == *b;
}

static void *g_vk_free4k = NULL;
static uint32_t g_vk_free4k_cnt = 0;
static void *g_vk_free8k = NULL;
static uint32_t g_vk_free8k_cnt = 0;

static void *vk_alloc(size_t size) {
    size_t total = (size + 16 + 4095) & ~(size_t)4095;
    if (total == 4096 && g_vk_free4k) {
        void *p = g_vk_free4k;
        g_vk_free4k = *(void **)p;
        g_vk_free4k_cnt--;
        *(size_t *)p = total;
        return (unsigned char *)p + 16;
    }
    if (total == 8192 && g_vk_free8k) {
        void *p = g_vk_free8k;
        g_vk_free8k = *(void **)p;
        g_vk_free8k_cnt--;
        *(size_t *)p = total;
        return (unsigned char *)p + 16;
    }
    void *p = sys_mmap(NULL, total, 3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
    if ((intptr_t)p < 0 && (intptr_t)p > -4096) return NULL;
    *(size_t *)p = total;
    return (unsigned char *)p + 16;
}

static void vk_free(void *ptr) {
    if (!ptr) return;
    unsigned char *base = (unsigned char *)ptr - 16;
    size_t total = *(size_t *)base;
    if (total == 4096 && g_vk_free4k_cnt < 512) {
        *(void **)base = g_vk_free4k;
        g_vk_free4k = base;
        g_vk_free4k_cnt++;
        return;
    }
    if (total == 8192 && g_vk_free8k_cnt < 256) {
        *(void **)base = g_vk_free8k;
        g_vk_free8k = base;
        g_vk_free8k_cnt++;
        return;
    }
    sys_munmap(base, total);
}

// ---- Wire transport over /dev/dri/renderD128 ----------------------------------------------------

typedef struct {
    int fd;
    int lost;
    uint32_t reply_bo;
    uint32_t reply_res;
    unsigned char *reply_map;
    size_t reply_size;
    unsigned char *cmd;
    size_t cmd_len;
    size_t cmd_cap;
    uint32_t next_id;
} VkTransport;

static int transport_submit(VkTransport *t, int wait_reply) {
    if (!t || t->lost) return -19;
    if (!t->cmd_len) return 0;
    uint32_t handles[1] = {t->reply_bo};
    struct {
        uint32_t flags, size;
        uint64_t command, bo_handles;
        uint32_t num_bo_handles;
        int32_t fence_fd;
        uint32_t ring_idx, pad;
    } eb;
    vk_memset(&eb, 0, sizeof(eb));
    eb.size = (uint32_t)t->cmd_len;
    eb.command = (uint64_t)(uintptr_t)t->cmd;
    eb.bo_handles = (uint64_t)(uintptr_t)handles;
    eb.num_bo_handles = 1;
    eb.fence_fd = -1;
    long r = sys_ioctl(t->fd, IOCTL_VIRTGPU_EXECBUFFER, &eb);
    t->cmd_len = 0;
    if (r < 0) {
        if (r == -19) t->lost = 1; // -ENODEV: GPU hot-unplugged or retired across migration
        return (int)r;
    }
    if (wait_reply) {
        struct { uint32_t handle, flags; } w = {t->reply_bo, 0};
        long wr = sys_ioctl(t->fd, IOCTL_VIRTGPU_WAIT, &w);
        if (wr < 0) {
            if (wr == -19) t->lost = 1;
            return (int)wr;
        }
    }
    return 0;
}

static unsigned char *transport_begin(VkTransport *t, uint32_t op, size_t payload_bytes) {
    size_t total = VK_CMD_HEADER_BYTES + payload_bytes;
    size_t aligned = (total + 3u) & ~(size_t)3u;
    if (t->cmd_len + aligned > t->cmd_cap) {
        if (transport_submit(t, 0) < 0) return NULL;
        if (aligned > t->cmd_cap) {
            size_t ncap = (aligned + 65535u) & ~(size_t)65535u;
            unsigned char *nb = vk_alloc(ncap);
            if (!nb) return NULL;
            vk_free(t->cmd);
            t->cmd = nb;
            t->cmd_cap = ncap;
        }
    }
    unsigned char *dst = t->cmd + t->cmd_len;
    uint32_t u_op = op, u_tot = (uint32_t)total;
    vk_memcpy(dst, &u_op, 4);
    vk_memcpy(dst + 4, &u_tot, 4);
    if (aligned > total) vk_memset(dst + total, 0, aligned - total);
    t->cmd_len += aligned;
    return dst + VK_CMD_HEADER_BYTES;
}

static VkTransport *g_active_transport = NULL;
static uint32_t g_last_color_img_id = 0;
static uint8_t g_query_written[1024];
static uint8_t g_query_is_ts[1024];
static uint64_t g_query_ts_val[1024];
static uint64_t g_query_ts_clock = 1000ull;
static uint32_t g_next_query_pool_id = 1u;

static int transport_open(VkTransport *t) {
    vk_memset(t, 0, sizeof(*t));
    t->fd = sys_open_rw("/dev/dri/renderD128");
    if (t->fd < 0) return -1;
    struct { uint64_t param, value; } param = {1 /* CAPSET_ID */, VK_CAPSET_ID};
    struct { uint32_t num_params, pad; uint64_t ptr; } ci = {1, 0, (uint64_t)(uintptr_t)&param};
    if (sys_ioctl(t->fd, IOCTL_VIRTGPU_CONTEXT_INIT, &ci) < 0) {
        sys_close(t->fd);
        return -1;
    }
    t->reply_size = 1u << 20; // 1 MiB reply buffer for readbacks
    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } blob;
    vk_memset(&blob, 0, sizeof(blob));
    blob.blob_mem = 1;
    blob.blob_flags = 1;
    blob.size = t->reply_size;
    if (sys_ioctl(t->fd, IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &blob) < 0) {
        sys_close(t->fd);
        return -1;
    }
    struct { uint64_t offset; uint32_t handle, pad; } m = {0, blob.bo_handle, 0};
    if (sys_ioctl(t->fd, IOCTL_VIRTGPU_MAP, &m) < 0) {
        sys_close(t->fd);
        return -1;
    }
    void *mapped = sys_mmap(NULL, t->reply_size, 3, 1 /* MAP_SHARED */, t->fd, (long)m.offset);
    if ((intptr_t)mapped < 0 && (intptr_t)mapped > -4096) {
        sys_close(t->fd);
        return -1;
    }
    t->reply_bo = blob.bo_handle;
    t->reply_res = blob.res_handle;
    t->reply_map = mapped;
    t->cmd_cap = 256u << 10;
    t->cmd = vk_alloc(t->cmd_cap);
    t->next_id = 1;
    if (!t->cmd) {
        sys_munmap(t->reply_map, t->reply_size);
        sys_close(t->fd);
        return -1;
    }
    unsigned char *p = transport_begin(t, VK_OP_SET_REPLY_BLOB, 4);
    vk_memcpy(p, &t->reply_res, 4);
    transport_submit(t, 0);
    g_active_transport = t;
    return 0;
}

static void transport_close(VkTransport *t) {
    if (!t) return;
    if (g_active_transport == t) g_active_transport = NULL;
    if (t->cmd) vk_free(t->cmd);
    if (t->reply_map) sys_munmap(t->reply_map, t->reply_size);
    if (t->fd >= 0) sys_close(t->fd);
}

// ---- Dispatchable & non-dispatchable Vulkan handles ---------------------------------------------

typedef struct VmiaPhysDev VmiaPhysDev;
typedef struct VmiaInstance {
    uintptr_t loader_magic;
    VkTransport transport;
    VkWireDeviceInfo info;
    VmiaPhysDev *phys;
} VmiaInstance;

struct VmiaPhysDev {
    uintptr_t loader_magic;
    VmiaInstance *inst;
};

typedef struct VmiaQueue {
    uintptr_t loader_magic;
    struct VmiaDevice *dev;
} VmiaQueue;

typedef struct VmiaBuffer VmiaBuffer;
typedef struct VmiaMemory VmiaMemory;
typedef struct VmiaImage VmiaImage;
typedef struct VmiaDevice {
    uintptr_t loader_magic;
    VmiaInstance *inst;
    VmiaQueue queue;
    VmiaMemory *mem_list;
    VmiaBuffer *buf_list;
    VmiaImage *img_list;
    uint32_t push_buf_id;
    uint32_t push_ring_off;
    uint32_t ext_mask;
} VmiaDevice;

struct VmiaBuffer {
    uint32_t id;
    uint64_t size;
    uint32_t usage;
    struct VmiaMemory *bound_mem;
    uint64_t bound_offset;
    uint64_t *page_hashes;
    uint32_t page_count;
    int has_hashes;
    int gpu_dirty;
    uint64_t dirty_lo;
    uint64_t dirty_hi;
    struct VmiaBuffer *next;
};

struct VmiaMemory {
    uint64_t size;
    unsigned char *host_shadow;
    VmiaBuffer *bound_buf;
    uint64_t bound_offset;
    VmiaImage *bound_img;
    uint64_t bound_img_offset;
    int is_mapped;
    struct VmiaMemory *next;
};

typedef struct {
    uint32_t id;
    uint32_t *spv_words;
    size_t spv_len;
} VmiaShader;

typedef struct {
    uint32_t id;
    int has_static_vp;
    float static_vp[6];
    int has_static_sc;
    int32_t static_sc[4];
    int has_static_bc;
    float static_bc[4];
    int has_static_sr;
    uint32_t static_sr_front;
    uint32_t static_sr_back;
} VmiaPipeline;

struct VmiaImage {
    uint32_t id;
    uint32_t width, height, depth, is_3d, mip_levels, array_layers, format, usage, tiling;
    int gpu_dirty;
    VmiaMemory *bound_mem;
    uint64_t bound_offset;
    struct VmiaImage *next;
};

static uint32_t vk_format_bpp(uint32_t fmt) {
    switch (fmt) {
    case 107u: case 108u: case 109u: return 16u; // RGBA32
    case 91u: case 92u: case 95u: case 96u: case 97u: case 101u: case 102u: case 103u: return 8u; // RGBA16, RG32
    case 9u: case 10u: case 13u: case 14u: return 1u; // R8
    case 16u: case 17u: case 20u: case 21u: case 70u: case 71u: case 74u: case 75u: case 76u: case 124u: return 2u; // RG8, R16, D16
    default: return 4u;
    }
}

typedef struct {
    VmiaImage *img;
    uint16_t swizzle; // 0 = identity; else 4 nibbles: r|(g<<4)|(b<<8)|(a<<12) with 1=ZERO,2=ONE,3=R,4=G,5=B,6=A
    uint8_t base_mip;
    uint8_t base_layer;
    uint8_t view_type;
    uint8_t is_srgb;
    uint8_t mip_count;
    uint8_t layer_count;
} VmiaImageView;

typedef struct {
    VmiaBuffer *buf;
    uint32_t format;
    uint64_t offset;
    uint64_t range;
} VmiaBufferView;

typedef struct {
    uint32_t id;
} VmiaSampler;

typedef struct {
    uint32_t color_count;
    uint32_t color_formats[VK_MAX_COLOR_ATTACHMENTS];
    uint8_t color_clear[VK_MAX_COLOR_ATTACHMENTS];
    uint32_t depth_format;
    uint8_t depth_clear;
    uint8_t stencil_clear;
    uint32_t att_count;
    uint32_t att_format[8];
    uint8_t att_clear[8];
    uint8_t att_stencil_clear[8];
    uint32_t subpass_count;
    uint32_t sp_color_count[8];
    uint32_t sp_color_att[8][VK_MAX_COLOR_ATTACHMENTS];
    uint32_t sp_resolve_att[8][VK_MAX_COLOR_ATTACHMENTS];
    uint32_t sp_depth_att[8];
} VmiaRenderPass;

typedef struct {
    uint32_t color_count;
    uint32_t color_img_ids[VK_MAX_COLOR_ATTACHMENTS];
    int32_t color_att_idx[VK_MAX_COLOR_ATTACHMENTS];
    uint8_t color_mip[VK_MAX_COLOR_ATTACHMENTS];
    uint8_t color_layer[VK_MAX_COLOR_ATTACHMENTS];
    uint8_t color_srgb[VK_MAX_COLOR_ATTACHMENTS];
    uint32_t depth_img_id;
    int32_t depth_att_idx;
    uint8_t depth_mip;
    uint8_t depth_layer;
    uint32_t att_count;
    uint32_t att_img_ids[8];
    uint8_t att_mips[8];
    uint8_t att_layers[8];
    uint8_t att_srgb[8];
    uint32_t width, height, layers;
} VmiaFramebuffer;

typedef struct {
    uint32_t slot;
    uint32_t samp_id;
    uint8_t dtype;
} VmiaImmSampler;

typedef struct {
    uint32_t imm_count;
    VmiaImmSampler imm[32];
} VmiaDescSetLayout;

typedef struct VmiaDescSet {
    VkWireBinding bindings[VK_MAX_BINDINGS];
    uint32_t is_dynamic[VK_MAX_BINDINGS];
    uint32_t count;
    uint32_t imm_count;
    VmiaImmSampler imm[32];
    struct VmiaDescSet *pool_next;
} VmiaDescSet;

typedef struct {
    VmiaDescSet *sets;
} VmiaDescPool;

typedef struct {
    uint32_t dst_binding;
    uint32_t dst_array_elem;
    uint32_t desc_count;
    uint32_t desc_type;
    size_t offset;
    size_t stride;
} VmiaTmplEntry;

typedef struct {
    uint32_t count;
    VmiaTmplEntry entries[32];
} VmiaDescTemplate;

typedef struct {
    uint32_t kind; // 1=dispatch, 2=copy, 3=begin_rp, 4=end_rp, 5=draw, 6=draw_indexed, 7=copy_buf_to_img, 8=viewport, 9=scissor, 10=stencil_ref, 11=blit_image, 12=resolve_image
    uint32_t pipe_id;
    uint32_t gx, gy, gz;
    VkWireBinding bindings[VK_MAX_BINDINGS];
    uint32_t storage_mask;
    uint32_t nbind;
    unsigned char push[256];
    uint32_t push_len;
    uint32_t src_id, dst_id;
    uint64_t src_off, dst_off, copy_size;
    VkWireRenderPassBegin rp;
    uint32_t vcnt, icnt, first_v, first_i;
    int32_t voff;
    uint32_t ibuf_id, idx_type;
    uint32_t vbufs[32]; // pairs of (buf_id, offset)
    uint32_t nvbuf;
    float viewport[6];
    int32_t scissor[4];
    int32_t blit_rect[8]; // sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1
    uint32_t img_dst_x, img_dst_y, img_dst_z, img_mip;
} VmiaRecordedOp;

typedef struct {
    uintptr_t loader_magic;
    VmiaDevice *dev;
    VmiaPipeline *bound_pipe[2];
    VmiaDescSet *bound_sets[2][4];
    uint32_t bound_dyn_offs[2][4][16];
    uint32_t bound_dyn_cnt[2][4];
    uint32_t bound_vbufs[32]; // pairs of (buf_id, offset)
    uint32_t bound_nvbuf;
    uint32_t bound_ibuf;
    uint32_t bound_itype;
    uint64_t bound_ioff;
    unsigned char push[256];
    uint32_t push_len;
    VmiaRecordedOp *ops;
    uint32_t op_count;
    uint32_t op_cap;
    VmiaRenderPass *active_rp;
    VmiaFramebuffer *active_fb;
    uint32_t active_subpass;
} VmiaCmdBuf;

typedef struct {
    int signaled;
} VmiaFence;

typedef struct {
    int signaled;
} VmiaEvent;

// ---- Core Vulkan API entrypoints ----------------------------------------------------------------

static VkResult vkCreateInstance_impl(const void *ci, const void *alloc, VmiaInstance **out) {
    (void)ci; (void)alloc;
    VmiaInstance *inst = vk_alloc(sizeof(*inst));
    if (!inst) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(inst, 0, sizeof(*inst));
    inst->loader_magic = VK_ICD_LOADER_MAGIC;
    if (transport_open(&inst->transport) < 0) {
        vk_free(inst);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    transport_begin(&inst->transport, VK_OP_GET_DEVICE_INFO, 0);
    if (transport_submit(&inst->transport, 1) == 0)
        vk_memcpy(&inst->info, inst->transport.reply_map, sizeof(inst->info));
    inst->phys = vk_alloc(sizeof(*inst->phys));
    if (!inst->phys) {
        transport_close(&inst->transport);
        vk_free(inst);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    inst->phys->loader_magic = VK_ICD_LOADER_MAGIC;
    inst->phys->inst = inst;
    *out = inst;
    return VK_SUCCESS;
}

static void vkDestroyInstance_impl(VmiaInstance *inst, const void *alloc) {
    (void)alloc;
    if (!inst) return;
    transport_close(&inst->transport);
    vk_free(inst->phys);
    vk_free(inst);
}

static VkResult vkEnumeratePhysicalDevices_impl(VmiaInstance *inst, uint32_t *count, VmiaPhysDev **devs) {
    if (!inst || !count) return VK_ERROR_INITIALIZATION_FAILED;
    if (!devs) { *count = 1; return VK_SUCCESS; }
    if (*count >= 1) { devs[0] = inst->phys; *count = 1; return VK_SUCCESS; }
    return VK_SUCCESS;
}

static void vkGetPhysicalDeviceProperties_impl(VmiaPhysDev *pd, void *props_out) {
    // VkPhysicalDeviceProperties layout: apiVersion(0), driverVersion(4), vendorID(8), deviceID(12),
    // deviceType(16), deviceName[256](20), pipelineCacheUUID[16](276), limits...
    unsigned char *p = props_out;
    vk_memset(p, 0, 824);
    const VkWireDeviceInfo *info = &pd->inst->info;
    uint32_t api = info->api_version ? info->api_version : ((1u << 22) | (1u << 12)); // Vulkan 1.1
    uint32_t drv = 1;
    vk_memcpy(p + 0, &api, 4);
    vk_memcpy(p + 4, &drv, 4);
    vk_memcpy(p + 8, &info->vendor_id, 4);
    vk_memcpy(p + 12, &info->device_id, 4);
    vk_memcpy(p + 16, &info->device_type, 4);
    if (info->device_name[0]) vk_memcpy(p + 20, info->device_name, 256);
    else vk_memcpy(p + 20, "VMIA Virtual Vulkan GPU", 24);
    static const unsigned char k_cache_uuid[16] = {'V','M','I','A','W','E','B','G','P','U','V','K','1','1','0','1'};
    vk_memcpy(p + 276, k_cache_uuid, 16);
    // Populate WebGPU-guaranteed VkPhysicalDeviceLimits (exact Khronos vulkan_core.h offsets, starts at 296)
    uint32_t lim_u32 = 8192;
    vk_memcpy(p + 296, &lim_u32, 4); // maxImageDimension1D
    vk_memcpy(p + 300, &lim_u32, 4); // maxImageDimension2D
    lim_u32 = 2048;
    vk_memcpy(p + 304, &lim_u32, 4); // maxImageDimension3D
    lim_u32 = 8192;
    vk_memcpy(p + 308, &lim_u32, 4); // maxImageDimensionCube
    lim_u32 = 256;
    vk_memcpy(p + 312, &lim_u32, 4); // maxImageArrayLayers
    lim_u32 = 65536;
    vk_memcpy(p + 316, &lim_u32, 4); // maxTexelBufferElements
    vk_memcpy(p + 320, &lim_u32, 4); // maxUniformBufferRange
    lim_u32 = 134217728;
    vk_memcpy(p + 324, &lim_u32, 4); // maxStorageBufferRange
    lim_u32 = 128;
    vk_memcpy(p + 328, &lim_u32, 4); // maxPushConstantsSize
    lim_u32 = 4096;
    vk_memcpy(p + 332, &lim_u32, 4); // maxMemoryAllocationCount
    vk_memcpy(p + 336, &lim_u32, 4); // maxSamplerAllocationCount
    uint64_t bigran = 1;
    vk_memcpy(p + 344, &bigran, 8);  // bufferImageGranularity
    lim_u32 = 4;
    vk_memcpy(p + 360, &lim_u32, 4); // maxBoundDescriptorSets
    lim_u32 = 32;
    for (size_t off = 364; off <= 384; off += 4) vk_memcpy(p + off, &lim_u32, 4); // per-stage descriptors
    lim_u32 = 256;
    vk_memcpy(p + 388, &lim_u32, 4); // maxPerStageResources
    lim_u32 = 128;
    for (size_t off = 392; off <= 420; off += 4) vk_memcpy(p + off, &lim_u32, 4); // descriptor set totals
    lim_u32 = 16;
    vk_memcpy(p + 424, &lim_u32, 4); // maxVertexInputAttributes
    vk_memcpy(p + 428, &lim_u32, 4); // maxVertexInputBindings
    lim_u32 = 2048;
    vk_memcpy(p + 432, &lim_u32, 4); // maxVertexInputAttributeOffset
    vk_memcpy(p + 436, &lim_u32, 4); // maxVertexInputBindingStride
    lim_u32 = 128;
    vk_memcpy(p + 440, &lim_u32, 4); // maxVertexOutputComponents
    lim_u32 = 32;
    vk_memcpy(p + 476, &lim_u32, 4); // maxGeometryShaderInvocations
    lim_u32 = 64;
    vk_memcpy(p + 480, &lim_u32, 4); // maxGeometryInputComponents
    vk_memcpy(p + 484, &lim_u32, 4); // maxGeometryOutputComponents
    lim_u32 = 256;
    vk_memcpy(p + 488, &lim_u32, 4); // maxGeometryOutputVertices
    lim_u32 = 1024;
    vk_memcpy(p + 492, &lim_u32, 4); // maxGeometryTotalOutputComponents
    lim_u32 = 128;
    vk_memcpy(p + 496, &lim_u32, 4); // maxFragmentInputComponents
    lim_u32 = 8;
    vk_memcpy(p + 500, &lim_u32, 4); // maxFragmentOutputAttachments
    lim_u32 = 1;
    vk_memcpy(p + 504, &lim_u32, 4); // maxFragmentDualSrcAttachments
    lim_u32 = 32;
    vk_memcpy(p + 508, &lim_u32, 4); // maxFragmentCombinedOutputResources
    lim_u32 = 32768;
    vk_memcpy(p + 512, &lim_u32, 4); // maxComputeSharedMemorySize
    lim_u32 = info->max_workgroup_count[0] ? info->max_workgroup_count[0] : 65535u;
    vk_memcpy(p + 516, &lim_u32, 4); // maxComputeWorkGroupCount[0]
    lim_u32 = info->max_workgroup_count[1] ? info->max_workgroup_count[1] : 65535u;
    vk_memcpy(p + 520, &lim_u32, 4); // maxComputeWorkGroupCount[1]
    lim_u32 = info->max_workgroup_count[2] ? info->max_workgroup_count[2] : 65535u;
    vk_memcpy(p + 524, &lim_u32, 4); // maxComputeWorkGroupCount[2]
    lim_u32 = info->max_workgroup_invocations ? info->max_workgroup_invocations : 256u;
    vk_memcpy(p + 528, &lim_u32, 4); // maxComputeWorkGroupInvocations
    lim_u32 = info->max_workgroup_size[0] ? info->max_workgroup_size[0] : 256u;
    vk_memcpy(p + 532, &lim_u32, 4); // maxComputeWorkGroupSize[0]
    lim_u32 = info->max_workgroup_size[1] ? info->max_workgroup_size[1] : 256u;
    vk_memcpy(p + 536, &lim_u32, 4); // maxComputeWorkGroupSize[1]
    lim_u32 = info->max_workgroup_size[2] ? info->max_workgroup_size[2] : 64u;
    vk_memcpy(p + 540, &lim_u32, 4); // maxComputeWorkGroupSize[2]
    lim_u32 = 8;
    vk_memcpy(p + 544, &lim_u32, 4); // subPixelPrecisionBits
    vk_memcpy(p + 548, &lim_u32, 4); // subTexelPrecisionBits
    vk_memcpy(p + 552, &lim_u32, 4); // mipmapPrecisionBits
    lim_u32 = 0xffffffffu;
    vk_memcpy(p + 556, &lim_u32, 4); // maxDrawIndexedIndexValue
    lim_u32 = 65535;
    vk_memcpy(p + 560, &lim_u32, 4); // maxDrawIndirectCount
    float lod_bias = 16.0f;
    vk_memcpy(p + 564, &lod_bias, 4); // maxSamplerLodBias
    vk_memcpy(p + 568, &lod_bias, 4); // maxSamplerAnisotropy
    lim_u32 = 1;
    vk_memcpy(p + 572, &lim_u32, 4); // maxViewports
    lim_u32 = 8192;
    vk_memcpy(p + 576, &lim_u32, 4); // maxViewportDimensions[0]
    vk_memcpy(p + 580, &lim_u32, 4); // maxViewportDimensions[1]
    float vp_min = -16384.0f, vp_max = 16384.0f;
    vk_memcpy(p + 584, &vp_min, 4);  // viewportBoundsRange[0]
    vk_memcpy(p + 588, &vp_max, 4);  // viewportBoundsRange[1]
    lim_u32 = 8;
    vk_memcpy(p + 592, &lim_u32, 4); // viewportSubPixelBits
    size_t d32 = sizeof(size_t) == 4 ? 8u : 0u; // minMemoryMapAlignment is size_t (4B on 32-bit vs 8B+4pad on 64-bit)
    size_t align_map = 64;
    uint64_t align64 = 64, align256 = 256;
    vk_memcpy(p + (sizeof(size_t) == 4 ? 596 : 600), &align_map, sizeof(size_t)); // minMemoryMapAlignment
    vk_memcpy(p + 608 - d32, &align256, 8); // minTexelBufferOffsetAlignment
    vk_memcpy(p + 616 - d32, &align256, 8); // minUniformBufferOffsetAlignment
    vk_memcpy(p + 624 - d32, &align256, 8); // minStorageBufferOffsetAlignment
    int32_t min_tex_off = -8;
    uint32_t max_tex_off = 7;
    vk_memcpy(p + 632 - d32, &min_tex_off, 4); // minTexelOffset
    vk_memcpy(p + 636 - d32, &max_tex_off, 4); // maxTexelOffset
    vk_memcpy(p + 640 - d32, &min_tex_off, 4); // minTexelGatherOffset
    vk_memcpy(p + 644 - d32, &max_tex_off, 4); // maxTexelGatherOffset
    float interp_min = -0.5f, interp_max = 0.5f;
    vk_memcpy(p + 648 - d32, &interp_min, 4);  // minInterpolationOffset
    vk_memcpy(p + 652 - d32, &interp_max, 4);  // maxInterpolationOffset
    lim_u32 = 4;
    vk_memcpy(p + 656 - d32, &lim_u32, 4);     // subPixelInterpolationOffsetBits
    vk_memcpy(p + 776 - d32, &align256, 8);    // optimalBufferCopyOffsetAlignment
    vk_memcpy(p + 784 - d32, &align256, 8);    // optimalBufferCopyRowPitchAlignment
    vk_memcpy(p + 792 - d32, &align64, 8);     // nonCoherentAtomSize
    lim_u32 = 8192;
    vk_memcpy(p + 660 - d32, &lim_u32, 4); // maxFramebufferWidth
    vk_memcpy(p + 664 - d32, &lim_u32, 4); // maxFramebufferHeight
    lim_u32 = 256;
    vk_memcpy(p + 668 - d32, &lim_u32, 4); // maxFramebufferLayers
    lim_u32 = 5; // VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT
    vk_memcpy(p + 672 - d32, &lim_u32, 4); // framebufferColorSampleCounts
    vk_memcpy(p + 676 - d32, &lim_u32, 4); // framebufferDepthSampleCounts
    vk_memcpy(p + 680 - d32, &lim_u32, 4); // framebufferStencilSampleCounts
    vk_memcpy(p + 684 - d32, &lim_u32, 4); // framebufferNoAttachmentsSampleCounts
    lim_u32 = 8;
    vk_memcpy(p + 688 - d32, &lim_u32, 4); // maxColorAttachments
    lim_u32 = 5;
    for (size_t off = 692; off <= 708; off += 4) vk_memcpy(p + off - d32, &lim_u32, 4); // sampled/storageImageSampleCounts
    lim_u32 = 1;
    vk_memcpy(p + 712 - d32, &lim_u32, 4);  // maxSampleMaskWords
    vk_memcpy(p + 716 - d32, &lim_u32, 4);  // timestampComputeAndGraphics
    float ts_period = 1.0f;
    vk_memcpy(p + 720 - d32, &ts_period, 4);// timestampPeriod
    lim_u32 = 8;
    vk_memcpy(p + 724 - d32, &lim_u32, 4); // maxClipDistances
    vk_memcpy(p + 728 - d32, &lim_u32, 4); // maxCullDistances
    vk_memcpy(p + 732 - d32, &lim_u32, 4); // maxCombinedClipAndCullDistances
    lim_u32 = 2;
    vk_memcpy(p + 736 - d32, &lim_u32, 4); // discreteQueuePriorities
    float one_f = 1.0f, max_pt_f = 256.0f, max_lw_f = 8.0f;
    vk_memcpy(p + 740 - d32, &one_f, 4);    // pointSizeRange[0]
    vk_memcpy(p + 744 - d32, &max_pt_f, 4); // pointSizeRange[1] (emulated via quad expansion)
    vk_memcpy(p + 748 - d32, &one_f, 4);    // lineWidthRange[0]
    vk_memcpy(p + 752 - d32, &max_lw_f, 4); // lineWidthRange[1]
    vk_memcpy(p + 756 - d32, &one_f, 4);    // pointSizeGranularity
    vk_memcpy(p + 760 - d32, &one_f, 4);    // lineWidthGranularity
}

static void vkGetPhysicalDeviceFeatures_impl(VmiaPhysDev *pd, void *features_out) {
    (void)pd;
    vk_memset(features_out, 0, 220);
    // Exact VkPhysicalDeviceFeatures (55 VkBool32 fields) required by Mesa Zink for OpenGL 3.3+ Core
    uint32_t *f = (uint32_t *)features_out;
    f[0]  = 1; // robustBufferAccess (guaranteed by WebGPU WGSL bounds checking)
    f[1]  = 1; // fullDrawIndexUint32
    f[2]  = 1; // imageCubeArray
    f[3]  = 1; // independentBlend
    f[4]  = 0; // geometryShader (not supported in WebGPU 1.0)
    f[6]  = 1; // sampleRateShading
    f[7]  = 1; // dualSrcBlend
    f[8]  = 1; // logicOp
    f[9]  = 1; // multiDrawIndirect
    f[10] = 1; // drawIndirectFirstInstance
    f[11] = 1; // depthClamp
    f[12] = 1; // depthBiasClamp
    f[13] = 1; // fillModeNonSolid (emulated via line-list wireframe expansion in webgpu_vk.mjs)
    f[14] = 0; // depthBounds (not supported in WebGPU)
    f[15] = 1; // wideLines
    f[16] = 1; // largePoints (emulated via point-sprite quad expansion in webgpu_vk.mjs)
    f[17] = 1; // alphaToOne
    f[19] = 1; // samplerAnisotropy
    f[22] = 1; // textureCompressionBC
    f[23] = 0; // occlusionQueryPrecise (WebGPU occlusion queries are conservative boolean)
    f[25] = 0; // vertexPipelineStoresAndAtomics (WebGPU 1.0 forbids writable storage in vertex stage)
    f[26] = 1; // fragmentStoresAndAtomics
    f[28] = 1; // shaderImageGatherExtended
    f[29] = 1; // shaderStorageImageExtendedFormats
    f[30] = 1; // shaderStorageImageMultisample
    f[31] = 1; // shaderStorageImageReadWithoutFormat
    f[32] = 1; // shaderStorageImageWriteWithoutFormat
    f[33] = 1; // shaderUniformBufferArrayDynamicIndexing
    f[34] = 1; // shaderSampledImageArrayDynamicIndexing
    f[35] = 1; // shaderStorageBufferArrayDynamicIndexing
    f[36] = 1; // shaderStorageImageArrayDynamicIndexing
    f[37] = 1; // shaderClipDistance
    f[38] = 1; // shaderCullDistance
}

static void vkGetPhysicalDeviceMemoryProperties_impl(VmiaPhysDev *pd, void *mem_out) {
    // VkPhysicalDeviceMemoryProperties: memoryTypeCount(0), memoryTypes[32](4..260),
    // memoryHeapCount(260), memoryHeaps[16](264..520)
    unsigned char *p = mem_out;
    vk_memset(p, 0, 520);
    uint32_t mt_count = 1, mh_count = 1;
    uint32_t flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    uint32_t heap_idx = 0;
    uint64_t heap_size = pd->inst->info.memory_heap_size ? pd->inst->info.memory_heap_size : (512ull << 20);
    uint32_t heap_flags = 1; // VK_MEMORY_HEAP_DEVICE_LOCAL_BIT
    vk_memcpy(p + 0, &mt_count, 4);
    vk_memcpy(p + 4, &flags, 4);
    vk_memcpy(p + 8, &heap_idx, 4);
    vk_memcpy(p + 260, &mh_count, 4);
    vk_memcpy(p + 264, &heap_size, 8);
    vk_memcpy(p + 272, &heap_flags, 4);
}

static void vkGetPhysicalDeviceQueueFamilyProperties_impl(VmiaPhysDev *pd, uint32_t *count, void *props_out) {
    (void)pd;
    if (!props_out) { *count = 1; return; }
    if (*count >= 1) {
        unsigned char *p = props_out;
        vk_memset(p, 0, 24);
        uint32_t qflags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
        uint32_t qcount = 1, tbits = 64, gran = 1;
        vk_memcpy(p + 0, &qflags, 4);
        vk_memcpy(p + 4, &qcount, 4);
        vk_memcpy(p + 8, &tbits, 4);
        vk_memcpy(p + 12, &gran, 4);
        vk_memcpy(p + 16, &gran, 4);
        vk_memcpy(p + 20, &gran, 4);
        *count = 1;
    }
}

static VkResult vkCreateDevice_impl(VmiaPhysDev *pd, const void *ci, const void *alloc, VmiaDevice **out) {
    (void)alloc;
    if (!pd || pd->inst->transport.lost) return VK_ERROR_DEVICE_LOST;
    if (ci) {
        const unsigned char *c = (const unsigned char *)ci;
        size_t off_pnext = sizeof(void *) == 4 ? 4 : 8;
        size_t off_feat  = sizeof(void *) == 4 ? 44 : 64;
        size_t hdr       = sizeof(void *) == 4 ? 8 : 16;
        uint32_t supported[55];
        vkGetPhysicalDeviceFeatures_impl(pd, supported);
        const uint32_t *req_feat = NULL;
        vk_memcpy(&req_feat, c + off_feat, sizeof(req_feat));
        if (req_feat) {
            for (uint32_t i = 0; i < 55u; ++i) {
                if (req_feat[i] && !supported[i]) return (VkResult)-8; // VK_ERROR_FEATURE_NOT_PRESENT
            }
        }
        const unsigned char *pn = NULL;
        vk_memcpy(&pn, c + off_pnext, sizeof(pn));
        while (pn) {
            uint32_t st = 0;
            vk_memcpy(&st, pn, 4);
            if (st == 1000059000u) { // VkPhysicalDeviceFeatures2
                const uint32_t *f2 = (const uint32_t *)(pn + hdr);
                for (uint32_t i = 0; i < 55u; ++i) {
                    if (f2[i] && !supported[i]) return (VkResult)-8;
                }
            } else if (st == 1000081001u || st == 1000254000u) {
                // ConditionalRenderingFeaturesEXT / ProvokingVertexFeaturesEXT: field 0 supported, field 1 unsupported.
                const uint32_t *fb = (const uint32_t *)(pn + hdr);
                if (fb[1]) return (VkResult)-8; // VK_ERROR_FEATURE_NOT_PRESENT
            } else {
                uint32_t nbools = 0;
                switch (st) {
                case 1000083000u: nbools = 4; break;  // 16BitStorageFeatures
                case 1000053001u: nbools = 3; break;  // MultiviewFeatures
                case 1000120000u: nbools = 2; break;  // VariablePointersFeatures
                case 1000145001u: nbools = 1; break;  // ProtectedMemoryFeatures
                case 1000156004u: nbools = 1; break;  // SamplerYcbcrConversionFeatures
                case 1000177000u: nbools = 3; break;  // 8BitStorageFeatures
                case 1000082000u: nbools = 2; break;  // ShaderFloat16Int8Features
                case 1000211000u: nbools = 1; break;  // UniformBufferStandardLayoutFeatures
                case 1000215000u: nbools = 1; break;  // ShaderSubgroupExtendedTypesFeatures
                case 1000246000u: nbools = 1; break;  // SeparateDepthStencilLayoutsFeatures
                case 1000261000u: nbools = 1; break;  // HostQueryResetFeatures
                case 1000257000u: nbools = 3; break;  // BufferDeviceAddressFeatures
                case 1000161000u: nbools = 20; break; // DescriptorIndexingFeatures
                case 1000197000u: nbools = 2; break;  // ShaderAtomicInt64Features
                case 1000199000u: nbools = 3; break;  // VulkanMemoryModelFeatures
                case 1000049000u: nbools = 12; break; // Vulkan11Features
                case 1000051000u: nbools = 47; break; // Vulkan12Features
                default: break;
                }
                if (nbools > 0u) {
                    const uint32_t *fb = (const uint32_t *)(pn + hdr);
                    for (uint32_t i = 0; i < nbools; ++i) {
                        if (fb[i]) return (VkResult)-8; // VK_ERROR_FEATURE_NOT_PRESENT
                    }
                }
            }
            const unsigned char *next = NULL;
            vk_memcpy(&next, pn + off_pnext, sizeof(next));
            pn = next;
        }
    }
    VmiaDevice *dev = vk_alloc(sizeof(*dev));
    if (!dev) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(dev, 0, sizeof(*dev));
    dev->loader_magic = VK_ICD_LOADER_MAGIC;
    dev->inst = pd->inst;
    dev->queue.loader_magic = VK_ICD_LOADER_MAGIC;
    dev->queue.dev = dev;
    if (ci) {
        const unsigned char *c = (const unsigned char *)ci;
        size_t off_ecnt = sizeof(void *) == 4 ? 36 : 48;
        size_t off_exts = sizeof(void *) == 4 ? 40 : 56;
        uint32_t ecnt = 0;
        const char *const *enames = NULL;
        vk_memcpy(&ecnt, c + off_ecnt, 4);
        vk_memcpy(&enames, c + off_exts, sizeof(enames));
        if (enames) {
            for (uint32_t i = 0; i < ecnt; ++i) {
                if (!enames[i]) continue;
                if (vk_streq(enames[i], "VK_KHR_bind_memory2")) dev->ext_mask |= 1u;
                else if (vk_streq(enames[i], "VK_KHR_get_memory_requirements2")) dev->ext_mask |= 2u;
            }
        }
    }
    *out = dev;
    return VK_SUCCESS;
}

static void vkDestroyDevice_impl(VmiaDevice *dev, const void *alloc) {
    (void)alloc;
    if (dev && dev->push_buf_id && dev->inst && !dev->inst->transport.lost) {
        unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_DESTROY_BUFFER, 4);
        if (p) {
            vk_memcpy(p, &dev->push_buf_id, 4);
            transport_submit(&dev->inst->transport, 0);
        }
    }
    vk_free(dev);
}

static void vkGetDeviceQueue_impl(VmiaDevice *dev, uint32_t fam, uint32_t idx, VmiaQueue **out) {
    (void)fam; (void)idx;
    *out = &dev->queue;
}

static VkResult vkCreateBuffer_impl(VmiaDevice *dev, const void *ci, const void *alloc, VkHandle64 *out) {
    (void)alloc;
    // VkBufferCreateInfo: 32-bit: size(16), usage(24); 64-bit: size(24), usage(32)
    const unsigned char *c = ci;
    uint64_t size = 0; uint32_t usage = 0;
    size_t off_sz = sizeof(void *) == 4 ? 16 : 24;
    vk_memcpy(&size, c + off_sz, 8);
    vk_memcpy(&usage, c + off_sz + 8, 4);
    if (size == 0 || size > (1ULL << 36)) return (VkResult)-2; // VK_ERROR_OUT_OF_DEVICE_MEMORY
    VmiaBuffer *b = vk_alloc(sizeof(*b));
    if (!b) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(b, 0, sizeof(*b));
    b->id = dev->inst->transport.next_id++;
    b->size = size;
    b->usage = usage;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_CREATE_BUFFER, 16);
    if (!p) { vk_free(b); return VK_ERROR_DEVICE_LOST; }
    vk_memcpy(p + 0, &b->id, 4);
    vk_memcpy(p + 4, &b->usage, 4);
    vk_memcpy(p + 8, &b->size, 8);
    transport_submit(&dev->inst->transport, 0);
    b->next = dev->buf_list;
    dev->buf_list = b;
    *out = ptr_to_h64(b);
    return VK_SUCCESS;
}

static void vkDestroyBuffer_impl(VmiaDevice *dev, VkHandle64 bh, const void *alloc) {
    (void)alloc;
    VmiaBuffer *b = h64_to_ptr(bh);
    if (!b) return;
    if (dev) {
        VmiaBuffer **pp = &dev->buf_list;
        while (*pp) {
            if (*pp == b) { *pp = b->next; break; }
            pp = &(*pp)->next;
        }
    }
    if (b->bound_mem && b->bound_mem->bound_buf == b) b->bound_mem->bound_buf = NULL;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_DESTROY_BUFFER, 4);
    if (p) { vk_memcpy(p, &b->id, 4); transport_submit(&dev->inst->transport, 0); }
    if (b->page_hashes) vk_free(b->page_hashes);
    vk_free(b);
}

static void vkGetBufferMemoryRequirements_impl(VmiaDevice *dev, VkHandle64 bh, void *req_out) {
    (void)dev;
    VmiaBuffer *b = h64_to_ptr(bh);
    unsigned char *p = req_out;
    uint64_t sz = b ? ((b->size + 255ull) & ~255ull) : 256ull;
    if (sz < 256ull) sz = 256ull;
    uint64_t align = 256;
    uint32_t bits = 1;
    vk_memcpy(p + 0, &sz, 8);
    vk_memcpy(p + 8, &align, 8);
    vk_memcpy(p + 16, &bits, 4);
}

static void vk_fill_mem_req2_pnext(void *req_out) {
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    size_t off_pnext = sizeof(void *) == 4 ? 4 : 8;
    unsigned char *pn = NULL;
    vk_memcpy(&pn, (unsigned char *)req_out + off_pnext, sizeof(pn));
    while (pn) {
        uint32_t st = 0;
        vk_memcpy(&st, pn, 4);
        if (st == 1000127000u) { // VkMemoryDedicatedRequirements
            uint32_t zero = 0;
            vk_memcpy(pn + hdr + 0, &zero, 4); // prefersDedicatedAllocation = VK_FALSE
            vk_memcpy(pn + hdr + 4, &zero, 4); // requiresDedicatedAllocation = VK_FALSE
        }
        unsigned char *next = NULL;
        vk_memcpy(&next, pn + off_pnext, sizeof(next));
        pn = next;
    }
}

static void vkGetBufferMemoryRequirements2_impl(VmiaDevice *dev, const void *info, void *req_out) {
    if (!info || !req_out) return;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    VkHandle64 bh = 0;
    vk_memcpy(&bh, (const unsigned char *)info + hdr, 8);
    vkGetBufferMemoryRequirements_impl(dev, bh, (unsigned char *)req_out + hdr);
    vk_fill_mem_req2_pnext(req_out);
}

static VkResult vkAllocateMemory_impl(VmiaDevice *dev, const void *ai, const void *alloc, VkHandle64 *out) {
    (void)alloc;
    uint64_t size = 0;
    size_t off_sz = sizeof(void *) == 4 ? 8 : 16;
    vk_memcpy(&size, (const unsigned char *)ai + off_sz, 8);
    VmiaMemory *m = vk_alloc(sizeof(*m));
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(m, 0, sizeof(*m));
    m->size = size;
    if (size > (256ull << 20)) {
        vk_free(m);
        return -2; // VK_ERROR_OUT_OF_DEVICE_MEMORY
    }
    size_t alloc_sz = size ? (size_t)size : 4096u;
    m->host_shadow = vk_alloc(alloc_sz);
    if (!m->host_shadow) { vk_free(m); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    vk_memset(m->host_shadow, 0, alloc_sz);
    if (dev) {
        m->next = dev->mem_list;
        dev->mem_list = m;
    }
    *out = ptr_to_h64(m);
    return VK_SUCCESS;
}

static void vkFreeMemory_impl(VmiaDevice *dev, VkHandle64 mh, const void *alloc) {
    (void)alloc;
    VmiaMemory *m = h64_to_ptr(mh);
    if (!m) return;
    if (dev) {
        VmiaMemory **pp = &dev->mem_list;
        while (*pp) {
            if (*pp == m) { *pp = m->next; break; }
            pp = &(*pp)->next;
        }
    }
    if (m->bound_buf && m->bound_buf->bound_mem == m) m->bound_buf->bound_mem = NULL;
    if (dev) {
        for (VmiaBuffer *b = dev->buf_list; b; b = b->next) {
            if (b->bound_mem == m) b->bound_mem = NULL;
        }
        for (VmiaImage *img = dev->img_list; img; img = img->next) {
            if (img->bound_mem == m) img->bound_mem = NULL;
        }
    }
    vk_free(m->host_shadow);
    vk_free(m);
}

static void sync_memory_bindings(VmiaDevice *dev, VmiaMemory *m);

static VkResult vkBindBufferMemory_impl(VmiaDevice *dev, VkHandle64 bh, VkHandle64 mh, VkDeviceSize off) {
    VmiaBuffer *b = h64_to_ptr(bh);
    VmiaMemory *m = h64_to_ptr(mh);
    if (!b || !m) return VK_SUCCESS;
    b->bound_mem = m;
    b->bound_offset = off;
    b->has_hashes = 0;
    m->bound_buf = b;
    m->bound_offset = off;
    // Vulkan allows writing & unmapping VkDeviceMemory before vkBindBufferMemory (e.g. Sascha
    // Willems' VulkanDevice::createBuffer); upload any pre-populated host_shadow immediately.
    if (dev && m->host_shadow) sync_memory_bindings(dev, m);
    return VK_SUCCESS;
}

static VkResult vkBindBufferMemory2_impl(VmiaDevice *dev, uint32_t cnt, const void *infos) {
    if (!infos) return VK_SUCCESS;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    size_t stride = hdr + 24;
    const unsigned char *p = infos;
    for (uint32_t i = 0; i < cnt; ++i) {
        VkHandle64 bh = 0, mh = 0; VkDeviceSize off = 0;
        vk_memcpy(&bh, p + i * stride + hdr, 8);
        vk_memcpy(&mh, p + i * stride + hdr + 8, 8);
        vk_memcpy(&off, p + i * stride + hdr + 16, 8);
        vkBindBufferMemory_impl(dev, bh, mh, off);
    }
    return VK_SUCCESS;
}

static uint64_t vk_hash_page(const unsigned char *p, size_t len, int *non_zero);

static void rehash_buffer_range(VmiaBuffer *b, VmiaMemory *m, uint64_t boff, uint64_t len) {
    if (!b || !m || !m->host_shadow || !b->has_hashes || !b->page_hashes || len == 0) return;
    if (b->bound_offset >= m->size) return;
    uint64_t total = b->size;
    if (b->bound_offset + total > m->size) total = m->size - b->bound_offset;
    if (boff >= total) return;
    uint64_t end = boff + len;
    if (end > total) end = total;
    const unsigned char *src = m->host_shadow + b->bound_offset;
    uint32_t pg_lo = (uint32_t)(boff / 4096u);
    uint32_t pg_hi = (uint32_t)((end + 4095u) / 4096u);
    if (pg_hi > b->page_count) pg_hi = b->page_count;
    for (uint32_t pg = pg_lo; pg < pg_hi; ++pg) {
        uint64_t off = (uint64_t)pg * 4096u;
        size_t plen = (total - off > 4096u) ? 4096u : (size_t)(total - off);
        int nz = 0;
        b->page_hashes[pg] = vk_hash_page(src + off, plen, &nz);
    }
}

static void mark_buf_gpu_dirty(VmiaDevice *dev, uint32_t buf_id, uint64_t off, uint64_t len) {
    if (!dev || !buf_id) return;
    for (VmiaBuffer *b = dev->buf_list; b; b = b->next) {
        if (b->id != buf_id) continue;
        uint64_t lo = off < b->size ? off : b->size;
        uint64_t hi = (len == 0 || len == ~(uint64_t)0 || lo + len > b->size || lo + len < lo) ? b->size : (lo + len);
        if (hi <= lo) return;
        if (!b->gpu_dirty) {
            b->gpu_dirty = 1;
            b->dirty_lo = lo;
            b->dirty_hi = hi;
        } else {
            if (lo < b->dirty_lo) b->dirty_lo = lo;
            if (hi > b->dirty_hi) b->dirty_hi = hi;
        }
        return;
    }
}

static void mark_img_gpu_dirty(VmiaDevice *dev, uint32_t img_id) {
    if (!dev || !img_id) return;
    for (VmiaImage *img = dev->img_list; img; img = img->next) {
        if (img->id == img_id) {
            if (img->tiling == 1u) img->gpu_dirty = 1;
            return;
        }
    }
}

static VkResult readback_linear_image_to_mem(VmiaDevice *dev, VmiaMemory *m, VmiaImage *img) {
    if (!dev || !m || !img || !m->host_shadow || dev->inst->transport.lost) return VK_SUCCESS;
    uint32_t bpp = vk_format_bpp(img->format);
    uint32_t bpr = img->width * bpp;
    uint64_t total = (uint64_t)bpr * (uint64_t)img->height;
    if (total == 0 || img->bound_offset + total > m->size || total > 64ull * 1024ull * 1024ull) {
        img->gpu_dirty = 0;
        return VK_SUCCESS;
    }
    VkTransport *t = &dev->inst->transport;
    uint32_t tmp_id = t->next_id++;
    uint32_t usage = 0x3u; // TRANSFER_SRC | TRANSFER_DST
    unsigned char *p = transport_begin(t, VK_OP_CREATE_BUFFER, 16);
    if (!p) return VK_ERROR_DEVICE_LOST;
    vk_memcpy(p + 0, &tmp_id, 4);
    vk_memcpy(p + 4, &usage, 4);
    vk_memcpy(p + 8, &total, 8);
    p = transport_begin(t, VK_OP_COPY_IMAGE_TO_BUFFER, 32);
    if (!p) return VK_ERROR_DEVICE_LOST;
    uint32_t zero = 0;
    vk_memcpy(p + 0, &img->id, 4);
    vk_memcpy(p + 4, &tmp_id, 4);
    vk_memcpy(p + 8, &zero, 4);
    vk_memcpy(p + 12, &zero, 4);
    vk_memcpy(p + 16, &img->width, 4);
    vk_memcpy(p + 20, &img->height, 4);
    vk_memcpy(p + 24, &bpr, 4);
    vk_memcpy(p + 28, &zero, 4);
    if (transport_submit(t, 0) < 0) return VK_ERROR_DEVICE_LOST;
    {
        struct { uint32_t handle, flags; } w = {t->reply_bo, 0};
        sys_ioctl(t->fd, IOCTL_VIRTGPU_WAIT, &w);
    }
    uint64_t max_chunk = t->reply_size > 4 ? (t->reply_size - 4) : 0;
    uint64_t rem = total, boff = 0, moff = img->bound_offset;
    while (rem > 0 && max_chunk > 0) {
        uint32_t ulen = (uint32_t)(rem > max_chunk ? max_chunk : rem);
        p = transport_begin(t, VK_OP_READ_BUFFER, 16);
        if (!p) break;
        vk_memcpy(p + 0, &tmp_id, 4);
        vk_memcpy(p + 4, &ulen, 4);
        vk_memcpy(p + 8, &boff, 8);
        if (transport_submit(t, 1) < 0) return VK_ERROR_DEVICE_LOST;
        uint32_t got = 0;
        vk_memcpy(&got, t->reply_map, 4);
        if (got > 0 && got <= ulen) vk_memcpy(m->host_shadow + moff, t->reply_map + 4, got);
        rem -= ulen;
        boff += ulen;
        moff += ulen;
    }
    p = transport_begin(t, VK_OP_DESTROY_BUFFER, 4);
    if (p) {
        vk_memcpy(p, &tmp_id, 4);
        transport_submit(t, 0);
    }
    img->gpu_dirty = 0;
    return VK_SUCCESS;
}

static VkResult sync_gpu_dirty_buffers(VmiaDevice *dev, VmiaMemory *only_mem) {
    if (!dev || !dev->inst || dev->inst->transport.lost) return VK_SUCCESS;
    int any_buf = 0, any_img = 0;
    for (VmiaBuffer *b = dev->buf_list; b; b = b->next) {
        if (!b->gpu_dirty || !b->bound_mem || !b->bound_mem->host_shadow) continue;
        if (only_mem ? (b->bound_mem != only_mem) : !b->bound_mem->is_mapped) continue;
        any_buf = 1;
        break;
    }
    for (VmiaImage *img = dev->img_list; img; img = img->next) {
        if (img->tiling != 1u || !img->gpu_dirty || !img->bound_mem || !img->bound_mem->host_shadow) continue;
        if (only_mem ? (img->bound_mem != only_mem) : !img->bound_mem->is_mapped) continue;
        any_img = 1;
        break;
    }
    if (!any_buf && !any_img) return VK_SUCCESS;
    VkTransport *t = &dev->inst->transport;
    if (any_buf) {
        struct { uint32_t handle, flags; } w = {t->reply_bo, 0};
        sys_ioctl(t->fd, IOCTL_VIRTGPU_WAIT, &w);
    }
    uint64_t max_chunk = t->reply_size > 4 ? (t->reply_size - 4) : 0;
    for (VmiaBuffer *b = dev->buf_list; b; b = b->next) {
        VmiaMemory *m = b->bound_mem;
        if (!b->gpu_dirty || !m || !m->host_shadow || b->bound_offset >= m->size) continue;
        if (only_mem ? (m != only_mem) : !m->is_mapped) continue;
        uint64_t max_b = m->size - b->bound_offset;
        if (max_b > b->size) max_b = b->size;
        uint64_t lo = b->dirty_lo < max_b ? b->dirty_lo : max_b;
        uint64_t hi = b->dirty_hi < max_b ? b->dirty_hi : max_b;
        uint64_t rem = hi > lo ? (hi - lo) : 0;
        uint64_t boff = lo;
        uint64_t moff = b->bound_offset + lo;
        while (rem > 0 && max_chunk > 0) {
            uint32_t ulen = (uint32_t)(rem > max_chunk ? max_chunk : rem);
            unsigned char *p = transport_begin(t, VK_OP_READ_BUFFER, 16);
            if (!p) break;
            vk_memcpy(p + 0, &b->id, 4);
            vk_memcpy(p + 4, &ulen, 4);
            vk_memcpy(p + 8, &boff, 8);
            if (transport_submit(t, 1) < 0) return VK_ERROR_DEVICE_LOST;
            uint32_t got = 0;
            vk_memcpy(&got, t->reply_map, 4);
            if (got > 0 && got <= ulen) vk_memcpy(m->host_shadow + moff, t->reply_map + 4, got);
            rem -= ulen;
            boff += ulen;
            moff += ulen;
        }
        if (hi > lo) rehash_buffer_range(b, m, lo, hi - lo);
        b->gpu_dirty = 0;
    }
    for (VmiaImage *img = dev->img_list; img; img = img->next) {
        VmiaMemory *m = img->bound_mem;
        if (img->tiling != 1u || !img->gpu_dirty || !m || !m->host_shadow || img->bound_offset >= m->size) continue;
        if (only_mem ? (m != only_mem) : !m->is_mapped) continue;
        VkResult r = readback_linear_image_to_mem(dev, m, img);
        if (r != VK_SUCCESS) return r;
    }
    return VK_SUCCESS;
}

static VkResult vkMapMemory_impl(VmiaDevice *dev, VkHandle64 mh, VkDeviceSize off, VkDeviceSize size, VkFlags flags, void **out) {
    (void)flags;
    VmiaMemory *m = h64_to_ptr(mh);
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    if (dev->inst->transport.lost) return VK_ERROR_DEVICE_LOST;
    {
        struct { uint32_t handle, flags; } w = {dev->inst->transport.reply_bo, 0};
        sys_ioctl(dev->inst->transport.fd, IOCTL_VIRTGPU_WAIT, &w);
    }
    for (VmiaBuffer *b = dev->buf_list; b; b = b->next) {
        if (b->bound_mem != m || b->bound_offset >= m->size) continue;
        uint64_t map_end = (size == ~(uint64_t)0 || off + size > m->size) ? m->size : (off + size);
        uint64_t b_start = b->bound_offset;
        uint64_t b_end = b_start + b->size;
        if (b_end > m->size) b_end = m->size;
        uint64_t lo = off > b_start ? off : b_start;
        uint64_t hi = map_end < b_end ? map_end : b_end;
        if (hi <= lo) continue;
        uint64_t rem = hi - lo;
        uint64_t boff = lo - b_start;
        uint64_t moff = lo;
        uint64_t max_chunk = dev->inst->transport.reply_size > 4 ? (dev->inst->transport.reply_size - 4) : 0;
        while (rem > 0 && max_chunk > 0) {
            uint32_t ulen = (uint32_t)(rem > max_chunk ? max_chunk : rem);
            unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_READ_BUFFER, 16);
            if (!p) break;
            vk_memcpy(p + 0, &b->id, 4);
            vk_memcpy(p + 4, &ulen, 4);
            vk_memcpy(p + 8, &boff, 8);
            if (transport_submit(&dev->inst->transport, 1) < 0) return VK_ERROR_DEVICE_LOST;
            uint32_t got = 0;
            vk_memcpy(&got, dev->inst->transport.reply_map, 4);
            if (got > 0 && got <= ulen) vk_memcpy(m->host_shadow + moff, dev->inst->transport.reply_map + 4, got);
            rem -= ulen;
            boff += ulen;
            moff += ulen;
        }
        rehash_buffer_range(b, m, lo - b_start, hi - lo);
        b->gpu_dirty = 0;
    }
    for (VmiaImage *img = dev->img_list; img; img = img->next) {
        if (img->tiling == 1u && img->gpu_dirty && img->bound_mem == m) {
            VkResult r = readback_linear_image_to_mem(dev, m, img);
            if (r != VK_SUCCESS) return r;
        }
    }
    m->is_mapped = 1;
    *out = m->host_shadow + off;
    return VK_SUCCESS;
}

static void upload_linear_image_from_mem(VmiaDevice *dev, VmiaMemory *m, VmiaImage *img) {
    if (!dev || !m || !img || !m->host_shadow || dev->inst->transport.lost) return;
    uint32_t bpp = vk_format_bpp(img->format);
    uint32_t bpr = img->width * bpp;
    uint64_t total = (uint64_t)bpr * (uint64_t)img->height;
    if (total == 0 || img->bound_offset + total > m->size || total > 64ull * 1024ull * 1024ull) return;
    VkTransport *t = &dev->inst->transport;
    uint32_t tmp_id = t->next_id++;
    uint32_t usage = 1u;
    unsigned char *p = transport_begin(t, VK_OP_CREATE_BUFFER, 16);
    if (!p) return;
    vk_memcpy(p + 0, &tmp_id, 4);
    vk_memcpy(p + 4, &usage, 4);
    vk_memcpy(p + 8, &total, 8);
    p = transport_begin(t, VK_OP_WRITE_BUFFER, 16u + (size_t)total);
    if (!p) return;
    uint32_t len32 = (uint32_t)total;
    uint64_t zero = 0;
    vk_memcpy(p + 0, &tmp_id, 4);
    vk_memcpy(p + 4, &len32, 4);
    vk_memcpy(p + 8, &zero, 8);
    vk_memcpy(p + 16, m->host_shadow + img->bound_offset, (size_t)total);
    p = transport_begin(t, VK_OP_COPY_BUFFER_TO_IMAGE, 20);
    if (!p) return;
    vk_memcpy(p + 0, &tmp_id, 4);
    vk_memcpy(p + 4, &img->id, 4);
    vk_memcpy(p + 8, &img->width, 4);
    vk_memcpy(p + 12, &img->height, 4);
    vk_memcpy(p + 16, &bpr, 4);
    p = transport_begin(t, VK_OP_DESTROY_BUFFER, 4);
    if (p) vk_memcpy(p, &tmp_id, 4);
    transport_submit(t, 0);
}

static uint64_t vk_hash_page(const unsigned char *data, size_t n, int *nonzero_out) {
    uint64_t h = 0xcbf29ce484222325ull;
    uint64_t acc = 0;
    size_t i = 0;
    for (; i + 8u <= n; i += 8u) {
        uint64_t w;
        vk_memcpy(&w, data + i, 8u);
        acc |= w;
        h ^= w;
        h *= 0x100000001b3ull;
    }
    for (; i < n; ++i) {
        acc |= data[i];
        h ^= data[i];
        h *= 0x100000001b3ull;
    }
    if (nonzero_out) *nonzero_out = (acc != 0);
    return h;
}

// Coalesced 4 KiB dirty-page flush for host-mapped buffers: avoids re-uploading megabytes of
// unchanged persistently-mapped vertex/index/UBO slabs on every vkQueueSubmit.
static int flush_buffer_dirty_pages(VkTransport *t, VmiaBuffer *b, VmiaMemory *m, int *wrote_any) {
    enum { PAGE_BYTES = 4096u, MAX_CHUNK = 65536u };
    if (!b || !m || !m->host_shadow || b->bound_offset >= m->size) return 0;
    uint64_t total = b->size;
    if (b->bound_offset + total > m->size) total = m->size - b->bound_offset;
    if (total > (16ull << 20)) total = (16ull << 20);
    if (total == 0) return 0;
    uint32_t npages = (uint32_t)((total + PAGE_BYTES - 1u) / PAGE_BYTES);
    if (b->page_count < npages) {
        if (b->page_hashes) vk_free(b->page_hashes);
        b->page_hashes = vk_alloc((size_t)npages * sizeof(uint64_t));
        b->page_count = b->page_hashes ? npages : 0;
        b->has_hashes = 0;
    }
    const unsigned char *src = m->host_shadow + b->bound_offset;
    if (!b->page_hashes) {
        // Fallback if hash allocation failed: upload full buffer.
        uint64_t off = 0;
        while (off < total) {
            uint32_t chunk = (uint32_t)((total - off > MAX_CHUNK) ? MAX_CHUNK : (total - off));
            unsigned char *p = transport_begin(t, VK_OP_WRITE_BUFFER, 16u + chunk);
            if (!p) return -1;
            vk_memcpy(p + 0, &b->id, 4);
            vk_memcpy(p + 4, &chunk, 4);
            vk_memcpy(p + 8, &off, 8);
            vk_memcpy(p + 16, src + off, chunk);
            off += chunk;
            if (wrote_any) *wrote_any = 1;
        }
        return 0;
    }
    uint32_t pg = 0;
    while (pg < npages) {
        uint64_t off = (uint64_t)pg * PAGE_BYTES;
        size_t len = (total - off > PAGE_BYTES) ? PAGE_BYTES : (size_t)(total - off);
        int nz = 0;
        uint64_t h = vk_hash_page(src + off, len, &nz);
        int dirty = b->has_hashes ? (h != b->page_hashes[pg]) : nz;
        b->page_hashes[pg] = h;
        if (!dirty) {
            ++pg;
            continue;
        }
        // Coalesce contiguous dirty pages up to MAX_CHUNK.
        uint64_t run_start = off;
        uint64_t run_len = len;
        ++pg;
        while (pg < npages && run_len < MAX_CHUNK) {
            uint64_t next_off = (uint64_t)pg * PAGE_BYTES;
            size_t next_len = (total - next_off > PAGE_BYTES) ? PAGE_BYTES : (size_t)(total - next_off);
            int next_nz = 0;
            uint64_t next_h = vk_hash_page(src + next_off, next_len, &next_nz);
            int next_dirty = b->has_hashes ? (next_h != b->page_hashes[pg]) : next_nz;
            b->page_hashes[pg] = next_h;
            if (!next_dirty) {
                ++pg;
                break;
            }
            run_len += next_len;
            ++pg;
        }
        uint32_t chunk = (uint32_t)run_len;
        unsigned char *p = transport_begin(t, VK_OP_WRITE_BUFFER, 16u + chunk);
        if (!p) return -1;
        vk_memcpy(p + 0, &b->id, 4);
        vk_memcpy(p + 4, &chunk, 4);
        vk_memcpy(p + 8, &run_start, 8);
        vk_memcpy(p + 16, src + run_start, chunk);
        if (wrote_any) *wrote_any = 1;
    }
    b->has_hashes = 1;
    return 0;
}

static void sync_memory_bindings(VmiaDevice *dev, VmiaMemory *m) {
    if (!dev || !m || !m->host_shadow || dev->inst->transport.lost) return;
    // Sync every image suballocated from this VkDeviceMemory.
    for (VmiaImage *img = dev->img_list; img; img = img->next) {
        if (img->bound_mem == m) upload_linear_image_from_mem(dev, m, img);
    }
    // Sync every buffer suballocated from this VkDeviceMemory at its own bound_offset.
    int wrote_any = 0;
    for (VmiaBuffer *b = dev->buf_list; b; b = b->next) {
        if (b->bound_mem != m || b->bound_offset >= m->size) continue;
        if (flush_buffer_dirty_pages(&dev->inst->transport, b, m, &wrote_any) < 0) return;
    }
    if (wrote_any) transport_submit(&dev->inst->transport, 0);
}

static void vkUnmapMemory_impl(VmiaDevice *dev, VkHandle64 mh) {
    VmiaMemory *m = h64_to_ptr(mh);
    if (!m) return;
    m->is_mapped = 0;
    sync_memory_bindings(dev, m);
}

static VkResult vkMapMemory2_impl(VmiaDevice *dev, const void *info, void **out) {
    if (!info) return VK_ERROR_OUT_OF_HOST_MEMORY;
    const unsigned char *p = info;
    VkFlags flags = 0;
    VkHandle64 mh = 0;
    VkDeviceSize off = 0, size = 0;
    if (sizeof(void *) == 8) {
        vk_memcpy(&flags, p + 16, 4);
        vk_memcpy(&mh, p + 24, 8);
        vk_memcpy(&off, p + 32, 8);
        vk_memcpy(&size, p + 40, 8);
    } else {
        vk_memcpy(&flags, p + 8, 4);
        vk_memcpy(&mh, p + 16, 8);
        vk_memcpy(&off, p + 24, 8);
        vk_memcpy(&size, p + 32, 8);
    }
    return vkMapMemory_impl(dev, mh, off, size, flags, out);
}

static VkResult vkUnmapMemory2_impl(VmiaDevice *dev, const void *info) {
    if (!info) return VK_SUCCESS;
    const unsigned char *p = info;
    VkHandle64 mh = 0;
    vk_memcpy(&mh, p + (sizeof(void *) == 8 ? 24 : 16), 8);
    vkUnmapMemory_impl(dev, mh);
    return VK_SUCCESS;
}

static VkResult vkFlushMappedMemoryRanges_impl(VmiaDevice *dev, uint32_t count, const void *ranges) {
    if (dev->inst->transport.lost) return VK_ERROR_DEVICE_LOST;
    if (ranges && count) {
        // VkMappedMemoryRange: 32-bit stride=24 (memory=8); 64-bit stride=40 (memory=16)
        size_t stride = sizeof(void *) == 4 ? 24u : 40u;
        size_t off_mem = sizeof(void *) == 4 ? 8u : 16u;
        const unsigned char *base = ranges;
        for (uint32_t i = 0; i < count; ++i) {
            VkHandle64 mh = 0;
            vk_memcpy(&mh, base + i * stride + off_mem, 8);
            VmiaMemory *m = h64_to_ptr(mh);
            if (m) sync_memory_bindings(dev, m);
        }
    }
    return VK_SUCCESS;
}

static VkResult vkCreateShaderModule_impl(VmiaDevice *dev, const void *ci, const void *alloc, VkHandle64 *out) {
    (void)alloc;
    // VkShaderModuleCreateInfo: 64-bit: codeSize(24), pCode(32); 32-bit: codeSize(12), pCode(16)
    const unsigned char *c = ci;
    size_t code_size; const void *code;
    size_t off_sz = sizeof(void *) == 4 ? 12 : 24;
    size_t off_pt = sizeof(void *) == 4 ? 16 : 32;
    vk_memcpy(&code_size, c + off_sz, sizeof(code_size));
    vk_memcpy(&code, c + off_pt, sizeof(code));
    VmiaShader *s = vk_alloc(sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->id = dev->inst->transport.next_id++;
    s->spv_words = NULL;
    s->spv_len = 0;
    uint32_t ulen = (uint32_t)code_size;
    if (ulen >= 20u && (ulen & 3u) == 0u && code) {
        s->spv_words = vk_alloc(ulen);
        if (s->spv_words) {
            vk_memcpy(s->spv_words, code, ulen);
            s->spv_len = ulen;
        }
    }
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_CREATE_SHADER, 8u + ulen);
    if (!p) { if (s->spv_words) vk_free(s->spv_words); vk_free(s); return VK_ERROR_DEVICE_LOST; }
    vk_memcpy(p + 0, &s->id, 4);
    vk_memcpy(p + 4, &ulen, 4);
    vk_memcpy(p + 8, code, ulen);
    transport_submit(&dev->inst->transport, 0);
    *out = ptr_to_h64(s);
    return VK_SUCCESS;
}

static void vkDestroyShaderModule_impl(VmiaDevice *dev, VkHandle64 sh, const void *alloc) {
    (void)alloc;
    VmiaShader *s = h64_to_ptr(sh);
    if (!s) return;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_DESTROY_SHADER, 4);
    if (p) { vk_memcpy(p, &s->id, 4); transport_submit(&dev->inst->transport, 0); }
    if (s->spv_words) vk_free(s->spv_words);
    vk_free(s);
}

static uint32_t vk_specialize_shader(VmiaDevice *dev, VmiaShader *sh, const void *spec_raw) {
    if (!sh) return 0;
    if (!spec_raw || !sh->spv_words || sh->spv_len < 20u) return sh->id;
    const unsigned char *si = spec_raw;
    uint32_t nent = 0;
    const unsigned char *entries = NULL;
    size_t data_sz = 0;
    const unsigned char *data = NULL;
    if (sizeof(void *) == 4) {
        vk_memcpy(&nent, si + 0, 4);
        vk_memcpy(&entries, si + 4, 4);
        vk_memcpy(&data_sz, si + 8, 4);
        vk_memcpy(&data, si + 12, 4);
    } else {
        vk_memcpy(&nent, si + 0, 4);
        vk_memcpy(&entries, si + 8, 8);
        vk_memcpy(&data_sz, si + 16, 8);
        vk_memcpy(&data, si + 24, 8);
    }
    if (nent == 0u || !entries || !data || data_sz == 0u) return sh->id;
    size_t ent_stride = sizeof(void *) == 4 ? 12u : 16u;
    size_t nwords = sh->spv_len / 4u;
    if (nwords < 5u || sh->spv_words[0] != 0x07230203u) return sh->id;
    uint32_t *w = vk_alloc(sh->spv_len);
    if (!w) return sh->id;
    vk_memcpy(w, sh->spv_words, sh->spv_len);
    uint32_t map_res[64];
    uint32_t map_ent[64];
    uint32_t nmap = 0;
    size_t pc = 5u;
    while (pc < nwords) {
        uint32_t wc = w[pc] >> 16;
        uint32_t op = w[pc] & 0xFFFFu;
        if (wc == 0u || pc + wc > nwords) break;
        if (op == 71u && wc >= 4u && w[pc + 2] == 1u) { // OpDecorate %target SpecId <cid>
            uint32_t tid = w[pc + 1], cid = w[pc + 3];
            for (uint32_t ei = 0; ei < nent; ++ei) {
                uint32_t ecid = 0;
                vk_memcpy(&ecid, entries + ei * ent_stride + 0, 4);
                if (ecid == cid && nmap < 64u) {
                    map_res[nmap] = tid;
                    map_ent[nmap] = ei;
                    nmap++;
                    break;
                }
            }
        }
        pc += wc;
    }
    int patched = 0;
    if (nmap > 0u) {
        pc = 5u;
        while (pc < nwords) {
            uint32_t wc = w[pc] >> 16;
            uint32_t op = w[pc] & 0xFFFFu;
            if (wc == 0u || pc + wc > nwords) break;
            if ((op == 48u || op == 49u || op == 50u) && wc >= 3u) {
                uint32_t rid = w[pc + 2];
                for (uint32_t mi = 0; mi < nmap; ++mi) {
                    if (map_res[mi] != rid) continue;
                    uint32_t eoff = 0; size_t esz = 0;
                    vk_memcpy(&eoff, entries + map_ent[mi] * ent_stride + 4, 4);
                    vk_memcpy(&esz, entries + map_ent[mi] * ent_stride + 8, sizeof(esz));
                    if (eoff + esz <= data_sz) {
                        if (op == 48u || op == 49u) {
                            uint32_t bval = 0;
                            vk_memcpy(&bval, data + eoff, esz >= 4u ? 4u : esz);
                            w[pc] = (wc << 16) | (bval ? 48u : 49u);
                            patched = 1;
                        } else if (op == 50u && wc >= 4u && esz >= 4u) {
                            uint32_t v0 = 0;
                            vk_memcpy(&v0, data + eoff, 4);
                            w[pc + 3] = v0;
                            if (wc >= 5u && esz >= 8u) {
                                uint32_t v1 = 0;
                                vk_memcpy(&v1, data + eoff + 4, 4);
                                w[pc + 4] = v1;
                            }
                            patched = 1;
                        }
                    }
                    break;
                }
            }
            pc += wc;
        }
    }
    if (!patched) {
        vk_free(w);
        return sh->id;
    }
    // If the shader decorates an OpSpecConstantComposite with BuiltIn WorkgroupSize (25),
    // sync its specialized (x, y, z) values into OpExecutionMode LocalSize (17) so Naga emits
    // the specialized @workgroup_size(x, y, z).
    {
        uint32_t wg_id = 0;
        pc = 5u;
        while (pc < nwords) {
            uint32_t wc = w[pc] >> 16, op = w[pc] & 0xFFFFu;
            if (wc == 0u || pc + wc > nwords) break;
            if (op == 71u && wc >= 4u && w[pc + 2] == 11u && w[pc + 3] == 25u) { // OpDecorate %id BuiltIn WorkgroupSize
                wg_id = w[pc + 1];
                break;
            }
            pc += wc;
        }
        if (wg_id) {
            uint32_t c_ids[3] = {0, 0, 0};
            int found_wg = 0;
            pc = 5u;
            while (pc < nwords) {
                uint32_t wc = w[pc] >> 16, op = w[pc] & 0xFFFFu;
                if (wc == 0u || pc + wc > nwords) break;
                if ((op == 51u || op == 44u) && wc >= 6u && w[pc + 2] == wg_id) {
                    c_ids[0] = w[pc + 3]; c_ids[1] = w[pc + 4]; c_ids[2] = w[pc + 5];
                    found_wg = 1;
                    break;
                }
                pc += wc;
            }
            if (found_wg) {
                uint32_t wg_vals[3] = {1u, 1u, 1u};
                pc = 5u;
                while (pc < nwords) {
                    uint32_t wc = w[pc] >> 16, op = w[pc] & 0xFFFFu;
                    if (wc == 0u || pc + wc > nwords) break;
                    if ((op == 50u || op == 43u) && wc >= 4u) {
                        for (int k = 0; k < 3; ++k) {
                            if (w[pc + 2] == c_ids[k]) wg_vals[k] = w[pc + 3];
                        }
                    }
                    pc += wc;
                }
                pc = 5u;
                while (pc < nwords) {
                    uint32_t wc = w[pc] >> 16, op = w[pc] & 0xFFFFu;
                    if (wc == 0u || pc + wc > nwords) break;
                    if (op == 16u && wc >= 6u && w[pc + 2] == 17u) { // OpExecutionMode %ep LocalSize x y z
                        w[pc + 3] = wg_vals[0];
                        w[pc + 4] = wg_vals[1];
                        w[pc + 5] = wg_vals[2];
                    }
                    pc += wc;
                }
            }
        }
    }
    uint32_t spec_id = dev->inst->transport.next_id++;
    uint32_t ulen = (uint32_t)sh->spv_len;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_CREATE_SHADER, 8u + ulen);
    if (!p) { vk_free(w); return sh->id; }
    vk_memcpy(p + 0, &spec_id, 4);
    vk_memcpy(p + 4, &ulen, 4);
    vk_memcpy(p + 8, w, ulen);
    transport_submit(&dev->inst->transport, 0);
    vk_free(w);
    return spec_id;
}

static VkResult vkCreateDummy_impl(VmiaDevice *dev, const void *ci, const void *alloc, VkHandle64 *out) {
    (void)dev; (void)ci; (void)alloc;
    void *obj = vk_alloc(16);
    if (!obj) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *out = ptr_to_h64(obj);
    return VK_SUCCESS;
}

static void vkDestroyDummy_impl(VmiaDevice *dev, VkHandle64 objh, const void *alloc) {
    (void)dev; (void)alloc;
    void *obj = h64_to_ptr(objh);
    if (obj) vk_free(obj);
}

static VkResult vkCreateComputePipelines_impl(VmiaDevice *dev, VkHandle64 cache, uint32_t count, const void *infos,
                                              const void *alloc, VkHandle64 *out) {
    (void)cache; (void)alloc;
    const unsigned char *base = infos;
    size_t stride = sizeof(void *) == 4 ? 64u : 96u;
    size_t off_mod = sizeof(void *) == 4 ? 32u : 48u;
    size_t off_name = sizeof(void *) == 4 ? 40u : 56u;
    size_t off_spec = sizeof(void *) == 4 ? 44u : 64u;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *ci = base + i * stride;
        VkHandle64 shh = 0; const char *entry = NULL; const void *spec = NULL;
        vk_memcpy(&shh, ci + off_mod, 8);
        vk_memcpy(&entry, ci + off_name, sizeof(entry));
        vk_memcpy(&spec, ci + off_spec, sizeof(spec));
        VmiaShader *sh = h64_to_ptr(shh);
        if (!entry) entry = "main";
        uint32_t elen = (uint32_t)vk_strlen(entry);
        VmiaPipeline *pipe = vk_alloc(sizeof(*pipe));
        if (!pipe) return VK_ERROR_OUT_OF_HOST_MEMORY;
        pipe->id = dev->inst->transport.next_id++;
        pipe->has_static_vp = 0;
        pipe->has_static_sc = 0;
        pipe->has_static_bc = 0;
        pipe->has_static_sr = 0;
        uint32_t sid = vk_specialize_shader(dev, sh, spec);
        unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_CREATE_COMPUTE_PIPELINE, 12u + elen);
        if (!p) { vk_free(pipe); return VK_ERROR_DEVICE_LOST; }
        vk_memcpy(p + 0, &pipe->id, 4);
        vk_memcpy(p + 4, &sid, 4);
        vk_memcpy(p + 8, &elen, 4);
        vk_memcpy(p + 12, entry, elen);
        transport_submit(&dev->inst->transport, 0);
        out[i] = ptr_to_h64(pipe);
    }
    return VK_SUCCESS;
}

static void vkDestroyPipeline_impl(VmiaDevice *dev, VkHandle64 ph, const void *alloc) {
    (void)alloc;
    VmiaPipeline *pipe = h64_to_ptr(ph);
    if (!pipe) return;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_DESTROY_PIPELINE, 4);
    if (p) { vk_memcpy(p, &pipe->id, 4); transport_submit(&dev->inst->transport, 0); }
    vk_free(pipe);
}

static VkResult vkCreateDescriptorPool_impl(VmiaDevice *dev, const void *ci, const void *alloc, VkHandle64 *out) {
    (void)dev; (void)ci; (void)alloc;
    VmiaDescPool *p = vk_alloc(sizeof(VmiaDescPool));
    if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
    p->sets = NULL;
    *out = ptr_to_h64(p);
    return VK_SUCCESS;
}

static VkResult vkResetDescriptorPool_impl(VmiaDevice *dev, VkHandle64 pool_h, VkFlags flags) {
    (void)dev; (void)flags;
    VmiaDescPool *p = h64_to_ptr(pool_h);
    if (!p) return VK_SUCCESS;
    VmiaDescSet *cur = p->sets;
    p->sets = NULL;
    while (cur) {
        VmiaDescSet *nxt = cur->pool_next;
        vk_free(cur);
        cur = nxt;
    }
    return VK_SUCCESS;
}

static void vkDestroyDescriptorPool_impl(VmiaDevice *dev, VkHandle64 pool_h, const void *alloc) {
    (void)alloc;
    VmiaDescPool *p = h64_to_ptr(pool_h);
    if (!p) return;
    vkResetDescriptorPool_impl(dev, pool_h, 0);
    vk_free(p);
}

static VkResult vkCreateDescriptorSetLayout_impl(VmiaDevice *dev, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)dev; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaDescSetLayout *dsl = vk_alloc(sizeof(VmiaDescSetLayout));
    if (!dsl) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(dsl, 0, sizeof(*dsl));
    if (ci_raw) {
        const unsigned char *ci = ci_raw;
        size_t off_bc = sizeof(void *) == 4 ? 12 : 20;
        size_t off_pb = sizeof(void *) == 4 ? 16 : 24;
        size_t bstride = sizeof(void *) == 4 ? 20 : 24;
        uint32_t bcnt = 0;
        const unsigned char *pb = NULL;
        vk_memcpy(&bcnt, ci + off_bc, 4);
        vk_memcpy(&pb, ci + off_pb, sizeof(pb));
        for (uint32_t i = 0; pb && i < bcnt; ++i) {
            const unsigned char *b = pb + i * bstride;
            uint32_t bind = 0, dtype = 0, dcnt = 0;
            const unsigned char *pimm = NULL;
            vk_memcpy(&bind, b + 0, 4);
            vk_memcpy(&dtype, b + 4, 4);
            vk_memcpy(&dcnt, b + 8, 4);
            vk_memcpy(&pimm, b + 16, sizeof(pimm));
            if ((dtype == 0u || dtype == 1u) && pimm && dcnt > 0u) {
                for (uint32_t j = 0; j < dcnt && dsl->imm_count < 32u; ++j) {
                    VkHandle64 sh = 0;
                    vk_memcpy(&sh, pimm + j * 8u, 8);
                    VmiaSampler *s = h64_to_ptr(sh);
                    if (!s) continue;
                    uint32_t slot = (j == 0u) ? bind : ((bind < 16u) ? (32u + bind * 24u + j) : (bind + j));
                    dsl->imm[dsl->imm_count++] = (VmiaImmSampler){slot, s->id, (uint8_t)dtype};
                }
            }
        }
    }
    *out = ptr_to_h64(dsl);
    return VK_SUCCESS;
}

static void vkDestroyDescriptorSetLayout_impl(VmiaDevice *dev, VkHandle64 h, const void *alloc) {
    (void)dev; (void)alloc;
    void *p = h64_to_ptr(h);
    if (p) vk_free(p);
}

static uint32_t ds_find_imm_sampler(const VmiaDescSet *ds, uint32_t slot) {
    if (!ds) return 0u;
    for (uint32_t i = 0; i < ds->imm_count; ++i) {
        if ((ds->imm[i].slot & 0xffffu) == (slot & 0xffffu)) return ds->imm[i].samp_id;
    }
    return 0u;
}

static VkResult vkAllocateDescriptorSets_impl(VmiaDevice *dev, const void *ai, VkHandle64 *out) {
    (void)dev;
    VkHandle64 pool_h = 0;
    uint32_t count = 0;
    const unsigned char *p_layouts = NULL;
    size_t off_pool = sizeof(void *) == 4 ? 8 : 16;
    size_t off_cnt = sizeof(void *) == 4 ? 16 : 24;
    size_t off_lay = sizeof(void *) == 4 ? 20 : 32;
    vk_memcpy(&pool_h, (const unsigned char *)ai + off_pool, 8);
    vk_memcpy(&count, (const unsigned char *)ai + off_cnt, 4);
    vk_memcpy(&p_layouts, (const unsigned char *)ai + off_lay, sizeof(p_layouts));
    VmiaDescPool *p = h64_to_ptr(pool_h);
    for (uint32_t i = 0; i < count; ++i) {
        VmiaDescSet *ds = vk_alloc(sizeof(VmiaDescSet));
        if (!ds) return VK_ERROR_OUT_OF_HOST_MEMORY;
        vk_memset(ds, 0, sizeof(VmiaDescSet));
        if (p_layouts) {
            VkHandle64 lh = 0;
            vk_memcpy(&lh, p_layouts + i * 8u, 8);
            VmiaDescSetLayout *dsl = h64_to_ptr(lh);
            if (dsl && dsl->imm_count > 0u) {
                ds->imm_count = dsl->imm_count;
                for (uint32_t k = 0; k < dsl->imm_count && k < 32u; ++k) {
                    ds->imm[k] = dsl->imm[k];
                    if (dsl->imm[k].dtype == 0u && ds->count < VK_MAX_BINDINGS) {
                        ds->bindings[ds->count] = (VkWireBinding){0x80000000u | dsl->imm[k].slot, 0, 0, (uint64_t)dsl->imm[k].samp_id};
                        ds->is_dynamic[ds->count] = 0;
                        ds->count++;
                    }
                }
            }
        }
        if (p) {
            ds->pool_next = p->sets;
            p->sets = ds;
        }
        out[i] = ptr_to_h64(ds);
    }
    return VK_SUCCESS;
}

static VkResult vkFreeDescriptorSets_impl(VmiaDevice *dev, VkHandle64 pool_h, uint32_t cnt, const VkHandle64 *sets) {
    (void)dev;
    VmiaDescPool *p = h64_to_ptr(pool_h);
    for (uint32_t i = 0; i < cnt; ++i) {
        VmiaDescSet *s = h64_to_ptr(sets[i]);
        if (!s) continue;
        if (p) {
            VmiaDescSet **pp = &p->sets;
            while (*pp) {
                if (*pp == s) { *pp = s->pool_next; break; }
                pp = &(*pp)->pool_next;
            }
        }
        vk_free(s);
    }
    return VK_SUCCESS;
}

static VkResult vkResetCommandPool_impl(VmiaDevice *dev, VkHandle64 pool, VkFlags flags) {
    (void)dev; (void)pool; (void)flags;
    return VK_SUCCESS;
}

static VkResult vkCreateDescriptorUpdateTemplate_impl(VmiaDevice *dev, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)dev; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaDescTemplate *t = vk_alloc(sizeof(VmiaDescTemplate));
    if (!t) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(t, 0, sizeof(*t));
    if (ci_raw) {
        const unsigned char *ci = ci_raw;
        uint32_t ecnt = 0;
        const unsigned char *ents = NULL;
        size_t off_ec = sizeof(void *) == 4 ? 12 : 20;
        size_t off_pe = sizeof(void *) == 4 ? 16 : 24;
        size_t e_stride = sizeof(void *) == 4 ? 24 : 32;
        size_t e_off = 16;
        size_t e_str = sizeof(void *) == 4 ? 20 : 24;
        vk_memcpy(&ecnt, ci + off_ec, 4);
        vk_memcpy(&ents, ci + off_pe, sizeof(ents));
        if (ents) {
            if (ecnt > 32) ecnt = 32;
            t->count = ecnt;
            for (uint32_t i = 0; i < ecnt; ++i) {
                const unsigned char *e = ents + i * e_stride;
                vk_memcpy(&t->entries[i].dst_binding, e + 0, 4);
                vk_memcpy(&t->entries[i].dst_array_elem, e + 4, 4);
                vk_memcpy(&t->entries[i].desc_count, e + 8, 4);
                vk_memcpy(&t->entries[i].desc_type, e + 12, 4);
                vk_memcpy(&t->entries[i].offset, e + e_off, sizeof(size_t));
                vk_memcpy(&t->entries[i].stride, e + e_str, sizeof(size_t));
            }
        }
    }
    *out = ptr_to_h64(t);
    return VK_SUCCESS;
}

static void vkDestroyDescriptorUpdateTemplate_impl(VmiaDevice *dev, VkHandle64 th, const void *alloc) {
    (void)dev; (void)alloc;
    void *t = h64_to_ptr(th);
    if (t) vk_free(t);
}

static inline uint32_t vk_flat_binding(uint32_t binding, uint32_t elem) {
    if (elem == 0u) return binding;
    if (binding < 16u) return 32u + binding * 24u + elem;
    return binding + elem;
}

static void vkUpdateDescriptorSetWithTemplate_impl(VmiaDevice *dev, VkHandle64 ds_h, VkHandle64 tmpl_h, const void *data) {
    (void)dev;
    VmiaDescSet *ds = h64_to_ptr(ds_h);
    VmiaDescTemplate *t = h64_to_ptr(tmpl_h);
    if (!ds || !t || !data) return;
    ds->count = 0;
    const unsigned char *base = data;
    for (uint32_t i = 0; i < t->count; ++i) {
        const VmiaTmplEntry *e = &t->entries[i];
        // 6 = UNIFORM_BUFFER, 7 = STORAGE_BUFFER, 8 = UNIFORM_BUFFER_DYNAMIC, 9 = STORAGE_BUFFER_DYNAMIC
        if (e->desc_type == 6 || e->desc_type == 7 || e->desc_type == 8 || e->desc_type == 9) {
            for (uint32_t j = 0; j < e->desc_count && ds->count < VK_MAX_BINDINGS; ++j) {
                const unsigned char *bi = base + e->offset + j * e->stride;
                VkHandle64 bh = 0; uint64_t off = 0, range = 0;
                vk_memcpy(&bh, bi + 0, 8);
                vk_memcpy(&off, bi + 8, 8);
                vk_memcpy(&range, bi + 16, 8);
                VmiaBuffer *buf = h64_to_ptr(bh);
                if (!buf) continue;
                uint32_t idx = ds->count++;
                ds->bindings[idx] = (VkWireBinding){vk_flat_binding(e->dst_binding, e->dst_array_elem + j), buf->id, off, range};
                ds->is_dynamic[idx] = ((e->desc_type == 8 || e->desc_type == 9) ? 1u : 0u)
                                    | ((e->desc_type == 7 || e->desc_type == 9) ? 2u : 0u);
            }
        } else if (e->desc_type == 0 || e->desc_type == 1 || e->desc_type == 2 || e->desc_type == 3) {
            // 0 = SAMPLER, 1 = COMBINED_IMAGE_SAMPLER, 2 = SAMPLED_IMAGE, 3 = STORAGE_IMAGE
            // Encode in VkWireBinding with buf_id=0, offset=img_id, range=sampler_id, binding|=0x80000000
            for (uint32_t j = 0; j < e->desc_count && ds->count < VK_MAX_BINDINGS; ++j) {
                const unsigned char *ii = base + e->offset + j * e->stride;
                VkHandle64 sh = 0, ivh = 0;
                vk_memcpy(&sh, ii + 0, 8);
                vk_memcpy(&ivh, ii + 8, 8);
                uint32_t flat_slot = vk_flat_binding(e->dst_binding, e->dst_array_elem + j);
                uint32_t imm_sid = (e->desc_type == 0 || e->desc_type == 1) ? ds_find_imm_sampler(ds, flat_slot) : 0u;
                VmiaSampler *samp = (!imm_sid && (e->desc_type == 0 || e->desc_type == 1)) ? h64_to_ptr(sh) : NULL;
                VmiaImageView *iv = (e->desc_type == 0) ? NULL : h64_to_ptr(ivh);
                uint32_t img_id = (iv && iv->img) ? iv->img->id : 0;
                uint32_t samp_id = imm_sid ? imm_sid : (samp ? samp->id : 0);
                if (!img_id && !samp_id) continue;
                uint64_t img_packed = (uint64_t)img_id
                    | ((uint64_t)(iv ? iv->swizzle : 0u) << 32)
                    | ((uint64_t)(iv ? (iv->layer_count & 0x1Fu) : 0u) << 48);
                uint64_t samp_packed = (uint64_t)samp_id
                    | ((uint64_t)(iv ? iv->base_mip : 0u) << 32)
                    | ((uint64_t)(iv ? iv->base_layer : 0u) << 40)
                    | ((uint64_t)(iv ? iv->is_srgb : 0u) << 48)
                    | ((uint64_t)(iv ? (iv->mip_count & 0xFu) : 0u) << 49);
                uint32_t idx = ds->count++;
                ds->bindings[idx] = (VkWireBinding){0x80000000u | vk_flat_binding(e->dst_binding, e->dst_array_elem + j), 0, img_packed, samp_packed};
                ds->is_dynamic[idx] = 0;
            }
        } else if (e->desc_type == 4 || e->desc_type == 5) {
            // 4 = UNIFORM_TEXEL_BUFFER, 5 = STORAGE_TEXEL_BUFFER (VkBufferView handle)
            for (uint32_t j = 0; j < e->desc_count && ds->count < VK_MAX_BINDINGS; ++j) {
                const unsigned char *ti = base + e->offset + j * e->stride;
                VkHandle64 bvh = 0;
                vk_memcpy(&bvh, ti, 8);
                VmiaBufferView *bv = h64_to_ptr(bvh);
                if (!bv || !bv->buf) continue;
                uint64_t off_packed = bv->offset & 0x0FFFFFFFFFFFull;
                if (e->desc_type == 4 && bv->format != 0u && bv->format < 256u &&
                    bv->format != 107u && bv->format != 108u && bv->format != 109u) {
                    off_packed |= ((uint64_t)(bv->format & 0xFFu) << 44);
                }
                uint32_t idx = ds->count++;
                ds->bindings[idx] = (VkWireBinding){vk_flat_binding(e->dst_binding, e->dst_array_elem + j), bv->buf->id, off_packed, bv->range};
                ds->is_dynamic[idx] = 0;
            }
        }
    }
}

static void ds_set_binding(VmiaDescSet *ds, VkWireBinding wb, uint8_t is_dyn) {
    uint32_t slot = wb.binding & 0xffffu;
    for (uint32_t k = 0; k < ds->count; ++k) {
        if ((ds->bindings[k].binding & 0xffffu) == slot) {
            ds->bindings[k] = wb;
            ds->is_dynamic[k] = is_dyn;
            return;
        }
    }
    if (ds->count < VK_MAX_BINDINGS) {
        uint32_t idx = ds->count++;
        ds->bindings[idx] = wb;
        ds->is_dynamic[idx] = is_dyn;
    }
}

static void vkUpdateDescriptorSets_impl(VmiaDevice *dev, uint32_t wcount, const void *writes, uint32_t ccount, const void *copies) {
    (void)dev;
    // VkWriteDescriptorSet: 32-bit stride=48 (dstSet=8, dstBinding=16, descriptorCount=24, descriptorType=28, pImageInfo=32, pBufferInfo=36, pTexelBufferView=40)
    //                       64-bit stride=64 (dstSet=16, dstBinding=24, descriptorCount=32, descriptorType=36, pImageInfo=40, pBufferInfo=48, pTexelBufferView=56)
    size_t stride = sizeof(void *) == 4 ? 48u : 64u;
    size_t off_ds = sizeof(void *) == 4 ? 8u : 16u;
    size_t off_b  = sizeof(void *) == 4 ? 16u : 24u;
    size_t off_ae = sizeof(void *) == 4 ? 20u : 28u;
    size_t off_dc = sizeof(void *) == 4 ? 24u : 32u;
    size_t off_dt = sizeof(void *) == 4 ? 28u : 36u;
    size_t off_ii = sizeof(void *) == 4 ? 32u : 40u;
    size_t off_bi = sizeof(void *) == 4 ? 36u : 48u;
    size_t off_tv = sizeof(void *) == 4 ? 40u : 56u;
    const unsigned char *wbase = writes;
    for (uint32_t i = 0; i < wcount; ++i) {
        const unsigned char *w = wbase + i * stride;
        VkHandle64 ds_h = 0; uint32_t binding = 0, arr_elem = 0, dcount = 0, dtype = 0;
        const unsigned char *iinfo = NULL, *binfo = NULL, *tviews = NULL;
        vk_memcpy(&ds_h, w + off_ds, 8);
        vk_memcpy(&binding, w + off_b, 4);
        vk_memcpy(&arr_elem, w + off_ae, 4);
        vk_memcpy(&dcount, w + off_dc, 4);
        vk_memcpy(&dtype, w + off_dt, 4);
        vk_memcpy(&iinfo, w + off_ii, sizeof(iinfo));
        vk_memcpy(&binfo, w + off_bi, sizeof(binfo));
        vk_memcpy(&tviews, w + off_tv, sizeof(tviews));
        VmiaDescSet *ds = h64_to_ptr(ds_h);
        if (!ds) continue;
        if ((dtype == 0 || dtype == 1 || dtype == 2 || dtype == 3 || dtype == 10) && iinfo) {
            for (uint32_t j = 0; j < dcount; ++j) {
                VkHandle64 sh = 0, ivh = 0;
                vk_memcpy(&sh, iinfo + j * 24u + 0, 8);
                vk_memcpy(&ivh, iinfo + j * 24u + 8, 8);
                uint32_t flat_slot = vk_flat_binding(binding, arr_elem + j);
                uint32_t imm_sid = (dtype == 0 || dtype == 1) ? ds_find_imm_sampler(ds, flat_slot) : 0u;
                VmiaSampler *samp = (!imm_sid && (dtype == 0 || dtype == 1)) ? h64_to_ptr(sh) : NULL;
                VmiaImageView *iv = (dtype == 0) ? NULL : h64_to_ptr(ivh);
                uint32_t img_id = (iv && iv->img) ? iv->img->id : 0;
                uint32_t samp_id = imm_sid ? imm_sid : (samp ? samp->id : 0);
                if (!img_id && !samp_id) continue;
                uint64_t img_packed = (uint64_t)img_id
                    | ((uint64_t)(iv ? iv->swizzle : 0u) << 32)
                    | ((uint64_t)(iv ? (iv->layer_count & 0x1Fu) : 0u) << 48);
                uint64_t samp_packed = (uint64_t)samp_id
                    | ((uint64_t)(iv ? iv->base_mip : 0u) << 32)
                    | ((uint64_t)(iv ? iv->base_layer : 0u) << 40)
                    | ((uint64_t)(iv ? iv->is_srgb : 0u) << 48)
                    | ((uint64_t)(iv ? (iv->mip_count & 0xFu) : 0u) << 49);
                ds_set_binding(ds, (VkWireBinding){0x80000000u | vk_flat_binding(binding, arr_elem + j), 0, img_packed, samp_packed}, 0);
            }
        } else if ((dtype == 4 || dtype == 5) && tviews) {
            for (uint32_t j = 0; j < dcount; ++j) {
                VkHandle64 bvh = 0;
                vk_memcpy(&bvh, tviews + j * 8u, 8);
                VmiaBufferView *bv = h64_to_ptr(bvh);
                if (!bv || !bv->buf) continue;
                uint64_t off_packed = bv->offset & 0x0FFFFFFFFFFFull;
                if (dtype == 4 && bv->format != 0u && bv->format < 256u &&
                    bv->format != 107u && bv->format != 108u && bv->format != 109u) {
                    off_packed |= ((uint64_t)(bv->format & 0xFFu) << 44);
                }
                ds_set_binding(ds, (VkWireBinding){vk_flat_binding(binding, arr_elem + j), bv->buf->id, off_packed, bv->range}, 0);
            }
        } else if (binfo) {
            for (uint32_t j = 0; j < dcount; ++j) {
                VkHandle64 buf_h = 0; uint64_t off = 0, range = 0;
                vk_memcpy(&buf_h, binfo + j * 24u + 0, 8);
                vk_memcpy(&off, binfo + j * 24u + 8, 8);
                vk_memcpy(&range, binfo + j * 24u + 16, 8);
                VmiaBuffer *buf = h64_to_ptr(buf_h);
                if (!buf) continue;
                ds_set_binding(ds, (VkWireBinding){vk_flat_binding(binding, arr_elem + j), buf->id, off, range},
                               (uint8_t)(((dtype == 8 || dtype == 9) ? 1u : 0u) | ((dtype == 7 || dtype == 9) ? 2u : 0u)));
            }
        }
    }
    if (copies && ccount) {
        // VkCopyDescriptorSet: 32-bit stride=44 (srcSet=8), 64-bit stride=56 (srcSet=16)
        size_t cstride = sizeof(void *) == 4 ? 44u : 56u;
        size_t off_src = sizeof(void *) == 4 ? 8u : 16u;
        const unsigned char *cbase = copies;
        for (uint32_t i = 0; i < ccount; ++i) {
            const unsigned char *c = cbase + i * cstride;
            VkHandle64 src_h = 0, dst_h = 0;
            uint32_t sb = 0, sae = 0, db = 0, dae = 0, cnt = 0;
            vk_memcpy(&src_h, c + off_src + 0u, 8);
            vk_memcpy(&sb,    c + off_src + 8u, 4);
            vk_memcpy(&sae,   c + off_src + 12u, 4);
            vk_memcpy(&dst_h, c + off_src + 16u, 8);
            vk_memcpy(&db,    c + off_src + 24u, 4);
            vk_memcpy(&dae,   c + off_src + 28u, 4);
            vk_memcpy(&cnt,   c + off_src + 32u, 4);
            VmiaDescSet *src = h64_to_ptr(src_h);
            VmiaDescSet *dst = h64_to_ptr(dst_h);
            if (!src || !dst) continue;
            VmiaDescSet src_snap = *src;
            for (uint32_t j = 0; j < cnt; ++j) {
                uint32_t sslot = vk_flat_binding(sb, sae + j) & 0xffffu;
                for (uint32_t k = 0; k < src_snap.count; ++k) {
                    if ((src_snap.bindings[k].binding & 0xffffu) == sslot) {
                        VkWireBinding wb = src_snap.bindings[k];
                        wb.binding = (wb.binding & 0x80000000u) | vk_flat_binding(db, dae + j);
                        ds_set_binding(dst, wb, src_snap.is_dynamic[k]);
                        break;
                    }
                }
            }
        }
    }
}

static VkResult vkAllocateCommandBuffers_impl(VmiaDevice *dev, const void *ai, VmiaCmdBuf **out) {
    uint32_t count;
    size_t off_cnt = sizeof(void *) == 4 ? 20 : 28;
    vk_memcpy(&count, (const unsigned char *)ai + off_cnt, 4);
    for (uint32_t i = 0; i < count; ++i) {
        VmiaCmdBuf *cb = vk_alloc(sizeof(*cb));
        if (!cb) return VK_ERROR_OUT_OF_HOST_MEMORY;
        vk_memset(cb, 0, sizeof(*cb));
        cb->loader_magic = VK_ICD_LOADER_MAGIC;
        cb->dev = dev;
        out[i] = cb;
    }
    return VK_SUCCESS;
}

static void vkFreeCommandBuffers_impl(VmiaDevice *dev, VkHandle64 pool, uint32_t count, VmiaCmdBuf **cbs) {
    (void)dev; (void)pool;
    for (uint32_t i = 0; i < count; ++i) {
        if (!cbs[i]) continue;
        vk_free(cbs[i]->ops);
        vk_free(cbs[i]);
    }
}

static VkResult vkBeginCommandBuffer_impl(VmiaCmdBuf *cb, const void *bi) {
    (void)bi;
    cb->op_count = 0;
    cb->bound_pipe[0] = NULL;
    cb->bound_pipe[1] = NULL;
    vk_memset(cb->bound_sets, 0, sizeof(cb->bound_sets));
    vk_memset(cb->bound_dyn_cnt, 0, sizeof(cb->bound_dyn_cnt));
    cb->bound_nvbuf = 0;
    cb->push_len = 0;
    return VK_SUCCESS;
}

static VkResult vkEndCommandBuffer_impl(VmiaCmdBuf *cb) { (void)cb; return VK_SUCCESS; }

static VmiaRecordedOp *cb_push_op(VmiaCmdBuf *cb);

static void vkCmdBindPipeline_impl(VmiaCmdBuf *cb, uint32_t bp, VkHandle64 pipe_h) {
    uint32_t idx = (bp == 1u) ? 1u : 0u;
    VmiaPipeline *pipe = h64_to_ptr(pipe_h);
    cb->bound_pipe[idx] = pipe;
    if (idx == 0u && pipe && pipe->has_static_vp) {
        VmiaRecordedOp *op = cb_push_op(cb);
        if (op) {
            op->kind = 8;
            vk_memcpy(op->viewport, pipe->static_vp, 24);
        }
    }
    if (idx == 0u && pipe && pipe->has_static_sc) {
        VmiaRecordedOp *op = cb_push_op(cb);
        if (op) {
            op->kind = 9;
            vk_memcpy(op->scissor, pipe->static_sc, 16);
        }
    }
    if (idx == 0u && pipe && pipe->has_static_bc) {
        VmiaRecordedOp *op = cb_push_op(cb);
        if (op) {
            op->kind = 17;
            vk_memcpy(op->viewport, pipe->static_bc, 16);
        }
    }
    if (idx == 0u && pipe && pipe->has_static_sr) {
        VmiaRecordedOp *op = cb_push_op(cb);
        if (op) {
            op->kind = 10;
            op->gx = (pipe->static_sr_front & 0xFFu) | (1u << 8);
        }
        VmiaRecordedOp *op2 = cb_push_op(cb);
        if (op2) {
            op2->kind = 10;
            op2->gx = (pipe->static_sr_back & 0xFFu) | (2u << 8);
        }
    }
}

static void vkCmdBindDescriptorSets_impl(VmiaCmdBuf *cb, uint32_t bp, VkHandle64 layout, uint32_t first, uint32_t count,
                                         const VkHandle64 *sets, uint32_t dcount, const uint32_t *doffs) {
    (void)layout;
    if (!cb || !sets) return;
    uint32_t bpi = (bp == 1u) ? 1u : 0u;
    uint32_t dpos = 0;
    for (uint32_t i = 0; i < count && first + i < 4; ++i) {
        VmiaDescSet *ds = h64_to_ptr(sets[i]);
        cb->bound_sets[bpi][first + i] = ds;
        cb->bound_dyn_cnt[bpi][first + i] = 0;
        if (ds && doffs) {
            for (uint32_t b = 0; b < ds->count && dpos < dcount && cb->bound_dyn_cnt[bpi][first + i] < 16; ++b) {
                if (ds->is_dynamic[b] & 1u) {
                    cb->bound_dyn_offs[bpi][first + i][cb->bound_dyn_cnt[bpi][first + i]++] = doffs[dpos++];
                }
            }
        }
    }
}

static void vkCmdPushConstants_impl(VmiaCmdBuf *cb, VkHandle64 layout, uint32_t stages, uint32_t off, uint32_t size, const void *vals) {
    (void)layout; (void)stages;
    if (off + size <= sizeof(cb->push)) {
        vk_memcpy(cb->push + off, vals, size);
        if (off + size > cb->push_len) cb->push_len = off + size;
    }
}

static VmiaRecordedOp *cb_push_op(VmiaCmdBuf *cb) {
    if (cb->op_count == cb->op_cap) {
        uint32_t ncap = cb->op_cap ? cb->op_cap * 2 : 16;
        VmiaRecordedOp *n = vk_alloc(ncap * sizeof(*n));
        if (!n) return NULL;
        if (cb->ops) { vk_memcpy(n, cb->ops, cb->op_count * sizeof(*n)); vk_free(cb->ops); }
        cb->ops = n;
        cb->op_cap = ncap;
    }
    VmiaRecordedOp *op = &cb->ops[cb->op_count++];
    vk_memset(op, 0, sizeof(*op));
    return op;
}

static void cb_collect_bindings(VmiaCmdBuf *cb, uint32_t bpi, VmiaRecordedOp *op) {
    op->nbind = 0;
    op->storage_mask = 0;
    for (uint32_t g = 0; g < 4; ++g) {
        VmiaDescSet *ds = cb->bound_sets[bpi][g];
        if (!ds) continue;
        uint32_t di = 0;
        for (uint32_t b = 0; b < ds->count && op->nbind < VK_MAX_BINDINGS; ++b) {
            VkWireBinding wb = ds->bindings[b];
            uint32_t img_flag = wb.binding & 0x80000000u;
            wb.binding = img_flag | (g << 16) | (wb.binding & 0xffffu);
            if ((ds->is_dynamic[b] & 1u) && di < cb->bound_dyn_cnt[bpi][g]) {
                wb.offset += cb->bound_dyn_offs[bpi][g][di++];
            }
            if (ds->is_dynamic[b] & 2u) op->storage_mask |= (1u << op->nbind);
            op->bindings[op->nbind++] = wb;
        }
    }
}

static void vkCmdDispatch_impl(VmiaCmdBuf *cb, uint32_t gx, uint32_t gy, uint32_t gz) {
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op || !cb->bound_pipe[1]) return;
    op->kind = 1;
    op->pipe_id = cb->bound_pipe[1]->id;
    op->gx = gx; op->gy = gy; op->gz = gz;
    cb_collect_bindings(cb, 1u, op);
    op->push_len = cb->push_len;
    if (cb->push_len) vk_memcpy(op->push, cb->push, cb->push_len);
}

static void vkCmdCopyBuffer_impl(VmiaCmdBuf *cb, VkHandle64 src_h, VkHandle64 dst_h, uint32_t count, const void *regions) {
    VmiaBuffer *src = h64_to_ptr(src_h), *dst = h64_to_ptr(dst_h);
    if (!src || !dst) return;
    const unsigned char *r = regions;
    for (uint32_t i = 0; i < count; ++i) {
        VmiaRecordedOp *op = cb_push_op(cb);
        if (!op) return;
        op->kind = 2;
        op->src_id = src->id; op->dst_id = dst->id;
        vk_memcpy(&op->src_off, r + i * 24u + 0, 8);
        vk_memcpy(&op->dst_off, r + i * 24u + 8, 8);
        vk_memcpy(&op->copy_size, r + i * 24u + 16, 8);
    }
}

static void vkCmdPipelineBarrier_impl(VmiaCmdBuf *cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d, const void *e,
                                      uint32_t f, const void *g, uint32_t h, const void *i) {
    (void)cb; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; (void)g; (void)h; (void)i;
}

static int vk_upload_push_ubo(VmiaDevice *dev, VkTransport *t, const VmiaRecordedOp *op, VkWireBinding *out_wb) {
    if (!op->push_len) return 0;
    if (!dev->push_buf_id) {
        dev->push_buf_id = t->next_id++;
        dev->push_ring_off = 0;
        uint32_t pusage = 0x30u; // UNIFORM_BUFFER | STORAGE_BUFFER
        uint64_t psize = 65536;  // 256 rolling 256-byte slots (WebGPU minUniformBufferOffsetAlignment = 256)
        unsigned char *cp = transport_begin(t, VK_OP_CREATE_BUFFER, 16);
        if (!cp) return -1;
        vk_memcpy(cp + 0, &dev->push_buf_id, 4);
        vk_memcpy(cp + 4, &pusage, 4);
        vk_memcpy(cp + 8, &psize, 8);
    }
    uint32_t plen = (op->push_len + 15u) & ~15u;
    if (plen > 256u) plen = 256u;
    uint64_t ring_off = dev->push_ring_off;
    dev->push_ring_off = (dev->push_ring_off + 256u) & 0xFFFFu;
    unsigned char *wp = transport_begin(t, VK_OP_WRITE_BUFFER, 16u + plen);
    if (!wp) return -1;
    vk_memcpy(wp + 0, &dev->push_buf_id, 4);
    vk_memcpy(wp + 4, &plen, 4);
    vk_memcpy(wp + 8, &ring_off, 8);
    vk_memcpy(wp + 16, op->push, plen);
    out_wb->binding = (3u << 16) | 30u;
    out_wb->buf_id = dev->push_buf_id;
    out_wb->offset = ring_off;
    out_wb->range = 256;
    return 1;
}

static VkResult vkQueueSubmit_impl(VmiaQueue *q, uint32_t count, const void *submits, VkHandle64 fence_h) {
    VmiaFence *fence = h64_to_ptr(fence_h);
    VkTransport *t = &q->dev->inst->transport;
    if (t->lost) return VK_ERROR_DEVICE_LOST;
    // Flush dirty pages of buffers bound to persistently mapped HOST_COHERENT memory (supports slab aliasing)
    for (VmiaBuffer *b = q->dev->buf_list; b; b = b->next) {
        VmiaMemory *m = b->bound_mem;
        if (!m || !m->is_mapped || !m->host_shadow) continue;
        if (flush_buffer_dirty_pages(t, b, m, NULL) < 0) return VK_ERROR_DEVICE_LOST;
    }
    // VkSubmitInfo: 64-bit stride=72 (cbCnt=40, pCbs=48); 32-bit stride=36 (cbCnt=20, pCbs=24)
    size_t stride = sizeof(void *) == 4 ? 36u : 72u;
    size_t off_cnt = sizeof(void *) == 4 ? 20u : 40u;
    size_t off_cbs = sizeof(void *) == 4 ? 24u : 48u;
    const unsigned char *sbase = submits;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *si = sbase + i * stride;
        uint32_t cb_count; VmiaCmdBuf *const *cbs;
        vk_memcpy(&cb_count, si + off_cnt, 4);
        vk_memcpy(&cbs, si + off_cbs, sizeof(cbs));
        for (uint32_t j = 0; j < cb_count; ++j) {
            VmiaCmdBuf *cb = cbs[j];
            for (uint32_t k = 0; k < cb->op_count; ++k) {
                const VmiaRecordedOp *op = &cb->ops[k];
                if (op->kind == 1) {
                    VkWireBinding push_wb;
                    int has_push = vk_upload_push_ubo(q->dev, t, op, &push_wb);
                    if (has_push < 0) return VK_ERROR_DEVICE_LOST;
                    uint32_t total_nbind = op->nbind + (uint32_t)has_push;
                    size_t bbytes = op->nbind * sizeof(VkWireBinding);
                    size_t pbytes = has_push ? sizeof(VkWireBinding) : 0u;
                    unsigned char *p = transport_begin(t, VK_OP_DISPATCH, 24u + bbytes + pbytes + op->push_len);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->pipe_id, 4);
                    vk_memcpy(p + 4, &op->gx, 4);
                    vk_memcpy(p + 8, &op->gy, 4);
                    vk_memcpy(p + 12, &op->gz, 4);
                    vk_memcpy(p + 16, &total_nbind, 4);
                    vk_memcpy(p + 20, &op->push_len, 4);
                    if (bbytes) vk_memcpy(p + 24, op->bindings, bbytes);
                    if (has_push) vk_memcpy(p + 24 + bbytes, &push_wb, pbytes);
                    if (op->push_len) vk_memcpy(p + 24 + bbytes + pbytes, op->push, op->push_len);
                    for (uint32_t bi = 0; bi < op->nbind; ++bi) {
                        if ((op->bindings[bi].binding & 0x80000000u) == 0 && op->bindings[bi].buf_id) {
                            mark_buf_gpu_dirty(q->dev, op->bindings[bi].buf_id, op->bindings[bi].offset, op->bindings[bi].range);
                        }
                    }
                } else if (op->kind == 2) {
                    unsigned char *p = transport_begin(t, VK_OP_COPY_BUFFER, 32);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->src_id, 4);
                    vk_memcpy(p + 4, &op->dst_id, 4);
                    vk_memcpy(p + 8, &op->src_off, 8);
                    vk_memcpy(p + 16, &op->dst_off, 8);
                    vk_memcpy(p + 24, &op->copy_size, 8);
                    mark_buf_gpu_dirty(q->dev, op->dst_id, op->dst_off, op->copy_size);
                } else if (op->kind == 3) {
                    unsigned char *p = transport_begin(t, VK_OP_BEGIN_RENDER_PASS, sizeof(VkWireRenderPassBegin));
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p, &op->rp, sizeof(VkWireRenderPassBegin));
                    mark_img_gpu_dirty(q->dev, op->rp.color_img_id);
                    for (uint32_t mi = 0; mi < 3u; ++mi) mark_img_gpu_dirty(q->dev, op->rp.extra_color_img_ids[mi]);
                } else if (op->kind == 4) {
                    if (!transport_begin(t, VK_OP_END_RENDER_PASS, 0)) return VK_ERROR_DEVICE_LOST;
                } else if (op->kind == 5) {
                    VkWireBinding push_wb;
                    int has_push = vk_upload_push_ubo(q->dev, t, op, &push_wb);
                    if (has_push < 0) return VK_ERROR_DEVICE_LOST;
                    uint32_t total_nbind = op->nbind + (uint32_t)has_push;
                    size_t vbytes = op->nvbuf * 8u;
                    size_t bbytes = op->nbind * sizeof(VkWireBinding);
                    size_t pbytes = has_push ? sizeof(VkWireBinding) : 0u;
                    unsigned char *p = transport_begin(t, VK_OP_DRAW, 28u + vbytes + bbytes + pbytes);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->pipe_id, 4);
                    vk_memcpy(p + 4, &op->vcnt, 4);
                    vk_memcpy(p + 8, &op->icnt, 4);
                    vk_memcpy(p + 12, &op->first_v, 4);
                    vk_memcpy(p + 16, &op->first_i, 4);
                    vk_memcpy(p + 20, &op->nvbuf, 4);
                    vk_memcpy(p + 24, &total_nbind, 4);
                    if (vbytes) vk_memcpy(p + 28, op->vbufs, vbytes);
                    if (bbytes) vk_memcpy(p + 28 + vbytes, op->bindings, bbytes);
                    if (pbytes) vk_memcpy(p + 28 + vbytes + bbytes, &push_wb, pbytes);
                    for (uint32_t bi = 0; bi < op->nbind; ++bi) {
                        if ((op->storage_mask & (1u << bi)) && op->bindings[bi].buf_id) {
                            mark_buf_gpu_dirty(q->dev, op->bindings[bi].buf_id, op->bindings[bi].offset, op->bindings[bi].range);
                        }
                    }
                } else if (op->kind == 6) {
                    VkWireBinding push_wb;
                    int has_push = vk_upload_push_ubo(q->dev, t, op, &push_wb);
                    if (has_push < 0) return VK_ERROR_DEVICE_LOST;
                    uint32_t total_nbind = op->nbind + (uint32_t)has_push;
                    size_t vbytes = op->nvbuf * 8u;
                    size_t bbytes = op->nbind * sizeof(VkWireBinding);
                    size_t pbytes = has_push ? sizeof(VkWireBinding) : 0u;
                    unsigned char *p = transport_begin(t, VK_OP_DRAW_INDEXED, 40u + vbytes + bbytes + pbytes);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->pipe_id, 4);
                    vk_memcpy(p + 4, &op->vcnt, 4);
                    vk_memcpy(p + 8, &op->icnt, 4);
                    vk_memcpy(p + 12, &op->first_v, 4);
                    vk_memcpy(p + 16, &op->voff, 4);
                    vk_memcpy(p + 20, &op->first_i, 4);
                    vk_memcpy(p + 24, &op->ibuf_id, 4);
                    vk_memcpy(p + 28, &op->idx_type, 4);
                    vk_memcpy(p + 32, &op->nvbuf, 4);
                    vk_memcpy(p + 36, &total_nbind, 4);
                    if (vbytes) vk_memcpy(p + 40, op->vbufs, vbytes);
                    if (bbytes) vk_memcpy(p + 40 + vbytes, op->bindings, bbytes);
                    if (pbytes) vk_memcpy(p + 40 + vbytes + bbytes, &push_wb, pbytes);
                    for (uint32_t bi = 0; bi < op->nbind; ++bi) {
                        if ((op->storage_mask & (1u << bi)) && op->bindings[bi].buf_id) {
                            mark_buf_gpu_dirty(q->dev, op->bindings[bi].buf_id, op->bindings[bi].offset, op->bindings[bi].range);
                        }
                    }
                } else if (op->kind == 7) {
                    if (op->src_off == 0) {
                        unsigned char *p = transport_begin(t, VK_OP_COPY_BUFFER_TO_IMAGE, 36);
                        if (!p) return VK_ERROR_DEVICE_LOST;
                        vk_memcpy(p + 0, &op->src_id, 4);
                        vk_memcpy(p + 4, &op->dst_id, 4);
                        vk_memcpy(p + 8, &op->gx, 4);
                        vk_memcpy(p + 12, &op->gy, 4);
                        vk_memcpy(p + 16, &op->gz, 4);
                        vk_memcpy(p + 20, &op->img_dst_x, 4);
                        vk_memcpy(p + 24, &op->img_dst_y, 4);
                        vk_memcpy(p + 28, &op->img_dst_z, 4);
                        vk_memcpy(p + 32, &op->img_mip, 4);
                    } else {
                        uint64_t total = (uint64_t)op->gz * (uint64_t)op->gy;
                        if (total > 0) {
                            uint64_t copy_sz = total;
                            for (VmiaBuffer *sb = q->dev->buf_list; sb; sb = sb->next) {
                                if (sb->id == op->src_id) {
                                    if (op->src_off < sb->size && op->src_off + copy_sz > sb->size) {
                                        copy_sz = sb->size - op->src_off;
                                    }
                                    break;
                                }
                            }
                            uint32_t tmp_id = t->next_id++;
                            uint32_t usage = 1u;
                            uint64_t zero = 0;
                            unsigned char *p = transport_begin(t, VK_OP_CREATE_BUFFER, 16);
                            if (!p) return VK_ERROR_DEVICE_LOST;
                            vk_memcpy(p + 0, &tmp_id, 4);
                            vk_memcpy(p + 4, &usage, 4);
                            vk_memcpy(p + 8, &total, 8);
                            p = transport_begin(t, VK_OP_COPY_BUFFER, 32);
                            if (!p) return VK_ERROR_DEVICE_LOST;
                            vk_memcpy(p + 0, &op->src_id, 4);
                            vk_memcpy(p + 4, &tmp_id, 4);
                            vk_memcpy(p + 8, &op->src_off, 8);
                            vk_memcpy(p + 16, &zero, 8);
                            vk_memcpy(p + 24, &copy_sz, 8);
                            p = transport_begin(t, VK_OP_COPY_BUFFER_TO_IMAGE, 36);
                            if (!p) return VK_ERROR_DEVICE_LOST;
                            vk_memcpy(p + 0, &tmp_id, 4);
                            vk_memcpy(p + 4, &op->dst_id, 4);
                            vk_memcpy(p + 8, &op->gx, 4);
                            vk_memcpy(p + 12, &op->gy, 4);
                            vk_memcpy(p + 16, &op->gz, 4);
                            vk_memcpy(p + 20, &op->img_dst_x, 4);
                            vk_memcpy(p + 24, &op->img_dst_y, 4);
                            vk_memcpy(p + 28, &op->img_dst_z, 4);
                            vk_memcpy(p + 32, &op->img_mip, 4);
                            p = transport_begin(t, VK_OP_DESTROY_BUFFER, 4);
                            if (p) vk_memcpy(p, &tmp_id, 4);
                        }
                    }
                } else if (op->kind == 8) {
                    unsigned char *p = transport_begin(t, VK_OP_SET_VIEWPORT, 24);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p, op->viewport, 24);
                } else if (op->kind == 9) {
                    unsigned char *p = transport_begin(t, VK_OP_SET_SCISSOR, 16);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p, op->scissor, 16);
                } else if (op->kind == 10) {
                    if ((op->gx & 0x20000000u) != 0u) {
                        uint32_t slot = op->gx & 0x3FFu;
                        uint32_t qcnt = (op->gx >> 10) & 0x3FFu;
                        for (uint32_t qi = 0; qi < qcnt; ++qi) {
                            uint32_t s = (slot + qi) & 1023u;
                            g_query_written[s] = 0;
                            g_query_ts_val[s] = 0;
                        }
                    } else if ((op->gx & 0x10000000u) != 0u) {
                        uint32_t s = op->gx & 0x3FFu;
                        g_query_written[s] = 1;
                        g_query_is_ts[s] = 1;
                        g_query_ts_val[s] = (g_query_ts_clock += 1000ull);
                    } else {
                        if ((op->gx & 0x80000000u) != 0u) g_query_written[op->gx & 0x3FFu] = 1;
                        unsigned char *p = transport_begin(t, VK_OP_SET_STENCIL_REF, 4);
                        if (!p) return VK_ERROR_DEVICE_LOST;
                        vk_memcpy(p, &op->gx, 4);
                    }
                } else if (op->kind == 17) {
                    unsigned char *p = transport_begin(t, VK_OP_SET_BLEND_CONSTANTS, 16);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p, op->viewport, 16);
                } else if (op->kind == 18) {
                    unsigned char *p = transport_begin(t, VK_OP_SET_DEPTH_BIAS, 12);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p, op->viewport, 12);
                } else if (op->kind == 11) {
                    unsigned char *p = transport_begin(t, VK_OP_BLIT_IMAGE, 44);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->src_id, 4);
                    vk_memcpy(p + 4, &op->dst_id, 4);
                    vk_memcpy(p + 8, op->blit_rect, 32);
                    vk_memcpy(p + 40, &op->gx, 4); // filter
                    mark_img_gpu_dirty(q->dev, op->dst_id);
                } else if (op->kind == 12) {
                    uint32_t gy = op->gy;
                    if (op->src_id == 0xFFFFFFFDu) {
                        uint32_t qslot = op->gx & 0xFFFFu;
                        uint32_t qcnt = (op->gx >> 16) & 0xFFFFu;
                        uint32_t any_unwritten = 0;
                        for (uint32_t qi = 0; qi < qcnt; ++qi) {
                            if (!g_query_written[(qslot + qi) & 1023u]) { any_unwritten = 1; break; }
                        }
                        if (any_unwritten) gy |= 0x80000000u;
                        uint32_t qoff = (gy & 0x3FFFu) << 2;
                        uint32_t qstr = ((gy >> 14) & 0x1FFFu) << 2;
                        mark_buf_gpu_dirty(q->dev, op->dst_id, qoff, (uint64_t)(qcnt ? qcnt : 1u) * (qstr ? qstr : 16u));
                    } else {
                        mark_img_gpu_dirty(q->dev, op->dst_id);
                    }
                    unsigned char *p = transport_begin(t, VK_OP_RESOLVE_IMAGE, 16);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->src_id, 4);
                    vk_memcpy(p + 4, &op->dst_id, 4);
                    vk_memcpy(p + 8, &op->gx, 4); // width (or query first|cnt)
                    vk_memcpy(p + 12, &gy, 4);    // height (or query off>>2|stride>>2|flags|unwritten)
                } else if (op->kind == 13) {
                    unsigned char *p = transport_begin(t, VK_OP_COPY_IMAGE_TO_BUFFER, 32);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    uint32_t x = (uint32_t)op->blit_rect[0], y = (uint32_t)op->blit_rect[1];
                    uint32_t doff = (uint32_t)op->dst_off;
                    vk_memcpy(p + 0, &op->src_id, 4);
                    vk_memcpy(p + 4, &op->dst_id, 4);
                    vk_memcpy(p + 8, &x, 4);
                    vk_memcpy(p + 12, &y, 4);
                    vk_memcpy(p + 16, &op->gx, 4); // width
                    vk_memcpy(p + 20, &op->gy, 4); // height
                    vk_memcpy(p + 24, &op->gz, 4); // bytes_per_row
                    vk_memcpy(p + 28, &doff, 4);   // dst_off
                    uint64_t row_b = op->gz ? (uint64_t)op->gz : ((uint64_t)op->gx * 16ull);
                    mark_buf_gpu_dirty(q->dev, op->dst_id, op->dst_off, row_b * (uint64_t)op->gy);
                } else if (op->kind == 14) {
                    VkWireBinding push_wb;
                    int has_push = vk_upload_push_ubo(q->dev, t, op, &push_wb);
                    if (has_push < 0) return VK_ERROR_DEVICE_LOST;
                    uint32_t total_nbind = op->nbind + (uint32_t)has_push;
                    size_t vbytes = op->nvbuf * 8u, bbytes = op->nbind * sizeof(VkWireBinding), pbytes = has_push ? sizeof(VkWireBinding) : 0u;
                    unsigned char *p = transport_begin(t, VK_OP_DRAW_INDIRECT, 32u + vbytes + bbytes + pbytes);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->pipe_id, 4);
                    vk_memcpy(p + 4, &op->src_id, 4);
                    vk_memcpy(p + 8, &op->src_off, 8);
                    vk_memcpy(p + 16, &op->gx, 4);
                    vk_memcpy(p + 20, &op->gy, 4);
                    vk_memcpy(p + 24, &op->nvbuf, 4);
                    vk_memcpy(p + 28, &total_nbind, 4);
                    if (vbytes) vk_memcpy(p + 32, op->vbufs, vbytes);
                    if (bbytes) vk_memcpy(p + 32 + vbytes, op->bindings, bbytes);
                    if (has_push) vk_memcpy(p + 32 + vbytes + bbytes, &push_wb, pbytes);
                } else if (op->kind == 15) {
                    VkWireBinding push_wb;
                    int has_push = vk_upload_push_ubo(q->dev, t, op, &push_wb);
                    if (has_push < 0) return VK_ERROR_DEVICE_LOST;
                    uint32_t total_nbind = op->nbind + (uint32_t)has_push;
                    size_t vbytes = op->nvbuf * 8u, bbytes = op->nbind * sizeof(VkWireBinding), pbytes = has_push ? sizeof(VkWireBinding) : 0u;
                    unsigned char *p = transport_begin(t, VK_OP_DRAW_INDEXED_INDIRECT, 40u + vbytes + bbytes + pbytes);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->pipe_id, 4);
                    vk_memcpy(p + 4, &op->src_id, 4);
                    vk_memcpy(p + 8, &op->src_off, 8);
                    vk_memcpy(p + 16, &op->gx, 4);
                    vk_memcpy(p + 20, &op->gy, 4);
                    vk_memcpy(p + 24, &op->ibuf_id, 4);
                    vk_memcpy(p + 28, &op->idx_type, 4);
                    vk_memcpy(p + 32, &op->nvbuf, 4);
                    vk_memcpy(p + 36, &total_nbind, 4);
                    if (vbytes) vk_memcpy(p + 40, op->vbufs, vbytes);
                    if (bbytes) vk_memcpy(p + 40 + vbytes, op->bindings, bbytes);
                    if (has_push) vk_memcpy(p + 40 + vbytes + bbytes, &push_wb, pbytes);
                } else if (op->kind == 16) {
                    // vkCmdFillBuffer: fill with repeated 32-bit pattern in <=64 KiB chunks.
                    static uint32_t fill_scratch[16384];
                    uint64_t rem = op->copy_size & ~3ull;
                    uint64_t cur = op->dst_off;
                    uint32_t fill_words = rem > sizeof(fill_scratch) ? 16384u : (uint32_t)(rem / 4u);
                    for (uint32_t fi = 0; fi < fill_words; ++fi) fill_scratch[fi] = op->gx;
                    while (rem > 0) {
                        uint32_t chunk = rem > sizeof(fill_scratch) ? (uint32_t)sizeof(fill_scratch) : (uint32_t)rem;
                        unsigned char *p = transport_begin(t, VK_OP_WRITE_BUFFER, 16u + chunk);
                        if (!p) return VK_ERROR_DEVICE_LOST;
                        vk_memcpy(p + 0, &op->dst_id, 4);
                        vk_memcpy(p + 4, &chunk, 4);
                        vk_memcpy(p + 8, &cur, 8);
                        vk_memcpy(p + 16, fill_scratch, chunk);
                        cur += chunk;
                        rem -= chunk;
                    }
                    mark_buf_gpu_dirty(q->dev, op->dst_id, op->dst_off, op->copy_size);
                } else if (op->kind == 20) {
                    uint32_t slot = op->gx & 0xFFFFu;
                    uint32_t cnt = (op->gx >> 16) & 0xFFFFu;
                    uint32_t flags = op->gy;
                    uint32_t val_sz = (flags & 1u) ? 8u : 4u;
                    uint32_t compact_str = (flags & 4u) ? (val_sz * 2u) : val_sz;
                    uint32_t str = op->src_off ? (uint32_t)op->src_off : compact_str;
                    for (uint32_t qi = 0; qi < cnt; ++qi) {
                        uint32_t s = (slot + qi) & 1023u;
                        uint64_t base_off = op->dst_off + (uint64_t)qi * (uint64_t)str;
                        if (!g_query_written[s] && !(flags & 4u)) continue;
                        uint64_t v = g_query_written[s] ? g_query_ts_val[s] : 0ull;
                        uint64_t avail = g_query_written[s] ? 1ull : 0ull;
                        uint32_t total_bytes = (flags & 4u) ? (val_sz * 2u) : val_sz;
                        unsigned char *p = transport_begin(t, VK_OP_WRITE_BUFFER, 16u + total_bytes);
                        if (!p) return VK_ERROR_DEVICE_LOST;
                        vk_memcpy(p + 0, &op->dst_id, 4);
                        vk_memcpy(p + 4, &total_bytes, 4);
                        vk_memcpy(p + 8, &base_off, 8);
                        vk_memcpy(p + 16, &v, val_sz);
                        if (flags & 4u) vk_memcpy(p + 16 + val_sz, &avail, val_sz);
                        mark_buf_gpu_dirty(q->dev, op->dst_id, base_off, total_bytes);
                    }
                    for (VmiaBuffer *db = q->dev->buf_list; db; db = db->next) {
                        if (db->id != op->dst_id) continue;
                        VmiaMemory *dm = db->bound_mem;
                        if (dm && dm->host_shadow && db->bound_offset + op->dst_off < dm->size) {
                            uint64_t avail = dm->size - (db->bound_offset + op->dst_off);
                            uint64_t mlen = (op->copy_size & ~3ull);
                            if (mlen > avail) mlen = avail & ~3ull;
                            unsigned char *dstp = dm->host_shadow + db->bound_offset + op->dst_off;
                            for (uint64_t mi = 0; mi < mlen; mi += 4u) vk_memcpy(dstp + mi, &op->gx, 4);
                            rehash_buffer_range(db, dm, op->dst_off, mlen);
                        }
                        break;
                    }
                } else if (op->kind == 19) {
                    VmiaEvent *ev = h64_to_ptr(op->src_off);
                    if (ev) ev->signaled = (int)op->gx;
                }
            }
        }
    }
    if (transport_submit(t, 0) < 0) return VK_ERROR_DEVICE_LOST;
    if (fence) fence->signaled = 1;
    return VK_SUCCESS;
}

static VkResult vkWaitIdle_impl(VmiaDevice *dev) {
    VkTransport *t = &dev->inst->transport;
    if (t->lost) return VK_ERROR_DEVICE_LOST;
    transport_begin(t, VK_OP_WAIT_IDLE, 0);
    if (transport_submit(t, 1) < 0) return VK_ERROR_DEVICE_LOST;
    int32_t res = 0;
    vk_memcpy(&res, t->reply_map, 4);
    if (res == VK_SUCCESS) {
        VkResult sr = sync_gpu_dirty_buffers(dev, NULL);
        if (sr != VK_SUCCESS) return sr;
    }
    return res;
}

static VkResult vkQueueWaitIdle_impl(VmiaQueue *q) { return vkWaitIdle_impl(q->dev); }
static VkResult vkCreateFence_impl(VmiaDevice *d, const void *ci, const void *a, VkHandle64 *out) {
    (void)d; (void)a;
    VmiaFence *f = vk_alloc(sizeof(VmiaFence));
    if (!f) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint32_t flags = 0;
    if (ci) {
        size_t off_flags = sizeof(void *) == 4 ? 8 : 16;
        vk_memcpy(&flags, (const unsigned char *)ci + off_flags, 4);
    }
    f->signaled = (flags & 1u) ? 1 : 0; // VK_FENCE_CREATE_SIGNALED_BIT
    *out = ptr_to_h64(f);
    return VK_SUCCESS;
}
static VkResult vkWaitForFences_impl(VmiaDevice *d, uint32_t c, const VkHandle64 *f, VkBool32 all, uint64_t to) {
    (void)to;
    if (c > 0 && f) {
        int any_sig = 0, all_sig = 1;
        for (uint32_t i = 0; i < c; ++i) {
            VmiaFence *fn = h64_to_ptr(f[i]);
            int s = fn ? fn->signaled : 1;
            if (s) any_sig = 1;
            else all_sig = 0;
        }
        if ((all && !all_sig) || (!all && !any_sig)) {
            return 2; // VK_TIMEOUT
        }
    }
    return vkWaitIdle_impl(d);
}
static VkResult vkResetFences_impl(VmiaDevice *d, uint32_t c, const VkHandle64 *f) {
    (void)d;
    for (uint32_t i = 0; i < c; ++i) {
        VmiaFence *fn = h64_to_ptr(f[i]);
        if (fn) fn->signaled = 0;
    }
    return VK_SUCCESS;
}
static VkResult vkGetFenceStatus_impl(VmiaDevice *d, VkHandle64 fence_h) {
    VmiaFence *fn = h64_to_ptr(fence_h);
    if (fn && !fn->signaled) return 1; // VK_NOT_READY
    if (d) {
        VkResult sr = sync_gpu_dirty_buffers(d, NULL);
        if (sr != VK_SUCCESS) return sr;
    }
    return VK_SUCCESS;
}
static VkResult vkWaitSemaphores_impl(VmiaDevice *d, const void *wi, uint64_t to) {
    (void)wi; (void)to;
    return vkWaitIdle_impl(d);
}
static VkResult vkGetSemaphoreCounterValue_impl(VmiaDevice *d, VkHandle64 sem, uint64_t *val) {
    (void)sem;
    if (d) {
        VkResult sr = sync_gpu_dirty_buffers(d, NULL);
        if (sr != VK_SUCCESS) return sr;
    }
    if (val) *val = 0xffffffffull;
    return VK_SUCCESS;
}
static VkResult vkSignalSemaphore_impl(VmiaDevice *d, const void *si) {
    (void)d; (void)si;
    return VK_SUCCESS;
}

static VkResult vkEnumeratePhysicalDeviceGroups_impl(VmiaInstance *inst, uint32_t *pCount, void *pGroups) {
    if (!pCount) return VK_SUCCESS;
    if (!pGroups) { *pCount = 1u; return VK_SUCCESS; }
    if (*pCount == 0u) return (VkResult)5; // VK_INCOMPLETE
    // VkPhysicalDeviceGroupProperties: sType(0), pNext(8/4), physicalDeviceCount(16/8), physicalDevices[32](24/12), subsetAllocation(280/140)
    unsigned char *g = (unsigned char *)pGroups;
    uint32_t one = 1u;
    if (sizeof(void *) == 8) {
        vk_memset(g + 16, 0, 272);
        vk_memcpy(g + 16, &one, 4);
        void *pd = &inst->phys;
        vk_memcpy(g + 24, &pd, 8);
    } else {
        vk_memset(g + 8, 0, 140);
        vk_memcpy(g + 8, &one, 4);
        void *pd = &inst->phys;
        vk_memcpy(g + 12, &pd, 4);
    }
    *pCount = 1u;
    return VK_SUCCESS;
}

static void vkGetDeviceGroupPeerMemoryFeatures_impl(VmiaDevice *d, uint32_t heapIndex, uint32_t localIdx, uint32_t remoteIdx, uint32_t *pFeatures) {
    (void)d; (void)heapIndex; (void)localIdx; (void)remoteIdx;
    if (pFeatures) *pFeatures = 0;
}

static VkResult vkCreateSamplerYcbcrConversion_impl(VmiaDevice *d, const void *ci, const void *alloc, VkHandle64 *out) {
    (void)d; (void)ci; (void)alloc;
    if (out) *out = 0x59434243ull;
    return VK_SUCCESS;
}

static void vkDestroySamplerYcbcrConversion_impl(VmiaDevice *d, VkHandle64 conv, const void *alloc) {
    (void)d; (void)conv; (void)alloc;
}

static VkResult vkGetDeviceGroupPresentCapabilitiesKHR_impl(VmiaDevice *d, void *pCaps) {
    (void)d;
    if (pCaps) {
        unsigned char *p = (unsigned char *)pCaps;
        size_t off = sizeof(void *) == 4 ? 8 : 16;
        vk_memset(p + off, 0, 132);
        uint32_t one = 1u;
        vk_memcpy(p + off, &one, 4); // presentMask[0] = 1
        vk_memcpy(p + off + 128, &one, 4); // modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR
    }
    return VK_SUCCESS;
}

static void vkCmdDrawIndirectByteCountEXT_impl(VmiaCmdBuf *cb, uint32_t inst_cnt, uint32_t first_inst,
                                               VkHandle64 counter_buf, VkDeviceSize counter_off,
                                               uint32_t counter_offset, uint32_t vertex_stride) {
    (void)cb; (void)inst_cnt; (void)first_inst; (void)counter_buf; (void)counter_off;
    (void)counter_offset; (void)vertex_stride;
}

// ---- Vulkan 1.1 Graphics & Properties2 ICD entrypoints ------------------------------------------

static VkResult vkEnumerateInstanceVersion_impl(uint32_t *pApiVersion) {
    if (pApiVersion) *pApiVersion = (1u << 22) | (1u << 12); // VK_API_VERSION_1_1
    return VK_SUCCESS;
}

static VkResult vkEnumerateInstanceLayerProperties_impl(uint32_t *pCount, void *pProps) {
    (void)pProps;
    if (pCount) *pCount = 0;
    return VK_SUCCESS;
}

static VkResult vkEnumerateDeviceExtensionProperties_impl(VmiaPhysDev *pd, const char *layer, uint32_t *pCount, void *pProps) {
    (void)pd; (void)layer;
    static const char *const exts[] = {
        "VK_KHR_swapchain",
        "VK_KHR_maintenance1",
        "VK_KHR_create_renderpass2",
        "VK_KHR_image_format_list",
        "VK_KHR_imageless_framebuffer",
        "VK_KHR_descriptor_update_template",
        "VK_KHR_timeline_semaphore",
        "VK_KHR_external_memory",
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
        "VK_EXT_image_drm_format_modifier",
        "VK_EXT_physical_device_drm",
        "VK_KHR_external_semaphore",
        "VK_KHR_external_semaphore_fd",
        "VK_KHR_driver_properties",
        "VK_KHR_bind_memory2",
        "VK_KHR_map_memory2",
        "VK_KHR_get_memory_requirements2",
        "VK_KHR_dedicated_allocation",
        "VK_EXT_scalar_block_layout",
        "VK_EXT_transform_feedback",
        "VK_EXT_conditional_rendering",
        "VK_EXT_vertex_attribute_divisor",
        "VK_EXT_provoking_vertex",
        "VK_EXT_depth_clip_enable",
        "VK_KHR_shader_draw_parameters",
    };
    uint32_t n = (uint32_t)(sizeof(exts) / sizeof(exts[0]));
    if (!pCount) return VK_SUCCESS;
    if (!pProps) { *pCount = n; return VK_SUCCESS; }
    uint32_t copy = *pCount < n ? *pCount : n;
    for (uint32_t i = 0; i < copy; ++i) {
        unsigned char *dst = (unsigned char *)pProps + (size_t)i * 260u;
        vk_memset(dst, 0, 260u);
        size_t len = vk_strlen(exts[i]);
        vk_memcpy(dst, exts[i], len);
        uint32_t ver = 1;
        vk_memcpy(dst + 256u, &ver, 4u);
    }
    *pCount = copy;
    return copy < n ? 5 /* VK_INCOMPLETE */ : VK_SUCCESS;
}

static VkResult vkEnumerateInstanceExtensionProperties_impl(const char *layer, uint32_t *pCount, void *pProps) {
    (void)layer;
    static const char *const exts[] = {
        "VK_KHR_surface",
        "VK_KHR_wayland_surface",
        "VK_KHR_get_physical_device_properties2",
        "VK_KHR_external_memory_capabilities",
        "VK_KHR_external_semaphore_capabilities",
    };
    uint32_t n = (uint32_t)(sizeof(exts) / sizeof(exts[0]));
    if (!pCount) return VK_SUCCESS;
    if (!pProps) { *pCount = n; return VK_SUCCESS; }
    uint32_t copy = *pCount < n ? *pCount : n;
    for (uint32_t i = 0; i < copy; ++i) {
        unsigned char *dst = (unsigned char *)pProps + (size_t)i * 260u;
        vk_memset(dst, 0, 260u);
        size_t len = vk_strlen(exts[i]);
        vk_memcpy(dst, exts[i], len);
        uint32_t ver = 1;
        vk_memcpy(dst + 256u, &ver, 4u);
    }
    *pCount = copy;
    return copy < n ? 5 /* VK_INCOMPLETE */ : VK_SUCCESS;
}

static int is_webgpu_image_format(uint32_t fmt) {
    return fmt == 9u || fmt == 10u || fmt == 13u || fmt == 14u ||
           fmt == 16u || fmt == 17u || fmt == 20u || fmt == 21u ||
           fmt == 37u || fmt == 38u || fmt == 41u || fmt == 42u || fmt == 43u ||
           fmt == 44u || fmt == 50u || fmt == 51u || fmt == 57u ||
           fmt == 64u || fmt == 68u ||
           fmt == 74u || fmt == 75u || fmt == 76u ||
           fmt == 81u || fmt == 82u || fmt == 83u ||
           (fmt >= 95u && fmt <= 103u) ||
           (fmt >= 107u && fmt <= 109u) ||
           (fmt >= 122u && fmt <= 146u);
}

static int is_webgpu_storage_image_format(uint32_t fmt) {
    // Exact WebGPU 1.0 core STORAGE_BINDING texture formats:
    // rgba8{unorm,snorm,uint,sint} (37,38,41,42), rgba16{uint,sint,float} (95,96,97),
    // r32{uint,sint,float} (98,99,100), rg32{uint,sint,float} (101,102,103),
    // rgba32{uint,sint,float} (107,108,109).
    return fmt == 37u || fmt == 38u || fmt == 41u || fmt == 42u ||
           (fmt >= 95u && fmt <= 103u) ||
           (fmt >= 107u && fmt <= 109u);
}

static void vkGetPhysicalDeviceFormatProperties_impl(VmiaPhysDev *pd, uint32_t fmt, void *out) {
    (void)pd;
    if (!out) return;
    uint32_t *p = out;
    uint32_t all = 0x0001ffffu; // all Vulkan 1.0/1.1 linear/optimal/buffer format features
    // WebGPU has no writable storage texel buffers (bits 4..5 = STORAGE_TEXEL_BUFFER[_ATOMIC]_BIT),
    // while UNIFORM_TEXEL_BUFFER (bit 3) is supported via native 128-bit RGBA32* plus GPU-side
    // format unpacking in webgpu_vk.mjs for standard 1/2/4/8-byte formats.
    uint32_t buf_feats = all & ~0x0038u;
    int tbo_ok =
        fmt == 9u || fmt == 10u || fmt == 13u || fmt == 14u ||
        fmt == 16u || fmt == 17u || fmt == 20u || fmt == 21u ||
        fmt == 37u || fmt == 38u || fmt == 41u || fmt == 42u || fmt == 44u ||
        fmt == 64u || fmt == 68u ||
        fmt == 70u || fmt == 71u || fmt == 74u || fmt == 75u || fmt == 76u ||
        fmt == 77u || fmt == 78u || fmt == 81u || fmt == 82u || fmt == 83u ||
        fmt == 91u || fmt == 92u || fmt == 95u || fmt == 96u || fmt == 97u ||
        (fmt >= 98u && fmt <= 103u) ||
        (fmt >= 107u && fmt <= 109u);
    if (tbo_ok) buf_feats |= 0x0008u;
    // Strip VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT (0x40) on formats not supported as WebGPU vertex
    // formats (*_SRGB, 24-bit R8G8B8_*/B8G8R8_*, 48-bit R16G16B16_*, A8B8G8R8_*, A2R10G10B10_*,
    // A2B10G10R10_UINT/SINT/SCALED, 64-bit).
    int vb_ok =
        (fmt >= 9u && fmt <= 14u) ||
        (fmt >= 16u && fmt <= 21u) ||
        (fmt >= 37u && fmt <= 42u) ||
        fmt == 44u || fmt == 64u || fmt == 65u ||
        (fmt >= 70u && fmt <= 83u) ||
        (fmt >= 91u && fmt <= 109u) ||
        fmt == 122u;
    if (!vb_ok) buf_feats &= ~0x0040u;
    // Per Vulkan spec, depth/stencil formats must have bufferFeatures == 0, and bufferFeatures
    // may only contain valid buffer feature bits (TBO + vertex buffer).
    if (fmt >= 124u && fmt <= 130u) buf_feats = 0u;
    else buf_feats &= 0x0048u;
    // Advertise image tiling features only for formats natively mapped by vkFormatToWebGPU
    // (so unsupported packed/scaled/3-channel/64-bit/ETC2/ASTC/16-bit-norm formats report 0,
    // allowing Mesa Zink to promote them and dEQP-VK to skip unsupported formats cleanly).
    if (!is_webgpu_image_format(fmt)) {
        p[0] = 0u;
        p[1] = 0u;
        p[2] = buf_feats;
        return;
    }
    // WebGPU core forbids RENDER_ATTACHMENT (and thus shader-based BLIT_DST) on *SNORM,
    // E5B9G9R9_UFLOAT (123), and BC* compressed (131..146) textures.
    uint32_t img_feats = all & ~0x0010u; // WebGPU has no STORAGE_IMAGE_ATOMIC_BIT
    if (!is_webgpu_storage_image_format(fmt)) {
        img_feats &= ~0x0008u; // strip STORAGE_IMAGE_BIT on non-storage WebGPU formats
    }
    if (fmt == 10u || fmt == 17u || fmt == 38u || fmt == 123u || (fmt >= 131u && fmt <= 146u)) {
        img_feats &= ~0x0980u; // strip COLOR_ATTACHMENT_BIT | COLOR_ATTACHMENT_BLEND_BIT | BLIT_DST_BIT
    }
    // WebGPU core forbids blending on 32-bit float formats (r32float/rg32float/rgba32float)
    // without the optional float32-blendable feature.
    if (fmt == 100u || fmt == 103u || fmt == 109u) {
        img_feats &= ~0x0100u; // strip COLOR_ATTACHMENT_BLEND_BIT
    }
    // Vulkan spec forbids linear filtering (0x1000) and blending (0x0100) on integer formats (*_UINT / *_SINT).
    if (fmt == 13u || fmt == 14u || fmt == 20u || fmt == 21u ||
        fmt == 41u || fmt == 42u || fmt == 68u ||
        fmt == 74u || fmt == 75u || fmt == 81u || fmt == 82u ||
        fmt == 95u || fmt == 96u || fmt == 98u || fmt == 99u ||
        fmt == 101u || fmt == 102u || fmt == 107u || fmt == 108u) {
        img_feats &= ~0x1100u;
    }
    p[0] = img_feats; // linearTilingFeatures
    p[1] = img_feats; // optimalTilingFeatures
    p[2] = buf_feats; // bufferFeatures
}

static void vkGetPhysicalDeviceFormatProperties2_impl(VmiaPhysDev *pd, uint32_t fmt, void *out) {
    if (!out) return;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    vkGetPhysicalDeviceFormatProperties_impl(pd, fmt, (unsigned char *)out + hdr);
    size_t off_pnext = sizeof(void *) == 4 ? 4 : 8;
    unsigned char *pn = NULL;
    vk_memcpy(&pn, (unsigned char *)out + off_pnext, sizeof(pn));
    while (pn) {
        uint32_t st = 0;
        vk_memcpy(&st, pn, 4);
        if (st == 1000158000u) { // VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT
            // 64-bit: sType(0), pNext(8), drmFormatModifierCount(16), pDrmFormatModifierProperties(24)
            // 32-bit: sType(0), pNext(4), drmFormatModifierCount(8), pDrmFormatModifierProperties(12)
            size_t off_cnt = hdr;
            size_t off_ptr = sizeof(void *) == 4 ? 12 : 24;
            uint32_t cnt = 0;
            unsigned char *arr = NULL;
            vk_memcpy(&cnt, pn + off_cnt, 4);
            vk_memcpy(&arr, pn + off_ptr, sizeof(arr));
            if (!arr) {
                uint32_t one = 1u;
                vk_memcpy(pn + off_cnt, &one, 4);
            } else if (cnt >= 1u) {
                uint32_t one = 1u, all = 0x0001ffffu;
                uint64_t mod = 0; // DRM_FORMAT_MOD_LINEAR
                vk_memcpy(pn + off_cnt, &one, 4);
                vk_memcpy(arr + 0, &mod, 8);
                vk_memcpy(arr + 8, &one, 4);
                vk_memcpy(arr + 12, &all, 4);
            }
        }
        unsigned char *next = NULL;
        vk_memcpy(&next, pn + off_pnext, sizeof(next));
        pn = next;
    }
}

static VkResult vkGetPhysicalDeviceImageFormatProperties_impl(VmiaPhysDev *pd, uint32_t fmt, uint32_t type,
                                                              uint32_t tiling, uint32_t usage, uint32_t flags, void *out) {
    (void)pd; (void)type; (void)tiling; (void)flags;
    if (fmt && !is_webgpu_image_format(fmt)) return -11 /* VK_ERROR_FORMAT_NOT_SUPPORTED */;
    // WebGPU core forbids depth-stencil (124..130) and BC* compressed (131..146) formats on 3D textures.
    if (type == 2u && fmt >= 124u && fmt <= 146u) return -11 /* VK_ERROR_FORMAT_NOT_SUPPORTED */;
    if ((usage & 0x10u) && (fmt == 10u || fmt == 17u || fmt == 38u || fmt == 123u || (fmt >= 131u && fmt <= 146u))) {
        return -11 /* VK_ERROR_FORMAT_NOT_SUPPORTED */;
    }
    if ((usage & 0x08u) && !is_webgpu_storage_image_format(fmt)) {
        return -11 /* VK_ERROR_FORMAT_NOT_SUPPORTED */;
    }
    if (!out) return VK_SUCCESS;
    unsigned char *p = out;
    uint32_t w = 8192, h = 8192, d = 1, mips = 14, layers = 256, samples = 5;
    if (type == 0u) { // VK_IMAGE_TYPE_1D
        h = 1; d = 1; samples = 1;
    } else if (type == 2u) { // VK_IMAGE_TYPE_3D
        w = 2048; h = 2048; d = 2048; mips = 12; layers = 1; samples = 1;
    }
    // WebGPU core forbids multisample resolve targets on integer formats (*_UINT/*_SINT),
    // 32-bit float formats (100/103/109), and non-renderable formats (*SNORM, E5B9G9R9, BC*).
    if (fmt == 10u || fmt == 13u || fmt == 14u || fmt == 17u || fmt == 20u || fmt == 21u ||
        fmt == 38u || fmt == 41u || fmt == 42u || fmt == 68u ||
        fmt == 74u || fmt == 75u || fmt == 81u || fmt == 82u ||
        fmt == 95u || fmt == 96u || fmt == 98u || fmt == 99u || fmt == 100u ||
        fmt == 101u || fmt == 102u || fmt == 103u || fmt == 107u || fmt == 108u || fmt == 109u ||
        fmt == 123u || (fmt >= 131u && fmt <= 146u)) {
        samples = 1;
    }
    uint64_t max_res = 256ull * 1024ull * 1024ull;
    vk_memcpy(p + 0, &w, 4);
    vk_memcpy(p + 4, &h, 4);
    vk_memcpy(p + 8, &d, 4);
    vk_memcpy(p + 12, &mips, 4);
    vk_memcpy(p + 16, &layers, 4);
    vk_memcpy(p + 20, &samples, 4);
    vk_memcpy(p + 24, &max_res, 8);
    return VK_SUCCESS;
}

static VkResult vkGetPhysicalDeviceImageFormatProperties2_impl(VmiaPhysDev *pd, const void *info, void *out) {
    if (!out) return VK_SUCCESS;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    uint32_t fmt = 0, type = 1, tiling = 0, usage = 0, flags = 0;
    if (info) {
        const unsigned char *ip = info;
        vk_memcpy(&fmt, ip + hdr + 0, 4);
        vk_memcpy(&type, ip + hdr + 4, 4);
        vk_memcpy(&tiling, ip + hdr + 8, 4);
        vk_memcpy(&usage, ip + hdr + 12, 4);
        vk_memcpy(&flags, ip + hdr + 16, 4);
    }
    VkResult r = vkGetPhysicalDeviceImageFormatProperties_impl(pd, fmt, type, tiling, usage, flags, (unsigned char *)out + hdr);
    size_t off_pnext = sizeof(void *) == 4 ? 4 : 8;
    unsigned char *pn = NULL;
    vk_memcpy(&pn, (unsigned char *)out + off_pnext, sizeof(pn));
    while (pn) {
        uint32_t st = 0;
        vk_memcpy(&st, pn, 4);
        if (st == 1000071003u) { // VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES
            uint32_t feats = 0x6u;   // EXPORTABLE | IMPORTABLE
            uint32_t types = 0x201u; // OPAQUE_FD | DMA_BUF_EXT
            vk_memcpy(pn + hdr + 0, &feats, 4);
            vk_memcpy(pn + hdr + 4, &types, 4);
            vk_memcpy(pn + hdr + 8, &types, 4);
        }
        unsigned char *next = NULL;
        vk_memcpy(&next, pn + off_pnext, sizeof(next));
        pn = next;
    }
    return r;
}

static void vkGetPhysicalDeviceProperties2_impl(VmiaPhysDev *pd, void *out) {
    if (!out) return;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    vkGetPhysicalDeviceProperties_impl(pd, (unsigned char *)out + hdr);
    size_t off_pnext = sizeof(void *) == 4 ? 4 : 8;
    unsigned char *pn = NULL;
    vk_memcpy(&pn, (unsigned char *)out + off_pnext, sizeof(pn));
    while (pn) {
        uint32_t st = 0;
        vk_memcpy(&st, pn, 4);
        if (st == 1000028001u) { // VkPhysicalDeviceTransformFeedbackPropertiesEXT
            uint32_t four = 4, d512 = 512, one = 1;
            uint64_t bsz = 65536ull;
            vk_memcpy(pn + hdr + 0, &four, 4);
            vk_memcpy(pn + hdr + 4, &four, 4);
            vk_memcpy(pn + hdr + 8, &bsz, 8);
            vk_memcpy(pn + hdr + 16, &d512, 4);
            vk_memcpy(pn + hdr + 20, &d512, 4);
            vk_memcpy(pn + hdr + 24, &d512, 4);
            vk_memcpy(pn + hdr + 28, &one, 4);
            vk_memcpy(pn + hdr + 32, &one, 4);
            vk_memcpy(pn + hdr + 36, &one, 4);
        } else if (st == 1000094000u) { // VkPhysicalDeviceSubgroupProperties (Vulkan 1.1 core)
            uint32_t sg_size = 32u;
            uint32_t sg_stages = 0x30u; // VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT
            uint32_t sg_ops = 0xFFu;    // BASIC | VOTE | ARITHMETIC | BALLOT | SHUFFLE | SHUFFLE_RELATIVE | CLUSTERED | QUAD
            uint32_t quad_all = 0u;
            vk_memcpy(pn + hdr + 0, &sg_size, 4);
            vk_memcpy(pn + hdr + 4, &sg_stages, 4);
            vk_memcpy(pn + hdr + 8, &sg_ops, 4);
            vk_memcpy(pn + hdr + 12, &quad_all, 4);
        } else if (st == 1000190000u) { // VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT
            uint32_t m = 65535;
            vk_memcpy(pn + hdr, &m, 4);
        } else if (st == 1000353000u) { // VkPhysicalDeviceDrmPropertiesEXT (ext 354)
            uint32_t zero32 = 0, one32 = 1;
            int64_t zero64 = 0, maj = 226, min = 128;
            vk_memcpy(pn + hdr + 0, &zero32, 4);  // hasPrimary = VK_FALSE
            vk_memcpy(pn + hdr + 4, &one32, 4);   // hasRender = VK_TRUE
            vk_memcpy(pn + hdr + 8, &zero64, 8);  // primaryMajor
            vk_memcpy(pn + hdr + 16, &zero64, 8); // primaryMinor
            vk_memcpy(pn + hdr + 24, &maj, 8);    // renderMajor = 226
            vk_memcpy(pn + hdr + 32, &min, 8);    // renderMinor = 128
        } else if (st == 1000196000u) { // VkPhysicalDeviceDriverProperties
            uint32_t drv_id = 0; // unknown/custom
            vk_memcpy(pn + hdr + 0, &drv_id, 4);
            vk_memset(pn + hdr + 4, 0, 512);
            const char *dn = "VMIA WebGPU";
            const char *di = "VMIA capset 26 Vulkan 1.1";
            vk_memcpy(pn + hdr + 4, dn, vk_strlen(dn));
            vk_memcpy(pn + hdr + 260, di, vk_strlen(di));
            unsigned char cv[4] = {1, 1, 0, 0};
            vk_memcpy(pn + hdr + 516, cv, 4);
        } else if (st == 1000117000u) { // VkPhysicalDevicePointClippingProperties
            uint32_t pcb = 1u; // VK_POINT_CLIPPING_BEHAVIOR_USER_CLIP_PLANES_ONLY
            vk_memcpy(pn + hdr + 0, &pcb, 4);
        }
        unsigned char *next = NULL;
        vk_memcpy(&next, pn + off_pnext, sizeof(next));
        pn = next;
    }
}

static void vkGetPhysicalDeviceFeatures2_impl(VmiaPhysDev *pd, void *out) {
    if (!out) return;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    vkGetPhysicalDeviceFeatures_impl(pd, (unsigned char *)out + hdr);
    size_t off_pnext = sizeof(void *) == 4 ? 4 : 8;
    unsigned char *pn = NULL;
    vk_memcpy(&pn, (unsigned char *)out + off_pnext, sizeof(pn));
    while (pn) {
        uint32_t st = 0, one = 1;
        vk_memcpy(&st, pn, 4);
        if (st == 1000028000u) { // VkPhysicalDeviceTransformFeedbackFeaturesEXT
            vk_memcpy(pn + hdr + 0, &one, 4);
            vk_memcpy(pn + hdr + 4, &one, 4);
        } else if (st == 1000081001u) { // VkPhysicalDeviceConditionalRenderingFeaturesEXT
            vk_memcpy(pn + hdr + 0, &one, 4);
        } else if (st == 1000190002u) { // VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT
            vk_memcpy(pn + hdr + 0, &one, 4);
            vk_memcpy(pn + hdr + 4, &one, 4);
        } else if (st == 1000102000u) { // VkPhysicalDeviceDepthClipEnableFeaturesEXT
            vk_memcpy(pn + hdr + 0, &one, 4);
        } else if (st == 1000108000u) { // VkPhysicalDeviceImagelessFramebufferFeatures
            vk_memcpy(pn + hdr + 0, &one, 4);
        } else if (st == 1000207000u) { // VkPhysicalDeviceTimelineSemaphoreFeatures
            vk_memcpy(pn + hdr + 0, &one, 4);
        } else if (st == 1000063000u) { // VkPhysicalDeviceShaderDrawParametersFeatures
            vk_memcpy(pn + hdr + 0, &one, 4);
        } else if (st == 1000221000u) { // VkPhysicalDeviceScalarBlockLayoutFeatures
            vk_memcpy(pn + hdr + 0, &one, 4);
        } else if (st == 1000254000u) { // VkPhysicalDeviceProvokingVertexFeaturesEXT
            vk_memcpy(pn + hdr + 0, &one, 4);
        }
        unsigned char *next = NULL;
        vk_memcpy(&next, pn + off_pnext, sizeof(next));
        pn = next;
    }
}

static void vkGetPhysicalDeviceMemoryProperties2_impl(VmiaPhysDev *pd, void *out) {
    if (!out) return;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    vkGetPhysicalDeviceMemoryProperties_impl(pd, (unsigned char *)out + hdr);
}

static void vkGetPhysicalDeviceQueueFamilyProperties2_impl(VmiaPhysDev *pd, uint32_t *cnt, void *out) {
    (void)pd;
    if (!cnt) return;
    if (!out) { *cnt = 1; return; }
    if (*cnt >= 1) {
        *cnt = 1;
        uint32_t one = 1;
        size_t hdr = sizeof(void *) == 4 ? 8 : 16;
        vkGetPhysicalDeviceQueueFamilyProperties_impl(pd, &one, (unsigned char *)out + hdr);
    }
}

static VkResult vkCreateImage_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)alloc;
    if (!d || !ci_raw || !out) return VK_ERROR_INITIALIZATION_FAILED;
    // VkImageCreateInfo: sType(0), pNext(4/8), flags(8/16), imageType(12/20), format(16/24), extent{w,h,d}, ...
    const unsigned char *ci = ci_raw;
    uint32_t flags = 0, img_type = 1, fmt = 37, w = 1, h = 1, depth = 1, mip_levels = 1, array_layers = 1, samples = 1, tiling = 0, usage = 0;
    size_t off_fmt = sizeof(void *) == 4 ? 16 : 24;
    vk_memcpy(&flags, ci + off_fmt - 8, 4);
    vk_memcpy(&img_type, ci + off_fmt - 4, 4);
    vk_memcpy(&fmt, ci + off_fmt, 4);
    vk_memcpy(&w, ci + off_fmt + 4, 4);
    vk_memcpy(&h, ci + off_fmt + 8, 4);
    vk_memcpy(&depth, ci + off_fmt + 12, 4);
    vk_memcpy(&mip_levels, ci + off_fmt + 16, 4);
    vk_memcpy(&array_layers, ci + off_fmt + 20, 4);
    vk_memcpy(&samples, ci + off_fmt + 24, 4);
    vk_memcpy(&tiling, ci + off_fmt + 28, 4);
    vk_memcpy(&usage, ci + off_fmt + 32, 4);
    // The word sent to webgpu_vk.mjs's createImage: bits 0-11 the core usage bits, 12-19 the
    // array layers - 1 (or 3D depth - 1), 20-23 the mip levels - 1, 25 3D texture,
    // 26 cube compatible, 27 one-dimensional, 28-31 the sample count.
    usage &= 0x00000FFFu;
    if (mip_levels > 1u) {
        uint32_t ml = mip_levels > 16u ? 16u : mip_levels;
        usage |= (((ml - 1u) & 0xFu) << 20);
    }
    if (img_type == 2u) {
        usage |= (1u << 25); // VK_IMAGE_TYPE_3D
        if (depth > 1u) {
            uint32_t dp = depth > 256u ? 256u : depth;
            usage |= (((dp - 1u) & 0xFFu) << 12);
        }
    } else {
        if ((flags & 0x10u) && array_layers == 6u) {
            usage |= (1u << 26); // VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT (6-layer cubemap)
        }
        if (array_layers > 1u) {
            uint32_t al = array_layers > 256u ? 256u : array_layers;
            usage |= (((al - 1u) & 0xFFu) << 12);
        }
    }
    if (img_type == 0u) usage |= (1u << 27); // VK_IMAGE_TYPE_1D
    if (samples > 1u) {
        uint32_t ms = samples >= 4u ? 4u : samples;
        usage |= ((ms & 0xFu) << 28);
    }
    VmiaImage *img = vk_alloc(sizeof(VmiaImage));
    if (!img) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(img, 0, sizeof(*img));
    img->id = d->inst->transport.next_id++;
    img->width = w ? w : 1;
    img->height = h ? h : 1;
    img->depth = depth ? depth : 1;
    img->is_3d = (img_type == 2u) ? 1u : 0u;
    img->mip_levels = mip_levels ? mip_levels : 1u;
    img->array_layers = array_layers ? array_layers : 1u;
    img->format = fmt;
    img->usage = usage;
    img->tiling = tiling;
    unsigned char *p = transport_begin(&d->inst->transport, VK_OP_CREATE_IMAGE, 20);
    if (!p) { vk_free(img); return VK_ERROR_DEVICE_LOST; }
    vk_memcpy(p + 0, &img->id, 4);
    vk_memcpy(p + 4, &img->width, 4);
    vk_memcpy(p + 8, &img->height, 4);
    vk_memcpy(p + 12, &img->format, 4);
    vk_memcpy(p + 16, &img->usage, 4);
    transport_submit(&d->inst->transport, 0);
    img->next = d->img_list;
    d->img_list = img;
    *out = ptr_to_h64(img);
    return VK_SUCCESS;
}

static void vkDestroyImage_impl(VmiaDevice *d, VkHandle64 img_h, const void *alloc) {
    (void)alloc;
    VmiaImage *img = h64_to_ptr(img_h);
    if (!d || !img) return;
    VmiaImage **pp = &d->img_list;
    while (*pp) {
        if (*pp == img) { *pp = img->next; break; }
        pp = &(*pp)->next;
    }
    if (img->bound_mem && img->bound_mem->bound_img == img) img->bound_mem->bound_img = NULL;
    unsigned char *p = transport_begin(&d->inst->transport, VK_OP_DESTROY_IMAGE, 4);
    if (p) { vk_memcpy(p, &img->id, 4); transport_submit(&d->inst->transport, 0); }
    vk_free(img);
}

static void vkGetImageMemoryRequirements_impl(VmiaDevice *d, VkHandle64 img_h, void *out) {
    (void)d;
    if (!out) return;
    VmiaImage *img = h64_to_ptr(img_h);
    uint64_t sz = img ? ((uint64_t)img->width * img->height * 4ull) : 4096ull;
    if (sz < 4096ull) sz = 4096ull;
    uint64_t align = 256ull;
    uint32_t bits = 1u;
    vk_memcpy((unsigned char *)out + 0, &sz, 8);
    vk_memcpy((unsigned char *)out + 8, &align, 8);
    vk_memcpy((unsigned char *)out + 16, &bits, 4);
}

static void vkGetImageMemoryRequirements2_impl(VmiaDevice *d, const void *info, void *out) {
    if (!info || !out) return;
    size_t off_h = sizeof(void *) == 4 ? 8 : 16;
    VkHandle64 img_h = 0;
    vk_memcpy(&img_h, (const unsigned char *)info + off_h, 8);
    vkGetImageMemoryRequirements_impl(d, img_h, (unsigned char *)out + off_h);
    vk_fill_mem_req2_pnext(out);
}

static VkResult vkBindImageMemory_impl(VmiaDevice *d, VkHandle64 img_h, VkHandle64 mem_h, VkDeviceSize off) {
    (void)d;
    VmiaImage *img = h64_to_ptr(img_h);
    VmiaMemory *m = h64_to_ptr(mem_h);
    if (img && m) {
        img->bound_mem = m;
        img->bound_offset = off;
        m->bound_img = img;
        m->bound_img_offset = off;
    }
    return VK_SUCCESS;
}

static VkResult vkBindImageMemory2_impl(VmiaDevice *d, uint32_t cnt, const void *infos) {
    if (!infos) return VK_SUCCESS;
    // VkBindImageMemoryInfo: 32-bit stride=32 (image=8, memory=16, memoryOffset=24); 64-bit stride=40 (image=16, memory=24, memoryOffset=32)
    size_t stride = sizeof(void *) == 4 ? 32u : 40u;
    size_t off_img = sizeof(void *) == 4 ? 8u : 16u;
    const unsigned char *base = infos;
    for (uint32_t i = 0; i < cnt; ++i) {
        VkHandle64 ih = 0, mh = 0;
        VkDeviceSize off = 0;
        vk_memcpy(&ih, base + i * stride + off_img + 0, 8);
        vk_memcpy(&mh, base + i * stride + off_img + 8, 8);
        vk_memcpy(&off, base + i * stride + off_img + 16, 8);
        vkBindImageMemory_impl(d, ih, mh, off);
    }
    return VK_SUCCESS;
}

static VkResult vkCreateImageView_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)d; (void)alloc;
    if (!ci_raw || !out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaImageView *iv = vk_alloc(sizeof(VmiaImageView));
    if (!iv) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(iv, 0, sizeof(*iv));
    // VkImageViewCreateInfo:
    //   32-bit: image(16,8B), viewType(24,4B), format(28,4B), components(32,16B), subresourceRange(48,20B)
    //   64-bit: image(24,8B), viewType(32,4B), format(36,4B), components(40,16B), subresourceRange(56,20B)
    const unsigned char *ci = ci_raw;
    size_t off_img = sizeof(void *) == 4 ? 16 : 24;
    VkHandle64 img_h = 0;
    uint32_t vtype = 1, vfmt = 0, comp[4] = {0, 0, 0, 0}, sr[5] = {0, 0, 1, 0, 1};
    vk_memcpy(&img_h, ci + off_img, 8);
    vk_memcpy(&vtype, ci + off_img + 8, 4);
    vk_memcpy(&vfmt, ci + off_img + 12, 4);
    vk_memcpy(comp, ci + off_img + 16, 16);
    vk_memcpy(sr, ci + off_img + 32, 20);
    iv->img = h64_to_ptr(img_h);
    iv->view_type = (uint8_t)vtype;
    iv->base_mip = (uint8_t)sr[1];
    iv->mip_count = (sr[2] >= 1u && sr[2] <= 15u) ? (uint8_t)sr[2] : 0u;
    iv->base_layer = (uint8_t)sr[3];
    iv->layer_count = (sr[4] >= 1u && sr[4] <= 31u) ? (uint8_t)sr[4] : 0u;
    iv->is_srgb = (vfmt == 43u || vfmt == 50u || vfmt == 57u) ? 1u : 0u;
    uint32_t c0 = comp[0] == 0u ? 3u : comp[0];
    uint32_t c1 = comp[1] == 0u ? 4u : comp[1];
    uint32_t c2 = comp[2] == 0u ? 5u : comp[2];
    uint32_t c3 = comp[3] == 0u ? 6u : comp[3];
    if (c0 == 3u && c1 == 4u && c2 == 5u && c3 == 6u) {
        iv->swizzle = 0;
    } else {
        iv->swizzle = (uint16_t)((c0 & 0xFu) | ((c1 & 0xFu) << 4) | ((c2 & 0xFu) << 8) | ((c3 & 0xFu) << 12));
    }
    *out = ptr_to_h64(iv);
    return VK_SUCCESS;
}

static void vkDestroyImageView_impl(VmiaDevice *d, VkHandle64 iv_h, const void *alloc) {
    (void)d; (void)alloc;
    void *iv = h64_to_ptr(iv_h);
    if (iv) vk_free(iv);
}

static VkResult vkCreateBufferView_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)d; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaBufferView *bv = vk_alloc(sizeof(VmiaBufferView));
    if (!bv) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(bv, 0, sizeof(*bv));
    if (ci_raw) {
        // VkBufferViewCreateInfo:
        //   32-bit: sType(0), pNext(4), flags(8), [pad 12..15], buffer(16,8B), format(24,4B), [pad 28..31], offset(32,8B), range(40,8B)
        //   64-bit: sType(0), pNext(8), flags(16), [pad 20..23], buffer(24,8B), format(32,4B), [pad 36..39], offset(40,8B), range(48,8B)
        const unsigned char *ci = ci_raw;
        size_t off_buf = sizeof(void *) == 4 ? 16 : 24;
        VkHandle64 bh = 0;
        vk_memcpy(&bh, ci + off_buf, 8);
        vk_memcpy(&bv->format, ci + off_buf + 8, 4);
        vk_memcpy(&bv->offset, ci + off_buf + 16, 8);
        vk_memcpy(&bv->range, ci + off_buf + 24, 8);
        bv->buf = h64_to_ptr(bh);
        if (bv->buf && (bv->range == ~0ull || bv->range == 0)) {
            bv->range = bv->buf->size > bv->offset ? (bv->buf->size - bv->offset) : 0;
        }
    }
    *out = ptr_to_h64(bv);
    return VK_SUCCESS;
}

static void vkDestroyBufferView_impl(VmiaDevice *d, VkHandle64 bv_h, const void *alloc) {
    (void)d; (void)alloc;
    void *bv = h64_to_ptr(bv_h);
    if (bv) vk_free(bv);
}

static int is_depth_vk_format(uint32_t fmt) {
    return fmt >= 124u && fmt <= 130u;
}

static VkResult vkCreateRenderPass_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)d; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaRenderPass *rp = vk_alloc(sizeof(VmiaRenderPass));
    if (!rp) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(rp, 0, sizeof(*rp));
    if (ci_raw) {
        const unsigned char *ci = ci_raw;
        uint32_t acnt = 0;
        const unsigned char *atts = NULL;
        size_t off_ac = sizeof(void *) == 4 ? 12 : 20;
        size_t off_pa = sizeof(void *) == 4 ? 16 : 24;
        vk_memcpy(&acnt, ci + off_ac, 4);
        vk_memcpy(&atts, ci + off_pa, sizeof(atts));
        if (atts) {
            rp->att_count = acnt < 8u ? acnt : 8u;
            for (uint32_t i = 0; i < acnt; ++i) {
                uint32_t fmt = 0, load_op = 0, st_load_op = 0;
                const unsigned char *a = atts + i * 36u;
                vk_memcpy(&fmt, a + 4u, 4);         // VkAttachmentDescription.format
                vk_memcpy(&load_op, a + 12u, 4);    // VkAttachmentDescription.loadOp (1 = CLEAR)
                vk_memcpy(&st_load_op, a + 20u, 4); // VkAttachmentDescription.stencilLoadOp
                if (i < 8u) {
                    rp->att_format[i] = fmt ? fmt : 37u;
                    rp->att_clear[i] = (load_op == 1u) ? 1u : 0u;
                    rp->att_stencil_clear[i] = (st_load_op == 1u) ? 1u : 0u;
                }
                if (is_depth_vk_format(fmt)) {
                    rp->depth_format = fmt;
                    rp->depth_clear = (load_op == 1u) ? 1u : 0u;
                    rp->stencil_clear = (st_load_op == 1u) ? 1u : 0u;
                } else if (rp->color_count < VK_MAX_COLOR_ATTACHMENTS) {
                    rp->color_clear[rp->color_count] = (load_op == 1u) ? 1u : 0u;
                    rp->color_formats[rp->color_count++] = fmt ? fmt : 37u;
                }
            }
        }
        uint32_t spcnt = 0;
        const unsigned char *sps = NULL;
        size_t off_sc = sizeof(void *) == 4 ? 20 : 32;
        size_t off_ps = sizeof(void *) == 4 ? 24 : 40;
        size_t sp_stride = sizeof(void *) == 4 ? 40 : 72;
        size_t sp_cc = sizeof(void *) == 4 ? 16 : 24;
        size_t sp_pca = sizeof(void *) == 4 ? 20 : 32;
        size_t sp_pra = sizeof(void *) == 4 ? 24 : 40;
        size_t sp_pda = sizeof(void *) == 4 ? 28 : 48;
        vk_memcpy(&spcnt, ci + off_sc, 4);
        vk_memcpy(&sps, ci + off_ps, sizeof(sps));
        if (sps && spcnt > 0u) {
            rp->subpass_count = spcnt < 8u ? spcnt : 8u;
            for (uint32_t s = 0; s < rp->subpass_count; ++s) {
                const unsigned char *sp = sps + s * sp_stride;
                uint32_t ccnt = 0;
                const unsigned char *pca = NULL, *pra = NULL, *pda = NULL;
                vk_memcpy(&ccnt, sp + sp_cc, 4);
                vk_memcpy(&pca, sp + sp_pca, sizeof(pca));
                vk_memcpy(&pra, sp + sp_pra, sizeof(pra));
                vk_memcpy(&pda, sp + sp_pda, sizeof(pda));
                rp->sp_color_count[s] = ccnt < VK_MAX_COLOR_ATTACHMENTS ? ccnt : VK_MAX_COLOR_ATTACHMENTS;
                for (uint32_t c = 0; c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
                    rp->sp_color_att[s][c] = 0xFFFFFFFFu;
                    rp->sp_resolve_att[s][c] = 0xFFFFFFFFu;
                }
                for (uint32_t c = 0; c < rp->sp_color_count[s] && pca; ++c) {
                    vk_memcpy(&rp->sp_color_att[s][c], pca + c * 8u, 4);
                    if (pra) vk_memcpy(&rp->sp_resolve_att[s][c], pra + c * 8u, 4);
                }
                rp->sp_depth_att[s] = 0xFFFFFFFFu;
                if (pda) vk_memcpy(&rp->sp_depth_att[s], pda, 4);
            }
        }
    }
    *out = ptr_to_h64(rp);
    return VK_SUCCESS;
}

static VkResult vkCreateRenderPass2_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)d; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaRenderPass *rp = vk_alloc(sizeof(VmiaRenderPass));
    if (!rp) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(rp, 0, sizeof(*rp));
    if (ci_raw) {
        const unsigned char *ci = ci_raw;
        uint32_t acnt = 0;
        const unsigned char *atts = NULL;
        size_t off_ac = sizeof(void *) == 4 ? 12 : 20;
        size_t off_pa = sizeof(void *) == 4 ? 16 : 24;
        size_t att_stride = sizeof(void *) == 4 ? 44 : 56;
        size_t att_fmt = sizeof(void *) == 4 ? 12 : 20;
        vk_memcpy(&acnt, ci + off_ac, 4);
        vk_memcpy(&atts, ci + off_pa, sizeof(atts));
        if (atts) {
            rp->att_count = acnt < 8u ? acnt : 8u;
            for (uint32_t i = 0; i < acnt; ++i) {
                uint32_t fmt = 0, load_op = 0, st_load_op = 0;
                const unsigned char *a = atts + i * att_stride + att_fmt;
                vk_memcpy(&fmt, a + 0u, 4);
                vk_memcpy(&load_op, a + 8u, 4);
                vk_memcpy(&st_load_op, a + 16u, 4);
                if (i < 8u) {
                    rp->att_format[i] = fmt ? fmt : 37u;
                    rp->att_clear[i] = (load_op == 1u) ? 1u : 0u;
                    rp->att_stencil_clear[i] = (st_load_op == 1u) ? 1u : 0u;
                }
                if (is_depth_vk_format(fmt)) {
                    rp->depth_format = fmt;
                    rp->depth_clear = (load_op == 1u) ? 1u : 0u;
                    rp->stencil_clear = (st_load_op == 1u) ? 1u : 0u;
                } else if (rp->color_count < VK_MAX_COLOR_ATTACHMENTS) {
                    rp->color_clear[rp->color_count] = (load_op == 1u) ? 1u : 0u;
                    rp->color_formats[rp->color_count++] = fmt ? fmt : 37u;
                }
            }
        }
        uint32_t spcnt = 0;
        const unsigned char *sps = NULL;
        size_t off_sc = sizeof(void *) == 4 ? 20 : 32;
        size_t off_ps = sizeof(void *) == 4 ? 24 : 40;
        size_t sp_stride = sizeof(void *) == 4 ? 52 : 88;
        size_t sp_cc = sizeof(void *) == 4 ? 28 : 40;
        size_t sp_pca = sizeof(void *) == 4 ? 32 : 48;
        size_t sp_pra = sizeof(void *) == 4 ? 36 : 56;
        size_t sp_pda = sizeof(void *) == 4 ? 40 : 64;
        size_t ar_stride = sizeof(void *) == 4 ? 20 : 32;
        size_t ar_att = sizeof(void *) == 4 ? 8 : 16;
        vk_memcpy(&spcnt, ci + off_sc, 4);
        vk_memcpy(&sps, ci + off_ps, sizeof(sps));
        if (sps && spcnt > 0u) {
            rp->subpass_count = spcnt < 8u ? spcnt : 8u;
            for (uint32_t s = 0; s < rp->subpass_count; ++s) {
                const unsigned char *sp = sps + s * sp_stride;
                uint32_t ccnt = 0;
                const unsigned char *pca = NULL, *pra = NULL, *pda = NULL;
                vk_memcpy(&ccnt, sp + sp_cc, 4);
                vk_memcpy(&pca, sp + sp_pca, sizeof(pca));
                vk_memcpy(&pra, sp + sp_pra, sizeof(pra));
                vk_memcpy(&pda, sp + sp_pda, sizeof(pda));
                rp->sp_color_count[s] = ccnt < VK_MAX_COLOR_ATTACHMENTS ? ccnt : VK_MAX_COLOR_ATTACHMENTS;
                for (uint32_t c = 0; c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
                    rp->sp_color_att[s][c] = 0xFFFFFFFFu;
                    rp->sp_resolve_att[s][c] = 0xFFFFFFFFu;
                }
                for (uint32_t c = 0; c < rp->sp_color_count[s] && pca; ++c) {
                    vk_memcpy(&rp->sp_color_att[s][c], pca + c * ar_stride + ar_att, 4);
                    if (pra) vk_memcpy(&rp->sp_resolve_att[s][c], pra + c * ar_stride + ar_att, 4);
                }
                rp->sp_depth_att[s] = 0xFFFFFFFFu;
                if (pda) vk_memcpy(&rp->sp_depth_att[s], pda + ar_att, 4);
            }
        }
    }
    *out = ptr_to_h64(rp);
    return VK_SUCCESS;
}

static void vkDestroyRenderPass_impl(VmiaDevice *d, VkHandle64 rp_h, const void *alloc) {
    (void)d; (void)alloc;
    void *rp = h64_to_ptr(rp_h);
    if (rp) vk_free(rp);
}

static VkResult vkCreateSampler_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)alloc;
    if (!d || !out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaSampler *s = vk_alloc(sizeof(VmiaSampler));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->id = d->inst->transport.next_id++;
    uint32_t mag = 1, min = 1, mip = 1, au = 0, av = 0, aw = 0, cmp_en = 0, cmp_op = 3;
    if (ci_raw) {
        const unsigned char *ci = ci_raw;
        size_t off_mag = sizeof(void *) == 4 ? 12 : 20;
        vk_memcpy(&mag, ci + off_mag + 0, 4);
        vk_memcpy(&min, ci + off_mag + 4, 4);
        vk_memcpy(&mip, ci + off_mag + 8, 4);
        vk_memcpy(&au, ci + off_mag + 12, 4);
        vk_memcpy(&av, ci + off_mag + 16, 4);
        vk_memcpy(&aw, ci + off_mag + 20, 4);
        uint32_t aniso_en = 0;
        float max_aniso = 1.0f;
        vk_memcpy(&aniso_en, ci + off_mag + 28, 4);
        vk_memcpy(&max_aniso, ci + off_mag + 32, 4);
        vk_memcpy(&cmp_en, ci + off_mag + 36, 4);
        vk_memcpy(&cmp_op, ci + off_mag + 40, 4);
        float min_lod = 0.0f, max_lod = 32.0f;
        vk_memcpy(&min_lod, ci + off_mag + 44, 4);
        vk_memcpy(&max_lod, ci + off_mag + 48, 4);
        // Encode minLod/maxLod both in legacy 1/4-LOD 8-bit fields (min) and high-precision
        // 1/256-LOD 16-bit fields in au[31:16] and av[23:8] (signaled by av bit 24) so fractional
        // LOD clamps like 0.1f, 0.2f, 0.7f, 1.3f, 2.7f preserve trilinear mip-blend accuracy.
        uint32_t min_lod_u = min_lod <= 0.0f ? 0u : (min_lod >= 63.75f ? 255u : (uint32_t)(min_lod * 4.0f + 0.5f));
        uint32_t max_lod_u = max_lod <= 0.0f ? 0u : (max_lod >= 63.75f ? 255u : (uint32_t)(max_lod * 4.0f + 0.5f));
        uint32_t min_lod_16 = min_lod <= 0.0f ? 0u : (min_lod >= 255.0f ? 65280u : (uint32_t)(min_lod * 256.0f + 0.5f));
        uint32_t max_lod_16 = max_lod <= 0.0f ? 0u : (max_lod >= 255.0f ? 65280u : (uint32_t)(max_lod * 256.0f + 0.5f));
        uint32_t aniso_u = aniso_en ? (max_aniso <= 1.0f ? 1u : (max_aniso >= 16.0f ? 16u : (uint32_t)(max_aniso + 0.5f))) : 0u;
        mag = (mag & 0xFu) | (cmp_en ? (1u << 8) : 0u) | ((cmp_op & 0xFu) << 12) | ((aniso_u & 0xFFu) << 16);
        min = (min & 0xFu) | ((mip & 0xFu) << 4) | ((min_lod_u & 0xFFu) << 8) | ((max_lod_u & 0xFFu) << 16) | (1u << 24) | (1u << 25) | (1u << 26);
        au = (au & 0xFFu) | ((aw & 0xFFu) << 8) | ((min_lod_16 & 0xFFFFu) << 16);
        av = (av & 0xFFu) | ((max_lod_16 & 0xFFFFu) << 8) | (1u << 24);
    }
    unsigned char *p = transport_begin(&d->inst->transport, VK_OP_CREATE_SAMPLER, 20);
    if (p) {
        vk_memcpy(p + 0, &s->id, 4);
        vk_memcpy(p + 4, &mag, 4);
        vk_memcpy(p + 8, &min, 4);
        vk_memcpy(p + 12, &au, 4);
        vk_memcpy(p + 16, &av, 4);
        transport_submit(&d->inst->transport, 0);
    }
    *out = ptr_to_h64(s);
    return VK_SUCCESS;
}

static void vkDestroySampler_impl(VmiaDevice *d, VkHandle64 s_h, const void *alloc) {
    (void)alloc;
    VmiaSampler *s = h64_to_ptr(s_h);
    if (!d || !s) return;
    unsigned char *p = transport_begin(&d->inst->transport, VK_OP_DESTROY_SAMPLER, 4);
    if (p) { vk_memcpy(p, &s->id, 4); transport_submit(&d->inst->transport, 0); }
    vk_free(s);
}

static VkResult vkCreateFramebuffer_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)d; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaFramebuffer *fb = vk_alloc(sizeof(VmiaFramebuffer));
    if (!fb) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(fb, 0, sizeof(*fb));
    fb->depth_att_idx = -1;
    if (ci_raw) {
        // VkFramebufferCreateInfo: 32-bit: attachmentCount(24), pAttachments(28), width(32), height(36)
        //                          64-bit: attachmentCount(32), pAttachments(40), width(48), height(52)
        const unsigned char *ci = ci_raw;
        uint32_t acnt = 0;
        const unsigned char *atts = NULL;
        size_t off_ac = sizeof(void *) == 4 ? 24 : 32;
        size_t off_pa = sizeof(void *) == 4 ? 28 : 40;
        size_t off_w  = sizeof(void *) == 4 ? 32 : 48;
        vk_memcpy(&acnt, ci + off_ac, 4);
        vk_memcpy(&atts, ci + off_pa, sizeof(atts));
        vk_memcpy(&fb->width, ci + off_w, 4);
        vk_memcpy(&fb->height, ci + off_w + 4, 4);
        vk_memcpy(&fb->layers, ci + off_w + 8, 4);
        if (fb->layers == 0u) fb->layers = 1u;
        if (atts) {
            fb->att_count = acnt < 8u ? acnt : 8u;
            for (uint32_t a = 0; a < acnt && a < 8; ++a) {
                VkHandle64 iv_h = 0;
                vk_memcpy(&iv_h, atts + a * 8u, 8);
                VmiaImageView *iv = h64_to_ptr(iv_h);
                if (!iv || !iv->img) continue;
                fb->att_img_ids[a] = iv->img->id;
                fb->att_mips[a] = iv->base_mip;
                fb->att_layers[a] = iv->base_layer;
                fb->att_srgb[a] = iv->is_srgb;
                if (is_depth_vk_format(iv->img->format)) {
                    fb->depth_img_id = iv->img->id;
                    fb->depth_att_idx = (int32_t)a;
                    fb->depth_mip = iv->base_mip;
                    fb->depth_layer = iv->base_layer;
                } else if (fb->color_count < VK_MAX_COLOR_ATTACHMENTS) {
                    fb->color_att_idx[fb->color_count] = (int32_t)a;
                    fb->color_mip[fb->color_count] = iv->base_mip;
                    fb->color_layer[fb->color_count] = iv->base_layer;
                    fb->color_srgb[fb->color_count] = iv->is_srgb;
                    fb->color_img_ids[fb->color_count++] = iv->img->id;
                }
            }
        }
    }
    *out = ptr_to_h64(fb);
    return VK_SUCCESS;
}

static void vkDestroyFramebuffer_impl(VmiaDevice *d, VkHandle64 fb_h, const void *alloc) {
    (void)d; (void)alloc;
    void *fb = h64_to_ptr(fb_h);
    if (fb) vk_free(fb);
}

static VkResult vkCreateGraphicsPipelines_impl(VmiaDevice *d, VkHandle64 cache, uint32_t cnt, const void *cis_raw,
                                               const void *alloc, VkHandle64 *out) {
    (void)cache; (void)alloc;
    if (!d || !out) return VK_ERROR_INITIALIZATION_FAILED;
    // VkGraphicsPipelineCreateInfo: 32-bit stride=104 (stageCount=12, pStages=16); 64-bit stride=144 (stageCount=20, pStages=24)
    // VkPipelineShaderStageCreateInfo: 32-bit stride=32 (stage=12, module=16); 64-bit stride=48 (stage=20, module=24)
    size_t ci_stride = sizeof(void *) == 4 ? 104 : 144;
    size_t off_sc = sizeof(void *) == 4 ? 12 : 20;
    size_t off_ps = sizeof(void *) == 4 ? 16 : 24;
    size_t st_stride = sizeof(void *) == 4 ? 32 : 48;
    size_t st_stage = sizeof(void *) == 4 ? 12 : 20;
    size_t st_mod = sizeof(void *) == 4 ? 16 : 24;
    const unsigned char *cis = cis_raw;
    for (uint32_t i = 0; i < cnt; ++i) {
        VmiaPipeline *pl = vk_alloc(sizeof(VmiaPipeline));
        if (!pl) return VK_ERROR_OUT_OF_HOST_MEMORY;
        pl->id = d->inst->transport.next_id++;
        VkWireGraphicsPipelineDesc desc;
        vk_memset(&desc, 0, sizeof(desc));
        desc.pipe_id = pl->id;
        desc.color_format = 37; // VK_FORMAT_R8G8B8A8_UNORM
        desc.topology = 3;      // triangle-list
        if (cis) {
            const unsigned char *ci = cis + i * ci_stride;
            uint32_t scnt = 0;
            const unsigned char *stages = NULL;
            vk_memcpy(&scnt, ci + off_sc, 4);
            vk_memcpy(&stages, ci + off_ps, sizeof(stages));
            if (stages) {
                size_t st_spec = sizeof(void *) == 4 ? 28u : 40u;
                for (uint32_t s = 0; s < scnt && s < 4; ++s) {
                    const unsigned char *st = stages + s * st_stride;
                    uint32_t flag = 0;
                    VkHandle64 mod_h = 0;
                    const void *spec = NULL;
                    vk_memcpy(&flag, st + st_stage, 4);
                    vk_memcpy(&mod_h, st + st_mod, 8);
                    vk_memcpy(&spec, st + st_spec, sizeof(spec));
                    VmiaShader *sh = h64_to_ptr(mod_h);
                    if (sh) {
                        uint32_t sid = vk_specialize_shader(d, sh, spec);
                        if (flag & 0x01) desc.vs_shader_id = sid;
                        if (flag & 0x10) desc.fs_shader_id = sid;
                    }
                }
            }
            // Parse pVertexInputState (32-bit offset 20, 64-bit offset 32)
            size_t off_vi = sizeof(void *) == 4 ? 20 : 32;
            const unsigned char *vi = NULL;
            vk_memcpy(&vi, ci + off_vi, sizeof(vi));
            if (vi) {
                uint32_t bcnt = 0, acnt = 0;
                const unsigned char *bdescs = NULL, *adescs = NULL;
                size_t off_bc = sizeof(void *) == 4 ? 12 : 20;
                size_t off_bd = sizeof(void *) == 4 ? 16 : 24;
                size_t off_ac = sizeof(void *) == 4 ? 20 : 32;
                size_t off_ad = sizeof(void *) == 4 ? 24 : 40;
                vk_memcpy(&bcnt, vi + off_bc, 4);
                vk_memcpy(&bdescs, vi + off_bd, sizeof(bdescs));
                vk_memcpy(&acnt, vi + off_ac, 4);
                vk_memcpy(&adescs, vi + off_ad, sizeof(adescs));
                if (bdescs) {
                    if (bcnt > 8) bcnt = 8;
                    desc.num_vbindings = bcnt;
                    for (uint32_t b = 0; b < bcnt; ++b) {
                        vk_memcpy(&desc.vbindings[b].binding, bdescs + b * 12u + 0, 4);
                        vk_memcpy(&desc.vbindings[b].stride, bdescs + b * 12u + 4, 4);
                        vk_memcpy(&desc.vbindings[b].input_rate, bdescs + b * 12u + 8, 4);
                    }
                    // Parse VkPipelineVertexInputDivisorStateCreateInfoEXT (sType = 1000190001) in vi->pNext
                    size_t vi_pnext_off = sizeof(void *) == 4 ? 4 : 8;
                    const unsigned char *vpn = NULL;
                    vk_memcpy(&vpn, vi + vi_pnext_off, sizeof(vpn));
                    while (vpn) {
                        uint32_t vst = 0;
                        vk_memcpy(&vst, vpn, 4);
                        if (vst == 1000190001u) {
                            uint32_t dcnt = 0;
                            const unsigned char *ddescs = NULL;
                            size_t off_dc = sizeof(void *) == 4 ? 8 : 16;
                            size_t off_dd = sizeof(void *) == 4 ? 12 : 24;
                            vk_memcpy(&dcnt, vpn + off_dc, 4);
                            vk_memcpy(&ddescs, vpn + off_dd, sizeof(ddescs));
                            if (ddescs) {
                                for (uint32_t di = 0; di < dcnt; ++di) {
                                    uint32_t db = 0, dv = 1;
                                    vk_memcpy(&db, ddescs + di * 8u + 0, 4);
                                    vk_memcpy(&dv, ddescs + di * 8u + 4, 4);
                                    for (uint32_t b = 0; b < bcnt; ++b) {
                                        if (desc.vbindings[b].binding == db && dv > 1u) {
                                            desc.vbindings[b].input_rate = (desc.vbindings[b].input_rate & 1u) | ((dv & 0xFFFFu) << 8);
                                        }
                                    }
                                }
                            }
                            break;
                        }
                        const unsigned char *vn = NULL;
                        vk_memcpy(&vn, vpn + vi_pnext_off, sizeof(vn));
                        vpn = vn;
                    }
                }
                if (adescs) {
                    if (acnt > 16) acnt = 16;
                    desc.num_vattribs = acnt;
                    for (uint32_t a = 0; a < acnt; ++a) {
                        vk_memcpy(&desc.vattribs[a].location, adescs + a * 16u + 0, 4);
                        vk_memcpy(&desc.vattribs[a].binding, adescs + a * 16u + 4, 4);
                        vk_memcpy(&desc.vattribs[a].format, adescs + a * 16u + 8, 4);
                        vk_memcpy(&desc.vattribs[a].offset, adescs + a * 16u + 12, 4);
                    }
                }
            }
            // Parse pInputAssemblyState (32-bit offset 24, 64-bit offset 40)
            size_t off_ia = sizeof(void *) == 4 ? 24 : 40;
            const unsigned char *ia = NULL;
            vk_memcpy(&ia, ci + off_ia, sizeof(ia));
            if (ia) {
                size_t off_topo = sizeof(void *) == 4 ? 12 : 20;
                vk_memcpy(&desc.topology, ia + off_topo, 4);
            }
            // Parse pDynamicState (32-bit offset 52, 64-bit offset 96) and static viewport/scissor/blendConstants/stencilRef
            int dyn_vp = 0, dyn_sc = 0, dyn_bc = 0, dyn_sr = 0;
            {
                size_t off_dyn = sizeof(void *) == 4 ? 52 : 96;
                const unsigned char *dyn_st = NULL;
                vk_memcpy(&dyn_st, ci + off_dyn, sizeof(dyn_st));
                if (dyn_st) {
                    size_t off_dc = sizeof(void *) == 4 ? 12 : 20;
                    size_t off_dp = sizeof(void *) == 4 ? 16 : 24;
                    uint32_t dcnt = 0; const uint32_t *dstates = NULL;
                    vk_memcpy(&dcnt, dyn_st + off_dc, 4);
                    vk_memcpy(&dstates, dyn_st + off_dp, sizeof(dstates));
                    if (dstates) {
                        for (uint32_t di = 0; di < dcnt; ++di) {
                            if (dstates[di] == 0u) dyn_vp = 1;
                            else if (dstates[di] == 1u) dyn_sc = 1;
                            else if (dstates[di] == 5u) dyn_bc = 1;
                            else if (dstates[di] == 8u) dyn_sr = 1;
                        }
                    }
                }
            }
            // Parse pRasterizationState (32-bit offset 36, 64-bit offset 64) first so rasterizerDiscardEnable
            // can guard unused pViewportState / pMultisampleState / pDepthStencilState / pColorBlendState pointers
            // (Vulkan 1.1 spec allows non-NULL invalid pointers for unused pipeline state structs).
            uint32_t rdiscard = 0;
            {
                size_t off_rs = sizeof(void *) == 4 ? 36 : 64;
                const unsigned char *rs_st = NULL;
                vk_memcpy(&rs_st, ci + off_rs, sizeof(rs_st));
                if (rs_st) {
                    size_t off_cm = sizeof(void *) == 4 ? 24 : 32;
                    uint32_t dclamp = 0, pm = 0, cm = 0, ff = 0, db_en = 0;
                    vk_memcpy(&dclamp, rs_st + off_cm - 12, 4);
                    vk_memcpy(&rdiscard, rs_st + off_cm - 8, 4);
                    vk_memcpy(&pm, rs_st + off_cm - 4, 4);
                    vk_memcpy(&cm, rs_st + off_cm + 0, 4);
                    vk_memcpy(&ff, rs_st + off_cm + 4, 4);
                    vk_memcpy(&db_en, rs_st + off_cm + 8, 4);
                    if (pm == 1u) desc.flags |= 512u;     // bit9 = VK_POLYGON_MODE_LINE
                    if (dclamp)   desc.flags |= 1024u;    // bit10 = depthClampEnable
                    desc.cull_mode = rdiscard ? 3u : cm;
                    desc.front_face = ff;
                    if (db_en) {
                        vk_memcpy(&desc.depth_bias_const, rs_st + off_cm + 12, 4);
                        vk_memcpy(&desc.depth_bias_slope, rs_st + off_cm + 20, 4);
                    }
                    const unsigned char *rs_pnext = NULL;
                    vk_memcpy(&rs_pnext, rs_st + (sizeof(void *) == 4 ? 4 : 8), sizeof(rs_pnext));
                    while (rs_pnext) {
                        uint32_t stype = 0;
                        vk_memcpy(&stype, rs_pnext, 4);
                        if (stype == 1000254001u) { // VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT
                            uint32_t pv_mode = 0;
                            vk_memcpy(&pv_mode, rs_pnext + (sizeof(void *) == 4 ? 8 : 16), 4);
                            if (pv_mode == 1u) desc.flags |= 65536u; // bit16 = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT
                        } else if (stype == 1000102001u) { // VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT
                            uint32_t dclip = 1;
                            vk_memcpy(&dclip, rs_pnext + (sizeof(void *) == 4 ? 12 : 20), 4);
                            if (!dclip) desc.flags |= 1024u; else desc.flags &= ~1024u;
                        }
                        vk_memcpy(&rs_pnext, rs_pnext + (sizeof(void *) == 4 ? 4 : 8), sizeof(rs_pnext));
                    }
                }
            }
            // Parse renderPass (32-bit offset 64, 64-bit offset 112) and subpass (72 / 120) before
            // pDepthStencilState / pColorBlendState so unused state pointers are ignored per spec.
            int rp_has_color = 1, rp_has_depth = 1;
            {
                size_t off_rp = sizeof(void *) == 4 ? 64 : 112;
                VkHandle64 rp_h = 0;
                uint32_t subpass = 0;
                vk_memcpy(&rp_h, ci + off_rp, 8);
                vk_memcpy(&subpass, ci + off_rp + 8, 4);
                VmiaRenderPass *rp_obj = h64_to_ptr(rp_h);
                if (rp_obj) {
                    if (rp_obj->subpass_count >= 1u && subpass < rp_obj->subpass_count && rp_obj->att_count > 0u) {
                        uint32_t scc = 0;
                        for (uint32_t c = 0; c < rp_obj->sp_color_count[subpass] && scc < VK_MAX_COLOR_ATTACHMENTS; ++c) {
                            uint32_t ai = rp_obj->sp_color_att[subpass][c];
                            if (ai != 0xFFFFFFFFu && ai < rp_obj->att_count) {
                                desc.color_formats[scc++] = rp_obj->att_format[ai];
                            }
                        }
                        uint32_t da = rp_obj->sp_depth_att[subpass];
                        uint32_t dfmt = (da != 0xFFFFFFFFu && da < rp_obj->att_count) ? rp_obj->att_format[da] : 0u;
                        rp_has_color = scc > 0u;
                        rp_has_depth = dfmt != 0u;
                        if (scc > 0u) {
                            desc.color_count = scc;
                            desc.color_format = desc.color_formats[0];
                        } else if (dfmt) {
                            desc.flags |= 16u;
                        }
                        if (dfmt) desc.depth_format = dfmt;
                    } else {
                        rp_has_color = rp_obj->color_count > 0u;
                        rp_has_depth = rp_obj->depth_format != 0u;
                        if (rp_obj->color_count > 0) {
                            desc.color_count = rp_obj->color_count;
                            desc.color_format = rp_obj->color_formats[0];
                            for (uint32_t c = 0; c < rp_obj->color_count && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
                                desc.color_formats[c] = rp_obj->color_formats[c];
                            }
                        } else if (rp_obj->depth_format) {
                            desc.flags |= 16u; // depth-only render pass (0 color attachments)
                        }
                        if (rp_obj->depth_format) desc.depth_format = rp_obj->depth_format;
                    }
                }
            }
            if (!rdiscard && (!dyn_vp || !dyn_sc)) {
                size_t off_vp = sizeof(void *) == 4 ? 32 : 56;
                const unsigned char *vp_st = NULL;
                vk_memcpy(&vp_st, ci + off_vp, sizeof(vp_st));
                if (vp_st) {
                    if (!dyn_vp) {
                        size_t off_vc = sizeof(void *) == 4 ? 12 : 20;
                        size_t off_vp_arr = sizeof(void *) == 4 ? 16 : 24;
                        uint32_t vcnt = 0; const float *vps = NULL;
                        vk_memcpy(&vcnt, vp_st + off_vc, 4);
                        vk_memcpy(&vps, vp_st + off_vp_arr, sizeof(vps));
                        if (vcnt >= 1u && vps) {
                            pl->has_static_vp = 1;
                            vk_memcpy(pl->static_vp, vps, 24);
                        }
                    }
                    if (!dyn_sc) {
                        size_t off_sc_cnt = sizeof(void *) == 4 ? 20 : 32;
                        size_t off_sc_arr = sizeof(void *) == 4 ? 24 : 40;
                        uint32_t scnt = 0; const int32_t *scs = NULL;
                        vk_memcpy(&scnt, vp_st + off_sc_cnt, 4);
                        vk_memcpy(&scs, vp_st + off_sc_arr, sizeof(scs));
                        if (scnt >= 1u && scs) {
                            pl->has_static_sc = 1;
                            vk_memcpy(pl->static_sc, scs, 16);
                        }
                    }
                }
            }
            // Parse pMultisampleState (32-bit offset 40, 64-bit offset 72)
            size_t off_ms = sizeof(void *) == 4 ? 40 : 72;
            const unsigned char *ms_st = NULL;
            vk_memcpy(&ms_st, ci + off_ms, sizeof(ms_st));
            if (ms_st && !rdiscard) {
                uint32_t samples = 1, a2c = 0;
                size_t off_samp = sizeof(void *) == 4 ? 12 : 20;
                size_t off_psm  = sizeof(void *) == 4 ? 24 : 32;
                size_t off_a2c  = sizeof(void *) == 4 ? 28 : 40;
                vk_memcpy(&samples, ms_st + off_samp, 4);
                vk_memcpy(&a2c, ms_st + off_a2c, 4);
                if (samples > 1u) desc.flags |= 8u; // bit3 = MSAA 4x
                if (a2c) desc.flags |= 256u;        // bit8 = alphaToCoverageEnable
                const uint32_t *p_sm = NULL;
                vk_memcpy(&p_sm, ms_st + off_psm, sizeof(p_sm));
                if (p_sm) {
                    uint32_t sm = 0xFFFFFFFFu;
                    vk_memcpy(&sm, p_sm, 4);
                    if ((sm & 0xFu) != 0xFu) {
                        desc.flags |= 2048u | ((sm & 0xFu) << 12);
                    }
                }
            }
            // Parse pDepthStencilState (32-bit offset 44, 64-bit offset 80)
            size_t off_ds = sizeof(void *) == 4 ? 44 : 80;
            const unsigned char *ds_st = NULL;
            vk_memcpy(&ds_st, ci + off_ds, sizeof(ds_st));
            if (ds_st && !rdiscard && rp_has_depth) {
                uint32_t dtest = 0, dwrite = 0, dcmp = 3, st_en = 0;
                size_t off_dt = sizeof(void *) == 4 ? 12 : 20;
                vk_memcpy(&dtest, ds_st + off_dt + 0, 4);
                vk_memcpy(&dwrite, ds_st + off_dt + 4, 4);
                vk_memcpy(&dcmp, ds_st + off_dt + 8, 4);
                vk_memcpy(&st_en, ds_st + off_dt + 16, 4);
                if (dtest) {
                    desc.flags |= 2u;
                    if (!desc.depth_format) desc.depth_format = 129; // VK_FORMAT_D24_UNORM_S8_UINT
                }
                if (dwrite) desc.flags |= 4u;
                desc.depth_compare_op = dcmp;
                desc.stencil_enable = st_en ? 1u : 0u;
                if (st_en) {
                    if (!desc.depth_format) desc.depth_format = 129;
                    size_t off_fr = off_dt + 20; // VkStencilOpState front (28B)
                    size_t off_bk = off_fr + 28; // VkStencilOpState back (28B)
                    uint32_t fr[7], bk[7];
                    vk_memcpy(fr, ds_st + off_fr, 28);
                    vk_memcpy(bk, ds_st + off_bk, 28);
                    desc.stencil_front.fail_op = (uint8_t)fr[0];
                    desc.stencil_front.pass_op = (uint8_t)fr[1];
                    desc.stencil_front.depth_fail_op = (uint8_t)fr[2];
                    desc.stencil_front.compare_op = (uint8_t)fr[3];
                    desc.stencil_read_mask = (fr[4] & 0xFFu) | ((bk[4] & 0xFFu) << 8) | 0x10000u;
                    desc.stencil_write_mask = (fr[5] & 0xFFu) | ((bk[5] & 0xFFu) << 8) | 0x10000u;
                    desc.stencil_back.fail_op = (uint8_t)bk[0];
                    desc.stencil_back.pass_op = (uint8_t)bk[1];
                    desc.stencil_back.depth_fail_op = (uint8_t)bk[2];
                    desc.stencil_back.compare_op = (uint8_t)bk[3];
                    if (!dyn_sr) {
                        pl->has_static_sr = 1;
                        pl->static_sr_front = fr[6] & 0xFFu;
                        pl->static_sr_back = bk[6] & 0xFFu;
                    }
                }
            }
            // Parse pColorBlendState (32-bit offset 48, 64-bit offset 88)
            size_t off_cb = sizeof(void *) == 4 ? 48 : 88;
            const unsigned char *cb_st = NULL;
            vk_memcpy(&cb_st, ci + off_cb, sizeof(cb_st));
            if (cb_st && !rdiscard && rp_has_color) {
                uint32_t acnt = 0;
                const unsigned char *atts = NULL;
                size_t off_ac = sizeof(void *) == 4 ? 20 : 28;
                size_t off_pa = sizeof(void *) == 4 ? 24 : 32;
                vk_memcpy(&acnt, cb_st + off_ac, 4);
                vk_memcpy(&atts, cb_st + off_pa, sizeof(atts));
                if (atts && acnt >= 1) {
                    uint32_t n = acnt > VK_MAX_COLOR_ATTACHMENTS ? VK_MAX_COLOR_ATTACHMENTS : acnt;
                    if (desc.color_count == 0) {
                        desc.color_count = n;
                        for (uint32_t c = 0; c < n; ++c) desc.color_formats[c] = desc.color_format;
                    }
                    for (uint32_t c = 0; c < n; ++c) {
                        uint32_t bs[8];
                        vk_memcpy(bs, atts + c * 32u, 32);
                        desc.blend_states[c].blend_enable = bs[0] ? 1u : 0u;
                        desc.blend_states[c].src_color_factor = (uint8_t)bs[1];
                        desc.blend_states[c].dst_color_factor = (uint8_t)bs[2];
                        desc.blend_states[c].color_blend_op = (uint8_t)bs[3];
                        desc.blend_states[c].src_alpha_factor = (uint8_t)bs[4];
                        desc.blend_states[c].dst_alpha_factor = (uint8_t)bs[5];
                        desc.blend_states[c].alpha_blend_op = (uint8_t)bs[6];
                        desc.blend_states[c].write_mask = (uint8_t)(bs[7] & 0xFu);
                        if (c == 0 && bs[0]) desc.flags |= 1u;
                    }
                }
                if (!dyn_bc) {
                    size_t off_bc = sizeof(void *) == 4 ? 28 : 40;
                    pl->has_static_bc = 1;
                    vk_memcpy(pl->static_bc, cb_st + off_bc, 16);
                }
            }
        }
        unsigned char *p = transport_begin(&d->inst->transport, VK_OP_CREATE_GRAPHICS_PIPELINE, sizeof(desc));
        if (p) {
            vk_memcpy(p, &desc, sizeof(desc));
            transport_submit(&d->inst->transport, 0);
        }
        out[i] = ptr_to_h64(pl);
    }
    return VK_SUCCESS;
}

static void cb_emit_subpass(VmiaCmdBuf *cb, VmiaRenderPass *rp, VmiaFramebuffer *fb, uint32_t sp_idx,
                            uint32_t ccnt, const float *cvals, int do_clear) {
    if (!cb || !rp || !fb || sp_idx >= rp->subpass_count) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 3;
    uint32_t c_ids[VK_MAX_COLOR_ATTACHMENTS] = {0, 0, 0, 0};
    int32_t c_att_idx[VK_MAX_COLOR_ATTACHMENTS] = {-1, -1, -1, -1};
    uint8_t c_mips[VK_MAX_COLOR_ATTACHMENTS] = {0, 0, 0, 0};
    uint8_t c_layers[VK_MAX_COLOR_ATTACHMENTS] = {0, 0, 0, 0};
    uint8_t c0_mip = 0, c0_layer = 0, c0_srgb = 0, c0_has_srgb = 0, d_mip = 0, d_layer = 0;
    uint32_t c_cnt = 0;
    int32_t d_att_idx = -1;
    uint32_t sp_cc = rp->sp_color_count[sp_idx];
    for (uint32_t ci = 0; ci < sp_cc && c_cnt < VK_MAX_COLOR_ATTACHMENTS; ++ci) {
        uint32_t a = rp->sp_color_att[sp_idx][ci];
        if (a == 0xFFFFFFFFu || a >= fb->att_count || !fb->att_img_ids[a]) continue;
        if (c_cnt == 0) {
            c0_mip = fb->att_mips[a];
            c0_layer = fb->att_layers[a];
            c0_srgb = fb->att_srgb[a];
            c0_has_srgb = 1;
        }
        c_ids[c_cnt] = fb->att_img_ids[a];
        c_att_idx[c_cnt] = (int32_t)a;
        c_mips[c_cnt] = fb->att_mips[a];
        c_layers[c_cnt] = fb->att_layers[a];
        c_cnt++;
        // Include MSAA resolve attachment right after its color attachment if present.
        uint32_t ra = rp->sp_resolve_att[sp_idx][ci];
        if (ra != 0xFFFFFFFFu && ra < fb->att_count && fb->att_img_ids[ra] && c_cnt < VK_MAX_COLOR_ATTACHMENTS) {
            c_ids[c_cnt] = fb->att_img_ids[ra];
            c_att_idx[c_cnt] = (int32_t)ra;
            c_mips[c_cnt] = fb->att_mips[ra];
            c_layers[c_cnt] = fb->att_layers[ra];
            c_cnt++;
        }
    }
    uint32_t da = rp->sp_depth_att[sp_idx];
    if (da != 0xFFFFFFFFu && da < fb->att_count && fb->att_img_ids[da]) {
        op->rp.depth_img_id = fb->att_img_ids[da];
        d_att_idx = (int32_t)da;
        d_mip = fb->att_mips[da];
        d_layer = fb->att_layers[da];
    }
    op->rp.color_count = c_cnt ? c_cnt : 1u;
    op->rp.color_img_id = c_ids[0];
    op->rp.flags |= ((uint32_t)(c0_mip & 0xFu) << 8) | ((uint32_t)(c0_layer & 0xFu) << 12)
                  | ((uint32_t)(d_mip & 0xFu) << 16) | ((uint32_t)(d_layer & 0xFu) << 20)
                  | ((uint32_t)(c0_srgb & 1u) << 24) | ((uint32_t)(c0_has_srgb & 1u) << 25);
    for (uint32_t c = 1; c < c_cnt && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
        op->rp.extra_color_img_ids[c - 1] = c_ids[c];
        op->rp.color_clear_mask |= ((uint32_t)(c_mips[c] & 0xFu) << (c * 8u))
                                 | ((uint32_t)(c_layers[c] & 0xFu) << (c * 8u + 4u));
    }
    if (op->rp.color_img_id) g_last_color_img_id = op->rp.color_img_id;
    if (do_clear && cvals) {
        for (uint32_t c = 0; c < c_cnt && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
            uint32_t ai = (uint32_t)c_att_idx[c];
            if (ai < ccnt && ai < 8u && rp->att_clear[ai]) {
                op->rp.color_clear_mask |= (1u << c);
                if (c == 0) {
                    op->rp.flags |= 1u;
                    op->rp.clear_r = cvals[ai * 4 + 0];
                    op->rp.clear_g = cvals[ai * 4 + 1];
                    op->rp.clear_b = cvals[ai * 4 + 2];
                    op->rp.clear_a = cvals[ai * 4 + 3];
                } else {
                    op->rp.extra_clear_colors[c - 1][0] = cvals[ai * 4 + 0];
                    op->rp.extra_clear_colors[c - 1][1] = cvals[ai * 4 + 1];
                    op->rp.extra_clear_colors[c - 1][2] = cvals[ai * 4 + 2];
                    op->rp.extra_clear_colors[c - 1][3] = cvals[ai * 4 + 3];
                }
            }
        }
        if (op->rp.depth_img_id && d_att_idx >= 0 && (uint32_t)d_att_idx < ccnt && (uint32_t)d_att_idx < 8u) {
            if (rp->att_clear[d_att_idx]) {
                op->rp.flags |= 2u;
                op->rp.clear_depth = cvals[d_att_idx * 4 + 0];
            }
            if (rp->att_stencil_clear[d_att_idx]) {
                op->rp.flags |= 4u;
                uint32_t st = 0;
                vk_memcpy(&st, &cvals[d_att_idx * 4 + 1], 4);
                op->rp.clear_stencil = st;
            }
        }
    }
}

static void vkCmdBeginRenderPass_impl(VmiaCmdBuf *cb, const void *bi_raw, uint32_t contents) {
    (void)contents;
    if (!cb || !bi_raw) return;
    // VkRenderPassBeginInfo: 32-bit: renderPass(8), framebuffer(16), clearValueCount(40), pClearValues(44)
    //                        64-bit: renderPass(16), framebuffer(24), clearValueCount(48), pClearValues(56)
    const unsigned char *bi = bi_raw;
    VkHandle64 rp_h = 0, fb_h = 0;
    uint32_t ccnt = 0;
    const float *cvals = NULL;
    size_t off_rp = sizeof(void *) == 4 ? 8 : 16;
    size_t off_fb = sizeof(void *) == 4 ? 16 : 24;
    size_t off_ra = sizeof(void *) == 4 ? 24 : 32;
    size_t off_cc = sizeof(void *) == 4 ? 40 : 48;
    size_t off_cv = sizeof(void *) == 4 ? 44 : 56;
    int32_t ra_x = 0, ra_y = 0;
    uint32_t ra_w = 0, ra_h = 0;
    vk_memcpy(&rp_h, bi + off_rp, 8);
    vk_memcpy(&fb_h, bi + off_fb, 8);
    vk_memcpy(&ra_x, bi + off_ra + 0, 4);
    vk_memcpy(&ra_y, bi + off_ra + 4, 4);
    vk_memcpy(&ra_w, bi + off_ra + 8, 4);
    vk_memcpy(&ra_h, bi + off_ra + 12, 4);
    vk_memcpy(&ccnt, bi + off_cc, 4);
    vk_memcpy(&cvals, bi + off_cv, sizeof(cvals));
    VmiaRenderPass *rp = h64_to_ptr(rp_h);
    VmiaFramebuffer *fb = h64_to_ptr(fb_h);
    cb->active_rp = rp;
    cb->active_fb = fb;
    cb->active_subpass = 0;
    // Populate framebuffer attachment slots from VK_KHR_imageless_framebuffer (VkRenderPassAttachmentBeginInfo, sType=1000108003)
    // before multi-subpass / single-subpass dispatch so cb_emit_subpass and vkCmdNextSubpass see the attachments.
    if (fb) {
        size_t off_pnext0 = sizeof(void *) == 4 ? 4 : 8;
        const unsigned char *pn0 = NULL;
        vk_memcpy(&pn0, bi + off_pnext0, sizeof(pn0));
        while (pn0) {
            uint32_t st0 = 0;
            vk_memcpy(&st0, pn0, 4);
            if (st0 == 1000108003u) {
                uint32_t acnt = 0;
                const unsigned char *atts = NULL;
                size_t off_ac = sizeof(void *) == 4 ? 8 : 16;
                size_t off_pa = sizeof(void *) == 4 ? 12 : 24;
                vk_memcpy(&acnt, pn0 + off_ac, 4);
                vk_memcpy(&atts, pn0 + off_pa, sizeof(atts));
                if (atts && acnt >= 1) {
                    fb->att_count = acnt > 8u ? 8u : acnt;
                    for (uint32_t a = 0; a < fb->att_count; ++a) {
                        VkHandle64 iv_h = 0;
                        vk_memcpy(&iv_h, atts + a * 8u, 8);
                        VmiaImageView *iv = h64_to_ptr(iv_h);
                        if (iv && iv->img) {
                            fb->att_img_ids[a] = iv->img->id;
                            fb->att_mips[a] = iv->base_mip;
                            fb->att_layers[a] = iv->base_layer;
                            fb->att_srgb[a] = iv->is_srgb;
                        } else {
                            fb->att_img_ids[a] = 0;
                        }
                    }
                }
                break;
            }
            const unsigned char *nx0 = NULL;
            vk_memcpy(&nx0, pn0 + off_pnext0, sizeof(nx0));
            pn0 = nx0;
        }
    }
    // Multi-subpass render pass: pre-clear any LOAD_OP_CLEAR attachment not bound in subpass 0,
    // then open subpass 0 with only subpass 0's own color/depth attachments so subsequent
    // vkCmdNextSubpass calls can cleanly switch render targets and read prior outputs as input attachments.
    if (rp && rp->subpass_count > 1u && fb && fb->att_count > 0u) {
        if (cvals) {
            for (uint32_t a = 0; a < rp->att_count && a < fb->att_count && a < 8u; ++a) {
                if (!fb->att_img_ids[a] || a >= ccnt) continue;
                if (!rp->att_clear[a] && !rp->att_stencil_clear[a]) continue;
                int in_sp0 = (rp->sp_depth_att[0] == a);
                for (uint32_t ci = 0; ci < rp->sp_color_count[0]; ++ci) {
                    if (rp->sp_color_att[0][ci] == a || rp->sp_resolve_att[0][ci] == a) in_sp0 = 1;
                }
                if (in_sp0) continue;
                VmiaRecordedOp *cl = cb_push_op(cb);
                if (!cl) return;
                cl->kind = 3;
                if (is_depth_vk_format(rp->att_format[a])) {
                    cl->rp.depth_img_id = fb->att_img_ids[a];
                    cl->rp.flags = (rp->att_clear[a] ? 2u : 0u) | (rp->att_stencil_clear[a] ? 4u : 0u)
                                 | (((uint32_t)(fb->att_mips[a] & 0xFu)) << 16)
                                 | (((uint32_t)(fb->att_layers[a] & 0xFu)) << 20);
                    cl->rp.clear_depth = cvals[a * 4 + 0];
                    uint32_t st = 0;
                    vk_memcpy(&st, &cvals[a * 4 + 1], 4);
                    cl->rp.clear_stencil = st;
                } else {
                    cl->rp.color_count = 1u;
                    cl->rp.color_img_id = fb->att_img_ids[a];
                    cl->rp.color_clear_mask = 1u;
                    cl->rp.flags = 1u
                                 | (((uint32_t)(fb->att_mips[a] & 0xFu)) << 8)
                                 | (((uint32_t)(fb->att_layers[a] & 0xFu)) << 12)
                                 | (((uint32_t)(fb->att_srgb[a] & 1u)) << 24) | (1u << 25);
                    cl->rp.clear_r = cvals[a * 4 + 0];
                    cl->rp.clear_g = cvals[a * 4 + 1];
                    cl->rp.clear_b = cvals[a * 4 + 2];
                    cl->rp.clear_a = cvals[a * 4 + 3];
                }
                VmiaRecordedOp *ce = cb_push_op(cb);
                if (ce) ce->kind = 4;
            }
        }
        cb_emit_subpass(cb, rp, fb, 0, ccnt, cvals, 1);
        return;
    }
    if (rp && rp->subpass_count == 1u && fb && fb->att_count > 0u) {
        int use_subpass = (rp->sp_color_count[0] != fb->color_count)
                       || (rp->sp_depth_att[0] != (fb->depth_att_idx >= 0 ? (uint32_t)fb->depth_att_idx : 0xFFFFFFFFu));
        if (!use_subpass) {
            for (uint32_t ci = 0; ci < rp->sp_color_count[0] && ci < VK_MAX_COLOR_ATTACHMENTS; ++ci) {
                if (rp->sp_resolve_att[0][ci] != 0xFFFFFFFFu || rp->sp_color_att[0][ci] != (uint32_t)fb->color_att_idx[ci]) {
                    use_subpass = 1;
                    break;
                }
            }
        }
        if (use_subpass) {
            cb_emit_subpass(cb, rp, fb, 0, ccnt, cvals, 1);
            return;
        }
    }
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 3;
    uint32_t c_ids[VK_MAX_COLOR_ATTACHMENTS] = {0, 0, 0, 0};
    int32_t c_att_idx[VK_MAX_COLOR_ATTACHMENTS] = {0, 1, 2, 3};
    uint8_t c_mips[VK_MAX_COLOR_ATTACHMENTS] = {0, 0, 0, 0};
    uint8_t c_layers[VK_MAX_COLOR_ATTACHMENTS] = {0, 0, 0, 0};
    uint8_t c0_mip = 0, c0_layer = 0, c0_srgb = 0, c0_has_srgb = 0, d_mip = 0, d_layer = 0;
    uint32_t c_cnt = 0;
    int32_t d_att_idx = -1;
    if (fb) {
        c_cnt = fb->color_count;
        for (uint32_t c = 0; c < c_cnt && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
            c_ids[c] = fb->color_img_ids[c];
            c_att_idx[c] = fb->color_att_idx[c];
            c_mips[c] = fb->color_mip[c];
            c_layers[c] = fb->color_layer[c];
        }
        c0_mip = fb->color_mip[0];
        c0_layer = fb->color_layer[0];
        if (c_cnt > 0) { c0_srgb = fb->color_srgb[0]; c0_has_srgb = 1; }
        op->rp.depth_img_id = fb->depth_img_id;
        d_att_idx = fb->depth_att_idx;
        d_mip = fb->depth_mip;
        d_layer = fb->depth_layer;
    }
    // Support VK_KHR_imageless_framebuffer: VkRenderPassAttachmentBeginInfo (sType = 1000108003) in pNext
    size_t off_pnext = sizeof(void *) == 4 ? 4 : 8;
    const unsigned char *pnext = NULL;
    vk_memcpy(&pnext, bi + off_pnext, sizeof(pnext));
    while (pnext) {
        uint32_t stype = 0;
        vk_memcpy(&stype, pnext, 4);
        if (stype == 1000108003u) {
            uint32_t acnt = 0;
            const unsigned char *atts = NULL;
            size_t off_ac = sizeof(void *) == 4 ? 8 : 16;
            size_t off_pa = sizeof(void *) == 4 ? 12 : 24;
            vk_memcpy(&acnt, pnext + off_ac, 4);
            vk_memcpy(&atts, pnext + off_pa, sizeof(atts));
            if (atts && acnt >= 1) {
                c_cnt = 0;
                op->rp.depth_img_id = 0;
                d_att_idx = -1;
                for (uint32_t a = 0; a < acnt && a < 8; ++a) {
                    VkHandle64 iv_h = 0;
                    vk_memcpy(&iv_h, atts + a * 8u, 8);
                    VmiaImageView *iv = h64_to_ptr(iv_h);
                    if (!iv || !iv->img) continue;
                    if (is_depth_vk_format(iv->img->format)) {
                        op->rp.depth_img_id = iv->img->id;
                        d_att_idx = (int32_t)a;
                        d_mip = iv->base_mip;
                        d_layer = iv->base_layer;
                    } else if (c_cnt < VK_MAX_COLOR_ATTACHMENTS) {
                        if (c_cnt == 0) { c0_mip = iv->base_mip; c0_layer = iv->base_layer; c0_srgb = iv->is_srgb; c0_has_srgb = 1; }
                        c_mips[c_cnt] = iv->base_mip;
                        c_layers[c_cnt] = iv->base_layer;
                        c_att_idx[c_cnt] = (int32_t)a;
                        c_ids[c_cnt++] = iv->img->id;
                    }
                }
            }
            break;
        }
        const unsigned char *next = NULL;
        vk_memcpy(&next, pnext + off_pnext, sizeof(next));
        pnext = next;
    }
    op->rp.color_count = c_cnt ? c_cnt : 1u;
    op->rp.color_img_id = c_ids[0];
    op->rp.flags |= ((uint32_t)(c0_mip & 0xFu) << 8) | ((uint32_t)(c0_layer & 0xFu) << 12)
                  | ((uint32_t)(d_mip & 0xFu) << 16) | ((uint32_t)(d_layer & 0xFu) << 20)
                  | ((uint32_t)(c0_srgb & 1u) << 24) | ((uint32_t)(c0_has_srgb & 1u) << 25);
    for (uint32_t c = 1; c < c_cnt && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
        op->rp.extra_color_img_ids[c - 1] = c_ids[c];
        op->rp.color_clear_mask |= ((uint32_t)(c_mips[c] & 0xFu) << (c * 8u))
                                 | ((uint32_t)(c_layers[c] & 0xFu) << (c * 8u + 4u));
    }
    if (op->rp.color_img_id) g_last_color_img_id = op->rp.color_img_id;
    if (cvals) {
        for (uint32_t c = 0; c < c_cnt && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
            uint32_t ai = (uint32_t)c_att_idx[c];
            if (ai < ccnt && (!rp || rp->color_clear[c])) {
                op->rp.color_clear_mask |= (1u << c);
                if (c == 0) {
                    op->rp.flags |= 1u;
                    op->rp.clear_r = cvals[ai * 4 + 0];
                    op->rp.clear_g = cvals[ai * 4 + 1];
                    op->rp.clear_b = cvals[ai * 4 + 2];
                    op->rp.clear_a = cvals[ai * 4 + 3];
                } else {
                    op->rp.extra_clear_colors[c - 1][0] = cvals[ai * 4 + 0];
                    op->rp.extra_clear_colors[c - 1][1] = cvals[ai * 4 + 1];
                    op->rp.extra_clear_colors[c - 1][2] = cvals[ai * 4 + 2];
                    op->rp.extra_clear_colors[c - 1][3] = cvals[ai * 4 + 3];
                }
            }
        }
        if (op->rp.depth_img_id && d_att_idx >= 0 && (uint32_t)d_att_idx < ccnt) {
            if (!rp || rp->depth_clear) {
                op->rp.flags |= 2u;
                op->rp.clear_depth = cvals[d_att_idx * 4 + 0];
            }
            if (!rp || rp->stencil_clear) {
                op->rp.flags |= 4u;
                uint32_t st = 0;
                vk_memcpy(&st, &cvals[d_att_idx * 4 + 1], 4);
                op->rp.clear_stencil = st;
            }
        }
    }
    // Vulkan LOAD_OP_CLEAR only clears pixels inside renderArea; WebGPU loadOp:'clear' clears
    // the whole texture, so for sub-rect renderArea open with loadOp:'load' and draw an in-pass
    // scissored clear for each cleared attachment.
    if (fb && fb->width > 0u && fb->height > 0u && ra_w > 0u && ra_h > 0u &&
        (ra_x > 0 || ra_y > 0 || ra_w < fb->width || ra_h < fb->height) &&
        ((op->rp.flags & 7u) != 0u || (op->rp.color_clear_mask & 0xFu) != 0u)) {
        VkWireRenderPassBegin base_rp = op->rp;
        op->rp.flags &= ~7u;
        op->rp.color_clear_mask &= ~0xFu;
        uint32_t lcnt = (fb->layers > 0u && fb->layers < 16u) ? fb->layers : 1u;
        for (uint32_t c = 0; c < c_cnt && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
            if ((base_rp.color_clear_mask & (1u << c)) == 0u) continue;
            VmiaRecordedOp *cl = cb_push_op(cb);
            if (!cl) return;
            cl->kind = 11;
            cl->src_id = 0xFFFFFFFEu;
            cl->dst_id = 1u | (c << 8);
            if (c == 0u) {
                vk_memcpy(&cl->blit_rect[0], &base_rp.clear_r, 4);
                vk_memcpy(&cl->blit_rect[1], &base_rp.clear_g, 4);
                vk_memcpy(&cl->blit_rect[2], &base_rp.clear_b, 4);
                vk_memcpy(&cl->blit_rect[3], &base_rp.clear_a, 4);
            } else {
                vk_memcpy(&cl->blit_rect[0], &base_rp.extra_clear_colors[c - 1][0], 16);
            }
            cl->blit_rect[4] = ra_x;
            cl->blit_rect[5] = ra_y;
            cl->blit_rect[6] = (int32_t)ra_w;
            cl->blit_rect[7] = (int32_t)ra_h;
            cl->gx = (lcnt << 16);
        }
        if ((base_rp.flags & 6u) != 0u) {
            VmiaRecordedOp *cl = cb_push_op(cb);
            if (!cl) return;
            cl->kind = 11;
            cl->src_id = 0xFFFFFFFEu;
            cl->dst_id = (base_rp.flags & 6u);
            vk_memcpy(&cl->blit_rect[0], &base_rp.clear_depth, 4);
            cl->blit_rect[1] = (int32_t)base_rp.clear_stencil;
            cl->blit_rect[4] = ra_x;
            cl->blit_rect[5] = ra_y;
            cl->blit_rect[6] = (int32_t)ra_w;
            cl->blit_rect[7] = (int32_t)ra_h;
            cl->gx = (lcnt << 16);
        }
        return;
    }
    // Vulkan LOAD_OP_CLEAR clears all framebuffer layers [0 .. fb->layers - 1]; WebGPU render
    // passes bind one 2D layer at a time, so clear layers 1..layers-1 and reopen layer 0 with loadOp:'load'.
    if (fb && fb->layers > 1u && ((op->rp.flags & 7u) != 0u || (op->rp.color_clear_mask & 0xFu) != 0u)) {
        VkWireRenderPassBegin base_rp = op->rp;
        uint32_t nlay = fb->layers < 16u ? fb->layers : 16u;
        VmiaRecordedOp *e0 = cb_push_op(cb);
        if (e0) e0->kind = 4;
        for (uint32_t l = 1u; l < nlay; ++l) {
            VmiaRecordedOp *b = cb_push_op(cb);
            if (!b) return;
            b->kind = 3;
            b->rp = base_rp;
            b->rp.flags = (base_rp.flags & ~((0xFu << 12) | (0xFu << 20)))
                        | (((uint32_t)(c0_layer + l) & 0xFu) << 12)
                        | (((uint32_t)(d_layer + l) & 0xFu) << 20);
            uint32_t ccm = base_rp.color_clear_mask & 0xFu;
            for (uint32_t c = 1; c < c_cnt && c < VK_MAX_COLOR_ATTACHMENTS; ++c) {
                ccm |= ((uint32_t)(c_mips[c] & 0xFu) << (c * 8u))
                     | (((uint32_t)(c_layers[c] + l) & 0xFu) << (c * 8u + 4u));
            }
            b->rp.color_clear_mask = ccm;
            VmiaRecordedOp *e = cb_push_op(cb);
            if (e) e->kind = 4;
        }
        VmiaRecordedOp *reopen = cb_push_op(cb);
        if (reopen) {
            reopen->kind = 3;
            reopen->rp = base_rp;
            reopen->rp.flags &= ~7u;
            reopen->rp.color_clear_mask &= ~0xFu;
        }
    }
}

static void vkCmdEndRenderPass_impl(VmiaCmdBuf *cb) {
    if (!cb) return;
    cb->active_rp = NULL;
    cb->active_fb = NULL;
    cb->active_subpass = 0;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (op) op->kind = 4;
}

static void vkCmdBindVertexBuffers_impl(VmiaCmdBuf *cb, uint32_t first, uint32_t cnt, const VkHandle64 *bufs, const VkDeviceSize *offs) {
    if (!cb || !bufs) return;
    for (uint32_t i = 0; i < cnt && first + i < 16; ++i) {
        VmiaBuffer *b = h64_to_ptr(bufs[i]);
        cb->bound_vbufs[(first + i) * 2 + 0] = b ? b->id : 0;
        cb->bound_vbufs[(first + i) * 2 + 1] = offs ? (uint32_t)offs[i] : 0;
        if (first + i + 1 > cb->bound_nvbuf) cb->bound_nvbuf = first + i + 1;
    }
}

static void vkCmdBindIndexBuffer_impl(VmiaCmdBuf *cb, VkHandle64 buf_h, VkDeviceSize off, uint32_t type) {
    if (!cb) return;
    VmiaBuffer *b = h64_to_ptr(buf_h);
    cb->bound_ibuf = b ? b->id : 0;
    cb->bound_itype = type;
    cb->bound_ioff = (uint64_t)off;
}

static void vkCmdSetViewport_impl(VmiaCmdBuf *cb, uint32_t first, uint32_t cnt, const void *vp) {
    (void)first;
    if (!cb || !vp || cnt == 0) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 8;
    vk_memcpy(op->viewport, vp, 24);
}
static void vkCmdSetScissor_impl(VmiaCmdBuf *cb, uint32_t first, uint32_t cnt, const void *sc) {
    (void)first;
    if (!cb || !sc || cnt == 0) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 9;
    vk_memcpy(op->scissor, sc, 16);
}
static void vkCmdSetLineWidth_impl(VmiaCmdBuf *cb, float w) { (void)cb; (void)w; }
static void vkCmdSetDepthBias_impl(VmiaCmdBuf *cb, float c, float cl, float s) {
    if (!cb) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 18;
    op->viewport[0] = c;
    op->viewport[1] = cl;
    op->viewport[2] = s;
}
static void vkCmdSetBlendConstants_impl(VmiaCmdBuf *cb, const float bc[4]) {
    if (!cb || !bc) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 17;
    vk_memcpy(op->viewport, bc, 16);
}
static void vkCmdSetDepthBounds_impl(VmiaCmdBuf *cb, float min_d, float max_d) { (void)cb; (void)min_d; (void)max_d; }
static void vkCmdSetStencilCompareMask_impl(VmiaCmdBuf *cb, uint32_t face, uint32_t mask) { (void)cb; (void)face; (void)mask; }
static void vkCmdSetStencilWriteMask_impl(VmiaCmdBuf *cb, uint32_t face, uint32_t mask) { (void)cb; (void)face; (void)mask; }
static void vkCmdSetStencilReference_impl(VmiaCmdBuf *cb, uint32_t face, uint32_t ref) {
    if (!cb) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 10;
    op->gx = (ref & 0xFFu) | ((face & 3u) << 8);
}

static void vkCmdBlitImage_impl(VmiaCmdBuf *cb, VkHandle64 src_h, uint32_t src_layout, VkHandle64 dst_h, uint32_t dst_layout,
                                uint32_t region_cnt, const void *regions_raw, uint32_t filter) {
    (void)src_layout; (void)dst_layout;
    VmiaImage *src = h64_to_ptr(src_h), *dst = h64_to_ptr(dst_h);
    if (!cb || !src || !dst || region_cnt == 0 || !regions_raw) return;
    // VkImageBlit (80B on both 32/64-bit): srcSubresource(0..15), srcOffsets[2](16..39), dstSubresource(40..55), dstOffsets[2](56..79)
    const unsigned char *r = regions_raw;
    for (uint32_t i = 0; i < region_cnt; ++i) {
        const unsigned char *reg = r + i * 80u;
        uint32_t src_mip = 0, dst_mip = 0, src_layer = 0, dst_layer = 0, src_lcnt = 1, dst_lcnt = 1;
        vk_memcpy(&src_mip, reg + 4, 4);
        vk_memcpy(&src_layer, reg + 8, 4);
        vk_memcpy(&src_lcnt, reg + 12, 4);
        vk_memcpy(&dst_mip, reg + 44, 4);
        vk_memcpy(&dst_layer, reg + 48, 4);
        vk_memcpy(&dst_lcnt, reg + 52, 4);
        uint32_t lcnt = src_lcnt < dst_lcnt ? src_lcnt : dst_lcnt;
        if (lcnt == 0u || lcnt > 16u) lcnt = 1u;
        int32_t so[6], doff[6];
        vk_memcpy(so, reg + 16, 24);
        vk_memcpy(doff, reg + 56, 24);
        if (src->is_3d && dst->is_3d) {
            uint32_t s_depth = src->depth >> src_mip; if (!s_depth) s_depth = 1u;
            uint32_t d_depth = dst->depth >> dst_mip; if (!d_depth) d_depth = 1u;
            int32_t dz_min = doff[2] < doff[5] ? doff[2] : doff[5];
            int32_t dz_max = doff[2] > doff[5] ? doff[2] : doff[5];
            if (dz_min < 0) dz_min = 0;
            if (dz_max > (int32_t)d_depth) dz_max = (int32_t)d_depth;
            int32_t dz_span = doff[5] - doff[2];
            for (int32_t dz = dz_min; dz < dz_max; ++dz) {
                float t = dz_span ? (((float)dz + 0.5f - (float)doff[2]) / (float)dz_span) : 0.5f;
                float sz_norm = ((float)so[2] + t * (float)(so[5] - so[2])) / (float)s_depth;
                if (sz_norm < 0.0f) sz_norm = 0.0f;
                if (sz_norm > 1.0f) sz_norm = 1.0f;
                uint32_t sz_q = (uint32_t)(sz_norm * 65535.0f + 0.5f);
                if (sz_q > 65535u) sz_q = 65535u;
                VmiaRecordedOp *op = cb_push_op(cb);
                if (!op) return;
                op->kind = 11;
                op->src_id = src->id;
                op->dst_id = dst->id;
                op->gx = (filter & 1u)
                    | ((sz_q & 0x7Fu) << 1)
                    | ((src_mip & 0xFu) << 8)
                    | (((sz_q >> 7) & 0xFu) << 12)
                    | ((dst_mip & 0xFu) << 16)
                    | (1u << 20)
                    | (((sz_q >> 11) & 0x1Fu) << 21)
                    | (((uint32_t)dz & 0x3Fu) << 26);
                op->blit_rect[0] = so[0]; op->blit_rect[1] = so[1];
                op->blit_rect[2] = so[3]; op->blit_rect[3] = so[4];
                op->blit_rect[4] = doff[0]; op->blit_rect[5] = doff[1];
                op->blit_rect[6] = doff[3]; op->blit_rect[7] = doff[4];
            }
            continue;
        }
        for (uint32_t l = 0; l < lcnt; ++l) {
            VmiaRecordedOp *op = cb_push_op(cb);
            if (!op) return;
            op->kind = 11;
            op->src_id = src->id;
            op->dst_id = dst->id;
            op->gx = (filter & 0xFFu)
                | ((src_mip & 0xFFu) << 8)
                | ((dst_mip & 0xFFu) << 16)
                | (((src_layer + l) & 0xFu) << 24)
                | (((dst_layer + l) & 0xFu) << 28);
            op->blit_rect[0] = so[0]; op->blit_rect[1] = so[1];
            op->blit_rect[2] = so[3]; op->blit_rect[3] = so[4];
            op->blit_rect[4] = doff[0]; op->blit_rect[5] = doff[1];
            op->blit_rect[6] = doff[3]; op->blit_rect[7] = doff[4];
        }
    }
}

static void vkCmdResolveImage_impl(VmiaCmdBuf *cb, VkHandle64 src_h, uint32_t src_layout, VkHandle64 dst_h, uint32_t dst_layout,
                                   uint32_t region_cnt, const void *regions_raw) {
    (void)src_layout; (void)dst_layout;
    VmiaImage *src = h64_to_ptr(src_h), *dst = h64_to_ptr(dst_h);
    if (!cb || !src || !dst) return;
    if (region_cnt == 0 || !regions_raw) {
        VmiaRecordedOp *op = cb_push_op(cb);
        if (!op) return;
        op->kind = 12;
        op->src_id = src->id;
        op->dst_id = dst->id;
        op->gx = dst->width;
        op->gy = dst->height;
        return;
    }
    const unsigned char *base = regions_raw;
    for (uint32_t r = 0; r < region_cnt; ++r) {
        // VkImageResolve (68B):
        //   srcSubresource(0..15): aspect(0), mip(4), baseLayer(8), layerCount(12)
        //   srcOffset(16..27): x(16), y(20), z(24)
        //   dstSubresource(28..43): aspect(28), mip(32), baseLayer(36), layerCount(40)
        //   dstOffset(44..55): x(44), y(48), z(52)
        //   extent(56..67): w(56), h(60), d(64)
        const unsigned char *reg = base + r * 68u;
        uint32_t src_layer = 0, src_lcnt = 1, dst_mip = 0, dst_layer = 0, dst_lcnt = 1;
        int32_t so[2] = {0, 0}, doff[2] = {0, 0};
        uint32_t ext[2] = {0, 0};
        vk_memcpy(&src_layer, reg + 8, 4);
        vk_memcpy(&src_lcnt, reg + 12, 4);
        vk_memcpy(so, reg + 16, 8);
        vk_memcpy(&dst_mip, reg + 32, 4);
        vk_memcpy(&dst_layer, reg + 36, 4);
        vk_memcpy(&dst_lcnt, reg + 40, 4);
        vk_memcpy(doff, reg + 44, 8);
        vk_memcpy(ext, reg + 56, 8);
        uint32_t w = ext[0] ? ext[0] : dst->width;
        uint32_t h = ext[1] ? ext[1] : dst->height;
        if (src_lcnt == 0xFFFFFFFFu) src_lcnt = src->array_layers > src_layer ? src->array_layers - src_layer : 1u;
        if (dst_lcnt == 0xFFFFFFFFu) dst_lcnt = dst->array_layers > dst_layer ? dst->array_layers - dst_layer : 1u;
        uint32_t lcnt = src_lcnt < dst_lcnt ? src_lcnt : dst_lcnt;
        if (lcnt == 0) lcnt = 1;
        if (region_cnt == 1u && so[0] == 0 && so[1] == 0 && doff[0] == 0 && doff[1] == 0 &&
            src_layer == 0 && dst_layer == 0 && dst_mip == 0 &&
            w == src->width && h == src->height && w == dst->width && h == dst->height &&
            lcnt == src->array_layers && lcnt == dst->array_layers) {
            VmiaRecordedOp *op = cb_push_op(cb);
            if (!op) return;
            op->kind = 12;
            op->src_id = src->id;
            op->dst_id = dst->id;
            op->gx = w & 0xFFFFu;
            op->gy = h & 0xFFFFu;
            continue;
        }
        for (uint32_t l = 0; l < lcnt; ++l) {
            VmiaRecordedOp *op = cb_push_op(cb);
            if (!op) return;
            op->kind = 11; // blitImage handles MSAA resolve with arbitrary srcOffset/dstOffset/extent/mip/layer
            op->src_id = src->id;
            op->dst_id = dst->id;
            op->gx = 0u
                | ((dst_mip & 0xFFu) << 16)
                | (((src_layer + l) & 0xFu) << 24)
                | (((dst_layer + l) & 0xFu) << 28);
            op->blit_rect[0] = so[0];
            op->blit_rect[1] = so[1];
            op->blit_rect[2] = so[0] + (int32_t)w;
            op->blit_rect[3] = so[1] + (int32_t)h;
            op->blit_rect[4] = doff[0];
            op->blit_rect[5] = doff[1];
            op->blit_rect[6] = doff[0] + (int32_t)w;
            op->blit_rect[7] = doff[1] + (int32_t)h;
        }
    }
}

static void vkCmdDraw_impl(VmiaCmdBuf *cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    if (!cb || !cb->bound_pipe[0]) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 5;
    op->pipe_id = cb->bound_pipe[0]->id;
    op->vcnt = vc; op->icnt = ic ? ic : 1; op->first_v = fv; op->first_i = fi;
    op->nvbuf = cb->bound_nvbuf;
    if (op->nvbuf) vk_memcpy(op->vbufs, cb->bound_vbufs, op->nvbuf * 8u);
    cb_collect_bindings(cb, 0u, op);
    op->push_len = cb->push_len;
    if (cb->push_len) vk_memcpy(op->push, cb->push, cb->push_len);
}

static void vkCmdDrawIndexed_impl(VmiaCmdBuf *cb, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t finst) {
    if (!cb || !cb->bound_pipe[0]) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 6;
    op->pipe_id = cb->bound_pipe[0]->id;
    op->vcnt = ic; op->icnt = inst ? inst : 1;
    uint64_t elem_sz = (cb->bound_itype == 0u) ? 2u : 4u;
    op->first_v = fi + (uint32_t)(cb->bound_ioff / elem_sz);
    op->voff = vo; op->first_i = finst;
    op->ibuf_id = cb->bound_ibuf; op->idx_type = cb->bound_itype;
    op->nvbuf = cb->bound_nvbuf;
    if (op->nvbuf) vk_memcpy(op->vbufs, cb->bound_vbufs, op->nvbuf * 8u);
    cb_collect_bindings(cb, 0u, op);
    op->push_len = cb->push_len;
    if (cb->push_len) vk_memcpy(op->push, cb->push, cb->push_len);
}

static void vkCmdCopyBufferToImage_impl(VmiaCmdBuf *cb, VkHandle64 src_h, VkHandle64 dst_h, uint32_t layout, uint32_t cnt, const void *reg) {
    (void)layout;
    VmiaBuffer *src = h64_to_ptr(src_h);
    VmiaImage *dst = h64_to_ptr(dst_h);
    if (!cb || !src || !dst) return;
    uint32_t bpp = vk_format_bpp(dst->format);
    uint32_t nreg = (cnt >= 1 && reg) ? cnt : 1u;
    for (uint32_t i = 0; i < nreg; ++i) {
        uint32_t w = dst->width, h = dst->height, bpr = dst->width * bpp;
        uint32_t dst_x = 0, dst_y = 0, dst_z = 0, mip = 0, nlayers = 1u, img_h = 0, aspect_mask = 0;
        uint64_t buf_off = 0;
        if (cnt >= 1 && reg) {
            // VkBufferImageCopy (56 bytes): bufferOffset(0,u64), bufferRowLength(8,u32), bufferImageHeight(12,u32),
            // aspectMask(16,u32), mipLevel(20,u32), baseArrayLayer(24,u32), layerCount(28,u32), imageOffset(32,3*i32), imageExtent(44,3*u32)
            const unsigned char *r = (const unsigned char *)reg + (size_t)i * 56u;
            uint32_t row_len = 0, base_layer = 0, layer_cnt = 1u, ew = 0, eh = 0, ed = 1u;
            int32_t ox = 0, oy = 0, oz = 0;
            vk_memcpy(&buf_off, r + 0, 8);
            vk_memcpy(&row_len, r + 8, 4);
            vk_memcpy(&img_h, r + 12, 4);
            vk_memcpy(&aspect_mask, r + 16, 4);
            vk_memcpy(&mip, r + 20, 4);
            vk_memcpy(&base_layer, r + 24, 4);
            vk_memcpy(&layer_cnt, r + 28, 4);
            vk_memcpy(&ox, r + 32, 4);
            vk_memcpy(&oy, r + 36, 4);
            vk_memcpy(&oz, r + 40, 4);
            vk_memcpy(&ew, r + 44, 4);
            vk_memcpy(&eh, r + 48, 4);
            vk_memcpy(&ed, r + 52, 4);
            if (ew) w = ew;
            if (eh) h = eh;
            // Per Vulkan spec, VkBufferImageCopy copies a single depth or stencil aspect:
            // STENCIL_BIT -> 1B/px; D16_UNORM_S8_UINT (128) DEPTH_BIT -> 2B/px; D32_SFLOAT_S8_UINT (130) DEPTH_BIT -> 4B/px.
            uint32_t eff_bpp = bpp;
            if (aspect_mask == 4u && dst->format >= 127u && dst->format <= 130u) eff_bpp = 1u;
            else if (aspect_mask == 2u && dst->format == 128u) eff_bpp = 2u;
            else if (aspect_mask == 2u && dst->format == 130u) eff_bpp = 4u;
            if (dst->format >= 131u && dst->format <= 146u) {
                uint32_t blk_bytes = (dst->format <= 134u || dst->format == 139u || dst->format == 140u) ? 8u : 16u;
                uint32_t bw = ((row_len ? row_len : w) + 3u) / 4u;
                bpr = (bw ? bw : 1u) * blk_bytes;
            } else {
                bpr = (row_len ? row_len : w) * eff_bpp;
            }
            dst_x = ox > 0 ? (uint32_t)ox : 0u;
            dst_y = oy > 0 ? (uint32_t)oy : 0u;
            dst_z = base_layer ? base_layer : (oz > 0 ? (uint32_t)oz : 0u);
            nlayers = layer_cnt > ed ? layer_cnt : ed;
            if (nlayers == 0u || nlayers > 256u) nlayers = 1u;
        }
        uint32_t is_stencil_copy = (aspect_mask == 4u && dst->format >= 127u && dst->format <= 130u) ? (1u << 24) : 0u;
        uint32_t is_d16_depth_copy = (aspect_mask == 2u && dst->format == 128u) ? (1u << 26) : 0u;
        uint32_t rows_per_img = (dst->format >= 131u && dst->format <= 146u)
            ? (((img_h ? img_h : h) + 3u) / 4u)
            : (img_h ? img_h : h);
        uint64_t layer_stride = (uint64_t)bpr * (uint64_t)(rows_per_img ? rows_per_img : 1u);
        for (uint32_t layer = 0; layer < nlayers; ++layer) {
            VmiaRecordedOp *op = cb_push_op(cb);
            if (!op) return;
            op->kind = 7;
            op->src_id = src->id;
            op->dst_id = dst->id;
            op->src_off = buf_off + (uint64_t)layer * layer_stride;
            op->gx = w;
            op->gy = h;
            op->gz = bpr;
            op->img_dst_x = dst_x;
            op->img_dst_y = dst_y;
            op->img_dst_z = dst_z + layer;
            op->img_mip = mip | is_stencil_copy | is_d16_depth_copy;
        }
    }
}

static void vkCmdCopyImage_impl(VmiaCmdBuf *cb, VkHandle64 src_h, uint32_t src_layout, VkHandle64 dst_h, uint32_t dst_layout,
                                uint32_t region_cnt, const void *regions_raw) {
    (void)src_layout; (void)dst_layout;
    VmiaImage *src = h64_to_ptr(src_h), *dst = h64_to_ptr(dst_h);
    if (!cb || !src || !dst || region_cnt == 0 || !regions_raw) return;
    // VkImageCopy (68B on 32/64-bit): srcOffset(16..27), dstOffset(44..55), extent(56..67)
    const unsigned char *r = regions_raw;
    for (uint32_t i = 0; i < region_cnt; ++i) {
        const unsigned char *reg = r + i * 68u;
        uint32_t src_mip = 0, dst_mip = 0, src_layer = 0, dst_layer = 0, src_lcnt = 1, dst_lcnt = 1;
        vk_memcpy(&src_mip, reg + 4, 4);
        vk_memcpy(&src_layer, reg + 8, 4);
        vk_memcpy(&src_lcnt, reg + 12, 4);
        vk_memcpy(&dst_mip, reg + 32, 4);
        vk_memcpy(&dst_layer, reg + 36, 4);
        vk_memcpy(&dst_lcnt, reg + 40, 4);
        uint32_t lcnt = src_lcnt < dst_lcnt ? src_lcnt : dst_lcnt;
        if (lcnt == 0u || lcnt > 16u) lcnt = 1u;
        int32_t so[3] = {0, 0, 0}, doff[3] = {0, 0, 0};
        uint32_t ext[3] = {src->width, src->height, 1};
        vk_memcpy(so, reg + 16, 12);
        vk_memcpy(doff, reg + 44, 12);
        vk_memcpy(ext, reg + 56, 12);
        uint32_t s_base = (so[2] > 0 && src_layer == 0u) ? (uint32_t)so[2] : src_layer;
        uint32_t d_base = (doff[2] > 0 && dst_layer == 0u) ? (uint32_t)doff[2] : dst_layer;
        if (ext[2] > lcnt && ext[2] <= 16u) lcnt = ext[2];
        for (uint32_t l = 0; l < lcnt; ++l) {
            VmiaRecordedOp *op = cb_push_op(cb);
            if (!op) return;
            op->kind = 11;
            op->src_id = src->id;
            op->dst_id = dst->id;
            op->gx = 2u
                | ((src_mip & 0xFFu) << 8)
                | ((dst_mip & 0xFFu) << 16)
                | (((s_base + l) & 0xFu) << 24)
                | (((d_base + l) & 0xFu) << 28); // filt=2: bit-exact vkCmdCopyImage + mip & layer/3D slice
            op->blit_rect[0] = so[0]; op->blit_rect[1] = so[1];
            op->blit_rect[2] = so[0] + (int32_t)ext[0]; op->blit_rect[3] = so[1] + (int32_t)ext[1];
            op->blit_rect[4] = doff[0]; op->blit_rect[5] = doff[1];
            op->blit_rect[6] = doff[0] + (int32_t)ext[0]; op->blit_rect[7] = doff[1] + (int32_t)ext[1];
        }
    }
}

static void vkCmdCopyImageToBuffer_impl(VmiaCmdBuf *cb, VkHandle64 src_h, uint32_t layout, VkHandle64 dst_h, uint32_t cnt, const void *reg) {
    (void)layout;
    VmiaImage *src = h64_to_ptr(src_h);
    VmiaBuffer *dst = h64_to_ptr(dst_h);
    if (!cb || !src || !dst || cnt == 0 || !reg) return;
    uint32_t bpp = vk_format_bpp(src->format);
    const unsigned char *r = reg;
    for (uint32_t i = 0; i < cnt; ++i) {
        // VkBufferImageCopy (56 bytes): bufferOffset(0,u64), bufferRowLength(8,u32), bufferImageHeight(12,u32),
        // imageSubresource{aspectMask(16), mipLevel(20), baseArrayLayer(24), layerCount(28)},
        // imageOffset{x,y,z}(32..43,i32), imageExtent{w,h,d}(44..55,u32)
        const unsigned char *item = r + i * 56u;
        uint64_t buf_off = 0;
        uint32_t row_len = 0, img_h = 0, aspect_mask = 0, mip = 0, base_layer = 0, layer_cnt = 1u, ew = 0, eh = 0, ed = 1u;
        int32_t ox = 0, oy = 0, oz = 0;
        vk_memcpy(&buf_off, item + 0, 8);
        vk_memcpy(&row_len, item + 8, 4);
        vk_memcpy(&img_h, item + 12, 4);
        vk_memcpy(&aspect_mask, item + 16, 4);
        vk_memcpy(&mip, item + 20, 4);
        vk_memcpy(&base_layer, item + 24, 4);
        vk_memcpy(&layer_cnt, item + 28, 4);
        vk_memcpy(&ox, item + 32, 4);
        vk_memcpy(&oy, item + 36, 4);
        vk_memcpy(&oz, item + 40, 4);
        vk_memcpy(&ew, item + 44, 4);
        vk_memcpy(&eh, item + 48, 4);
        vk_memcpy(&ed, item + 52, 4);
        if (ox < 0) ox = 0;
        if (oy < 0) oy = 0;
        if (oz < 0) oz = 0;
        uint32_t w = ew ? ew : src->width;
        uint32_t h = eh ? eh : src->height;
        uint32_t eff_bpp = bpp;
        if (aspect_mask == 4u) eff_bpp = 1u; // VK_IMAGE_ASPECT_STENCIL_BIT = 1 byte/pixel
        else if (aspect_mask == 2u && src->format == 128u) eff_bpp = 2u; // D16_UNORM_S8_UINT depth = 2 bytes/pixel
        else if (aspect_mask == 2u && src->format == 130u) eff_bpp = 4u; // D32_SFLOAT_S8_UINT depth = 4 bytes/pixel
        uint32_t bpr, rows_per_img;
        if (src->format >= 131u && src->format <= 146u) {
            uint32_t blk_bytes = (src->format <= 134u || src->format == 139u || src->format == 140u) ? 8u : 16u;
            uint32_t bw = ((row_len ? row_len : w) + 3u) / 4u;
            bpr = (bw ? bw : 1u) * blk_bytes;
            rows_per_img = ((img_h ? img_h : h) + 3u) / 4u;
        } else {
            bpr = (row_len ? row_len : w) * eff_bpp;
            rows_per_img = img_h ? img_h : h;
        }
        uint64_t layer_stride = (uint64_t)bpr * (uint64_t)(rows_per_img ? rows_per_img : 1u);
        uint32_t base_z = base_layer ? base_layer : (uint32_t)oz;
        uint32_t nlayers = layer_cnt > ed ? layer_cnt : ed;
        if (nlayers == 0u || nlayers > 256u) nlayers = 1u;
        for (uint32_t layer = 0; layer < nlayers; ++layer) {
            VmiaRecordedOp *op = cb_push_op(cb);
            if (!op) return;
            op->kind = 13;
            op->src_id = src->id;
            op->dst_id = dst->id;
            op->blit_rect[0] = (int32_t)(((uint32_t)ox & 0xFFFFu) | (((base_z + layer) & 0xFFFFu) << 16));
            op->blit_rect[1] = (int32_t)(((uint32_t)oy & 0xFFFFu) | ((mip & 0xFFFFu) << 16));
            op->gx = w;
            op->gy = h;
            op->gz = bpr;
            op->dst_off = buf_off + (uint64_t)layer * layer_stride;
        }
    }
}

static void vkGetImageSubresourceLayout_impl(VmiaDevice *d, VkHandle64 img_h, const void *sub, void *out) {
    (void)d; (void)sub;
    if (!out) return;
    VmiaImage *img = h64_to_ptr(img_h);
    uint64_t bpp = img ? (uint64_t)vk_format_bpp(img->format) : 4ull;
    uint64_t row = img ? ((uint64_t)img->width * bpp) : 4ull;
    uint64_t sz = img ? (row * (uint64_t)img->height) : 4096ull;
    uint64_t zero = 0;
    vk_memcpy((unsigned char *)out + 0, &zero, 8);
    vk_memcpy((unsigned char *)out + 8, &sz, 8);
    vk_memcpy((unsigned char *)out + 16, &row, 8);
    vk_memcpy((unsigned char *)out + 24, &sz, 8);
    vk_memcpy((unsigned char *)out + 32, &sz, 8);
}

static void vkCmdClearColorImage_impl(VmiaCmdBuf *cb, VkHandle64 img_h, uint32_t layout, const void *color, uint32_t cnt, const void *ranges) {
    (void)layout;
    VmiaImage *img = h64_to_ptr(img_h);
    if (!cb || !img || !color) return;
    const float *c = color;
    uint32_t n = (cnt && ranges) ? cnt : 1u;
    const unsigned char *r = ranges;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t base_mip = 0, lvl_cnt = 1, base_layer = 0, lay_cnt = 1;
        if (cnt && ranges) {
            vk_memcpy(&base_mip, r + i * 20u + 4u, 4);
            vk_memcpy(&lvl_cnt, r + i * 20u + 8u, 4);
            vk_memcpy(&base_layer, r + i * 20u + 12u, 4);
            vk_memcpy(&lay_cnt, r + i * 20u + 16u, 4);
            if (lvl_cnt == 0xFFFFFFFFu) lvl_cnt = (base_mip < img->mip_levels) ? (img->mip_levels - base_mip) : 1u;
            if (lvl_cnt == 0) lvl_cnt = 1u;
            if (lvl_cnt > 16u) lvl_cnt = 16u;
            if (lay_cnt == 0xFFFFFFFFu) lay_cnt = (base_layer < img->array_layers) ? (img->array_layers - base_layer) : 1u;
            if (lay_cnt == 0) lay_cnt = 1u;
            if (lay_cnt > 16u) lay_cnt = 16u;
        }
        for (uint32_t ml = 0; ml < lvl_cnt; ++ml) {
            uint32_t eff_lay = lay_cnt;
            uint32_t eff_base = base_layer;
            if (img->is_3d) {
                uint32_t d = img->depth >> (base_mip + ml);
                eff_lay = d ? d : 1u;
                if (eff_lay > 16u) eff_lay = 16u;
                eff_base = 0;
            }
            for (uint32_t la = 0; la < eff_lay; ++la) {
                VmiaRecordedOp *b = cb_push_op(cb);
                if (!b) return;
                b->kind = 3;
                b->rp.color_count = 1;
                b->rp.color_img_id = img->id;
                b->rp.color_clear_mask = 1u;
                b->rp.flags = 1u | (((base_mip + ml) & 0xFu) << 8) | (((eff_base + la) & 0xFu) << 12);
                b->rp.clear_r = c[0]; b->rp.clear_g = c[1]; b->rp.clear_b = c[2]; b->rp.clear_a = c[3];
                VmiaRecordedOp *e = cb_push_op(cb);
                if (e) e->kind = 4;
            }
        }
    }
}
static void vkCmdClearDepthStencilImage_impl(VmiaCmdBuf *cb, VkHandle64 img_h, uint32_t layout, const void *ds, uint32_t cnt, const void *ranges) {
    (void)layout;
    VmiaImage *img = h64_to_ptr(img_h);
    if (!cb || !img || !ds) return;
    uint32_t n = (cnt && ranges) ? cnt : 1u;
    const unsigned char *r = ranges;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t aspect = 6u, base_mip = 0, lvl_cnt = 1, base_layer = 0, lay_cnt = 1;
        if (cnt && ranges) {
            vk_memcpy(&aspect, r + i * 20u + 0u, 4);
            vk_memcpy(&base_mip, r + i * 20u + 4u, 4);
            vk_memcpy(&lvl_cnt, r + i * 20u + 8u, 4);
            vk_memcpy(&base_layer, r + i * 20u + 12u, 4);
            vk_memcpy(&lay_cnt, r + i * 20u + 16u, 4);
            if (lvl_cnt == 0xFFFFFFFFu) lvl_cnt = (base_mip < img->mip_levels) ? (img->mip_levels - base_mip) : 1u;
            if (lvl_cnt == 0) lvl_cnt = 1u;
            if (lvl_cnt > 16u) lvl_cnt = 16u;
            if (lay_cnt == 0xFFFFFFFFu) lay_cnt = (base_layer < img->array_layers) ? (img->array_layers - base_layer) : 1u;
            if (lay_cnt == 0) lay_cnt = 1u;
            if (lay_cnt > 16u) lay_cnt = 16u;
        }
        uint32_t ds_flags = ((aspect & 2u) ? 2u : 0u) | ((aspect & 4u) ? 4u : 0u);
        if (!ds_flags) ds_flags = 6u;
        for (uint32_t ml = 0; ml < lvl_cnt; ++ml) {
            for (uint32_t la = 0; la < lay_cnt; ++la) {
                VmiaRecordedOp *b = cb_push_op(cb);
                if (!b) return;
                b->kind = 3;
                b->rp.depth_img_id = img->id;
                b->rp.flags = ds_flags | (((base_mip + ml) & 0xFu) << 16) | (((base_layer + la) & 0xFu) << 20);
                vk_memcpy(&b->rp.clear_depth, ds, 4);
                vk_memcpy(&b->rp.clear_stencil, (const unsigned char *)ds + 4, 4);
                VmiaRecordedOp *e = cb_push_op(cb);
                if (e) e->kind = 4;
            }
        }
    }
}
static void vkCmdClearAttachments_impl(VmiaCmdBuf *cb, uint32_t acnt, const void *atts, uint32_t rcnt, const void *rects) {
    if (!cb || !acnt || !atts || !rcnt || !rects) return;
    // VkClearAttachment (24B): aspectMask(0), colorAttachment(4), clearValue(8..23)
    // VkClearRect (24B): rect{x(0), y(4), w(8), h(12)}, baseArrayLayer(16), layerCount(20)
    const unsigned char *a = atts;
    const unsigned char *r = rects;
    for (uint32_t i = 0; i < acnt; ++i) {
        uint32_t aspect = 0, catt = 0;
        int32_t cv[4] = {0, 0, 0, 0};
        vk_memcpy(&aspect, a + i * 24u + 0u, 4);
        vk_memcpy(&catt, a + i * 24u + 4u, 4);
        vk_memcpy(cv, a + i * 24u + 8u, 16);
        for (uint32_t j = 0; j < rcnt; ++j) {
            int32_t rx = 0, ry = 0;
            uint32_t rw = 0, rh = 0, base_l = 0, lcnt = 1;
            vk_memcpy(&rx, r + j * 24u + 0u, 4);
            vk_memcpy(&ry, r + j * 24u + 4u, 4);
            vk_memcpy(&rw, r + j * 24u + 8u, 4);
            vk_memcpy(&rh, r + j * 24u + 12u, 4);
            vk_memcpy(&base_l, r + j * 24u + 16u, 4);
            vk_memcpy(&lcnt, r + j * 24u + 20u, 4);
            if (!rw || !rh) continue;
            VmiaRecordedOp *op = cb_push_op(cb);
            if (!op) return;
            op->kind = 11;
            op->src_id = 0xFFFFFFFEu; // sentinel: in-pass vkCmdClearAttachments
            op->dst_id = (aspect & 0xFFu) | ((catt & 0xFFu) << 8);
            op->blit_rect[0] = cv[0]; op->blit_rect[1] = cv[1];
            op->blit_rect[2] = cv[2]; op->blit_rect[3] = cv[3];
            op->blit_rect[4] = rx; op->blit_rect[5] = ry;
            op->blit_rect[6] = (int32_t)rw; op->blit_rect[7] = (int32_t)rh;
            op->gx = (base_l & 0xFFFFu) | ((lcnt & 0xFFFFu) << 16);
        }
    }
}
static void vkCmdUpdateBuffer_impl(VmiaCmdBuf *cb, VkHandle64 dst_h, VkDeviceSize off, VkDeviceSize sz, const void *data) {
    VmiaBuffer *dst = h64_to_ptr(dst_h);
    if (!cb || !dst || !data || sz == 0 || !cb->dev || !cb->dev->inst) return;
    unsigned char *p = transport_begin(&cb->dev->inst->transport, VK_OP_WRITE_BUFFER, 16u + (size_t)sz);
    if (!p) return;
    uint32_t len32 = (uint32_t)sz;
    uint64_t off64 = (uint64_t)off;
    vk_memcpy(p + 0, &dst->id, 4);
    vk_memcpy(p + 4, &len32, 4);
    vk_memcpy(p + 8, &off64, 8);
    vk_memcpy(p + 16, data, (size_t)sz);
    transport_submit(&cb->dev->inst->transport, 0);
    VmiaMemory *m = dst->bound_mem;
    if (m && m->host_shadow && dst->bound_offset + off + sz <= m->size) {
        vk_memcpy(m->host_shadow + dst->bound_offset + off, data, (size_t)sz);
        rehash_buffer_range(dst, m, off, sz);
    }
}
static void vkCmdFillBuffer_impl(VmiaCmdBuf *cb, VkHandle64 dst_h, VkDeviceSize off, VkDeviceSize sz, uint32_t data) {
    VmiaBuffer *dst = h64_to_ptr(dst_h);
    if (!cb || !dst || off >= dst->size) return;
    uint64_t len = (sz == ~(uint64_t)0 || off + sz > dst->size || off + sz < off) ? (dst->size - off) : (uint64_t)sz;
    len &= ~3ull;
    if (len == 0) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 16;
    op->dst_id = dst->id;
    op->dst_off = off;
    op->copy_size = len;
    op->gx = data;
}
static void vkCmdBeginRenderPass2_impl(VmiaCmdBuf *cb, const void *begin_info, const void *subpass_begin) {
    (void)subpass_begin;
    vkCmdBeginRenderPass_impl(cb, begin_info, 0);
}
static void vkCmdEndRenderPass2_impl(VmiaCmdBuf *cb, const void *subpass_end) {
    (void)subpass_end;
    vkCmdEndRenderPass_impl(cb);
}
static void vkCmdNextSubpass_impl(VmiaCmdBuf *cb, uint32_t contents) {
    (void)contents;
    if (!cb || !cb->active_rp || !cb->active_fb) return;
    if (cb->active_subpass + 1u >= cb->active_rp->subpass_count) return;
    cb->active_subpass++;
    VmiaRecordedOp *end_op = cb_push_op(cb);
    if (end_op) end_op->kind = 4;
    cb_emit_subpass(cb, cb->active_rp, cb->active_fb, cb->active_subpass, 0, NULL, 0);
}
static void vkCmdNextSubpass2_impl(VmiaCmdBuf *cb, const void *sb, const void *se) {
    (void)sb; (void)se;
    vkCmdNextSubpass_impl(cb, 0);
}

// ---- Vulkan 1.0/1.1 core queries, indirect draw/dispatch, events, misc & advertised EXT procs ----

typedef struct VmiaQueryPool {
    uint32_t pool_id;
    uint32_t query_type;
    uint32_t query_count;
    uint32_t pad;
} VmiaQueryPool;

static inline uint32_t vk_query_slot(VkHandle64 qp, uint32_t q) {
    const VmiaQueryPool *p = (const VmiaQueryPool *)h64_to_ptr(qp);
    uint32_t pid = p ? p->pool_id : (uint32_t)(qp >> 4);
    return (uint32_t)((((pid & 0x1Fu) * 32u) + (q & 0x1Fu)) & 1023u);
}
static VkResult vkCreateQueryPool_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)d; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaQueryPool *p = vk_alloc(sizeof(VmiaQueryPool));
    if (!p) return VK_ERROR_OUT_OF_HOST_MEMORY;
    uint32_t qtype = 0, qcnt = 32;
    if (ci_raw) {
        const unsigned char *ci = (const unsigned char *)ci_raw;
        size_t off_qt = sizeof(void *) == 4 ? 12 : 20;
        vk_memcpy(&qtype, ci + off_qt, 4);
        vk_memcpy(&qcnt, ci + off_qt + 4, 4);
    }
    p->pool_id = g_next_query_pool_id++;
    p->query_type = qtype;
    p->query_count = qcnt;
    uint32_t n = qcnt > 32u ? 32u : qcnt;
    uint32_t base = (p->pool_id & 0x1Fu) * 32u;
    for (uint32_t qi = 0; qi < n; ++qi) {
        uint32_t s = (base + qi) & 1023u;
        g_query_written[s] = 0;
        g_query_is_ts[s] = (qtype == 2u) ? 1u : 0u;
        g_query_ts_val[s] = 0;
    }
    *out = ptr_to_h64(p);
    return VK_SUCCESS;
}
static void vkCmdBeginQuery_impl(VmiaCmdBuf *cb, VkHandle64 qp, uint32_t q, uint32_t flags) {
    (void)flags;
    if (!cb) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 10; // VK_OP_SET_STENCIL_REF sentinel: bit 31 = beginOcclusionQuery(slot)
    op->gx = 0x80000000u | vk_query_slot(qp, q);
}
static void vkCmdEndQuery_impl(VmiaCmdBuf *cb, VkHandle64 qp, uint32_t q) {
    (void)qp; (void)q;
    if (!cb) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 10; // VK_OP_SET_STENCIL_REF sentinel: bit 30 = endOcclusionQuery
    op->gx = 0x40000000u;
}
static void vkCmdBeginQueryIndexedEXT_impl(VmiaCmdBuf *cb, VkHandle64 qp, uint32_t q, uint32_t flags, uint32_t idx) {
    (void)idx;
    vkCmdBeginQuery_impl(cb, qp, q, flags);
}
static void vkCmdEndQueryIndexedEXT_impl(VmiaCmdBuf *cb, VkHandle64 qp, uint32_t q, uint32_t idx) {
    (void)idx;
    vkCmdEndQuery_impl(cb, qp, q);
}
static void vkCmdResetQueryPool_impl(VmiaCmdBuf *cb, VkHandle64 qp, uint32_t first, uint32_t cnt) {
    if (!cb || !cnt) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    uint32_t slot = vk_query_slot(qp, first);
    uint32_t c = cnt > 1023u ? 1023u : cnt;
    op->kind = 10; // sentinel: bit 29 = reset query slots in submission order
    op->gx = 0x20000000u | (slot & 0x3FFu) | (c << 10);
}
static void vkCmdWriteTimestamp_impl(VmiaCmdBuf *cb, uint32_t stage, VkHandle64 qp, uint32_t q) {
    (void)stage;
    if (!cb) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 10; // sentinel: bit 28 = write timestamp in submission order
    op->gx = 0x10000000u | vk_query_slot(qp, q);
}
static void vkCmdCopyQueryPoolResults_impl(VmiaCmdBuf *cb, VkHandle64 qp, uint32_t first, uint32_t cnt, VkHandle64 dst_h, VkDeviceSize off, VkDeviceSize stride, uint32_t flags) {
    VmiaBuffer *dst = h64_to_ptr(dst_h);
    if (!cb || !dst || !cnt) return;
    uint32_t slot = vk_query_slot(qp, first);
    const VmiaQueryPool *qpool = (const VmiaQueryPool *)h64_to_ptr(qp);
    int is_ts = (qpool && qpool->query_type == 2u) || g_query_is_ts[slot];
    if (is_ts) {
        VmiaRecordedOp *op = cb_push_op(cb);
        if (!op) return;
        op->kind = 20;
        op->dst_id = dst->id;
        op->dst_off = off;
        op->src_off = stride;
        op->gx = (slot & 0xFFFFu) | ((cnt & 0xFFFFu) << 16);
        op->gy = flags;
        return;
    }
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 12; // VK_OP_RESOLVE_IMAGE sentinel 0xFFFFFFFD: resolveQuerySet -> dst buffer
    op->src_id = 0xFFFFFFFDu;
    op->dst_id = dst->id;
    op->gx = (slot & 0xFFFFu) | ((cnt & 0xFFFFu) << 16);
    op->gy = (((uint32_t)off >> 2) & 0x3FFFu) | ((((uint32_t)stride >> 2) & 0x1FFFu) << 14) | ((flags & 0x0Fu) << 27);
}
static VkResult vkGetQueryPoolResults_impl(VmiaDevice *d, VkHandle64 qp, uint32_t first, uint32_t cnt, size_t data_sz, void *data, VkDeviceSize stride, uint32_t flags) {
    if (!d || !d->inst || !data || !data_sz || !cnt) return VK_SUCCESS;
    uint32_t slot = vk_query_slot(qp, first);
    uint32_t any_unwritten = 0, any_written = 0;
    const VmiaQueryPool *qpool = (const VmiaQueryPool *)h64_to_ptr(qp);
    int is_ts = (qpool && qpool->query_type == 2u) || g_query_is_ts[slot];
    for (uint32_t qi = 0; qi < cnt; ++qi) {
        if (g_query_written[(slot + qi) & 1023u]) any_written = 1;
        else any_unwritten = 1;
    }
    uint32_t val_sz = (flags & 1u) ? 8u : 4u;
    uint32_t compact_str = (flags & 4u) ? (val_sz * 2u) : val_sz;
    uint32_t str = stride ? (uint32_t)stride : compact_str;
    if (is_ts) {
        for (uint32_t qi = 0; qi < cnt; ++qi) {
            uint32_t s = (slot + qi) & 1023u;
            size_t doff = (size_t)qi * str;
            if (g_query_written[s]) {
                uint64_t v = g_query_ts_val[s];
                uint64_t avail = 1ull;
                if (doff + val_sz <= data_sz) vk_memcpy((unsigned char *)data + doff, &v, val_sz);
                if ((flags & 4u) && doff + val_sz * 2u <= data_sz) vk_memcpy((unsigned char *)data + doff + val_sz, &avail, val_sz);
            } else {
                uint64_t zero = 0ull;
                if ((flags & 4u)) {
                    if (doff + val_sz <= data_sz) vk_memcpy((unsigned char *)data + doff, &zero, val_sz);
                    if (doff + val_sz * 2u <= data_sz) vk_memcpy((unsigned char *)data + doff + val_sz, &zero, val_sz);
                }
            }
        }
        return any_unwritten ? 1 /* VK_NOT_READY */ : VK_SUCCESS;
    }
    if (any_unwritten && !any_written) {
        if (flags & 4u) { // VK_QUERY_RESULT_WITH_AVAILABILITY_BIT: zero availability word only
            for (uint32_t qi = 0; qi < cnt; ++qi) {
                size_t aoff = (size_t)qi * str + val_sz;
                if (aoff + val_sz <= data_sz) vk_memset((unsigned char *)data + aoff, 0, val_sz);
            }
        }
        return 1 /* VK_NOT_READY */;
    }
    uint32_t compact_total = cnt * compact_str;
    if (compact_total > 4096u) compact_total = 4096u;
    // Reuse a dedicated scratch buffer id (0x7FFFFF01) to resolve & read back occlusion queries compactly,
    // then scatter to caller's arbitrary stride without clobbering inter-stride padding bytes.
    static uint32_t s_qbuf_inited = 0;
    uint32_t qbuf = 0x7FFFFF01u;
    VkTransport *t = &d->inst->transport;
    if (!s_qbuf_inited) {
        unsigned char *cp = transport_begin(t, VK_OP_CREATE_BUFFER, 16);
        if (cp) {
            uint32_t usage = 0x1Fu; uint64_t sz = 4096u;
            vk_memcpy(cp + 0, &qbuf, 4);
            vk_memcpy(cp + 4, &usage, 4);
            vk_memcpy(cp + 8, &sz, 8);
            transport_submit(t, 0);
            s_qbuf_inited = 1;
        }
    }
    unsigned char *rp = transport_begin(t, VK_OP_RESOLVE_IMAGE, 16);
    if (rp) {
        uint32_t sentinel = 0xFFFFFFFDu;
        uint32_t gx = (slot & 0xFFFFu) | ((cnt & 0xFFFFu) << 16);
        uint32_t gy = (((compact_str >> 2) & 0x1FFFu) << 14) | ((flags & 0x0Fu) << 27);
        vk_memcpy(rp + 0, &sentinel, 4);
        vk_memcpy(rp + 4, &qbuf, 4);
        vk_memcpy(rp + 8, &gx, 4);
        vk_memcpy(rp + 12, &gy, 4);
        // Use want_reply=1 so host waits until async query resolve mapAsync finishes
        // populating qbuf.shadow before VK_OP_READ_BUFFER reads it.
        transport_submit(t, 1);
    }
    unsigned char *rd = transport_begin(t, VK_OP_READ_BUFFER, 16);
    if (rd) {
        uint64_t zero = 0;
        vk_memcpy(rd + 0, &qbuf, 4);
        vk_memcpy(rd + 4, &compact_total, 4);
        vk_memcpy(rd + 8, &zero, 8);
        if (transport_submit(t, 1) == 0 && t->reply_map) {
            uint32_t got = 0;
            vk_memcpy(&got, t->reply_map, 4);
            if (got > compact_total) got = compact_total;
            const unsigned char *src = (const unsigned char *)t->reply_map + 4;
            for (uint32_t qi = 0; qi < cnt; ++qi) {
                size_t soff = (size_t)qi * compact_str;
                size_t doff = (size_t)qi * str;
                if (g_query_written[(slot + qi) & 1023u]) {
                    if (soff + compact_str <= got && doff + compact_str <= data_sz) {
                        vk_memcpy((unsigned char *)data + doff, src + soff, compact_str);
                    }
                } else if (flags & 4u) {
                    if (doff + compact_str <= data_sz) vk_memset((unsigned char *)data + doff, 0, compact_str);
                }
            }
        }
    }
    return any_unwritten ? 1 /* VK_NOT_READY */ : VK_SUCCESS;
}
static void vkResetQueryPool_impl(VmiaDevice *d, VkHandle64 qp, uint32_t first, uint32_t cnt) {
    (void)d;
    for (uint32_t qi = 0; qi < cnt; ++qi) {
        g_query_written[vk_query_slot(qp, first + qi)] = 0;
    }
}
static void vkCmdDrawIndirect_impl(VmiaCmdBuf *cb, VkHandle64 buf_h, VkDeviceSize off, uint32_t cnt, uint32_t stride) {
    VmiaBuffer *buf = h64_to_ptr(buf_h);
    if (!cb || !cb->bound_pipe[0] || !buf || !cnt) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 14;
    op->pipe_id = cb->bound_pipe[0]->id;
    op->src_id = buf->id;
    op->src_off = off;
    op->gx = cnt;
    op->gy = stride ? stride : 16u;
    op->nvbuf = cb->bound_nvbuf;
    if (op->nvbuf) vk_memcpy(op->vbufs, cb->bound_vbufs, op->nvbuf * 8u);
    cb_collect_bindings(cb, 0u, op);
    op->push_len = cb->push_len;
    if (cb->push_len) vk_memcpy(op->push, cb->push, cb->push_len);
}
static void vkCmdDrawIndexedIndirect_impl(VmiaCmdBuf *cb, VkHandle64 buf_h, VkDeviceSize off, uint32_t cnt, uint32_t stride) {
    VmiaBuffer *buf = h64_to_ptr(buf_h);
    if (!cb || !cb->bound_pipe[0] || !buf || !cnt) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 15;
    op->pipe_id = cb->bound_pipe[0]->id;
    op->src_id = buf->id;
    op->src_off = off;
    op->gx = cnt;
    op->gy = stride ? stride : 20u;
    op->ibuf_id = cb->bound_ibuf;
    op->idx_type = (cb->bound_itype & 1u) | ((uint32_t)cb->bound_ioff & ~1u);
    op->nvbuf = cb->bound_nvbuf;
    if (op->nvbuf) vk_memcpy(op->vbufs, cb->bound_vbufs, op->nvbuf * 8u);
    cb_collect_bindings(cb, 0u, op);
    op->push_len = cb->push_len;
    if (cb->push_len) vk_memcpy(op->push, cb->push, cb->push_len);
}
static void vkCmdDispatchIndirect_impl(VmiaCmdBuf *cb, VkHandle64 buf_h, VkDeviceSize off) {
    VmiaBuffer *buf = h64_to_ptr(buf_h);
    if (!cb || !cb->bound_pipe[1] || !buf) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 1; // VK_OP_DISPATCH with gx=0xFFFFFFFF sentinel -> dispatchWorkgroupsIndirect
    op->pipe_id = cb->bound_pipe[1]->id;
    op->gx = 0xFFFFFFFFu;
    op->gy = buf->id;
    op->gz = (uint32_t)off;
    cb_collect_bindings(cb, 1u, op);
    op->push_len = cb->push_len;
    if (cb->push_len) vk_memcpy(op->push, cb->push, cb->push_len);
}
static void vkCmdDispatchBase_impl(VmiaCmdBuf *cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t gx, uint32_t gy, uint32_t gz) {
    (void)bx; (void)by; (void)bz;
    vkCmdDispatch_impl(cb, gx, gy, gz);
}
static VkResult vkCreateEvent_impl(VmiaDevice *d, const void *ci, const void *alloc, VkHandle64 *out) {
    (void)d; (void)ci; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaEvent *ev = vk_alloc(sizeof(*ev));
    if (!ev) return VK_ERROR_OUT_OF_HOST_MEMORY;
    ev->signaled = 0;
    *out = ptr_to_h64(ev);
    return VK_SUCCESS;
}
static void vkDestroyEvent_impl(VmiaDevice *d, VkHandle64 ev_h, const void *alloc) {
    (void)d; (void)alloc;
    VmiaEvent *ev = h64_to_ptr(ev_h);
    if (ev) vk_free(ev);
}
static void vkCmdSetEvent_impl(VmiaCmdBuf *cb, VkHandle64 ev, uint32_t stage) {
    (void)stage;
    if (!cb || !ev) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 19;
    op->src_off = ev;
    op->gx = 1;
}
static void vkCmdResetEvent_impl(VmiaCmdBuf *cb, VkHandle64 ev, uint32_t stage) {
    (void)stage;
    if (!cb || !ev) return;
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op) return;
    op->kind = 19;
    op->src_off = ev;
    op->gx = 0;
}
static void vkCmdWaitEvents_impl(VmiaCmdBuf *cb, uint32_t ec, const VkHandle64 *ev, uint32_t sm, uint32_t dm, uint32_t mc, const void *mb, uint32_t bc, const void *bb, uint32_t ic, const void *ib) {
    (void)cb; (void)ec; (void)ev; (void)sm; (void)dm; (void)mc; (void)mb; (void)bc; (void)bb; (void)ic; (void)ib;
}
static VkResult vkGetEventStatus_impl(VmiaDevice *d, VkHandle64 ev_h) {
    (void)d;
    VmiaEvent *ev = h64_to_ptr(ev_h);
    return (ev && ev->signaled) ? 3 /* VK_EVENT_SET */ : 4 /* VK_EVENT_RESET */;
}
static VkResult vkSetEvent_impl(VmiaDevice *d, VkHandle64 ev_h) {
    (void)d;
    VmiaEvent *ev = h64_to_ptr(ev_h);
    if (ev) ev->signaled = 1;
    return VK_SUCCESS;
}
static VkResult vkResetEvent_impl(VmiaDevice *d, VkHandle64 ev_h) {
    (void)d;
    VmiaEvent *ev = h64_to_ptr(ev_h);
    if (ev) ev->signaled = 0;
    return VK_SUCCESS;
}
static void vkCmdExecuteCommands_impl(VmiaCmdBuf *cb, uint32_t cnt, const void *cbs) {
    if (!cb || !cbs || cnt == 0u) return;
    VmiaCmdBuf *const *sec_list = (VmiaCmdBuf *const *)cbs;
    for (uint32_t i = 0; i < cnt; ++i) {
        VmiaCmdBuf *sec = sec_list[i];
        if (!sec || sec->op_count == 0u) continue;
        for (uint32_t j = 0; j < sec->op_count; ++j) {
            VmiaRecordedOp *dst = cb_push_op(cb);
            if (!dst) return;
            *dst = sec->ops[j];
        }
    }
}
static void vkCmdSetDeviceMask_impl(VmiaCmdBuf *cb, uint32_t mask) { (void)cb; (void)mask; }
static void vkTrimCommandPool_impl(VmiaDevice *d, VkHandle64 pool, uint32_t flags) { (void)d; (void)pool; (void)flags; }
static VkResult vkGetPipelineCacheData_impl(VmiaDevice *d, VkHandle64 cache, size_t *sz, void *data) {
    (void)cache;
    if (!sz) return VK_SUCCESS;
    if (!data) { *sz = 32u; return VK_SUCCESS; }
    if (*sz < 32u) { *sz = 0u; return (VkResult)5; } // VK_INCOMPLETE
    unsigned char *p = (unsigned char *)data;
    uint32_t hdr_sz = 32u, hdr_ver = 1u;
    uint32_t vid = (d && d->inst) ? d->inst->info.vendor_id : 0u;
    uint32_t did = (d && d->inst) ? d->inst->info.device_id : 0u;
    static const unsigned char k_cache_uuid[16] = {'V','M','I','A','W','E','B','G','P','U','V','K','1','1','0','1'};
    vk_memcpy(p + 0, &hdr_sz, 4);
    vk_memcpy(p + 4, &hdr_ver, 4);
    vk_memcpy(p + 8, &vid, 4);
    vk_memcpy(p + 12, &did, 4);
    vk_memcpy(p + 16, k_cache_uuid, 16);
    *sz = 32u;
    return VK_SUCCESS;
}
static VkResult vkMergePipelineCaches_impl(VmiaDevice *d, VkHandle64 dst, uint32_t cnt, const VkHandle64 *srcs) { (void)d; (void)dst; (void)cnt; (void)srcs; return VK_SUCCESS; }
static void vkGetRenderAreaGranularity_impl(VmiaDevice *d, VkHandle64 rp, void *out) {
    (void)d; (void)rp;
    if (out) { uint32_t one[2] = {1, 1}; vk_memcpy(out, one, 8); }
}
static void vkGetDeviceQueue2_impl(VmiaDevice *d, const void *info, VmiaQueue **out) {
    (void)info;
    vkGetDeviceQueue_impl(d, 0, 0, out);
}
static void vkGetDescriptorSetLayoutSupport_impl(VmiaDevice *d, const void *ci, void *out) {
    (void)d; (void)ci;
    if (out) { size_t off = sizeof(void *) == 4 ? 8 : 16; uint32_t one = 1; vk_memcpy((unsigned char *)out + off, &one, 4); }
}
static VkResult vkEnumerateDeviceLayerProperties_impl(VmiaPhysDev *pd, uint32_t *cnt, void *props) {
    (void)pd; (void)props;
    if (cnt) *cnt = 0;
    return VK_SUCCESS;
}
static void vkGetDeviceMemoryCommitment_impl(VmiaDevice *d, VkHandle64 mem, VkDeviceSize *out) { (void)d; (void)mem; if (out) *out = 0; }
static void vkGetPhysicalDeviceExternalBufferProperties_impl(VmiaPhysDev *pd, const void *info, void *out) {
    (void)pd; (void)info;
    if (out) {
        size_t off = sizeof(void *) == 4 ? 8 : 16;
        uint32_t feats = 0x6u, types = 0x201u;
        vk_memcpy((unsigned char *)out + off + 0, &feats, 4);
        vk_memcpy((unsigned char *)out + off + 4, &types, 4);
        vk_memcpy((unsigned char *)out + off + 8, &types, 4);
    }
}
static void vkGetPhysicalDeviceExternalFenceProperties_impl(VmiaPhysDev *pd, const void *info, void *out) {
    (void)pd; (void)info;
    if (out) { size_t off = sizeof(void *) == 4 ? 8 : 16; vk_memset((unsigned char *)out + off, 0, 12); }
}
static void vkGetPhysicalDeviceExternalSemaphoreProperties_impl(VmiaPhysDev *pd, const void *info, void *out) {
    (void)pd; (void)info;
    if (out) { size_t off = sizeof(void *) == 4 ? 8 : 16; vk_memset((unsigned char *)out + off, 0, 12); }
}
static void vkGetPhysicalDeviceSparseImageFormatProperties_impl(VmiaPhysDev *pd, uint32_t f, uint32_t t, uint32_t s, uint32_t u, uint32_t ti, uint32_t *cnt, void *out) {
    (void)pd; (void)f; (void)t; (void)s; (void)u; (void)ti; (void)out;
    if (cnt) *cnt = 0;
}
static void vkGetPhysicalDeviceSparseImageFormatProperties2_impl(VmiaPhysDev *pd, const void *info, uint32_t *cnt, void *out) {
    (void)pd; (void)info; (void)out;
    if (cnt) *cnt = 0;
}
static void vkGetImageSparseMemoryRequirements_impl(VmiaDevice *d, VkHandle64 img, uint32_t *cnt, void *out) {
    (void)d; (void)img; (void)out;
    if (cnt) *cnt = 0;
}
static void vkGetImageSparseMemoryRequirements2_impl(VmiaDevice *d, const void *info, uint32_t *cnt, void *out) {
    (void)d; (void)info; (void)out;
    if (cnt) *cnt = 0;
}
static VkResult vkQueueBindSparse_impl(VmiaQueue *q, uint32_t cnt, const void *info, VkHandle64 fence) {
    (void)q; (void)cnt; (void)info; (void)fence;
    return VK_SUCCESS;
}
static void vkCmdBeginTransformFeedbackEXT_impl(VmiaCmdBuf *cb, uint32_t first, uint32_t cnt, const VkHandle64 *bufs, const VkDeviceSize *offs) {
    (void)cb; (void)first; (void)cnt; (void)bufs; (void)offs;
}
static void vkCmdEndTransformFeedbackEXT_impl(VmiaCmdBuf *cb, uint32_t first, uint32_t cnt, const VkHandle64 *bufs, const VkDeviceSize *offs) {
    (void)cb; (void)first; (void)cnt; (void)bufs; (void)offs;
}
static void vkCmdBindTransformFeedbackBuffersEXT_impl(VmiaCmdBuf *cb, uint32_t first, uint32_t cnt, const VkHandle64 *bufs, const VkDeviceSize *offs, const VkDeviceSize *szs) {
    (void)cb; (void)first; (void)cnt; (void)bufs; (void)offs; (void)szs;
}
static void vkCmdBeginConditionalRenderingEXT_impl(VmiaCmdBuf *cb, const void *info) { (void)cb; (void)info; }
static void vkCmdEndConditionalRenderingEXT_impl(VmiaCmdBuf *cb) { (void)cb; }
static VkResult vkGetSwapchainStatusKHR_impl(VmiaDevice *d, VkHandle64 sc) { (void)d; (void)sc; return VK_SUCCESS; }

// ---- Vulkan Wayland WSI (VK_KHR_surface + VK_KHR_wayland_surface + VK_KHR_swapchain) ------------

struct vk_wl_proxy;
struct vk_wl_display;
struct vk_wl_interface;
struct vk_wl_message { const char *name; const char *signature; const struct vk_wl_interface **types; };
struct vk_wl_interface {
    const char *name; int version;
    int method_count; const struct vk_wl_message *methods;
    int event_count; const struct vk_wl_message *events;
};
union vk_wl_argument { int32_t i; uint32_t u; int32_t f; const char *s; void *o; uint32_t n; void *a; int32_t h; };

__attribute__((weak)) extern struct vk_wl_proxy *wl_proxy_marshal_array_flags(
    struct vk_wl_proxy *proxy, uint32_t opcode, const struct vk_wl_interface *interface,
    uint32_t version, uint32_t flags, union vk_wl_argument *args);
__attribute__((weak)) extern void wl_proxy_destroy(struct vk_wl_proxy *proxy);
__attribute__((weak)) extern int wl_display_flush(struct vk_wl_display *display);
__attribute__((weak)) extern const struct vk_wl_interface wl_registry_interface;
__attribute__((weak)) extern const struct vk_wl_interface wl_buffer_interface;
__attribute__((weak)) extern void *dlopen(const char *filename, int flags);
__attribute__((weak)) extern void *dlsym(void *handle, const char *symbol);

typedef struct vk_wl_proxy *(*vk_wl_marshal_fn)(
    struct vk_wl_proxy *, uint32_t, const struct vk_wl_interface *,
    uint32_t, uint32_t, union vk_wl_argument *);
typedef void (*vk_wl_destroy_fn)(struct vk_wl_proxy *);
typedef int (*vk_wl_flush_fn)(struct vk_wl_display *);

static vk_wl_marshal_fn g_wl_marshal;
static vk_wl_destroy_fn g_wl_destroy;
static vk_wl_flush_fn g_wl_flush;
static const struct vk_wl_interface *g_wl_registry_iface;
static const struct vk_wl_interface *g_wl_buffer_iface;
static int g_wl_resolved;

static const struct vk_wl_interface vk_dmabuf_params_iface;
static const struct vk_wl_interface *vk_dmabuf_create_params_types[] = {&vk_dmabuf_params_iface};
static const struct vk_wl_interface *vk_dmabuf_null_types[] = {NULL, NULL, NULL, NULL, NULL, NULL};
static const struct vk_wl_interface *vk_dmabuf_create_immed_types[] = {NULL, NULL, NULL, NULL, NULL};

static int vk_wsi_resolve_wl(void) {
    if (!g_wl_resolved) {
        g_wl_resolved = 1;
        g_wl_marshal = wl_proxy_marshal_array_flags;
        g_wl_destroy = wl_proxy_destroy;
        g_wl_flush = wl_display_flush;
        g_wl_registry_iface = &wl_registry_interface;
        g_wl_buffer_iface = &wl_buffer_interface;
        if (!g_wl_marshal && dlopen && dlsym) {
            void *h = dlopen("libwayland-client.so.0", 1 /* RTLD_LAZY */);
            if (!h) h = dlopen("libwayland-client.so", 1 /* RTLD_LAZY */);
            if (h) {
                g_wl_marshal = (vk_wl_marshal_fn)dlsym(h, "wl_proxy_marshal_array_flags");
                g_wl_destroy = (vk_wl_destroy_fn)dlsym(h, "wl_proxy_destroy");
                g_wl_flush = (vk_wl_flush_fn)dlsym(h, "wl_display_flush");
                g_wl_registry_iface = (const struct vk_wl_interface *)dlsym(h, "wl_registry_interface");
                g_wl_buffer_iface = (const struct vk_wl_interface *)dlsym(h, "wl_buffer_interface");
            }
        }
        vk_dmabuf_create_immed_types[0] = g_wl_buffer_iface;
    }
    return g_wl_marshal && g_wl_registry_iface && g_wl_buffer_iface;
}
static const struct vk_wl_message vk_dmabuf_requests[] = {
    {"destroy", "", vk_dmabuf_null_types},
    {"create_params", "n", vk_dmabuf_create_params_types},
};
static const struct vk_wl_message vk_dmabuf_events[] = {
    {"format", "u", vk_dmabuf_null_types},
    {"modifier", "3uuu", vk_dmabuf_null_types},
};
static const struct vk_wl_interface vk_dmabuf_iface = {
    "zwp_linux_dmabuf_v1", 3, 2, vk_dmabuf_requests, 2, vk_dmabuf_events,
};
static const struct vk_wl_message vk_dmabuf_params_requests[] = {
    {"destroy", "", vk_dmabuf_null_types},
    {"add", "huuuuu", vk_dmabuf_null_types},
    {"create", "iiuu", vk_dmabuf_null_types},
    {"create_immed", "2niiuu", vk_dmabuf_create_immed_types},
};
static const struct vk_wl_message vk_dmabuf_params_events[] = {
    {"created", "n", vk_dmabuf_create_immed_types},
    {"failed", "", vk_dmabuf_null_types},
};
static const struct vk_wl_interface vk_dmabuf_params_iface = {
    "zwp_linux_buffer_params_v1", 3, 4, vk_dmabuf_params_requests, 2, vk_dmabuf_params_events,
};

// Matches Khronos vulkan-loader VkIcdSurfaceWayland ABI (vk_icd.h) so both
// direct libvulkan_vmia.so and Khronos vulkan-loader pass identical surface layouts.
typedef struct {
    uint32_t platform; // 1 = VK_ICD_WSI_PLATFORM_WAYLAND
    struct vk_wl_display *display;
    struct vk_wl_proxy *surface;
} VmiaSurface;

typedef struct {
    VmiaDevice *dev;
    VmiaSurface *surf;
    struct vk_wl_proxy *dmabuf;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t image_count;
    uint32_t next_img;
    VmiaImage *images[4];
    struct vk_wl_proxy *wl_bufs[4];
} VmiaSwapchain;

static struct vk_wl_proxy *vk_wsi_ensure_dmabuf(VmiaSwapchain *sc) {
    if (!sc || !sc->surf || !sc->surf->display) return NULL;
    if (sc->dmabuf) return sc->dmabuf;
    if (!vk_wsi_resolve_wl()) return NULL;
    union vk_wl_argument reg_args[1];
    reg_args[0].n = 0;
    struct vk_wl_proxy *reg = g_wl_marshal(
        (struct vk_wl_proxy *)sc->surf->display, 1 /* wl_display.get_registry */,
        g_wl_registry_iface, 1, 0, reg_args);
    if (!reg) return NULL;
    union vk_wl_argument bind_args[4];
    bind_args[0].u = 13u; /* VMIA fixed GLOBAL_DMABUF = 13 */
    bind_args[1].s = vk_dmabuf_iface.name;
    bind_args[2].u = 3u;
    bind_args[3].n = 0;
    sc->dmabuf = g_wl_marshal(reg, 0 /* wl_registry.bind */, &vk_dmabuf_iface, 3, 0, bind_args);
    if (g_wl_destroy) g_wl_destroy(reg);
    return sc->dmabuf;
}

static int vk_wsi_export_image_dmabuf(VkTransport *t, uint32_t img_id) {
    if (!t || t->fd < 0 || t->lost || !img_id) return -1;
    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } blob;
    vk_memset(&blob, 0, sizeof(blob));
    blob.blob_mem = 1;
    blob.blob_flags = 2; // SHAREABLE
    blob.size = 4096;
    if (sys_ioctl(t->fd, IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &blob) < 0) return -1;
    unsigned char *p = transport_begin(t, VK_OP_EXPORT_IMAGE, 8);
    if (!p) return -1;
    vk_memcpy(p + 0, &img_id, 4);
    vk_memcpy(p + 4, &blob.res_handle, 4);
    if (transport_submit(t, 0) < 0) return -1;
    struct { uint32_t handle, flags; int32_t fd; } prime = {blob.bo_handle, 02000000 /* CLOEXEC */, -1};
    if (sys_ioctl(t->fd, 0xc00c642du /* DRM_IOCTL_PRIME_HANDLE_TO_FD */, &prime) < 0) return -1;
    return prime.fd;
}

static VkResult vkGetMemoryFdKHR_impl(VmiaDevice *d, const void *info_raw, int *pFd) {
    if (!d || !d->inst || !info_raw || !pFd) return VK_ERROR_INITIALIZATION_FAILED;
    size_t off_mem = sizeof(void *) == 4 ? 8 : 16;
    VkHandle64 mh = 0;
    vk_memcpy(&mh, (const unsigned char *)info_raw + off_mem, 8);
    VmiaMemory *m = h64_to_ptr(mh);
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    VmiaImage *img = m->bound_img;
    if (!img) {
        for (VmiaImage *it = d->img_list; it; it = it->next) {
            if (it->bound_mem == m) { img = it; break; }
        }
    }
    int fd = -1;
    if (img) {
        fd = vk_wsi_export_image_dmabuf(&d->inst->transport, img->id);
    } else {
        VkTransport *t = &d->inst->transport;
        struct {
            uint32_t blob_mem, blob_flags, bo_handle, res_handle;
            uint64_t size;
            uint32_t pad, cmd_size;
            uint64_t cmd, blob_id;
        } blob;
        vk_memset(&blob, 0, sizeof(blob));
        blob.blob_mem = 1;
        blob.blob_flags = 2;
        blob.size = m->size ? m->size : 4096;
        if (sys_ioctl(t->fd, IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &blob) == 0) {
            struct { uint32_t handle, flags; int32_t fd; } prime = {blob.bo_handle, 02000000, -1};
            if (sys_ioctl(t->fd, 0xc00c642du, &prime) == 0) fd = prime.fd;
        }
    }
    if (fd < 0) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *pFd = fd;
    return VK_SUCCESS;
}

static VkResult vkGetMemoryFdPropertiesKHR_impl(VmiaDevice *d, uint32_t handleType, int fd, void *out) {
    (void)d; (void)handleType; (void)fd;
    if (out) {
        size_t hdr = sizeof(void *) == 4 ? 8 : 16;
        uint32_t bits = 1u;
        vk_memcpy((unsigned char *)out + hdr, &bits, 4);
    }
    return VK_SUCCESS;
}

static VkResult vkGetImageDrmFormatModifierPropertiesEXT_impl(VmiaDevice *d, VkHandle64 img_h, void *out) {
    (void)d; (void)img_h;
    if (out) {
        size_t hdr = sizeof(void *) == 4 ? 8 : 16;
        uint64_t linear = 0; // DRM_FORMAT_MOD_LINEAR
        vk_memcpy((unsigned char *)out + hdr, &linear, 8);
    }
    return VK_SUCCESS;
}

static VkResult vkImportSemaphoreFdKHR_impl(VmiaDevice *d, const void *info) {
    (void)d; (void)info;
    return VK_SUCCESS;
}

static VkResult vkGetSemaphoreFdKHR_impl(VmiaDevice *d, const void *info, int *pFd) {
    (void)d; (void)info;
    if (pFd) *pFd = -1;
    return -8; // VK_ERROR_FEATURE_NOT_PRESENT
}

static VkResult vkCreateWaylandSurfaceKHR_impl(VmiaInstance *inst, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)inst; (void)alloc;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaSurface *s = vk_alloc(sizeof(VmiaSurface));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(s, 0, sizeof(*s));
    s->platform = 1u; // VK_ICD_WSI_PLATFORM_WAYLAND
    if (ci_raw) {
        const unsigned char *ci = ci_raw;
        size_t off_dpy = sizeof(void *) == 4 ? 12 : 24;
        size_t off_srf = sizeof(void *) == 4 ? 16 : 32;
        vk_memcpy(&s->display, ci + off_dpy, sizeof(s->display));
        vk_memcpy(&s->surface, ci + off_srf, sizeof(s->surface));
    }
    *out = ptr_to_h64(s);
    return VK_SUCCESS;
}

static void vkDestroySurfaceKHR_impl(VmiaInstance *inst, VkHandle64 s_h, const void *alloc) {
    (void)inst; (void)alloc;
    VmiaSurface *s = h64_to_ptr(s_h);
    if (s) vk_free(s);
}

static VkBool32 vkGetPhysicalDeviceWaylandPresentationSupportKHR_impl(VmiaPhysDev *pd, uint32_t qf, void *display) {
    (void)pd; (void)qf; (void)display;
    return 1;
}

static VkResult vkGetPhysicalDeviceSurfaceSupportKHR_impl(VmiaPhysDev *pd, uint32_t qf, VkHandle64 surf, VkBool32 *pSupported) {
    (void)pd; (void)qf; (void)surf;
    if (pSupported) *pSupported = 1;
    return VK_SUCCESS;
}

static VkResult vkGetPhysicalDeviceSurfaceCapabilitiesKHR_impl(VmiaPhysDev *pd, VkHandle64 surf, void *out) {
    (void)pd; (void)surf;
    if (!out) return VK_SUCCESS;
    uint32_t caps[13] = {
        2u, 4u,                         // minImageCount, maxImageCount
        0xFFFFFFFFu, 0xFFFFFFFFu,       // currentExtent (Wayland surface-defined)
        1u, 1u,                         // minImageExtent
        8192u, 8192u,                   // maxImageExtent
        1u,                             // maxImageArrayLayers
        1u, 1u,                         // supportedTransforms, currentTransform (IDENTITY)
        3u,                             // supportedCompositeAlpha (OPAQUE | PRE_MULTIPLIED)
        0x1Fu,                          // supportedUsageFlags (TRANSFER_SRC|DST|SAMPLED|STORAGE|COLOR_ATTACHMENT)
    };
    vk_memcpy(out, caps, sizeof(caps));
    return VK_SUCCESS;
}

static VkResult vkGetPhysicalDeviceSurfaceCapabilities2KHR_impl(VmiaPhysDev *pd, const void *info, void *out) {
    (void)info;
    if (!out) return VK_SUCCESS;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    return vkGetPhysicalDeviceSurfaceCapabilitiesKHR_impl(pd, 0, (unsigned char *)out + hdr);
}

static VkResult vkGetPhysicalDeviceSurfaceFormatsKHR_impl(VmiaPhysDev *pd, VkHandle64 surf, uint32_t *pCount, void *pFormats) {
    (void)pd; (void)surf;
    static const uint32_t fmts[2][2] = {
        {37u, 0u}, // VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
        {44u, 0u}, // VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR
    };
    if (!pCount) return VK_SUCCESS;
    if (!pFormats) { *pCount = 2; return VK_SUCCESS; }
    uint32_t copy = *pCount < 2 ? *pCount : 2;
    vk_memcpy(pFormats, fmts, copy * 8u);
    *pCount = copy;
    return VK_SUCCESS;
}

static VkResult vkGetPhysicalDeviceSurfaceFormats2KHR_impl(VmiaPhysDev *pd, const void *info, uint32_t *pCount, void *pFormats) {
    (void)pd; (void)info;
    static const uint32_t fmts[2][2] = {{37u, 0u}, {44u, 0u}};
    if (!pCount) return VK_SUCCESS;
    if (!pFormats) { *pCount = 2; return VK_SUCCESS; }
    uint32_t copy = *pCount < 2 ? *pCount : 2;
    size_t hdr = sizeof(void *) == 4 ? 8 : 16;
    size_t stride = hdr + 8;
    for (uint32_t i = 0; i < copy; ++i) {
        vk_memcpy((unsigned char *)pFormats + i * stride + hdr, fmts[i], 8);
    }
    *pCount = copy;
    return VK_SUCCESS;
}

static VkResult vkGetPhysicalDeviceSurfacePresentModesKHR_impl(VmiaPhysDev *pd, VkHandle64 surf, uint32_t *pCount, uint32_t *pModes) {
    (void)pd; (void)surf;
    static const uint32_t modes[2] = {2u /* FIFO */, 0u /* IMMEDIATE */};
    if (!pCount) return VK_SUCCESS;
    if (!pModes) { *pCount = 2; return VK_SUCCESS; }
    uint32_t copy = *pCount < 2 ? *pCount : 2;
    vk_memcpy(pModes, modes, copy * 4u);
    *pCount = copy;
    return VK_SUCCESS;
}

static VkResult vkCreateSwapchainKHR_impl(VmiaDevice *d, const void *ci_raw, const void *alloc, VkHandle64 *out) {
    (void)alloc;
    if (!d || !out) return VK_ERROR_INITIALIZATION_FAILED;
    VmiaSwapchain *sc = vk_alloc(sizeof(VmiaSwapchain));
    if (!sc) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(sc, 0, sizeof(*sc));
    sc->dev = d;
    sc->width = 1280;
    sc->height = 720;
    sc->format = 37u;
    sc->image_count = 2;
    uint32_t usage = 0x13u;
    if (ci_raw) {
        const unsigned char *ci = ci_raw;
        size_t off_srf = sizeof(void *) == 4 ? 16 : 24;
        VkHandle64 sh = 0;
        uint32_t cnt = 2, fmt = 37, w = 1280, h = 720, u = 0x13u;
        vk_memcpy(&sh, ci + off_srf, 8);
        vk_memcpy(&cnt, ci + off_srf + 8, 4);
        vk_memcpy(&fmt, ci + off_srf + 12, 4);
        vk_memcpy(&w, ci + off_srf + 20, 4);
        vk_memcpy(&h, ci + off_srf + 24, 4);
        vk_memcpy(&u, ci + off_srf + 32, 4);
        sc->surf = h64_to_ptr(sh);
        if (cnt < 2) cnt = 2;
        if (cnt > 4) cnt = 4;
        sc->image_count = cnt;
        if (fmt) sc->format = fmt;
        if (w) sc->width = w;
        if (h) sc->height = h;
        if (u) usage = u;
    }
    for (uint32_t i = 0; i < sc->image_count; ++i) {
        VmiaImage *img = vk_alloc(sizeof(VmiaImage));
        if (!img) return VK_ERROR_OUT_OF_HOST_MEMORY;
        vk_memset(img, 0, sizeof(*img));
        img->id = d->inst->transport.next_id++;
        img->width = sc->width;
        img->height = sc->height;
        img->format = sc->format;
        img->usage = usage;
        unsigned char *p = transport_begin(&d->inst->transport, VK_OP_CREATE_IMAGE, 20);
        if (!p) { vk_free(img); return VK_ERROR_DEVICE_LOST; }
        vk_memcpy(p + 0, &img->id, 4);
        vk_memcpy(p + 4, &img->width, 4);
        vk_memcpy(p + 8, &img->height, 4);
        vk_memcpy(p + 12, &img->format, 4);
        vk_memcpy(p + 16, &img->usage, 4);
        transport_submit(&d->inst->transport, 0);
        sc->images[i] = img;
    }
    *out = ptr_to_h64(sc);
    return VK_SUCCESS;
}

static void vkDestroySwapchainKHR_impl(VmiaDevice *d, VkHandle64 sc_h, const void *alloc) {
    (void)alloc;
    VmiaSwapchain *sc = h64_to_ptr(sc_h);
    if (!d || !sc) return;
    for (uint32_t i = 0; i < sc->image_count; ++i) {
        if (sc->wl_bufs[i] && vk_wsi_resolve_wl()) {
            union vk_wl_argument args[1];
            g_wl_marshal(sc->wl_bufs[i], 0 /* wl_buffer.destroy */, NULL, 1, 1 /* DESTROY */, args);
        }
        if (sc->images[i]) vkDestroyImage_impl(d, ptr_to_h64(sc->images[i]), NULL);
    }
    vk_free(sc);
}

static VkResult vkGetSwapchainImagesKHR_impl(VmiaDevice *d, VkHandle64 sc_h, uint32_t *pCount, VkHandle64 *pImages) {
    (void)d;
    VmiaSwapchain *sc = h64_to_ptr(sc_h);
    if (!sc || !pCount) return VK_SUCCESS;
    if (!pImages) { *pCount = sc->image_count; return VK_SUCCESS; }
    uint32_t copy = *pCount < sc->image_count ? *pCount : sc->image_count;
    for (uint32_t i = 0; i < copy; ++i) pImages[i] = ptr_to_h64(sc->images[i]);
    *pCount = copy;
    return VK_SUCCESS;
}

static VkResult vkAcquireNextImageKHR_impl(VmiaDevice *d, VkHandle64 sc_h, uint64_t timeout, VkHandle64 sem, VkHandle64 fence, uint32_t *pIndex) {
    (void)d; (void)timeout; (void)sem; (void)fence;
    VmiaSwapchain *sc = h64_to_ptr(sc_h);
    if (!sc || !pIndex) return VK_ERROR_INITIALIZATION_FAILED;
    *pIndex = sc->next_img;
    sc->next_img = (sc->next_img + 1u) % sc->image_count;
    return VK_SUCCESS;
}

static VkResult vkAcquireNextImage2KHR_impl(VmiaDevice *d, const void *info_raw, uint32_t *pIndex) {
    if (!info_raw || !pIndex) return VK_ERROR_INITIALIZATION_FAILED;
    size_t off_sc = sizeof(void *) == 4 ? 8 : 16;
    VkHandle64 sc_h = 0;
    vk_memcpy(&sc_h, (const unsigned char *)info_raw + off_sc, 8);
    return vkAcquireNextImageKHR_impl(d, sc_h, 0, 0, 0, pIndex);
}

static VkResult vkQueuePresentKHR_impl(VmiaQueue *q, const void *pi_raw) {
    if (!q || !q->dev || !q->dev->inst || !pi_raw) return VK_SUCCESS;
    const unsigned char *pi = pi_raw;
    size_t off_cnt = sizeof(void *) == 4 ? 16 : 32;
    size_t off_scs = sizeof(void *) == 4 ? 20 : 40;
    size_t off_idx = sizeof(void *) == 4 ? 24 : 48;
    size_t off_res = sizeof(void *) == 4 ? 28 : 56;
    uint32_t cnt = 0;
    const VkHandle64 *scs = NULL;
    const uint32_t *idxs = NULL;
    VkResult *res = NULL;
    vk_memcpy(&cnt, pi + off_cnt, 4);
    vk_memcpy(&scs, pi + off_scs, sizeof(scs));
    vk_memcpy(&idxs, pi + off_idx, sizeof(idxs));
    vk_memcpy(&res, pi + off_res, sizeof(res));
    for (uint32_t i = 0; i < cnt; ++i) {
        if (res) res[i] = VK_SUCCESS;
        if (!scs || !idxs) continue;
        VmiaSwapchain *sc = h64_to_ptr(scs[i]);
        uint32_t idx = idxs[i];
        if (!sc || idx >= sc->image_count || !sc->images[idx]) continue;
        VmiaImage *img = sc->images[idx];
        g_last_color_img_id = img->id;
        VmiaSurface *s = sc->surf;
        if (!s || !s->surface || !vk_wsi_resolve_wl()) continue;
        if (!sc->wl_bufs[idx]) {
            struct vk_wl_proxy *dmabuf = vk_wsi_ensure_dmabuf(sc);
            int fd = dmabuf ? vk_wsi_export_image_dmabuf(&q->dev->inst->transport, img->id) : -1;
            if (fd >= 0) {
                union vk_wl_argument cp_args[1];
                cp_args[0].n = 0;
                struct vk_wl_proxy *params = g_wl_marshal(
                    dmabuf, 1 /* create_params */, &vk_dmabuf_params_iface, 3, 0, cp_args);
                if (params) {
                    union vk_wl_argument add_args[6];
                    add_args[0].h = fd;
                    add_args[1].u = 0;
                    add_args[2].u = 0;
                    add_args[3].u = sc->width * 4u;
                    add_args[4].u = 0;
                    add_args[5].u = 0;
                    g_wl_marshal(params, 1 /* add */, NULL, 3, 0, add_args);

                    union vk_wl_argument ci_args[5];
                    ci_args[0].n = 0;
                    ci_args[1].i = (int32_t)sc->width;
                    ci_args[2].i = (int32_t)sc->height;
                    ci_args[3].u = (sc->format == 44u) ? 0x34325241u /* ARGB8888 */ : 0x34324241u /* ABGR8888 */;
                    ci_args[4].u = 0;
                    sc->wl_bufs[idx] = g_wl_marshal(
                        params, 3 /* create_immed */, g_wl_buffer_iface, 3, 0, ci_args);

                    union vk_wl_argument d_args[1];
                    g_wl_marshal(params, 0 /* destroy */, NULL, 3, 1 /* DESTROY */, d_args);
                }
                sys_close(fd);
            }
        }
        if (sc->wl_bufs[idx]) {
            union vk_wl_argument att_args[3];
            att_args[0].o = sc->wl_bufs[idx];
            att_args[1].i = 0;
            att_args[2].i = 0;
            g_wl_marshal(s->surface, 1 /* wl_surface.attach */, NULL, 1, 0, att_args);

            union vk_wl_argument dmg_args[4];
            dmg_args[0].i = 0;
            dmg_args[1].i = 0;
            dmg_args[2].i = (int32_t)sc->width;
            dmg_args[3].i = (int32_t)sc->height;
            g_wl_marshal(s->surface, 2 /* wl_surface.damage */, NULL, 1, 0, dmg_args);

            union vk_wl_argument cmt_args[1];
            g_wl_marshal(s->surface, 6 /* wl_surface.commit */, NULL, 1, 0, cmt_args);
            if (g_wl_flush && s->display) g_wl_flush(s->display);
        }
    }
    return VK_SUCCESS;
}

// ---- Khronos Loader ICD exports -----------------------------------------------------------------

static void *lookup_proc(const char *name) {
    if (!name) return NULL;
    static const struct { const char *n; void *fn; } procs[] = {
#include "vk_procs_gen.inc"
    };
    for (size_t i = 0; i < sizeof(procs) / sizeof(procs[0]); ++i)
        if (vk_streq(name, procs[i].n)) return procs[i].fn;
    return NULL;
}

VK_EXPORT VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (pSupportedVersion && *pSupportedVersion > 5) *pSupportedVersion = 5;
    return VK_SUCCESS;
}

static int is_instance_or_physdev_proc(const char *n) {
    if (!n) return 1;
    // Prefix check for "vkGetPhysicalDevice" (19 chars) and "vkEnumerateInstance" (19 chars)
    static const char p1[] = "vkGetPhysicalDevice";
    static const char p2[] = "vkEnumerateInstance";
    int m1 = 1, m2 = 1;
    for (int i = 0; i < 19; ++i) {
        if (n[i] != p1[i]) m1 = 0;
        if (n[i] != p2[i]) m2 = 0;
        if (!n[i]) break;
    }
    if (m1 || m2) return 1;
    return vk_streq(n, "vkGetInstanceProcAddr")
        || vk_streq(n, "vkCreateInstance")
        || vk_streq(n, "vkDestroyInstance")
        || vk_streq(n, "vkEnumeratePhysicalDevices")
        || vk_streq(n, "vkEnumeratePhysicalDeviceGroups")
        || vk_streq(n, "vkEnumeratePhysicalDeviceGroupsKHR")
        || vk_streq(n, "vkCreateDevice")
        || vk_streq(n, "vkEnumerateDeviceExtensionProperties")
        || vk_streq(n, "vkEnumerateDeviceLayerProperties")
        || vk_streq(n, "vkCreateWaylandSurfaceKHR")
        || vk_streq(n, "vkDestroySurfaceKHR");
}

VK_EXPORT void *vkGetDeviceProcAddr(void *device, const char *pName) {
    if (!device || !pName) return NULL;
    if (vk_streq(pName, "vkGetDeviceProcAddr")) return (void *)vkGetDeviceProcAddr;
    if (is_instance_or_physdev_proc(pName)) return NULL;
    VmiaDevice *dev = (VmiaDevice *)device;
    if (vk_streq(pName, "vkCreateSamplerYcbcrConversionKHR") ||
        vk_streq(pName, "vkDestroySamplerYcbcrConversionKHR")) return NULL;
    if ((vk_streq(pName, "vkBindBufferMemory2KHR") || vk_streq(pName, "vkBindImageMemory2KHR")) &&
        !(dev->ext_mask & 1u)) return NULL;
    if ((vk_streq(pName, "vkGetBufferMemoryRequirements2KHR") || vk_streq(pName, "vkGetImageMemoryRequirements2KHR")) &&
        !(dev->ext_mask & 2u)) return NULL;
    return lookup_proc(pName);
}

VK_EXPORT void *vk_icdGetInstanceProcAddr(void *instance, const char *pName) {
    if (!pName) return NULL;
    if (vk_streq(pName, "vkGetInstanceProcAddr")) return (void *)vk_icdGetInstanceProcAddr;
    if (!instance) {
        if (vk_streq(pName, "vkCreateInstance") ||
            vk_streq(pName, "vkEnumerateInstanceExtensionProperties") ||
            vk_streq(pName, "vkEnumerateInstanceLayerProperties") ||
            vk_streq(pName, "vkEnumerateInstanceVersion"))
            return lookup_proc(pName);
        return NULL;
    }
    if (vk_streq(pName, "vkGetDeviceProcAddr")) return (void *)vkGetDeviceProcAddr;
    return lookup_proc(pName);
}

VK_EXPORT void *vkGetInstanceProcAddr(void *instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}

VK_EXPORT int vmia_vk_export_last_image_dmabuf(int32_t w, int32_t h) {
    VkTransport *t = g_active_transport;
    if (!t || t->fd < 0 || t->lost || !g_last_color_img_id || w <= 0 || h <= 0) return -1;
    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } blob;
    vk_memset(&blob, 0, sizeof(blob));
    blob.blob_mem = 1;
    blob.blob_flags = 2; // SHAREABLE
    blob.size = 4096;
    if (sys_ioctl(t->fd, IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &blob) < 0) return -1;
    unsigned char *p = transport_begin(t, VK_OP_EXPORT_IMAGE, 8);
    if (!p) return -1;
    vk_memcpy(p + 0, &g_last_color_img_id, 4);
    vk_memcpy(p + 4, &blob.res_handle, 4);
    if (transport_submit(t, 0) < 0) return -1;
    struct { uint32_t handle, flags; int32_t fd; } prime = {blob.bo_handle, 02000000 /* CLOEXEC */, -1};
    if (sys_ioctl(t->fd, 0xc00c642du /* DRM_IOCTL_PRIME_HANDLE_TO_FD */, &prime) < 0) return -1;
    return prime.fd;
}
