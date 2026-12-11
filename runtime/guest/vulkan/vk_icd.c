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

static void *vk_alloc(size_t size) {
    size_t total = (size + 16 + 4095) & ~(size_t)4095;
    void *p = sys_mmap(NULL, total, 3 /* RW */, 0x22 /* PRIVATE|ANON */, -1, 0);
    if ((intptr_t)p < 0 && (intptr_t)p > -4096) return NULL;
    *(size_t *)p = total;
    return (unsigned char *)p + 16;
}

static void vk_free(void *ptr) {
    if (!ptr) return;
    unsigned char *base = (unsigned char *)ptr - 16;
    sys_munmap(base, *(size_t *)base);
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
    return 0;
}

static void transport_close(VkTransport *t) {
    if (!t) return;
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

typedef struct VmiaDevice {
    uintptr_t loader_magic;
    VmiaInstance *inst;
    VmiaQueue queue;
} VmiaDevice;

typedef struct {
    uint32_t id;
    uint64_t size;
    uint32_t usage;
    struct VmiaMemory *bound_mem;
    uint64_t bound_offset;
} VmiaBuffer;

typedef struct VmiaMemory {
    uint64_t size;
    unsigned char *host_shadow;
    VmiaBuffer *bound_buf;
    uint64_t bound_offset;
} VmiaMemory;

typedef struct {
    uint32_t id;
} VmiaShader;

typedef struct {
    uint32_t id;
} VmiaPipeline;

typedef struct {
    VkWireBinding bindings[VK_MAX_BINDINGS];
    uint32_t count;
} VmiaDescSet;

typedef struct {
    uint32_t kind; // 1=dispatch, 2=copy
    uint32_t pipe_id;
    uint32_t gx, gy, gz;
    VkWireBinding bindings[VK_MAX_BINDINGS];
    uint32_t nbind;
    unsigned char push[256];
    uint32_t push_len;
    uint32_t src_id, dst_id;
    uint64_t src_off, dst_off, copy_size;
} VmiaRecordedOp;

typedef struct {
    uintptr_t loader_magic;
    VmiaDevice *dev;
    VmiaPipeline *bound_pipe;
    VmiaDescSet *bound_set;
    unsigned char push[256];
    uint32_t push_len;
    VmiaRecordedOp *ops;
    uint32_t op_count;
    uint32_t op_cap;
} VmiaCmdBuf;

typedef struct {
    int signaled;
} VmiaFence;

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
}

static void vkGetPhysicalDeviceFeatures_impl(VmiaPhysDev *pd, void *features_out) {
    (void)pd;
    vk_memset(features_out, 0, 220);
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

static VkResult vkEnumerateExtensionProperties_impl(const void *a, const char *layer, uint32_t *count, void *props) {
    (void)a; (void)layer; (void)props;
    if (count) *count = 0;
    return VK_SUCCESS;
}

static VkResult vkCreateDevice_impl(VmiaPhysDev *pd, const void *ci, const void *alloc, VmiaDevice **out) {
    (void)ci; (void)alloc;
    if (!pd || pd->inst->transport.lost) return VK_ERROR_DEVICE_LOST;
    VmiaDevice *dev = vk_alloc(sizeof(*dev));
    if (!dev) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(dev, 0, sizeof(*dev));
    dev->loader_magic = VK_ICD_LOADER_MAGIC;
    dev->inst = pd->inst;
    dev->queue.loader_magic = VK_ICD_LOADER_MAGIC;
    dev->queue.dev = dev;
    *out = dev;
    return VK_SUCCESS;
}

static void vkDestroyDevice_impl(VmiaDevice *dev, const void *alloc) { (void)alloc; vk_free(dev); }

static void vkGetDeviceQueue_impl(VmiaDevice *dev, uint32_t fam, uint32_t idx, VmiaQueue **out) {
    (void)fam; (void)idx;
    *out = &dev->queue;
}

static VkResult vkCreateBuffer_impl(VmiaDevice *dev, const void *ci, const void *alloc, VmiaBuffer **out) {
    (void)alloc;
    // VkBufferCreateInfo: size at offset 24, usage at offset 32
    const unsigned char *c = ci;
    uint64_t size; uint32_t usage;
    vk_memcpy(&size, c + 24, 8);
    vk_memcpy(&usage, c + 32, 4);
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
    *out = b;
    return VK_SUCCESS;
}

static void vkDestroyBuffer_impl(VmiaDevice *dev, VmiaBuffer *b, const void *alloc) {
    (void)alloc;
    if (!b) return;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_DESTROY_BUFFER, 4);
    if (p) vk_memcpy(p, &b->id, 4);
    vk_free(b);
}

