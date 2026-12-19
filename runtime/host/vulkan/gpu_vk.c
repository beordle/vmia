#include "host/vulkan/gpu_vk.h"

#include "core/gpu/air_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
typedef HMODULE VmiaDlHandle;
static VmiaDlHandle vk_dlopen(const char *name) { return LoadLibraryA(name); }
static void *vk_dlsym(VmiaDlHandle h, const char *sym) { return (void *)(uintptr_t)GetProcAddress(h, sym); }
static void vk_dlclose(VmiaDlHandle h) { if (h) FreeLibrary(h); }
#else
#include <dlfcn.h>
typedef void *VmiaDlHandle;
static VmiaDlHandle vk_dlopen(const char *name) { return dlopen(name, RTLD_LAZY | RTLD_LOCAL); }
static void *vk_dlsym(VmiaDlHandle h, const char *sym) { return dlsym(h, sym); }
static void vk_dlclose(VmiaDlHandle h) { if (h) dlclose(h); }
#endif

// Minimal ABI-stable Vulkan 1.1 definitions (zero Vulkan SDK build dependency).
typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint64_t VkDeviceSize;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void *VkDevice;
typedef void *VkQueue;
typedef uint64_t VkShaderModule;

enum {
    VK_SUCCESS = 0,
    VK_STRUCTURE_TYPE_APPLICATION_INFO = 0,
    VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2,
    VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3,
    VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 16,
    VK_QUEUE_GRAPHICS_BIT = 0x1,
    VK_QUEUE_COMPUTE_BIT = 0x2,
};

typedef struct {
    uint32_t sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct {
    uint32_t queueFlags;
    uint32_t queueCount;
    uint32_t timestampValidBits;
    uint32_t minImageTransferGranularity[3];
} VkQueueFamilyProperties;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
    uint32_t queueCount;
    const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t queueCreateInfoCount;
    const VkDeviceQueueCreateInfo *pQueueCreateInfos;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
    const void *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    size_t codeSize;
    const uint32_t *pCode;
} VkShaderModuleCreateInfo;

typedef struct {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t rest[768];
} VkPhysicalDeviceProperties;

