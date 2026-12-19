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
typedef void *VkCommandBuffer;
typedef uint64_t VkShaderModule;
typedef uint64_t VkCommandPool;
typedef uint64_t VkDescriptorSetLayout;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkRenderPass;
typedef uint64_t VkPipeline;
typedef uint64_t VkPipelineCache;
typedef uint64_t VkFence;

enum {
    VK_SUCCESS = 0,
    VK_STRUCTURE_TYPE_APPLICATION_INFO = 0,
    VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2,
    VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3,
    VK_STRUCTURE_TYPE_SUBMIT_INFO = 4,
    VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 16,
    VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 18,
    VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO = 19,
    VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO = 20,
    VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO = 22,
    VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO = 23,
    VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO = 24,
    VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO = 26,
    VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO = 27,
    VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO = 28,
    VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO = 29,
    VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 30,
    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32,
    VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO = 38,
    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42,
    VK_QUEUE_GRAPHICS_BIT = 0x1,
    VK_QUEUE_COMPUTE_BIT = 0x2,
    VK_SHADER_STAGE_VERTEX_BIT = 0x1,
    VK_SHADER_STAGE_FRAGMENT_BIT = 0x10,
    VK_SHADER_STAGE_COMPUTE_BIT = 0x20,
    VK_PIPELINE_BIND_POINT_GRAPHICS = 0,
    VK_PIPELINE_BIND_POINT_COMPUTE = 1,
    VK_FORMAT_B8G8R8A8_UNORM = 44,
    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL = 2,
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
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkCommandPool commandPool;
    uint32_t level;
    uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    const void *pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    uint32_t waitSemaphoreCount;
    const uint64_t *pWaitSemaphores;
    const uint32_t *pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const uint64_t *pSignalSemaphores;
} VkSubmitInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t setLayoutCount;
    const VkDescriptorSetLayout *pSetLayouts;
    uint32_t pushConstantRangeCount;
    const void *pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t stage;
    VkShaderModule module;
    const char *pName;
    const void *pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkPipelineShaderStageCreateInfo stage;
    VkPipelineLayout layout;
    VkPipeline basePipelineHandle;
    int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t vertexBindingDescriptionCount;
    const void *pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount;
    const void *pVertexAttributeDescriptions;
} VkPipelineVertexInputStateCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t topology;
    uint32_t primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;

typedef struct {
    float x, y, width, height, minDepth, maxDepth;
} VkViewport;

typedef struct {
    int32_t x, y;
    uint32_t width, height;
} VkRect2D;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t viewportCount;
    const VkViewport *pViewports;
    uint32_t scissorCount;
    const VkRect2D *pScissors;
} VkPipelineViewportStateCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t depthClampEnable;
    uint32_t rasterizerDiscardEnable;
    uint32_t polygonMode;
    uint32_t cullMode;
    uint32_t frontFace;
    uint32_t depthBiasEnable;
    float depthBiasConstantFactor;
    float depthBiasClamp;
    float depthBiasSlopeFactor;
    float lineWidth;
} VkPipelineRasterizationStateCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t rasterizationSamples;
    uint32_t sampleShadingEnable;
    float minSampleShading;
    const uint32_t *pSampleMask;
    uint32_t alphaToCoverageEnable;
    uint32_t alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;

typedef struct {
    uint32_t blendEnable;
    uint32_t srcColorBlendFactor;
    uint32_t dstColorBlendFactor;
    uint32_t colorBlendOp;
    uint32_t srcAlphaBlendFactor;
    uint32_t dstAlphaBlendFactor;
    uint32_t alphaBlendOp;
    uint32_t colorWriteMask;
} VkPipelineColorBlendAttachmentState;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t logicOpEnable;
    uint32_t logicOp;
    uint32_t attachmentCount;
    const VkPipelineColorBlendAttachmentState *pAttachments;
    float blendConstants[4];
} VkPipelineColorBlendStateCreateInfo;

typedef struct {
    uint32_t flags;
    uint32_t format;
    uint32_t samples;
    uint32_t loadOp;
    uint32_t storeOp;
    uint32_t stencilLoadOp;
    uint32_t stencilStoreOp;
    uint32_t initialLayout;
    uint32_t finalLayout;
} VkAttachmentDescription;

typedef struct {
    uint32_t attachment;
    uint32_t layout;
} VkAttachmentReference;