static void vkGetBufferMemoryRequirements_impl(VmiaDevice *dev, VmiaBuffer *b, void *req_out) {
    (void)dev;
    unsigned char *p = req_out;
    uint64_t sz = (b->size + 255ull) & ~255ull;
    uint64_t align = 256;
    uint32_t bits = 1;
    vk_memcpy(p + 0, &sz, 8);
    vk_memcpy(p + 8, &align, 8);
    vk_memcpy(p + 16, &bits, 4);
}

static VkResult vkAllocateMemory_impl(VmiaDevice *dev, const void *ai, const void *alloc, VmiaMemory **out) {
    (void)dev; (void)alloc;
    uint64_t size;
    vk_memcpy(&size, (const unsigned char *)ai + 16, 8);
    VmiaMemory *m = vk_alloc(sizeof(*m));
    if (!m) return VK_ERROR_OUT_OF_HOST_MEMORY;
    vk_memset(m, 0, sizeof(*m));
    m->size = size;
    m->host_shadow = vk_alloc((size_t)(size ? size : 16));
    if (!m->host_shadow) { vk_free(m); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    *out = m;
    return VK_SUCCESS;
}

static void vkFreeMemory_impl(VmiaDevice *dev, VmiaMemory *m, const void *alloc) {
    (void)dev; (void)alloc;
    if (!m) return;
    vk_free(m->host_shadow);
    vk_free(m);
}

static VkResult vkBindBufferMemory_impl(VmiaDevice *dev, VmiaBuffer *b, VmiaMemory *m, VkDeviceSize off) {
    (void)dev;
    b->bound_mem = m;
    b->bound_offset = off;
    m->bound_buf = b;
    m->bound_offset = off;
    return VK_SUCCESS;
}

static VkResult vkMapMemory_impl(VmiaDevice *dev, VmiaMemory *m, VkDeviceSize off, VkDeviceSize size, VkFlags flags, void **out) {
    (void)flags;
    if (dev->inst->transport.lost) return VK_ERROR_DEVICE_LOST;
    if (m->bound_buf) {
        uint64_t len = (size == ~(uint64_t)0 || off + size > m->bound_buf->size) ? (m->bound_buf->size - off) : size;
        if (len > 0 && len + 4 <= dev->inst->transport.reply_size) {
            unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_READ_BUFFER, 16);
            if (p) {
                uint32_t ulen = (uint32_t)len;
                vk_memcpy(p + 0, &m->bound_buf->id, 4);
                vk_memcpy(p + 4, &ulen, 4);
                vk_memcpy(p + 8, &off, 8);
                if (transport_submit(&dev->inst->transport, 1) < 0) return VK_ERROR_DEVICE_LOST;
                uint32_t got = 0;
                vk_memcpy(&got, dev->inst->transport.reply_map, 4);
                if (got > 0 && got <= len) vk_memcpy(m->host_shadow + off, dev->inst->transport.reply_map + 4, got);
            }
        }
    }
    *out = m->host_shadow + off;
    return VK_SUCCESS;
}