typedef void *(*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef void (*PFN_vkDestroyInstance)(VkInstance, const void *);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties *);
typedef void (*PFN_vkGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
typedef VkResult (*PFN_vkCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
typedef void (*PFN_vkDestroyDevice)(VkDevice, const void *);
typedef VkResult (*PFN_vkCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
typedef void (*PFN_vkDestroyShaderModule)(VkDevice, VkShaderModule, const void *);

typedef struct {
    VmiaDlHandle lib;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    uint32_t queue_family;
    char device_name[128];

    PFN_vkDestroyInstance destroy_instance;
    PFN_vkDestroyDevice destroy_device;
    PFN_vkCreateShaderModule create_shader_module;
    PFN_vkDestroyShaderModule destroy_shader_module;

    // Fallback soft GPU context for host-visible buffers/textures/submits while Vulkan pipelines expand.
    void *soft_ctx;
} VkGpuCtx;

typedef struct {
    AirMtlb mtlb;
    int has_mtlb;
} VkGpuLibrary;

typedef struct {
    AirSpirvModule spv;
    int has_spv;
    VkShaderModule shader_module;
} VkGpuFunction;

static VmiaDlHandle vk_open_runtime(void) {
#ifdef _WIN32
    return vk_dlopen("vulkan-1.dll");
#elif defined(__APPLE__)
    static const char *const kLibs[] = {
        "libMoltenVK.dylib",
        "libvulkan.1.dylib",
        "/usr/local/lib/libMoltenVK.dylib",
        "/opt/homebrew/lib/libMoltenVK.dylib",
    };
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        VmiaDlHandle h = vk_dlopen(kLibs[i]);
        if (h) return h;
    }
    return NULL;
#else
    static const char *const kLibs[] = {
        "libvulkan.so.1",
        "libvulkan.so",
    };
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        VmiaDlHandle h = vk_dlopen(kLibs[i]);
        if (h) return h;
    }
    return NULL;
#endif
}

static void *vk_context_create(void) {
    VmiaDlHandle lib = vk_open_runtime();
    if (!lib) return NULL;

    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)vk_dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) {
        vk_dlclose(lib);
        return NULL;
    }
    PFN_vkCreateInstance create_inst = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    if (!create_inst) {
        vk_dlclose(lib);
        return NULL;
    }

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vmia",
        .applicationVersion = 1,
        .pEngineName = "vmia-air-spirv",
        .engineVersion = 1,
        .apiVersion = (1u << 22) | (1u << 12), // Vulkan 1.1
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkInstance inst = NULL;
    if (create_inst(&ici, NULL, &inst) != VK_SUCCESS || !inst) {
        vk_dlclose(lib);
        return NULL;
    }

    PFN_vkDestroyInstance destroy_inst = (PFN_vkDestroyInstance)gipa(inst, "vkDestroyInstance");
    PFN_vkEnumeratePhysicalDevices enum_phys = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties get_props = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties get_qfp =
        (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkCreateDevice create_dev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkDestroyDevice destroy_dev = (PFN_vkDestroyDevice)gipa(inst, "vkDestroyDevice");
    PFN_vkCreateShaderModule create_sm = (PFN_vkCreateShaderModule)gipa(inst, "vkCreateShaderModule");
    PFN_vkDestroyShaderModule destroy_sm = (PFN_vkDestroyShaderModule)gipa(inst, "vkDestroyShaderModule");

    if (!enum_phys || !get_qfp || !create_dev || !create_sm || !destroy_sm) {
        if (destroy_inst) destroy_inst(inst, NULL);
        vk_dlclose(lib);
        return NULL;
    }

    uint32_t pcount = 0;
    if (enum_phys(inst, &pcount, NULL) != VK_SUCCESS || pcount == 0) {
        if (destroy_inst) destroy_inst(inst, NULL);
        vk_dlclose(lib);
        return NULL;
    }
    if (pcount > 16) pcount = 16;
    VkPhysicalDevice phys_list[16];
    if (enum_phys(inst, &pcount, phys_list) != VK_SUCCESS || pcount == 0) {
        if (destroy_inst) destroy_inst(inst, NULL);
        vk_dlclose(lib);
        return NULL;
    }

    VkPhysicalDevice chosen = phys_list[0];
    uint32_t qf_idx = 0;
    int found_q = 0;
    for (uint32_t d = 0; d < pcount && !found_q; ++d) {
        uint32_t qc = 0;
        get_qfp(phys_list[d], &qc, NULL);
        if (qc == 0) continue;
        if (qc > 16) qc = 16;
        VkQueueFamilyProperties qprops[16];
        get_qfp(phys_list[d], &qc, qprops);
        for (uint32_t q = 0; q < qc; ++q) {
            if ((qprops[q].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0) {
                chosen = phys_list[d];
                qf_idx = q;
                found_q = 1;
                break;
            }
        }
    }
    if (!found_q) {
        if (destroy_inst) destroy_inst(inst, NULL);
        vk_dlclose(lib);
        return NULL;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qf_idx,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    VkDevice dev = NULL;
    if (create_dev(chosen, &dci, NULL, &dev) != VK_SUCCESS || !dev) {
        if (destroy_inst) destroy_inst(inst, NULL);
        vk_dlclose(lib);
        return NULL;
    }

    VkGpuCtx *c = calloc(1, sizeof(*c));
    if (!c) {
        if (destroy_dev) destroy_dev(dev, NULL);
        if (destroy_inst) destroy_inst(inst, NULL);
        vk_dlclose(lib);
        return NULL;
    }
    c->lib = lib;
    c->instance = inst;
    c->phys = chosen;
    c->device = dev;
    c->queue_family = qf_idx;
    c->destroy_instance = destroy_inst;
    c->destroy_device = destroy_dev;
    c->create_shader_module = create_sm;
    c->destroy_shader_module = destroy_sm;
    c->soft_ctx = kernel_gpu_soft_backend.context_create();

    snprintf(c->device_name, sizeof(c->device_name), "VMIA Vulkan (AIR->SPIR-V)");
    if (get_props) {
        VkPhysicalDeviceProperties props;
        memset(&props, 0, sizeof(props));
        get_props(chosen, &props);
        if (props.deviceName[0]) {
            snprintf(c->device_name, sizeof(c->device_name), "VMIA Vulkan (%s)", props.deviceName);
        }
    }
    return c;
}

static void vk_context_destroy(void *ctx) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    if (!c) return;
    if (c->soft_ctx) kernel_gpu_soft_backend.context_destroy(c->soft_ctx);
    if (c->device && c->destroy_device) c->destroy_device(c->device, NULL);
    if (c->instance && c->destroy_instance) c->destroy_instance(c->instance, NULL);
    vk_dlclose(c->lib);
    free(c);
}

static void vk_get_caps(void *ctx, VmiaGpuCaps *caps) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    kernel_gpu_soft_backend.get_caps(c ? c->soft_ctx : NULL, caps);
    if (caps && c) {
        snprintf(caps->name, sizeof(caps->name), "%s", c->device_name);
    }
}