typedef struct {
    uint32_t flags;
    uint32_t pipelineBindPoint;
    uint32_t inputAttachmentCount;
    const VkAttachmentReference *pInputAttachments;
    uint32_t colorAttachmentCount;
    const VkAttachmentReference *pColorAttachments;
    const VkAttachmentReference *pResolveAttachments;
    const VkAttachmentReference *pDepthStencilAttachment;
    uint32_t preserveAttachmentCount;
    const uint32_t *pPreserveAttachments;
} VkSubpassDescription;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t attachmentCount;
    const VkAttachmentDescription *pAttachments;
    uint32_t subpassCount;
    const VkSubpassDescription *pSubpasses;
    uint32_t dependencyCount;
    const void *pDependencies;
} VkRenderPassCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t stageCount;
    const VkPipelineShaderStageCreateInfo *pStages;
    const VkPipelineVertexInputStateCreateInfo *pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo *pInputAssemblyState;
    const void *pTessellationState;
    const VkPipelineViewportStateCreateInfo *pViewportState;
    const VkPipelineRasterizationStateCreateInfo *pRasterizationState;
    const VkPipelineMultisampleStateCreateInfo *pMultisampleState;
    const void *pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo *pColorBlendState;
    const void *pDynamicState;
    VkPipelineLayout layout;
    VkRenderPass renderPass;
    uint32_t subpass;
    VkPipeline basePipelineHandle;
    int32_t basePipelineIndex;
} VkGraphicsPipelineCreateInfo;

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
typedef void (*PFN_vkGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
typedef VkResult (*PFN_vkCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
typedef void (*PFN_vkDestroyCommandPool)(VkDevice, VkCommandPool, const void *);
typedef VkResult (*PFN_vkAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
typedef void (*PFN_vkFreeCommandBuffers)(VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer *);
typedef VkResult (*PFN_vkBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
typedef VkResult (*PFN_vkEndCommandBuffer)(VkCommandBuffer);
typedef VkResult (*PFN_vkCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *, VkPipelineLayout *);
typedef void (*PFN_vkDestroyPipelineLayout)(VkDevice, VkPipelineLayout, const void *);
typedef VkResult (*PFN_vkCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo *, const void *, VkRenderPass *);
typedef void (*PFN_vkDestroyRenderPass)(VkDevice, VkRenderPass, const void *);
typedef VkResult (*PFN_vkCreateGraphicsPipelines)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo *, const void *, VkPipeline *);
typedef VkResult (*PFN_vkCreateComputePipelines)(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo *, const void *, VkPipeline *);
typedef void (*PFN_vkDestroyPipeline)(VkDevice, VkPipeline, const void *);
typedef void (*PFN_vkCmdBindPipeline)(VkCommandBuffer, uint32_t, VkPipeline);
typedef void (*PFN_vkCmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (*PFN_vkQueueWaitIdle)(VkQueue);

typedef struct {
    VmiaDlHandle lib;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    VkCommandPool cmd_pool;
    VkPipelineLayout empty_layout;
    VkRenderPass default_rp;
    uint32_t queue_family;
    char device_name[128];

    PFN_vkDestroyInstance destroy_instance;
    PFN_vkDestroyDevice destroy_device;
    PFN_vkCreateShaderModule create_shader_module;
    PFN_vkDestroyShaderModule destroy_shader_module;
    PFN_vkDestroyCommandPool destroy_cmd_pool;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs;
    PFN_vkFreeCommandBuffers free_cmd_bufs;
    PFN_vkBeginCommandBuffer begin_cmd;
    PFN_vkEndCommandBuffer end_cmd;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout;
    PFN_vkDestroyRenderPass destroy_render_pass;
    PFN_vkCreateGraphicsPipelines create_gfx_pipelines;
    PFN_vkCreateComputePipelines create_comp_pipelines;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCmdBindPipeline cmd_bind_pipeline;
    PFN_vkCmdDispatch cmd_dispatch;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkQueueWaitIdle queue_wait_idle;

    // Fallback soft GPU context for host-visible buffers/textures/submits.
    void *soft_ctx;
} VkGpuCtx;

typedef struct {
    VkPipeline pipeline;
} VkGpuPipeline;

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
    c->destroy_cmd_pool = (PFN_vkDestroyCommandPool)gipa(inst, "vkDestroyCommandPool");
    c->alloc_cmd_bufs = (PFN_vkAllocateCommandBuffers)gipa(inst, "vkAllocateCommandBuffers");
    c->free_cmd_bufs = (PFN_vkFreeCommandBuffers)gipa(inst, "vkFreeCommandBuffers");
    c->begin_cmd = (PFN_vkBeginCommandBuffer)gipa(inst, "vkBeginCommandBuffer");
    c->end_cmd = (PFN_vkEndCommandBuffer)gipa(inst, "vkEndCommandBuffer");
    c->destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout)gipa(inst, "vkDestroyPipelineLayout");
    c->destroy_render_pass = (PFN_vkDestroyRenderPass)gipa(inst, "vkDestroyRenderPass");
    c->create_gfx_pipelines = (PFN_vkCreateGraphicsPipelines)gipa(inst, "vkCreateGraphicsPipelines");
    c->create_comp_pipelines = (PFN_vkCreateComputePipelines)gipa(inst, "vkCreateComputePipelines");
    c->destroy_pipeline = (PFN_vkDestroyPipeline)gipa(inst, "vkDestroyPipeline");
    c->cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gipa(inst, "vkCmdBindPipeline");
    c->cmd_dispatch = (PFN_vkCmdDispatch)gipa(inst, "vkCmdDispatch");
    c->queue_submit = (PFN_vkQueueSubmit)gipa(inst, "vkQueueSubmit");
    c->queue_wait_idle = (PFN_vkQueueWaitIdle)gipa(inst, "vkQueueWaitIdle");

    PFN_vkGetDeviceQueue get_q = (PFN_vkGetDeviceQueue)gipa(inst, "vkGetDeviceQueue");
    if (get_q) get_q(dev, qf_idx, 0, &c->queue);

    PFN_vkCreateCommandPool create_cp = (PFN_vkCreateCommandPool)gipa(inst, "vkCreateCommandPool");
    if (create_cp) {
        VkCommandPoolCreateInfo cpci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = 0x2, // VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT
            .queueFamilyIndex = qf_idx,
        };
        (void)create_cp(dev, &cpci, NULL, &c->cmd_pool);
    }

    PFN_vkCreatePipelineLayout create_pl = (PFN_vkCreatePipelineLayout)gipa(inst, "vkCreatePipelineLayout");
    if (create_pl) {
        VkPipelineLayoutCreateInfo plci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        (void)create_pl(dev, &plci, NULL, &c->empty_layout);
    }

    PFN_vkCreateRenderPass create_rp = (PFN_vkCreateRenderPass)gipa(inst, "vkCreateRenderPass");
    if (create_rp) {
        VkAttachmentDescription color_att = {
            .format = VK_FORMAT_B8G8R8A8_UNORM,
            .samples = 1,
            .loadOp = 1,  // CLEAR
            .storeOp = 0, // STORE
            .stencilLoadOp = 2,
            .stencilStoreOp = 1,
            .initialLayout = 0,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        VkAttachmentReference color_ref = {
            .attachment = 0,
            .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        VkSubpassDescription subpass = {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color_ref,
        };
        VkRenderPassCreateInfo rpci = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &color_att,
            .subpassCount = 1,
            .pSubpasses = &subpass,
        };
        (void)create_rp(dev, &rpci, NULL, &c->default_rp);
    }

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
    if (c->default_rp && c->device && c->destroy_render_pass) c->destroy_render_pass(c->device, c->default_rp, NULL);
    if (c->empty_layout && c->device && c->destroy_pipeline_layout)
        c->destroy_pipeline_layout(c->device, c->empty_layout, NULL);
    if (c->cmd_pool && c->device && c->destroy_cmd_pool) c->destroy_cmd_pool(c->device, c->cmd_pool, NULL);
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
    if (kind == VMIA_GPU_OBJ_RENDER_PIPELINE || kind == VMIA_GPU_OBJ_COMPUTE_PIPELINE) {
        VkGpuPipeline *pso = (VkGpuPipeline *)backend_obj;
        if (pso->pipeline && c && c->device && c->destroy_pipeline) {
            c->destroy_pipeline(c->device, pso->pipeline, NULL);
        }
        free(pso);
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
    VkGpuPipeline *pso = calloc(1, sizeof(*pso));
    if (!pso) return NULL;
    if (c && c->device && c->create_gfx_pipelines && c->empty_layout && c->default_rp && gctx && d) {
        VkGpuFunction *vfn = d->vertex_function_handle
                                 ? (VkGpuFunction *)kernel_gpu_lookup(gctx, d->vertex_function_handle, VMIA_GPU_OBJ_FUNCTION)
                                 : NULL;
        VkGpuFunction *ffn = d->fragment_function_handle
                                 ? (VkGpuFunction *)kernel_gpu_lookup(gctx, d->fragment_function_handle, VMIA_GPU_OBJ_FUNCTION)
                                 : NULL;
        if (vfn && vfn->shader_module && ffn && ffn->shader_module) {
            VkPipelineShaderStageCreateInfo stages[2] = {
                {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 .stage = VK_SHADER_STAGE_VERTEX_BIT,
                 .module = vfn->shader_module,
                 .pName = vfn->spv.entry_name[0] ? vfn->spv.entry_name : "main"},
                {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                 .module = ffn->shader_module,
                 .pName = ffn->spv.entry_name[0] ? ffn->spv.entry_name : "main"},
            };
            VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
            VkPipelineInputAssemblyStateCreateInfo ia = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                .topology = 3, // TRIANGLE_LIST
            };
            VkViewport vp = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
            VkRect2D sc = {0, 0, 1, 1};
            VkPipelineViewportStateCreateInfo vps = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                .viewportCount = 1,
                .pViewports = &vp,
                .scissorCount = 1,
                .pScissors = &sc,
            };
            VkPipelineRasterizationStateCreateInfo rs = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                .lineWidth = 1.0f,
            };
            VkPipelineMultisampleStateCreateInfo ms = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                .rasterizationSamples = 1,
            };
            VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xFu};
            VkPipelineColorBlendStateCreateInfo cb = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .attachmentCount = 1,
                .pAttachments = &cba,
            };
            VkGraphicsPipelineCreateInfo gpci = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .stageCount = 2,
                .pStages = stages,
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vps,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pColorBlendState = &cb,
                .layout = c->empty_layout,
                .renderPass = c->default_rp,
                .basePipelineIndex = -1,
            };
            (void)c->create_gfx_pipelines(c->device, 0, 1, &gpci, NULL, &pso->pipeline);
        }
    }
    return pso;
}