static void vkUnmapMemory_impl(VmiaDevice *dev, VmiaMemory *m) {
    if (!m || !m->bound_buf || dev->inst->transport.lost) return;
    uint32_t len = (uint32_t)m->bound_buf->size;
    uint64_t off = 0;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_WRITE_BUFFER, 16u + len);
    if (!p) return;
    vk_memcpy(p + 0, &m->bound_buf->id, 4);
    vk_memcpy(p + 4, &len, 4);
    vk_memcpy(p + 8, &off, 8);
    vk_memcpy(p + 16, m->host_shadow, len);
    transport_submit(&dev->inst->transport, 0);
}

static VkResult vkFlushMappedMemoryRanges_impl(VmiaDevice *dev, uint32_t count, const void *ranges) {
    (void)count; (void)ranges;
    return dev->inst->transport.lost ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

static VkResult vkCreateShaderModule_impl(VmiaDevice *dev, const void *ci, const void *alloc, VmiaShader **out) {
    (void)alloc;
    // VkShaderModuleCreateInfo: codeSize at offset 24, pCode at offset 32
    const unsigned char *c = ci;
    size_t code_size; const void *code;
    vk_memcpy(&code_size, c + 24, sizeof(code_size));
    vk_memcpy(&code, c + 32, sizeof(code));
    VmiaShader *s = vk_alloc(sizeof(*s));
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->id = dev->inst->transport.next_id++;
    uint32_t ulen = (uint32_t)code_size;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_CREATE_SHADER, 8u + ulen);
    if (!p) { vk_free(s); return VK_ERROR_DEVICE_LOST; }
    vk_memcpy(p + 0, &s->id, 4);
    vk_memcpy(p + 4, &ulen, 4);
    vk_memcpy(p + 8, code, ulen);
    *out = s;
    return VK_SUCCESS;
}

static void vkDestroyShaderModule_impl(VmiaDevice *dev, VmiaShader *s, const void *alloc) {
    (void)alloc;
    if (!s) return;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_DESTROY_SHADER, 4);
    if (p) vk_memcpy(p, &s->id, 4);
    vk_free(s);
}

static VkResult vkCreateDummy_impl(VmiaDevice *dev, const void *ci, const void *alloc, void **out) {
    (void)dev; (void)ci; (void)alloc;
    *out = vk_alloc(16);
    return *out ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}

static void vkDestroyDummy_impl(VmiaDevice *dev, void *obj, const void *alloc) { (void)dev; (void)alloc; vk_free(obj); }

static VkResult vkCreateComputePipelines_impl(VmiaDevice *dev, void *cache, uint32_t count, const void *infos,
                                              const void *alloc, VmiaPipeline **out) {
    (void)cache; (void)alloc;
    // VkComputePipelineCreateInfo: stage (VkPipelineShaderStageCreateInfo) starts at offset 24;
    // inside stage: module at +24 (total 48), pName at +32 (total 56).
    const unsigned char *base = infos;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *ci = base + i * 96u;
        VmiaShader *sh; const char *entry;
        vk_memcpy(&sh, ci + 48, sizeof(sh));
        vk_memcpy(&entry, ci + 56, sizeof(entry));
        if (!entry) entry = "main";
        uint32_t elen = (uint32_t)vk_strlen(entry);
        VmiaPipeline *pipe = vk_alloc(sizeof(*pipe));
        if (!pipe) return VK_ERROR_OUT_OF_HOST_MEMORY;
        pipe->id = dev->inst->transport.next_id++;
        unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_CREATE_COMPUTE_PIPELINE, 12u + elen);
        if (!p) { vk_free(pipe); return VK_ERROR_DEVICE_LOST; }
        vk_memcpy(p + 0, &pipe->id, 4);
        vk_memcpy(p + 4, &sh->id, 4);
        vk_memcpy(p + 8, &elen, 4);
        vk_memcpy(p + 12, entry, elen);
        out[i] = pipe;
    }
    return VK_SUCCESS;
}