static void *vk_library_create(void *ctx, const void *data, size_t size, int is_source) {
    (void)ctx;
    VkGpuLibrary *lib = calloc(1, sizeof(*lib));
    if (!lib) return NULL;
    if (!is_source && data && size >= 0x58) {
        if (air_mtlb_parse(&lib->mtlb, data, size, 1) == 0) {
            lib->has_mtlb = 1;
        }
    }
    return lib;
}

static void *vk_library_create_opts(void *ctx, const void *data, size_t size, int is_source,
                                    uint32_t language_version, uint32_t compile_flags) {
    (void)language_version;
    (void)compile_flags;
    return vk_library_create(ctx, data, size, is_source);
}

static int vk_library_get_functions(void *ctx, void *lib_obj, char *out_buf, size_t out_cap, size_t *out_len) {
    (void)ctx;
    VkGpuLibrary *lib = (VkGpuLibrary *)lib_obj;
    if (!lib || !lib->has_mtlb || !out_buf || out_cap == 0) {
        if (out_len) *out_len = 0;
        return 0;
    }
    size_t pos = 0;
    for (size_t i = 0; i < lib->mtlb.func_count; ++i) {
        const char *name = lib->mtlb.funcs[i].name;
        if (!name) continue;
        size_t nlen = strlen(name);
        if (pos + nlen + 1 > out_cap) break;
        memcpy(out_buf + pos, name, nlen + 1);
        pos += nlen + 1;
    }
    if (out_len) *out_len = pos;
    return 0;
}

static uint32_t vk_get_function_type(void *ctx, void *lib_obj, const char *name) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuLibrary *lib = (VkGpuLibrary *)lib_obj;
    if (lib && lib->has_mtlb && name) {
        const AirMtlbFunction *fn = air_mtlb_find(&lib->mtlb, name);
        if (fn) {
            if (fn->type == AIR_FUNC_VERTEX) return 1u;
            if (fn->type == AIR_FUNC_FRAGMENT) return 2u;
            if (fn->type == AIR_FUNC_KERNEL) return 3u;
            if (fn->type == AIR_FUNC_VISIBLE) return 5u;
        }
    }
    return kernel_gpu_soft_backend.get_function_type(c ? c->soft_ctx : NULL, NULL, name);
}

static void *vk_function_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuFunctionDesc *desc,
                                size_t desc_bytes, uint32_t *out_func_type) {
    (void)desc_bytes;
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuLibrary *lib = (gctx && desc)
                            ? (VkGpuLibrary *)kernel_gpu_lookup(gctx, desc->library, VMIA_GPU_OBJ_LIBRARY)
                            : NULL;
    VkGpuFunction *fn = calloc(1, sizeof(*fn));
    if (!fn) return NULL;
    if (out_func_type) *out_func_type = vk_get_function_type(ctx, lib, desc ? desc->name : NULL);
    if (lib && lib->has_mtlb && desc && desc->name[0]) {
        if (air_mtlb_translate_to_spirv(&lib->mtlb, desc->name, &fn->spv) == 0 &&
            air_spirv_validate_basic(fn->spv.words, fn->spv.word_count) == 0) {
            fn->has_spv = 1;
            if (c && c->device && c->create_shader_module) {
                VkShaderModuleCreateInfo smci = {
                    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                    .codeSize = fn->spv.word_count * sizeof(uint32_t),
                    .pCode = fn->spv.words,
                };
                (void)c->create_shader_module(c->device, &smci, NULL, &fn->shader_module);
            }
        }
    }
    return fn;
}

static void vk_object_destroy(void *ctx, uint32_t kind, void *backend_obj) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    if (!backend_obj) return;
    if (kind == VMIA_GPU_OBJ_LIBRARY) {
        VkGpuLibrary *lib = (VkGpuLibrary *)backend_obj;
        if (lib->has_mtlb) air_mtlb_destroy(&lib->mtlb);
        free(lib);
        return;
    }
    if (kind == VMIA_GPU_OBJ_FUNCTION) {
        VkGpuFunction *fn = (VkGpuFunction *)backend_obj;
        if (fn->shader_module && c && c->device && c->destroy_shader_module) {
            c->destroy_shader_module(c->device, fn->shader_module, NULL);
        }
        if (fn->has_spv) air_spirv_destroy(&fn->spv);
        free(fn);
        return;
    }
    kernel_gpu_soft_backend.object_destroy(c ? c->soft_ctx : NULL, kind, backend_obj);
}

static void *vk_buffer_create(void *ctx, void *va, uint64_t len, uint32_t opts) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.buffer_create(c ? c->soft_ctx : NULL, va, len, opts);
}

static void *vk_texture_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *d, void *va) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.texture_create(c ? c->soft_ctx : NULL, gctx, d, va);
}

static void *vk_render_pipeline_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuRenderPipelineDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.render_pipeline_create(c ? c->soft_ctx : NULL, gctx, d);
}