static void *vk_tile_pipeline_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTilePipelineDesc *d,
                                     VmiaGpuPipelineInfo *info) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.tile_pipeline_create(c ? c->soft_ctx : NULL, gctx, d, info);
}

static void *vk_compute_pipeline_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuComputePipelineDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuPipeline *pso = calloc(1, sizeof(*pso));
    if (!pso) return NULL;
    if (c && c->device && c->create_comp_pipelines && c->empty_layout && gctx && d && d->function_handle) {
        VkGpuFunction *cfn = (VkGpuFunction *)kernel_gpu_lookup(gctx, d->function_handle, VMIA_GPU_OBJ_FUNCTION);
        if (cfn && cfn->shader_module) {
            VkComputePipelineCreateInfo cpci = {
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = cfn->shader_module,
                    .pName = cfn->spv.entry_name[0] ? cfn->spv.entry_name : "main",
                },
                .layout = c->empty_layout,
                .basePipelineIndex = -1,
            };
            (void)c->create_comp_pipelines(c->device, 0, 1, &cpci, NULL, &pso->pipeline);
        }
    }
    return pso;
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
    // Execute any bound real Vulkan compute pipelines on the host VkQueue if available.
    if (c && c->device && c->queue && c->cmd_pool && c->alloc_cmd_bufs && c->begin_cmd && c->end_cmd &&
        c->cmd_bind_pipeline && c->cmd_dispatch && c->queue_submit && c->queue_wait_idle && cmd && len >= sizeof(VmiaGpuCmdHeader)) {
        const uint8_t *p = (const uint8_t *)cmd;
        const uint8_t *end = p + len;
        VkPipeline cur_comp = 0;
        VkCommandBuffer cb = NULL;
        while (p + sizeof(VmiaGpuCmdHeader) <= end) {
            VmiaGpuCmdHeader hdr;
            memcpy(&hdr, p, sizeof(hdr));
            if (hdr.size < sizeof(VmiaGpuCmdHeader) || hdr.size > (size_t)(end - p)) break;
            if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_PIPELINE && hdr.size >= sizeof(VmiaGpuCmdHeader) + 4 && gctx) {
                uint32_t handle = 0;
                memcpy(&handle, p + sizeof(VmiaGpuCmdHeader), 4);
                VkGpuPipeline *pso = (VkGpuPipeline *)kernel_gpu_lookup(gctx, handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE);
                cur_comp = pso ? pso->pipeline : 0;
            } else if (hdr.op == VMIA_GPU_CMD_DISPATCH_THREADGROUPS && cur_comp && hdr.size >= sizeof(VmiaGpuCmdDispatch)) {
                VmiaGpuCmdDispatch d;
                memcpy(&d, p, sizeof(d));
                if (!cb) {
                    VkCommandBufferAllocateInfo cbai = {
                        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                        .commandPool = c->cmd_pool,
                        .level = 0,
                        .commandBufferCount = 1,
                    };
                    if (c->alloc_cmd_bufs(c->device, &cbai, &cb) == VK_SUCCESS && cb) {
                        VkCommandBufferBeginInfo bi = {
                            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                            .flags = 0x1, // ONE_TIME_SUBMIT
                        };
                        (void)c->begin_cmd(cb, &bi);
                    }
                }
                if (cb) {
                    c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cur_comp);
                    c->cmd_dispatch(cb, d.gx ? d.gx : 1, d.gy ? d.gy : 1, d.gz ? d.gz : 1);
                }
            }
            p += hdr.size;
        }
        if (cb) {
            (void)c->end_cmd(cb);
            VkSubmitInfo si = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1,
                .pCommandBuffers = &cb,
            };
            if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) {
                (void)c->queue_wait_idle(c->queue);
            }
            if (c->free_cmd_bufs) c->free_cmd_bufs(c->device, c->cmd_pool, 1, &cb);
        }
    }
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