static void vkDestroyPipeline_impl(VmiaDevice *dev, VmiaPipeline *pipe, const void *alloc) {
    (void)alloc;
    if (!pipe) return;
    unsigned char *p = transport_begin(&dev->inst->transport, VK_OP_DESTROY_PIPELINE, 4);
    if (p) vk_memcpy(p, &pipe->id, 4);
    vk_free(pipe);
}

static VkResult vkAllocateDescriptorSets_impl(VmiaDevice *dev, const void *ai, VmiaDescSet **out) {
    (void)dev;
    uint32_t count;
    vk_memcpy(&count, (const unsigned char *)ai + 24, 4);
    for (uint32_t i = 0; i < count; ++i) {
        out[i] = vk_alloc(sizeof(VmiaDescSet));
        if (!out[i]) return VK_ERROR_OUT_OF_HOST_MEMORY;
        vk_memset(out[i], 0, sizeof(VmiaDescSet));
    }
    return VK_SUCCESS;
}

static void vkUpdateDescriptorSets_impl(VmiaDevice *dev, uint32_t wcount, const void *writes, uint32_t ccount, const void *copies) {
    (void)dev; (void)ccount; (void)copies;
    // VkWriteDescriptorSet (64 bytes): dstSet(16), dstBinding(24), descriptorCount(32), pBufferInfo(48)
    const unsigned char *wbase = writes;
    for (uint32_t i = 0; i < wcount; ++i) {
        const unsigned char *w = wbase + i * 64u;
        VmiaDescSet *ds; uint32_t binding, dcount; const unsigned char *binfo;
        vk_memcpy(&ds, w + 16, sizeof(ds));
        vk_memcpy(&binding, w + 24, 4);
        vk_memcpy(&dcount, w + 32, 4);
        vk_memcpy(&binfo, w + 48, sizeof(binfo));
        if (!ds || !binfo) continue;
        for (uint32_t j = 0; j < dcount && ds->count < VK_MAX_BINDINGS; ++j) {
            VmiaBuffer *buf; uint64_t off, range;
            vk_memcpy(&buf, binfo + j * 24u + 0, sizeof(buf));
            vk_memcpy(&off, binfo + j * 24u + 8, 8);
            vk_memcpy(&range, binfo + j * 24u + 16, 8);
            if (!buf) continue;
            ds->bindings[ds->count++] = (VkWireBinding){binding + j, buf->id, off, range};
        }
    }
}