static void *vk_tile_pipeline_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTilePipelineDesc *d,
                                     VmiaGpuPipelineInfo *info) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.tile_pipeline_create(c ? c->soft_ctx : NULL, gctx, d, info);
}

static void *vk_compute_pipeline_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuComputePipelineDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.compute_pipeline_create(c ? c->soft_ctx : NULL, gctx, d);
}

static void vk_pipeline_get_info(void *ctx, uint32_t kind, void *pso, VmiaGpuPipelineInfo *info) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    kernel_gpu_soft_backend.pipeline_get_info(c ? c->soft_ctx : NULL, kind, pso, info);
}

static void *vk_sampler_create(void *ctx, const VmiaGpuSamplerDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.sampler_create(c ? c->soft_ctx : NULL, d);
}

static void *vk_depth_stencil_create(void *ctx, const VmiaGpuDepthStencilDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.depth_stencil_create(c ? c->soft_ctx : NULL, d);
}

static void *vk_fence_create(void *ctx) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.fence_create(c ? c->soft_ctx : NULL);
}

static void *vk_event_create(void *ctx, int is_shared) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.event_create(c ? c->soft_ctx : NULL, is_shared);
}

static int vk_event_op(void *ctx, void *ev, uint32_t op, uint64_t val, uint64_t tmo, uint64_t *out) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.event_op(c ? c->soft_ctx : NULL, ev, op, val, tmo, out);
}

static void *vk_vft_create(void *ctx, const KernelGpuContext *gctx, uint32_t pso, uint32_t kind, uint32_t cnt) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.vft_create(c ? c->soft_ctx : NULL, gctx, pso, kind, cnt);
}

static void *vk_func_handle_get(void *ctx, const KernelGpuContext *gctx, uint32_t pso, uint32_t kind, uint32_t fn) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.func_handle_get(c ? c->soft_ctx : NULL, gctx, pso, kind, fn);
}

static int vk_vft_set_func(void *ctx, const KernelGpuContext *gctx, uint32_t vft, uint32_t fh, uint32_t idx) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.vft_set_func(c ? c->soft_ctx : NULL, gctx, vft, fh, idx);
}

static void *vk_icb_create(void *ctx, const VmiaGpuIcbDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.icb_create(c ? c->soft_ctx : NULL, d);
}

static int vk_submit(void *ctx, const KernelGpuContext *gctx, const void *cmd, size_t len, uint64_t *fence) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.submit(c ? c->soft_ctx : NULL, gctx, cmd, len, fence);
}

static int vk_wait_fence(void *ctx, uint64_t fence) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.wait_fence(c ? c->soft_ctx : NULL, fence);
}

static int vk_texture_upload(void *ctx, void *tex, const VmiaGpuTexUploadDesc *d, const void *px) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.texture_upload(c ? c->soft_ctx : NULL, tex, d, px);
}

static int vk_texture_read(void *ctx, void *tex, const VmiaGpuTexUploadDesc *d, void *out) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.texture_read(c ? c->soft_ctx : NULL, tex, d, out);
}

const KernelGpuBackend kernel_gpu_vulkan_backend = {
    .name = "vulkan-air-spirv",
    .context_create = vk_context_create,
    .context_destroy = vk_context_destroy,
    .get_caps = vk_get_caps,
    .buffer_create = vk_buffer_create,
    .texture_create = vk_texture_create,
    .library_create = vk_library_create,
    .library_create_opts = vk_library_create_opts,
    .library_get_functions = vk_library_get_functions,
    .get_function_type = vk_get_function_type,
    .function_create = vk_function_create,
    .render_pipeline_create = vk_render_pipeline_create,
    .tile_pipeline_create = vk_tile_pipeline_create,
    .compute_pipeline_create = vk_compute_pipeline_create,
    .pipeline_get_info = vk_pipeline_get_info,
    .sampler_create = vk_sampler_create,
    .depth_stencil_create = vk_depth_stencil_create,
    .fence_create = vk_fence_create,
    .event_create = vk_event_create,
    .event_op = vk_event_op,
    .vft_create = vk_vft_create,
    .func_handle_get = vk_func_handle_get,
    .vft_set_func = vk_vft_set_func,
    .icb_create = vk_icb_create,
    .object_destroy = vk_object_destroy,
    .submit = vk_submit,
    .wait_fence = vk_wait_fence,
    .texture_upload = vk_texture_upload,
    .texture_read = vk_texture_read,
};

const KernelGpuBackend *kernel_gpu_vulkan_backend_probe(void) {
    void *ctx = vk_context_create();
    if (!ctx) return NULL;
    vk_context_destroy(ctx);
    return &kernel_gpu_vulkan_backend;
}