static VkResult vkAllocateCommandBuffers_impl(VmiaDevice *dev, const void *ai, VmiaCmdBuf **out) {
    uint32_t count;
    vk_memcpy(&count, (const unsigned char *)ai + 28, 4);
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

static void vkFreeCommandBuffers_impl(VmiaDevice *dev, void *pool, uint32_t count, VmiaCmdBuf **cbs) {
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
    cb->bound_pipe = NULL;
    cb->bound_set = NULL;
    cb->push_len = 0;
    return VK_SUCCESS;
}

static VkResult vkEndCommandBuffer_impl(VmiaCmdBuf *cb) { (void)cb; return VK_SUCCESS; }

static void vkCmdBindPipeline_impl(VmiaCmdBuf *cb, uint32_t bp, VmiaPipeline *pipe) { (void)bp; cb->bound_pipe = pipe; }

static void vkCmdBindDescriptorSets_impl(VmiaCmdBuf *cb, uint32_t bp, void *layout, uint32_t first, uint32_t count,
                                         VmiaDescSet *const *sets, uint32_t dcount, const uint32_t *doffs) {
    (void)bp; (void)layout; (void)first; (void)dcount; (void)doffs;
    if (count && sets) cb->bound_set = sets[0];
}

static void vkCmdPushConstants_impl(VmiaCmdBuf *cb, void *layout, uint32_t stages, uint32_t off, uint32_t size, const void *vals) {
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

static void vkCmdDispatch_impl(VmiaCmdBuf *cb, uint32_t gx, uint32_t gy, uint32_t gz) {
    VmiaRecordedOp *op = cb_push_op(cb);
    if (!op || !cb->bound_pipe) return;
    op->kind = 1;
    op->pipe_id = cb->bound_pipe->id;
    op->gx = gx; op->gy = gy; op->gz = gz;
    if (cb->bound_set) {
        op->nbind = cb->bound_set->count;
        vk_memcpy(op->bindings, cb->bound_set->bindings, op->nbind * sizeof(VkWireBinding));
    }
    op->push_len = cb->push_len;
    if (cb->push_len) vk_memcpy(op->push, cb->push, cb->push_len);
}

static void vkCmdCopyBuffer_impl(VmiaCmdBuf *cb, VmiaBuffer *src, VmiaBuffer *dst, uint32_t count, const void *regions) {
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

static VkResult vkQueueSubmit_impl(VmiaQueue *q, uint32_t count, const void *submits, VmiaFence *fence) {
    VkTransport *t = &q->dev->inst->transport;
    if (t->lost) return VK_ERROR_DEVICE_LOST;
    // VkSubmitInfo (72 bytes): commandBufferCount at 40, pCommandBuffers at 48
    const unsigned char *sbase = submits;
    for (uint32_t i = 0; i < count; ++i) {
        const unsigned char *si = sbase + i * 72u;
        uint32_t cb_count; VmiaCmdBuf *const *cbs;
        vk_memcpy(&cb_count, si + 40, 4);
        vk_memcpy(&cbs, si + 48, sizeof(cbs));
        for (uint32_t j = 0; j < cb_count; ++j) {
            VmiaCmdBuf *cb = cbs[j];
            for (uint32_t k = 0; k < cb->op_count; ++k) {
                const VmiaRecordedOp *op = &cb->ops[k];
                if (op->kind == 1) {
                    size_t bbytes = op->nbind * sizeof(VkWireBinding);
                    unsigned char *p = transport_begin(t, VK_OP_DISPATCH, 24u + bbytes + op->push_len);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->pipe_id, 4);
                    vk_memcpy(p + 4, &op->gx, 4);
                    vk_memcpy(p + 8, &op->gy, 4);
                    vk_memcpy(p + 12, &op->gz, 4);
                    vk_memcpy(p + 16, &op->nbind, 4);
                    vk_memcpy(p + 20, &op->push_len, 4);
                    if (bbytes) vk_memcpy(p + 24, op->bindings, bbytes);
                    if (op->push_len) vk_memcpy(p + 24 + bbytes, op->push, op->push_len);
                } else if (op->kind == 2) {
                    unsigned char *p = transport_begin(t, VK_OP_COPY_BUFFER, 32);
                    if (!p) return VK_ERROR_DEVICE_LOST;
                    vk_memcpy(p + 0, &op->src_id, 4);
                    vk_memcpy(p + 4, &op->dst_id, 4);
                    vk_memcpy(p + 8, &op->src_off, 8);
                    vk_memcpy(p + 16, &op->dst_off, 8);
                    vk_memcpy(p + 24, &op->copy_size, 8);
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
    return res;
}

static VkResult vkQueueWaitIdle_impl(VmiaQueue *q) { return vkWaitIdle_impl(q->dev); }
static VkResult vkCreateFence_impl(VmiaDevice *d, const void *ci, const void *a, VmiaFence **out) {
    (void)d; (void)ci; (void)a;
    *out = vk_alloc(sizeof(VmiaFence));
    if (!*out) return VK_ERROR_OUT_OF_HOST_MEMORY;
    (*out)->signaled = 0;
    return VK_SUCCESS;
}
static VkResult vkWaitForFences_impl(VmiaDevice *d, uint32_t c, VmiaFence *const *f, VkBool32 all, uint64_t to) {
    (void)c; (void)f; (void)all; (void)to;
    return vkWaitIdle_impl(d);
}
static VkResult vkResetFences_impl(VmiaDevice *d, uint32_t c, VmiaFence *const *f) {
    (void)d;
    for (uint32_t i = 0; i < c; ++i) if (f[i]) f[i]->signaled = 0;
    return VK_SUCCESS;
}

// ---- Khronos Loader ICD exports -----------------------------------------------------------------

static void *lookup_proc(const char *name) {
    if (!name) return NULL;
    if (vk_streq(name, "vkCreateInstance")) return (void *)vkCreateInstance_impl;
    if (vk_streq(name, "vkDestroyInstance")) return (void *)vkDestroyInstance_impl;
    if (vk_streq(name, "vkEnumeratePhysicalDevices")) return (void *)vkEnumeratePhysicalDevices_impl;
    if (vk_streq(name, "vkGetPhysicalDeviceProperties")) return (void *)vkGetPhysicalDeviceProperties_impl;
    if (vk_streq(name, "vkGetPhysicalDeviceFeatures")) return (void *)vkGetPhysicalDeviceFeatures_impl;
    if (vk_streq(name, "vkGetPhysicalDeviceMemoryProperties")) return (void *)vkGetPhysicalDeviceMemoryProperties_impl;
    if (vk_streq(name, "vkGetPhysicalDeviceQueueFamilyProperties")) return (void *)vkGetPhysicalDeviceQueueFamilyProperties_impl;
    if (vk_streq(name, "vkEnumerateInstanceExtensionProperties")) return (void *)vkEnumerateExtensionProperties_impl;
    if (vk_streq(name, "vkEnumerateDeviceExtensionProperties")) return (void *)vkEnumerateExtensionProperties_impl;
    if (vk_streq(name, "vkCreateDevice")) return (void *)vkCreateDevice_impl;
    if (vk_streq(name, "vkDestroyDevice")) return (void *)vkDestroyDevice_impl;
    if (vk_streq(name, "vkGetDeviceQueue")) return (void *)vkGetDeviceQueue_impl;
    if (vk_streq(name, "vkCreateBuffer")) return (void *)vkCreateBuffer_impl;
    if (vk_streq(name, "vkDestroyBuffer")) return (void *)vkDestroyBuffer_impl;
    if (vk_streq(name, "vkGetBufferMemoryRequirements")) return (void *)vkGetBufferMemoryRequirements_impl;
    if (vk_streq(name, "vkAllocateMemory")) return (void *)vkAllocateMemory_impl;
    if (vk_streq(name, "vkFreeMemory")) return (void *)vkFreeMemory_impl;
    if (vk_streq(name, "vkBindBufferMemory")) return (void *)vkBindBufferMemory_impl;
    if (vk_streq(name, "vkMapMemory")) return (void *)vkMapMemory_impl;
    if (vk_streq(name, "vkUnmapMemory")) return (void *)vkUnmapMemory_impl;
    if (vk_streq(name, "vkFlushMappedMemoryRanges")) return (void *)vkFlushMappedMemoryRanges_impl;
    if (vk_streq(name, "vkInvalidateMappedMemoryRanges")) return (void *)vkFlushMappedMemoryRanges_impl;
    if (vk_streq(name, "vkCreateShaderModule")) return (void *)vkCreateShaderModule_impl;
    if (vk_streq(name, "vkDestroyShaderModule")) return (void *)vkDestroyShaderModule_impl;
    if (vk_streq(name, "vkCreateDescriptorSetLayout")) return (void *)vkCreateDummy_impl;
    if (vk_streq(name, "vkDestroyDescriptorSetLayout")) return (void *)vkDestroyDummy_impl;
    if (vk_streq(name, "vkCreatePipelineLayout")) return (void *)vkCreateDummy_impl;
    if (vk_streq(name, "vkDestroyPipelineLayout")) return (void *)vkDestroyDummy_impl;
    if (vk_streq(name, "vkCreateComputePipelines")) return (void *)vkCreateComputePipelines_impl;
    if (vk_streq(name, "vkDestroyPipeline")) return (void *)vkDestroyPipeline_impl;
    if (vk_streq(name, "vkCreateDescriptorPool")) return (void *)vkCreateDummy_impl;
    if (vk_streq(name, "vkDestroyDescriptorPool")) return (void *)vkDestroyDummy_impl;
    if (vk_streq(name, "vkAllocateDescriptorSets")) return (void *)vkAllocateDescriptorSets_impl;
    if (vk_streq(name, "vkFreeDescriptorSets")) return (void *)vkFlushMappedMemoryRanges_impl;
    if (vk_streq(name, "vkUpdateDescriptorSets")) return (void *)vkUpdateDescriptorSets_impl;
    if (vk_streq(name, "vkCreateCommandPool")) return (void *)vkCreateDummy_impl;
    if (vk_streq(name, "vkDestroyCommandPool")) return (void *)vkDestroyDummy_impl;
    if (vk_streq(name, "vkAllocateCommandBuffers")) return (void *)vkAllocateCommandBuffers_impl;
    if (vk_streq(name, "vkFreeCommandBuffers")) return (void *)vkFreeCommandBuffers_impl;
    if (vk_streq(name, "vkBeginCommandBuffer")) return (void *)vkBeginCommandBuffer_impl;
    if (vk_streq(name, "vkEndCommandBuffer")) return (void *)vkEndCommandBuffer_impl;
    if (vk_streq(name, "vkResetCommandBuffer")) return (void *)vkBeginCommandBuffer_impl;
    if (vk_streq(name, "vkCmdBindPipeline")) return (void *)vkCmdBindPipeline_impl;
    if (vk_streq(name, "vkCmdBindDescriptorSets")) return (void *)vkCmdBindDescriptorSets_impl;
    if (vk_streq(name, "vkCmdPushConstants")) return (void *)vkCmdPushConstants_impl;
    if (vk_streq(name, "vkCmdCopyBuffer")) return (void *)vkCmdCopyBuffer_impl;
    if (vk_streq(name, "vkCmdDispatch")) return (void *)vkCmdDispatch_impl;
    if (vk_streq(name, "vkCmdPipelineBarrier")) return (void *)vkCmdPipelineBarrier_impl;
    if (vk_streq(name, "vkQueueSubmit")) return (void *)vkQueueSubmit_impl;
    if (vk_streq(name, "vkQueueWaitIdle")) return (void *)vkQueueWaitIdle_impl;
    if (vk_streq(name, "vkDeviceWaitIdle")) return (void *)vkWaitIdle_impl;
    if (vk_streq(name, "vkCreateFence")) return (void *)vkCreateFence_impl;
    if (vk_streq(name, "vkDestroyFence")) return (void *)vkDestroyDummy_impl;
    if (vk_streq(name, "vkWaitForFences")) return (void *)vkWaitForFences_impl;
    if (vk_streq(name, "vkResetFences")) return (void *)vkResetFences_impl;
    return NULL;
}

VK_EXPORT VkResult vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (pSupportedVersion && *pSupportedVersion > 5) *pSupportedVersion = 5;
    return VK_SUCCESS;
}

VK_EXPORT void *vk_icdGetInstanceProcAddr(void *instance, const char *pName) {
    (void)instance;
    if (vk_streq(pName, "vkGetInstanceProcAddr")) return (void *)vk_icdGetInstanceProcAddr;
    if (vk_streq(pName, "vkGetDeviceProcAddr")) return (void *)vk_icdGetInstanceProcAddr;
    return lookup_proc(pName);
}

VK_EXPORT void *vkGetInstanceProcAddr(void *instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}

VK_EXPORT void *vkGetDeviceProcAddr(void *device, const char *pName) {
    return vk_icdGetInstanceProcAddr(device, pName);
}
