#include "host/vulkan/gpu_vk.h"
#include "host/vulkan/air_llvm.h"

#include "core/gpu/air_spirv.h"

#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <time.h>
static int64_t vk_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}
#else
static int64_t vk_now_ns(void) { return 0; }
#endif
static _Thread_local int64_t g_vk_perf_h2d_ns, g_vk_perf_ios_ns, g_vk_perf_desc_ns;
static _Thread_local uint64_t g_vk_perf_h2d_bytes;
static _Thread_local uint32_t g_vk_perf_desc_nw;

#ifdef _WIN32
#include <windows.h>
typedef HMODULE VmiaDlHandle;
static VmiaDlHandle vk_dlopen(const char *name) { return LoadLibraryA(name); }
static void *vk_dlsym(VmiaDlHandle h, const char *sym) { return (void *)(uintptr_t)GetProcAddress(h, sym); }
static void vk_dlclose(VmiaDlHandle h) { if (h) FreeLibrary(h); }
#else
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
typedef void *VmiaDlHandle;
static VmiaDlHandle vk_dlopen(const char *name) { return dlopen(name, RTLD_LAZY | RTLD_GLOBAL); }
static void *vk_dlsym(VmiaDlHandle h, const char *sym) { return dlsym(h, sym); }
#if !defined(__APPLE__)
static VmiaDlHandle g_vk_sws_handle = NULL;
#endif
static void vk_dlclose(VmiaDlHandle h) {
    if (!h) return;
#if !defined(__APPLE__)
    if (h == g_vk_sws_handle) return; // keep SwiftShader loaded across probe() -> worker sandbox/chroot
#endif
    dlclose(h);
}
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
typedef uint64_t VkDescriptorPool;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkRenderPass;
typedef uint64_t VkPipeline;
typedef uint64_t VkPipelineCache;
typedef uint64_t VkFence;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkBuffer;
typedef uint64_t VkImage;
typedef uint64_t VkImageView;
typedef uint64_t VkSampler;
typedef uint64_t VkFramebuffer;

enum {
    VK_SUCCESS = 0,
    VK_STRUCTURE_TYPE_APPLICATION_INFO = 0,
    VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2,
    VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3,
    VK_STRUCTURE_TYPE_SUBMIT_INFO = 4,
    VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5,
    VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12,
    VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO = 14,
    VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO = 15,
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
    VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO = 31,
    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32,
    VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO = 33,
    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO = 34,
    VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET = 35,
    VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO = 37,
    VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO = 38,
    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42,
    VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO = 43,
    VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER = 45,
    VK_STRUCTURE_TYPE_MEMORY_BARRIER = 46,
    VK_QUEUE_GRAPHICS_BIT = 0x1,
    VK_QUEUE_COMPUTE_BIT = 0x2,
    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x1,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x2,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x4,
    VK_MEMORY_PROPERTY_HOST_CACHED_BIT = 0x8,
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 0x1,
    VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x2,
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT = 0x10,
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x20,
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT = 0x40,
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 0x80,
    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT = 0x100,
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 0x1,
    VK_IMAGE_USAGE_TRANSFER_DST_BIT = 0x2,
    VK_IMAGE_USAGE_SAMPLED_BIT = 0x4,
    VK_IMAGE_USAGE_STORAGE_BIT = 0x8,
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 0x10,
    VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT = 0x80,
    VK_IMAGE_ASPECT_COLOR_BIT = 0x1,
    VK_IMAGE_LAYOUT_UNDEFINED = 0,
    VK_IMAGE_LAYOUT_GENERAL = 1,
    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL = 2,
    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL = 5,
    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL = 6,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL = 7,
    VK_ACCESS_INPUT_ATTACHMENT_READ_BIT = 0x10,
    VK_ACCESS_SHADER_READ_BIT = 0x20,
    VK_ACCESS_TRANSFER_WRITE_BIT = 0x1000,
    VK_DEPENDENCY_BY_REGION_BIT = 0x1,
    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT = 0x1,
    VK_PIPELINE_STAGE_VERTEX_SHADER_BIT = 0x08,
    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT = 0x80,
    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT = 0x800,
    VK_FORMAT_R8_UNORM = 9,
    VK_FORMAT_R16G16_SFLOAT = 83,
    VK_FORMAT_R16G16B16A16_SFLOAT = 97,
    VK_FORMAT_R32_SFLOAT = 100,
    VK_FORMAT_R32G32_SFLOAT = 103,
    VK_FORMAT_R32G32B32_SFLOAT = 106,
    VK_FORMAT_R32G32B32A32_SFLOAT = 109,
    VK_DESCRIPTOR_TYPE_SAMPLER = 0,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE = 2,
    VK_DESCRIPTOR_TYPE_STORAGE_IMAGE = 3,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 7,
    VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT = 10,
    VK_SHADER_STAGE_VERTEX_BIT = 0x1,
    VK_SHADER_STAGE_FRAGMENT_BIT = 0x10,
    VK_SHADER_STAGE_COMPUTE_BIT = 0x20,
    VK_SHADER_STAGE_ALL = 0x7FFFFFFF,
    VK_PIPELINE_BIND_POINT_GRAPHICS = 0,
    VK_PIPELINE_BIND_POINT_COMPUTE = 1,
    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT = 0x400,
    VK_PIPELINE_STAGE_TRANSFER_BIT = 0x1000,
    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT = 0x10000,
    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT = 0x80,
    VK_ACCESS_SHADER_WRITE_BIT = 0x40,
    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT = 0x100,
    VK_ACCESS_TRANSFER_READ_BIT = 0x800,
    VK_DYNAMIC_STATE_VIEWPORT = 0,
    VK_DYNAMIC_STATE_SCISSOR = 1,
    VK_FORMAT_R8G8B8A8_UNORM = 37,
    VK_FORMAT_B8G8R8A8_UNORM = 44,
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
    VkFlags usage;
} VkImageViewUsageCreateInfo;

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
    uint32_t binding;
    uint32_t stride;
    uint32_t inputRate;
} VkVertexInputBindingDescription;

typedef struct {
    uint32_t location;
    uint32_t binding;
    uint32_t format;
    uint32_t offset;
} VkVertexInputAttributeDescription;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t vertexBindingDescriptionCount;
    const VkVertexInputBindingDescription *pVertexBindingDescriptions;
    uint32_t vertexAttributeDescriptionCount;
    const VkVertexInputAttributeDescription *pVertexAttributeDescriptions;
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
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
} VkMemoryBarrier;

typedef struct {
    uint32_t srcSubpass;
    uint32_t dstSubpass;
    VkFlags srcStageMask;
    VkFlags dstStageMask;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
    VkFlags dependencyFlags;
} VkSubpassDependency;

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
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t dynamicStateCount;
    const uint32_t *pDynamicStates;
} VkPipelineDynamicStateCreateInfo;

typedef struct {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t memoryTypeBits;
} VkMemoryRequirements;

typedef struct {
    uint32_t propertyFlags;
    uint32_t heapIndex;
} VkMemoryType;

typedef struct {
    VkDeviceSize size;
    uint32_t flags;
} VkMemoryHeap;

typedef struct {
    uint32_t memoryTypeCount;
    VkMemoryType memoryTypes[32];
    uint32_t memoryHeapCount;
    VkMemoryHeap memoryHeaps[16];
} VkPhysicalDeviceMemoryProperties;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkDeviceSize allocationSize;
    uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkDeviceSize size;
    uint32_t usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct {
    uint32_t width, height, depth;
} VkExtent3D;

typedef struct {
    int32_t x, y, z;
} VkOffset3D;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t imageType;
    uint32_t format;
    VkExtent3D extent;
    uint32_t mipLevels;
    uint32_t arrayLayers;
    uint32_t samples;
    uint32_t tiling;
    uint32_t usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t initialLayout;
} VkImageCreateInfo;

typedef struct {
    uint32_t aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceRange;

typedef struct {
    uint32_t aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceLayers;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkImage image;
    uint32_t viewType;
    uint32_t format;
    uint32_t components[4];
    VkImageSubresourceRange subresourceRange;
} VkImageViewCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t magFilter;
    uint32_t minFilter;
    uint32_t mipmapMode;
    uint32_t addressModeU;
    uint32_t addressModeV;
    uint32_t addressModeW;
    float mipLodBias;
    uint32_t anisotropyEnable;
    float maxAnisotropy;
    uint32_t compareEnable;
    uint32_t compareOp;
    float minLod;
    float maxLod;
    uint32_t borderColor;
    uint32_t unnormalizedCoordinates;
} VkSamplerCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkRenderPass renderPass;
    uint32_t attachmentCount;
    const VkImageView *pAttachments;
    uint32_t width;
    uint32_t height;
    uint32_t layers;
} VkFramebufferCreateInfo;

typedef union {
    float float32[4];
    int32_t int32[4];
    uint32_t uint32[4];
} VkClearValue;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkRenderPass renderPass;
    VkFramebuffer framebuffer;
    VkRect2D renderArea;
    uint32_t clearValueCount;
    const VkClearValue *pClearValues;
} VkRenderPassBeginInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    uint32_t srcAccessMask;
    uint32_t dstAccessMask;
    uint32_t oldLayout;
    uint32_t newLayout;
    uint32_t srcQueueFamilyIndex;
    uint32_t dstQueueFamilyIndex;
    VkImage image;
    VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;

typedef struct {
    VkDeviceSize bufferOffset;
    uint32_t bufferRowLength;
    uint32_t bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset;
    VkExtent3D imageExtent;
} VkBufferImageCopy;

typedef struct {
    uint32_t binding;
    uint32_t descriptorType;
    uint32_t descriptorCount;
    uint32_t stageFlags;
    const VkSampler *pImmutableSamplers;
} VkDescriptorSetLayoutBinding;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t bindingCount;
    const VkDescriptorSetLayoutBinding *pBindings;
} VkDescriptorSetLayoutCreateInfo;

typedef struct {
    uint32_t type;
    uint32_t descriptorCount;
} VkDescriptorPoolSize;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t maxSets;
    uint32_t poolSizeCount;
    const VkDescriptorPoolSize *pPoolSizes;
} VkDescriptorPoolCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkDescriptorPool descriptorPool;
    uint32_t descriptorSetCount;
    const VkDescriptorSetLayout *pSetLayouts;
} VkDescriptorSetAllocateInfo;

typedef struct {
    VkSampler sampler;
    VkImageView imageView;
    uint32_t imageLayout;
} VkDescriptorImageInfo;

typedef struct {
    VkBuffer buffer;
    VkDeviceSize offset;
    VkDeviceSize range;
} VkDescriptorBufferInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkDescriptorSet dstSet;
    uint32_t dstBinding;
    uint32_t dstArrayElement;
    uint32_t descriptorCount;
    uint32_t descriptorType;
    const VkDescriptorImageInfo *pImageInfo;
    const VkDescriptorBufferInfo *pBufferInfo;
    const uint64_t *pTexelBufferView;
} VkWriteDescriptorSet;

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
typedef void (*PFN_vkGetPhysicalDeviceFeatures)(VkPhysicalDevice, uint32_t *);
typedef struct { uint32_t linearTilingFeatures, optimalTilingFeatures, bufferFeatures; } VkFormatProperties;
typedef void (*PFN_vkGetPhysicalDeviceFormatProperties)(VkPhysicalDevice, uint32_t, VkFormatProperties *);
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
typedef struct {
    uint32_t sType; // VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO = 17
    const void *pNext;
    uint32_t flags;
    size_t initialDataSize;
    const void *pInitialData;
} VkPipelineCacheCreateInfo;

typedef VkResult (*PFN_vkCreatePipelineCache)(VkDevice, const VkPipelineCacheCreateInfo *, const void *, VkPipelineCache *);
typedef void (*PFN_vkDestroyPipelineCache)(VkDevice, VkPipelineCache, const void *);
typedef VkResult (*PFN_vkGetPipelineCacheData)(VkDevice, VkPipelineCache, size_t *, void *);
typedef VkResult (*PFN_vkCreateGraphicsPipelines)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo *, const void *, VkPipeline *);
typedef VkResult (*PFN_vkCreateComputePipelines)(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo *, const void *, VkPipeline *);
typedef void (*PFN_vkDestroyPipeline)(VkDevice, VkPipeline, const void *);
typedef void (*PFN_vkCmdBindPipeline)(VkCommandBuffer, uint32_t, VkPipeline);
typedef void (*PFN_vkCmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
typedef void (*PFN_vkGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
typedef VkResult (*PFN_vkAllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
typedef void (*PFN_vkFreeMemory)(VkDevice, VkDeviceMemory, const void *);
typedef VkResult (*PFN_vkMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
typedef void (*PFN_vkUnmapMemory)(VkDevice, VkDeviceMemory);
typedef VkResult (*PFN_vkCreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
typedef void (*PFN_vkDestroyBuffer)(VkDevice, VkBuffer, const void *);
typedef void (*PFN_vkGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
typedef VkResult (*PFN_vkBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateImage)(VkDevice, const VkImageCreateInfo *, const void *, VkImage *);
typedef void (*PFN_vkDestroyImage)(VkDevice, VkImage, const void *);
typedef void (*PFN_vkGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements *);
typedef VkResult (*PFN_vkBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
typedef VkResult (*PFN_vkCreateImageView)(VkDevice, const VkImageViewCreateInfo *, const void *, VkImageView *);
typedef void (*PFN_vkDestroyImageView)(VkDevice, VkImageView, const void *);
typedef VkResult (*PFN_vkCreateSampler)(VkDevice, const VkSamplerCreateInfo *, const void *, VkSampler *);
typedef void (*PFN_vkDestroySampler)(VkDevice, VkSampler, const void *);
typedef VkResult (*PFN_vkCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo *, const void *, VkFramebuffer *);
typedef void (*PFN_vkDestroyFramebuffer)(VkDevice, VkFramebuffer, const void *);
typedef void (*PFN_vkCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo *, uint32_t);
typedef void (*PFN_vkCmdEndRenderPass)(VkCommandBuffer);
typedef void (*PFN_vkCmdClearColorImage)(VkCommandBuffer, VkImage, uint32_t, const VkClearValue *, uint32_t, const VkImageSubresourceRange *);
typedef void (*PFN_vkCmdClearDepthStencilImage)(VkCommandBuffer, VkImage, uint32_t, const VkClearValue *, uint32_t, const VkImageSubresourceRange *);
typedef void (*PFN_vkCmdSetViewport)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport *);
typedef void (*PFN_vkCmdSetScissor)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D *);
typedef void (*PFN_vkCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*PFN_vkCmdBindIndexBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t);
typedef void (*PFN_vkCmdDrawIndexed)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
typedef void (*PFN_vkCmdDrawIndexedIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t, uint32_t);
typedef void (*PFN_vkCmdDispatchIndirect)(VkCommandBuffer, VkBuffer, VkDeviceSize);
typedef void (*PFN_vkCmdSetStencilReference)(VkCommandBuffer, uint32_t, uint32_t);
typedef void (*PFN_vkCmdSetBlendConstants)(VkCommandBuffer, const float[4]);
typedef void (*PFN_vkCmdSetDepthBias)(VkCommandBuffer, float, float, float);
typedef void (*PFN_vkCmdFillBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize, uint32_t);
typedef struct {
    VkDeviceSize srcOffset;
    VkDeviceSize dstOffset;
    VkDeviceSize size;
} VkBufferCopy;
typedef void (*PFN_vkCmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const VkBufferCopy *);
typedef uint64_t VkQueryPool;
typedef struct {
    uint32_t sType; // VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO = 11
    const void *pNext;
    VkFlags flags;
    uint32_t queryType; // 0 = VK_QUERY_TYPE_OCCLUSION
    uint32_t queryCount;
    VkFlags pipelineStatistics;
} VkQueryPoolCreateInfo;
typedef VkResult (*PFN_vkCreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo *, const void *, VkQueryPool *);
typedef void (*PFN_vkDestroyQueryPool)(VkDevice, VkQueryPool, const void *);
typedef void (*PFN_vkCmdResetQueryPool)(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t);
typedef void (*PFN_vkCmdBeginQuery)(VkCommandBuffer, VkQueryPool, uint32_t, VkFlags);
typedef void (*PFN_vkCmdEndQuery)(VkCommandBuffer, VkQueryPool, uint32_t);
typedef void (*PFN_vkCmdCopyQueryPoolResults)(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t, VkBuffer, VkDeviceSize, VkDeviceSize, VkFlags);
typedef struct {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffset;
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffset;
    VkExtent3D extent;
} VkImageCopy;

typedef struct {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
} VkImageBlit;

typedef struct {
    uint32_t failOp, passOp, depthFailOp, compareOp;
    uint32_t compareMask, writeMask, reference;
} VkStencilOpState;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t depthTestEnable;
    uint32_t depthWriteEnable;
    uint32_t depthCompareOp;
    uint32_t depthBoundsTestEnable;
    uint32_t stencilTestEnable;
    VkStencilOpState front;
    VkStencilOpState back;
    float minDepthBounds;
    float maxDepthBounds;
} VkPipelineDepthStencilStateCreateInfo;

typedef void (*PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy *);
typedef void (*PFN_vkCmdCopyBufferToImage)(VkCommandBuffer, VkBuffer, VkImage, uint32_t, uint32_t, const VkBufferImageCopy *);
typedef void (*PFN_vkCmdCopyImage)(VkCommandBuffer, VkImage, uint32_t, VkImage, uint32_t, uint32_t, const VkImageCopy *);
typedef void (*PFN_vkCmdBlitImage)(VkCommandBuffer, VkImage, uint32_t, VkImage, uint32_t, uint32_t, const VkImageBlit *, uint32_t);
typedef void (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *);
typedef VkResult (*PFN_vkCreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const void *, VkDescriptorSetLayout *);
typedef void (*PFN_vkDestroyDescriptorSetLayout)(VkDevice, VkDescriptorSetLayout, const void *);
typedef VkResult (*PFN_vkCreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo *, const void *, VkDescriptorPool *);
typedef void (*PFN_vkDestroyDescriptorPool)(VkDevice, VkDescriptorPool, const void *);
typedef VkResult (*PFN_vkAllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *);
typedef void (*PFN_vkUpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *);
typedef void (*PFN_vkCmdBindDescriptorSets)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *);
typedef struct {
    VkFlags stageFlags;
    uint32_t offset;
    uint32_t size;
} VkPushConstantRange;

typedef void (*PFN_vkCmdPushConstants)(VkCommandBuffer, VkPipelineLayout, VkFlags, uint32_t, uint32_t, const void *);
typedef void (*PFN_vkCmdBindVertexBuffers)(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer *, const VkDeviceSize *);
typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
} VkFenceCreateInfo;

typedef VkResult (*PFN_vkCreateFence)(VkDevice, const VkFenceCreateInfo *, const void *, VkFence *);
typedef void (*PFN_vkDestroyFence)(VkDevice, VkFence, const void *);
typedef VkResult (*PFN_vkWaitForFences)(VkDevice, uint32_t, const VkFence *, uint32_t, uint64_t);
typedef VkResult (*PFN_vkResetFences)(VkDevice, uint32_t, const VkFence *);

typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (*PFN_vkQueueWaitIdle)(VkQueue);

typedef struct {
    uint32_t count;
    uint32_t depth_fmt;
    uint32_t depth_load_op;
    uint32_t stencil_load_op;
    uint32_t samples;
    uint32_t resolve_mask;
    uint32_t vk_formats[8];
    uint32_t load_ops[8];
    VkRenderPass rp;
    size_t fwords;
} VkRpCacheEntry;

#define VMIA_VK_DS_PAGE_SIZE 256u
#define VMIA_VK_INLINE_PAGE_SIZE (256u * 1024u)

typedef struct {
    VkDescriptorBufferInfo bufs[VMIA_VK_MAX_BUFFERS];
    VkDescriptorImageInfo imgs[VMIA_VK_MAX_TEXTURES];
    VkDescriptorImageInfo smps[VMIA_VK_MAX_SAMPLERS];
    VkDescriptorImageInfo in_atts[4];
    VkDescriptorImageInfo simgs[VMIA_VK_MAX_STORAGE_IMAGES];
    uint32_t buf_mask;
    uint32_t img_mask;
    uint32_t smp_mask;
    uint8_t in_att_mask;
    uint8_t simg_mask;
} VkDescSetShadow;

typedef struct {
    VkDescriptorPool pool;
    VkDescriptorSet sets[VMIA_VK_SET_COUNT][VMIA_VK_DS_PAGE_SIZE];
    VkDescSetShadow *shadows; // [VMIA_VK_SET_COUNT * VMIA_VK_DS_PAGE_SIZE]
    uint16_t ds_used[VMIA_VK_SET_COUNT]; // high-water allocated slots per set in this page
} VkDescPoolPage;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint32_t size;
    void *mapped;
} VkInlinePage;

enum { VMIA_VK_FRAME_SLOTS = 2 };

typedef struct {
    VkCommandPool cmd_pool;
    VkCommandBuffer cb;
    VkDescPoolPage *ds_pages;
    uint32_t ds_page_count;
    uint32_t ds_page_cap;
    VkInlinePage *inline_pages;
    uint32_t inline_page_count;
    uint32_t inline_page_cap;
} VkFrameSlot;

typedef struct {
    VmiaDlHandle lib;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    VkCommandPool cmd_pool; // general/sync pool (init, AHB blit, replace_region, get_bytes)
    VkDescriptorSetLayout desc_layouts[VMIA_VK_SET_COUNT];
    VkFrameSlot frame_slots[VMIA_VK_FRAME_SLOTS];
    uint32_t frame_slot;
    VkWriteDescriptorSet *ds_batch_ws;
    VkDescriptorBufferInfo *ds_batch_bis;
    VkDescriptorImageInfo *ds_batch_iis;
    uint32_t ds_batch_nw, ds_batch_wcap;
    uint32_t ds_batch_nbi, ds_batch_bicap;
    uint32_t ds_batch_nii, ds_batch_iicap;
    VkPipelineLayout empty_layout;
    VkRenderPass default_rp;
    VkRenderPass load_rp;
    VkRpCacheEntry rp_cache[512];
    uint32_t rp_cache_count;
    int has_any_fs_simg;
    VkBuffer dummy_buf;
    VkDeviceMemory dummy_buf_mem;
    VkImage dummy_img;
    VkDeviceMemory dummy_img_mem;
    VkImageView dummy_img_view;
    VkSampler dummy_sampler;
    _Atomic int submit_lock;
#ifndef _WIN32
    pthread_mutex_t submit_mu;
    int submit_mu_ready;
    pthread_mutex_t rp_mu;
    int rp_mu_ready;
#endif
    VkPhysicalDeviceMemoryProperties mem_props;
    uint32_t queue_family;
    char device_name[128];

    PFN_vkDestroyInstance destroy_instance;
    PFN_vkDestroyDevice destroy_device;
    PFN_vkGetPhysicalDeviceFormatProperties get_fmt_props;
    PFN_vkCreateShaderModule create_shader_module;
    PFN_vkDestroyShaderModule destroy_shader_module;
    PFN_vkAllocateMemory alloc_mem;
    PFN_vkFreeMemory free_mem;
    PFN_vkMapMemory map_mem;
    PFN_vkUnmapMemory unmap_mem;
    PFN_vkCreateBuffer create_buf;
    PFN_vkDestroyBuffer destroy_buf;
    PFN_vkGetBufferMemoryRequirements get_buf_mem_req;
    PFN_vkBindBufferMemory bind_buf_mem;
    PFN_vkCreateImage create_img;
    PFN_vkDestroyImage destroy_img;
    PFN_vkGetImageMemoryRequirements get_img_mem_req;
    PFN_vkBindImageMemory bind_img_mem;
    PFN_vkCreateImageView create_img_view;
    PFN_vkDestroyImageView destroy_img_view;
    PFN_vkCreateSampler create_sampler;
    PFN_vkDestroySampler destroy_sampler;
    PFN_vkCreateFramebuffer create_fb;
    PFN_vkDestroyFramebuffer destroy_fb;
    PFN_vkDestroyCommandPool destroy_cmd_pool;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs;
    PFN_vkFreeCommandBuffers free_cmd_bufs;
    PFN_vkBeginCommandBuffer begin_cmd;
    PFN_vkEndCommandBuffer end_cmd;
    PFN_vkDestroyDescriptorSetLayout destroy_desc_layout;
    PFN_vkCreateDescriptorPool create_desc_pool;
    PFN_vkDestroyDescriptorPool destroy_desc_pool;
    PFN_vkAllocateDescriptorSets alloc_desc_sets;
    PFN_vkUpdateDescriptorSets update_desc_sets;
    PFN_vkCmdBindDescriptorSets cmd_bind_desc_sets;
    PFN_vkCmdPushConstants cmd_push_constants;
    PFN_vkCmdBindVertexBuffers cmd_bind_vbs;
    PFN_vkCmdBindIndexBuffer cmd_bind_ib;
    PFN_vkCmdDrawIndexed cmd_draw_indexed;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout;
    PFN_vkCreateRenderPass create_render_pass;
    PFN_vkDestroyRenderPass destroy_render_pass;
    PFN_vkCreatePipelineCache create_pipeline_cache;
    PFN_vkDestroyPipelineCache destroy_pipeline_cache;
    PFN_vkGetPipelineCacheData get_pipeline_cache_data;
    VkPipelineCache pipeline_cache;
    uint32_t pipeline_cache_dirty;
    int64_t pipeline_cache_saved_ns;
    uint32_t pso_created_since_save;
    PFN_vkCreateGraphicsPipelines create_gfx_pipelines;
    PFN_vkCreateComputePipelines create_comp_pipelines;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCmdBindPipeline cmd_bind_pipeline;
    PFN_vkCmdBeginRenderPass cmd_begin_rp;
    PFN_vkCmdEndRenderPass cmd_end_rp;
    PFN_vkCmdClearColorImage cmd_clear_color_image;
    PFN_vkCmdClearDepthStencilImage cmd_clear_ds_image;
    PFN_vkCmdSetViewport cmd_set_vp;
    PFN_vkCmdSetScissor cmd_set_scissor;
    PFN_vkCmdDraw cmd_draw;
    PFN_vkCmdDispatch cmd_dispatch;
    PFN_vkCmdDrawIndirect cmd_draw_indirect;
    PFN_vkCmdDrawIndexedIndirect cmd_draw_indexed_indirect;
    PFN_vkCmdDispatchIndirect cmd_dispatch_indirect;
    PFN_vkCmdSetStencilReference cmd_set_stencil_ref;
    PFN_vkCmdSetBlendConstants cmd_set_blend_constants;
    PFN_vkCmdSetDepthBias cmd_set_depth_bias;
    PFN_vkCmdFillBuffer cmd_fill_buf;
    PFN_vkCmdCopyBuffer cmd_copy_buf;
    PFN_vkCreateQueryPool create_query_pool;
    PFN_vkDestroyQueryPool destroy_query_pool;
    PFN_vkCmdResetQueryPool cmd_reset_query_pool;
    PFN_vkCmdBeginQuery cmd_begin_query;
    PFN_vkCmdEndQuery cmd_end_query;
    PFN_vkCmdCopyQueryPoolResults cmd_copy_query_results;
    VkQueryPool occ_query_pool;
    int has_depth_clamp;
    int has_mirror_clamp;
    int has_anisotropy;
    int has_tex_bc;
    int has_tex_etc2;
    int has_tex_astc_ldr;
    int is_swiftshader;
    int has_occ_precise;
    int has_vtx_divisor;
    int has_alpha_to_one;
    int has_fill_mode_non_solid;
    int has_independent_blend;
    int has_dual_src_blend;
    int has_depth_bias_clamp;
    PFN_vkCmdCopyImageToBuffer cmd_copy_img_to_buf;
    PFN_vkCmdCopyBufferToImage cmd_copy_buf_to_img;
    PFN_vkCmdCopyImage cmd_copy_img;
    PFN_vkCmdBlitImage cmd_blit_img;
    PFN_vkCmdPipelineBarrier cmd_barrier;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkQueueWaitIdle queue_wait_idle;
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkWaitForFences wait_fences;
    PFN_vkResetFences reset_fences;
    VkFence async_render_fence;
    VkFence async_ahb_fence;
    VkFence sync_submit_fence;

    // Fallback soft GPU context for host-visible buffers/textures/submits.
    void *soft_ctx;
    int is_software;
    int is_adreno;
    int is_adreno_5xx;
    int is_apple_gpu;
    VkImage mega_img;
    VkDeviceMemory mega_mem;
    uint32_t mega_w, mega_h, mega_fmt;
    uint32_t mega_layout;
#ifndef _WIN32
    pthread_t async_thread;
    pthread_mutex_t async_mu;
    pthread_cond_t async_cv;
    int async_ready;
    int async_stop;
    int async_busy;
    int async_gpu_unsynced;
    uint64_t async_pending_fence;
    uint64_t async_done_fence;
    VkCommandBuffer async_cb;
    VkCommandPool async_cb_pool;
    int async_cb_reused;
    VkCommandBuffer async_ahb_cb;
    VkCommandBuffer async_ahb_done_cb;
    uint32_t async_ahb_slot;
    int async_ahb_pending;
    int async_save_cache;
    VkFramebuffer *async_tmp_fbs;
    uint32_t async_tmp_fb_count;
    VkImageView *async_tmp_views;
    uint32_t async_tmp_view_count;
    void *async_rb_rts[64];
    uint32_t async_rb_n;
    struct { uint32_t kind; void *obj; } *retired;
    uint32_t retired_count;
    uint32_t retired_cap;
    pthread_mutex_t tex_mu;
    void *tex_head;
#ifdef __ANDROID__
    int has_ahb_ext;
    int has_ahb_foreign;
    void *get_ahb_props; // PFN_vkGetAndroidHardwareBufferPropertiesANDROID
    void *ahb_dl;
    void *ahb_buf[2];
    VkImage ahb_img[2];
    VkDeviceMemory ahb_mem[2];
    VkCommandBuffer ahb_cb[2];
    uint32_t ahb_layout[2];
    uint32_t ahb_w, ahb_h, ahb_slot;
    const void *ahb_vas[8];
    uint32_t ahb_va_count;
    int ahb_sock;
    int ahb_failed;
#endif
#endif
    struct {
        void *tex;
        VkBufferImageCopy bic;
    } *pending_uploads;
    uint32_t pending_upload_count;
    uint32_t pending_upload_cap;
    uint64_t submit_seq;
    uint64_t async_inflight_seq;
    uint64_t frame_gen; // frames presented through an AHardwareBuffer (Android); 0 elsewhere
    struct VkMemSlab *mem_slabs;
    VkFormatProperties fmt_props_cache[256];
    uint8_t fmt_props_valid[256];
    struct {
        uint32_t fmt;
        VkFormatProperties props;
    } fmt_props_ext[32];
    uint32_t fmt_props_ext_n;
} VkGpuCtx;

typedef struct VkMemSlab {
    VkDeviceMemory mem;
    void *mapped;
    uint64_t size;
    uint64_t used;
    uint32_t mem_type;
    uint32_t refcount;
    int kind; // 0 = host-visible buffer, 1 = device-local image
    struct VkMemSlab *next;
} VkMemSlab;

typedef struct {
    uint32_t constantID;
    uint32_t offset;
    size_t size;
} VkSpecializationMapEntry;

typedef struct {
    uint32_t mapEntryCount;
    const VkSpecializationMapEntry *pMapEntries;
    size_t dataSize;
    const void *pData;
} VkSpecializationInfo;

typedef struct VkGpuFunction VkGpuFunction;

typedef struct {
    VmiaGpuDepthStencilDesc desc;
    void *soft_ds;
} VkGpuDepthStencil;

typedef struct {
    uint64_t key;
    uint64_t key2;
    VkPipeline pipe;
} VkGpuPsoDsVariant;

typedef struct {
    VkPipeline pipeline;
    VkPipeline topo_pipes[5]; // 0=POINT, 1=LINE, 2=LINE_STRIP, 3=TRIANGLE, 4=TRIANGLE_STRIP
    VkGpuPsoDsVariant *ds_variants;
    uint32_t ds_variant_count;
    uint32_t ds_variant_cap;
    uint64_t last_ds_key;
    uint64_t last_ds_key2;
    VkPipeline last_ds_pipe;
    uint32_t has_depth;
    uint32_t sample_count;
    uint32_t alpha_to_coverage;
    uint32_t alpha_to_one;
    uint32_t raster_discard;
    char vname[128];
    char fname[128];
    uint32_t na, nb;
    VkShaderModule vmod, fmod;
    VkShaderModule owned_vmod;
    VkShaderModule owned_fmod;
    VkGpuFunction *vfn_ref, *ffn_ref; // keeps shader_module & spec_info alive for lazy topo_pipes[]
    VkVertexInputBindingDescription vbinds[16];
    VkVertexInputAttributeDescription vattrs[16];
    struct { uint32_t binding; uint32_t divisor; } vdivs[16];
    uint32_t vdiv_strides[16];
    uint32_t ndiv;
    uint32_t natt;
    VkPipelineColorBlendAttachmentState cbas[8];
    VkRenderPass rp;
    size_t fwords;
    VkSpecializationInfo vspec_info, fspec_info;
    uint8_t fs_simg_mask;
    uint8_t fs_inline_smp_mask;
    uint8_t vs_inline_smp_mask;
    uint8_t vs_writes_ssbo;
    uint8_t fs_writes_ssbo;
    uint8_t fs_uses_input_att;
    uint8_t fmod_msaa_patched;
    uint32_t vs_buf_mask;
    uint32_t fs_buf_mask;
    uint16_t vs_tex_mask;
    uint16_t fs_tex_mask;
    uint16_t vs_smp_mask;
    uint16_t fs_smp_mask;
    uint16_t fs_cube_read_mask;
    uint16_t fs_dref_smp_mask;
    uint16_t vs_dref_smp_mask;
    uint8_t vs_has_vp_idx;
    uint8_t is_tile;
    uint8_t tile_imgblk_mask;
    uint8_t fs_has_barycentric;
    uint8_t comp_stage_in_count;
    uint8_t comp_stage_in_locs[16];
    uint32_t stage_index_type;
    uint32_t stage_index_buffer_index;
    uint8_t patch_type;                // 0 = none, 1 = triangle, 2 = quad
    uint8_t patch_cp_count;
    uint8_t patch_cp_attr_count;
    uint8_t patch_cp_attr_locs[16];
    uint32_t max_tess_factor;
    uint32_t tess_scale_enabled;
    uint32_t tess_cp_index_type;       // 0 = none, 1 = uint16, 2 = uint32
    uint32_t tess_step_fn;             // 0 = constant, 1 = perPatch, 2 = perInstance, 3 = perPatchAndPerInstance
    uint32_t tess_winding;             // 0 = CW, 1 = CCW
    uint32_t tess_partition_mode;      // 0 = pow2, 1 = integer, 2 = fractionalOdd, 3 = fractionalEven
    VmiaGpuVertexAttrDesc raw_vattrs[16];
    VmiaGpuVertexLayoutDesc raw_vlayouts[16];
    uint32_t raw_vattr_count;
    uint32_t raw_vlayout_count;
    uint8_t vb_needs_remap;
    uint8_t vb_count;
    uint8_t vb_metal_slot[16];
    VkSampler fs_inline_smps[4];
    VkSampler vs_inline_smps[4];
    char linked_fn_names[16][128];
    uint32_t linked_fn_count;
} VkGpuPipeline;

typedef struct {
    uint32_t fn_id; // 1-based index into PSO linked_fn_names[]
} VkGpuFuncHandle;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    uint32_t *mapped;
    uint32_t count;
} VkGpuVft;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkMemSlab *slab;
    void *mapped;
    void *host_va;
    uint64_t length;
    uint64_t last_sync_seq;
    uint64_t last_sync_h0;
    uint64_t last_sync_h1;
    uint8_t has_synced;
    void *soft_buf;
} VkGpuBuffer;

typedef struct {
    VkImage img;
    VkDeviceMemory img_mem;
    VkMemSlab *img_slab;
    VkImageView view;
    VkImageView storage_view;
    VkImageView depth_sample_view;
    VkImage ds_1x_img;
    VkDeviceMemory ds_1x_mem;
    VkMemSlab *ds_1x_slab;
    VkImageView ds_1x_view;
    uint32_t ds_1x_layout;
    VkFramebuffer fb;
    VkImageView mip_views[16];
    VkFramebuffer mip_fbs[16];
    VkBuffer readback_buf;
    VkDeviceMemory readback_mem;
    VkMemSlab *readback_slab;
    void *readback_mapped;
    uint64_t readback_alloc_size;
    uint32_t width, height, depth, bytes_per_row, pixel_format;
    uint32_t mip_levels, array_layers, texture_type, sample_count;
    uint32_t vk_format;
    uint32_t cur_layout;
    uint32_t bpp;
    uint32_t block_w;
    uint32_t block_h;
    uint32_t block_bytes;
    int rt_initialized;
    int skip_readback;
    int has_uploaded;
    uint64_t uploaded_hash;
    uint64_t uploaded_frame_gen;
    uint64_t last_upload_seq;
    uint8_t upload_pending;
    int has_storage_usage;
    int has_color_att_usage;
    int has_input_att_usage;
    int has_non_ident_swiz;
    int is_depth;
    int has_stencil;
    int is_view;
    uint32_t base_level;
    uint32_t base_slice;
    void *parent_tex;
    uint8_t *host_pixels; // borrowed shared IOSurface VA if present
    uint64_t host_pixels_size;
    uint32_t surface_pixel_format;
    uint32_t surface_plane;
    uint32_t plane_count;
    VmiaGpuSurfacePlane planes[4];
    void *soft_tex;
    struct VkGpuTextureNode *next_tex;
} VkGpuTexture;

static VkGpuCtx *g_last_vk_ctx = NULL;

typedef struct {
    float lod_min;
    float lod_max;
    VkSampler sampler;
    VkSampler cmp_sampler;
} VkGpuSamplerLodVariant;

typedef struct {
    VkSampler sampler;
    VkSampler cmp_sampler;
    int normalized_coords;
    int has_mip;
    VkSamplerCreateInfo base_sci;
    VkGpuSamplerLodVariant *lod_vars;
    uint32_t lod_var_count;
    uint32_t lod_var_cap;
} VkGpuSampler;

typedef struct {
    char name[128];
    AirSpirvModule spv;
} VkStitchedFn;

typedef struct {
    _Atomic uint32_t refs;
    AirMtlb mtlb;
    int has_mtlb;
    uint64_t mtlb_hash;
    VkStitchedFn *stitched_fns;
    uint32_t stitched_count;
#ifndef _WIN32
    void *mmap_buf;
    size_t mmap_size;
#endif
} VkGpuLibrary;

static inline void vk_library_retain(VkGpuLibrary *lib) {
    if (lib) atomic_fetch_add(&lib->refs, 1u);
}

static void vk_library_release(VkGpuLibrary *lib) {
    if (!lib) return;
    if (atomic_fetch_sub(&lib->refs, 1u) != 1u) return;
    if (lib->has_mtlb) air_mtlb_destroy(&lib->mtlb);
    for (uint32_t i = 0; i < lib->stitched_count; ++i)
        air_spirv_destroy(&lib->stitched_fns[i].spv);
    free(lib->stitched_fns);
#ifndef _WIN32
    if (lib->mmap_buf && lib->mmap_size) munmap(lib->mmap_buf, lib->mmap_size);
#endif
    free(lib);
}

struct VkGpuFunction {
    _Atomic uint32_t refs;
    VkGpuLibrary *lib_ref;
    char fn_name[128];
    uint32_t *fc_ids;
    char **fc_names;
    AirLlvmFcVal *fc_raw;
    uint32_t fc_cnt;
    AirSpirvModule spv;
    int has_spv;
    VkShaderModule shader_module;
    VkSpecializationMapEntry *spec_entries;
    uint32_t *spec_data;
    VkSpecializationInfo spec_info;
};

static inline void vk_function_retain(VkGpuFunction *fn) {
    if (fn) atomic_fetch_add(&fn->refs, 1u);
}

static void vk_function_release(VkGpuCtx *c, VkGpuFunction *fn) {
    if (!fn) return;
    if (atomic_fetch_sub(&fn->refs, 1u) != 1u) return;
    if (fn->shader_module && c && c->device && c->destroy_shader_module) {
        c->destroy_shader_module(c->device, fn->shader_module, NULL);
    }
    if (fn->has_spv) air_spirv_destroy(&fn->spv);
    if (fn->fc_names) {
        for (uint32_t i = 0; i < fn->fc_cnt; ++i) free(fn->fc_names[i]);
        free(fn->fc_names);
    }
    free(fn->fc_ids);
    free(fn->fc_raw);
    vk_library_release(fn->lib_ref);
    free(fn->spec_entries);
    free(fn->spec_data);
    free(fn);
}

static int g_vk_trace = 0;
static int g_vk_perf = 0;
static char g_vk_cache_dir[512];

static VmiaDlHandle vk_open_swiftshader(void) {
#if !defined(_WIN32) && !defined(__APPLE__)
    if (g_vk_sws_handle) return g_vk_sws_handle;
    if (g_vk_cache_dir[0]) { // $VMIA_HOME/lib; never the cache itself, which a sandboxed worker can write
        char path[640];
        if (snprintf(path, sizeof(path), "%s/../../lib/libvk_swiftshader.so", g_vk_cache_dir) < (int)sizeof(path)) {
            VmiaDlHandle h = vk_dlopen(path);
            if (h) { g_vk_sws_handle = h; return h; }
        }
    }
    static const char *const kSwsLibs[] = {
        "libvk_swiftshader.so",
        "/usr/lib64/libvk_swiftshader.so",
        "/usr/lib/x86_64-linux-gnu/libvk_swiftshader.so",
        "/usr/local/lib/libvk_swiftshader.so",
    };
    for (size_t i = 0; i < sizeof(kSwsLibs) / sizeof(kSwsLibs[0]); ++i) {
        VmiaDlHandle h = vk_dlopen(kSwsLibs[i]);
        if (h) { g_vk_sws_handle = h; return h; }
    }
#endif
    return NULL;
}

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
#if !defined(__ANDROID__)
    // Mesa Lavapipe's LLVM ORC JIT resolves llvm_orc_registerEHFrameSectionWrapper via RTLD_DEFAULT;
    // because libvulkan.so.1 opens ICDs with RTLD_LOCAL, pre-promote libLLVM into the global namespace.
    static const char *const kLlvmLibs[] = {
        "libLLVM.so", "libLLVM-20.so", "libLLVM-19.so", "libLLVM-18.so", "libLLVM-17.so", "libLLVM-16.so",
    };
    for (size_t i = 0; i < sizeof(kLlvmLibs) / sizeof(kLlvmLibs[0]); ++i) {
        if (dlopen(kLlvmLibs[i], RTLD_LAZY | RTLD_GLOBAL)) break;
    }
#endif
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

static int vk_find_mem_type(const VkGpuCtx *c, uint32_t type_bits, uint32_t req_flags, uint32_t *out_idx);

static int vk_desc_pool_grow(VkGpuCtx *c) {
    if (!c || !c->device || !c->create_desc_pool || !c->alloc_desc_sets || !c->update_desc_sets) return 0;
    for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
        if (!c->desc_layouts[set]) return 0;
    }
    VkFrameSlot *fs = &c->frame_slots[c->frame_slot];
    if (fs->ds_page_count == fs->ds_page_cap) {
        uint32_t ncap = fs->ds_page_cap ? fs->ds_page_cap * 2u : 4u;
        VkDescPoolPage *np = realloc(fs->ds_pages, (size_t)ncap * sizeof(*np));
        if (!np) return 0;
        fs->ds_pages = np;
        fs->ds_page_cap = ncap;
    }
    VkDescPoolPage page;
    memset(&page, 0, sizeof(page));
    VkDescriptorPoolSize sizes[5] = {
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VMIA_VK_DS_PAGE_SIZE * 3u * VMIA_VK_MAX_BUFFERS},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VMIA_VK_DS_PAGE_SIZE * 3u * VMIA_VK_MAX_TEXTURES},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VMIA_VK_DS_PAGE_SIZE * 2u * VMIA_VK_MAX_STORAGE_IMAGES},
        {VK_DESCRIPTOR_TYPE_SAMPLER, VMIA_VK_DS_PAGE_SIZE * 3u * VMIA_VK_MAX_SAMPLERS},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, VMIA_VK_DS_PAGE_SIZE * 4u},
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = VMIA_VK_DS_PAGE_SIZE * VMIA_VK_SET_COUNT,
        .poolSizeCount = 5,
        .pPoolSizes = sizes,
    };
    if (c->create_desc_pool(c->device, &dpci, NULL, &page.pool) != VK_SUCCESS || !page.pool) {
        return 0;
    }
    for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
        VkDescriptorSetLayout layouts[VMIA_VK_DS_PAGE_SIZE];
        for (uint32_t i = 0; i < VMIA_VK_DS_PAGE_SIZE; ++i) layouts[i] = c->desc_layouts[set];
        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = page.pool,
            .descriptorSetCount = VMIA_VK_DS_PAGE_SIZE,
            .pSetLayouts = layouts,
        };
        if (c->alloc_desc_sets(c->device, &dsai, page.sets[set]) != VK_SUCCESS) {
            if (c->destroy_desc_pool) c->destroy_desc_pool(c->device, page.pool, NULL);
            return 0;
        }
    }
    // Pitfall 4: Pre-populate every newly allocated set with safe read-only fallbacks
    // (64 KiB zeroed dummy_buf, 1x1 white dummy_img_view, CLAMP_TO_EDGE+LINEAR dummy_sampler).
    VkDescriptorBufferInfo bi = {c->dummy_buf, 0, 65536};
    VkDescriptorImageInfo ii_img = {0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo ii_smp = {c->dummy_sampler, 0, 0};
    for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
        VkWriteDescriptorSet ws[96];
        uint32_t nw = 0;
        memset(ws, 0, sizeof(ws));
        if (c->dummy_buf) {
            for (uint32_t i = 0; i < VMIA_VK_MAX_BUFFERS; ++i) {
                ws[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstBinding = VMIA_VK_BIND_BUF_BASE + i, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi,
                };
            }
        }
        if (c->dummy_img_view) {
            for (uint32_t i = 0; i < VMIA_VK_MAX_TEXTURES; ++i) {
                ws[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstBinding = VMIA_VK_BIND_TEX_BASE + i, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii_img,
                };
            }
        }
        if (c->dummy_sampler) {
            uint32_t smp_base = (set == VMIA_VK_SET_COMPUTE) ? VMIA_VK_BIND_COMP_SMP_BASE : VMIA_VK_BIND_SMP_BASE;
            for (uint32_t i = 0; i < VMIA_VK_MAX_SAMPLERS; ++i) {
                ws[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstBinding = smp_base + i, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii_smp,
                };
            }
        }
        for (uint32_t s = 0; s < VMIA_VK_DS_PAGE_SIZE && nw > 0; ++s) {
            for (uint32_t k = 0; k < nw; ++k) ws[k].dstSet = page.sets[set][s];
            c->update_desc_sets(c->device, nw, ws, 0, NULL);
        }
    }
    page.shadows = calloc(VMIA_VK_SET_COUNT * VMIA_VK_DS_PAGE_SIZE, sizeof(VkDescSetShadow));
    if (page.shadows) {
        for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
            for (uint32_t s = 0; s < VMIA_VK_DS_PAGE_SIZE; ++s) {
                VkDescSetShadow *sh = &page.shadows[set * VMIA_VK_DS_PAGE_SIZE + s];
                if (c->dummy_buf) {
                    for (uint32_t i = 0; i < VMIA_VK_MAX_BUFFERS; ++i) sh->bufs[i] = bi;
                }
                if (c->dummy_img_view) {
                    for (uint32_t i = 0; i < VMIA_VK_MAX_TEXTURES; ++i) sh->imgs[i] = ii_img;
                }
                if (c->dummy_sampler) {
                    for (uint32_t i = 0; i < VMIA_VK_MAX_SAMPLERS; ++i) sh->smps[i] = ii_smp;
                }
            }
        }
    }
    fs->ds_pages[fs->ds_page_count++] = page;
    return 1;
}

static VkInlinePage *vk_inline_alloc(VkGpuCtx *c, uint32_t *page_idx, uint32_t *cursor,
                                     uint32_t aligned, uint32_t *out_off) {
    if (!c || !c->device || !c->create_buf || !c->get_buf_mem_req || !c->alloc_mem ||
        !c->bind_buf_mem || !c->map_mem || !page_idx || !cursor || !out_off || aligned == 0u) {
        return NULL;
    }
    VkFrameSlot *fs = &c->frame_slots[c->frame_slot];
    while (*page_idx < fs->inline_page_count) {
        VkInlinePage *pg = &fs->inline_pages[*page_idx];
        if (*cursor + aligned <= pg->size && pg->mapped) {
            *out_off = *cursor;
            *cursor += aligned;
            return pg;
        }
        (*page_idx)++;
        *cursor = 0u;
    }
    if (fs->inline_page_count == fs->inline_page_cap) {
        uint32_t ncap = fs->inline_page_cap ? fs->inline_page_cap * 2u : 4u;
        VkInlinePage *np = realloc(fs->inline_pages, (size_t)ncap * sizeof(*np));
        if (!np) return NULL;
        fs->inline_pages = np;
        fs->inline_page_cap = ncap;
    }
    uint32_t psize = aligned > VMIA_VK_INLINE_PAGE_SIZE ? aligned : VMIA_VK_INLINE_PAGE_SIZE;
    VkInlinePage pg;
    memset(&pg, 0, sizeof(pg));
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = psize,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    if (c->create_buf(c->device, &bci, NULL, &pg.buf) != VK_SUCCESS || !pg.buf) return NULL;
    VkMemoryRequirements req = {0};
    c->get_buf_mem_req(c->device, pg.buf, &req);
    uint32_t mt = 0;
    if (!vk_find_mem_type(c, req.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt) &&
        !vk_find_mem_type(c, req.memoryTypeBits, 0, &mt)) {
        if (c->destroy_buf) c->destroy_buf(c->device, pg.buf, NULL);
        return NULL;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size ? req.size : psize,
        .memoryTypeIndex = mt,
    };
    if (c->alloc_mem(c->device, &mai, NULL, &pg.mem) != VK_SUCCESS || !pg.mem) {
        if (c->destroy_buf) c->destroy_buf(c->device, pg.buf, NULL);
        return NULL;
    }
    (void)c->bind_buf_mem(c->device, pg.buf, pg.mem, 0);
    if (c->map_mem(c->device, pg.mem, 0, psize, 0, &pg.mapped) != VK_SUCCESS || !pg.mapped) {
        if (c->destroy_buf) c->destroy_buf(c->device, pg.buf, NULL);
        if (c->free_mem) c->free_mem(c->device, pg.mem, NULL);
        return NULL;
    }
    pg.size = psize;
    fs->inline_pages[fs->inline_page_count] = pg;
    *page_idx = fs->inline_page_count++;
    *out_off = 0u;
    *cursor = aligned;
    return &fs->inline_pages[*page_idx];
}

static int vk_init_instance_from_lib(VmiaDlHandle lib, PFN_vkGetInstanceProcAddr *out_gipa,
                                     VkInstance *out_inst, PFN_vkDestroyInstance *out_destroy_inst,
                                     PFN_vkGetPhysicalDeviceProperties *out_get_props,
                                     PFN_vkCreateDevice *out_create_dev, PFN_vkDestroyDevice *out_destroy_dev,
                                     PFN_vkCreateShaderModule *out_create_sm, PFN_vkDestroyShaderModule *out_destroy_sm,
                                     VkPhysicalDevice *out_chosen, uint32_t *out_qf_idx,
                                     uint32_t *out_dev_type, int *out_is_swiftshader) {
    if (!lib) { if (g_vk_trace) fprintf(stderr, "[vk-init] step=dlopen NULL\n"); return 0; }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)vk_dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)vk_dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) { if (g_vk_trace) fprintf(stderr, "[vk-init] step=gipa NULL\n"); return 0; }
    PFN_vkCreateInstance create_inst = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    if (!create_inst) { if (g_vk_trace) fprintf(stderr, "[vk-init] step=create_inst NULL\n"); return 0; }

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
    VkResult ci_rc = create_inst(&ici, NULL, &inst);
    if (ci_rc != VK_SUCCESS || !inst) { if (g_vk_trace) fprintf(stderr, "[vk-init] step=vkCreateInstance rc=%d\n", (int)ci_rc); return 0; }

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
        return 0;
    }

    uint32_t pcount = 0;
    if (enum_phys(inst, &pcount, NULL) != VK_SUCCESS || pcount == 0) {
        if (destroy_inst) destroy_inst(inst, NULL);
        return 0;
    }
    if (pcount > 16) pcount = 16;
    VkPhysicalDevice phys_list[16];
    if (enum_phys(inst, &pcount, phys_list) != VK_SUCCESS || pcount == 0) {
        if (destroy_inst) destroy_inst(inst, NULL);
        return 0;
    }

    VkPhysicalDevice chosen = NULL;
    uint32_t qf_idx = 0;
    uint32_t best_type = 0;
    int best_is_sws = 0;
    int best_rank = -1;
    for (uint32_t d = 0; d < pcount; ++d) {
        uint32_t qc = 0;
        get_qfp(phys_list[d], &qc, NULL);
        if (qc == 0) continue;
        if (qc > 16) qc = 16;
        VkQueueFamilyProperties qprops[16];
        get_qfp(phys_list[d], &qc, qprops);
        uint32_t found_q_idx = UINT32_MAX;
        for (uint32_t q = 0; q < qc; ++q) {
            if ((qprops[q].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) != 0) {
                found_q_idx = q;
                break;
            }
        }
        if (found_q_idx == UINT32_MAX) continue;
        uint32_t dtype = 0;
        int is_sws = 0;
        if (get_props) {
            VkPhysicalDeviceProperties dp;
            memset(&dp, 0, sizeof(dp));
            get_props(phys_list[d], &dp);
            dtype = dp.deviceType;
            if (strstr(dp.deviceName, "SwiftShader") != NULL) is_sws = 1;
        }
        // Prefer discrete GPU (2) > integrated GPU (1) > virtual GPU (3) > CPU (4) > other (0).
        int rank = (dtype == 2u) ? 4 : (dtype == 1u) ? 3 : (dtype == 3u) ? 2 : (dtype == 4u) ? 1 : 0;
        if (rank > best_rank) {
            best_rank = rank;
            best_type = dtype;
            best_is_sws = is_sws;
            chosen = phys_list[d];
            qf_idx = found_q_idx;
        }
    }
    if (!chosen) {
        if (destroy_inst) destroy_inst(inst, NULL);
        return 0;
    }
    *out_gipa = gipa;
    *out_inst = inst;
    *out_destroy_inst = destroy_inst;
    *out_get_props = get_props;
    *out_create_dev = create_dev;
    *out_destroy_dev = destroy_dev;
    *out_create_sm = create_sm;
    *out_destroy_sm = destroy_sm;
    *out_chosen = chosen;
    *out_qf_idx = qf_idx;
    *out_dev_type = best_type;
    *out_is_swiftshader = best_is_sws;
    return 1;
}

static void *vk_context_create(void) {
    VmiaDlHandle lib = vk_open_runtime();
    PFN_vkGetInstanceProcAddr gipa = NULL;
    VkInstance inst = NULL;
    PFN_vkDestroyInstance destroy_inst = NULL;
    PFN_vkGetPhysicalDeviceProperties get_props = NULL;
    PFN_vkCreateDevice create_dev = NULL;
    PFN_vkDestroyDevice destroy_dev = NULL;
    PFN_vkCreateShaderModule create_sm = NULL;
    PFN_vkDestroyShaderModule destroy_sm = NULL;
    VkPhysicalDevice chosen = NULL;
    uint32_t qf_idx = 0;
    uint32_t dev_type = 0;
    int is_sws = 0;

    int ok = vk_init_instance_from_lib(lib, &gipa, &inst, &destroy_inst, &get_props,
                                       &create_dev, &destroy_dev, &create_sm, &destroy_sm,
                                       &chosen, &qf_idx, &dev_type, &is_sws);
    if (!ok && lib) {
        vk_dlclose(lib);
        lib = NULL;
    }
    // On Linux without a hardware Vulkan GPU, automatically probe libvk_swiftshader.so directly
    // (no ICD JSON required) for faster CPU shader JIT compilation without host libLLVM dependencies.
    if (!ok || (dev_type == 4u && !is_sws)) {
        VmiaDlHandle sws_lib = vk_open_swiftshader();
        if (sws_lib) {
            PFN_vkGetInstanceProcAddr s_gipa = NULL;
            VkInstance s_inst = NULL;
            PFN_vkDestroyInstance s_destroy_inst = NULL;
            PFN_vkGetPhysicalDeviceProperties s_get_props = NULL;
            PFN_vkCreateDevice s_create_dev = NULL;
            PFN_vkDestroyDevice s_destroy_dev = NULL;
            PFN_vkCreateShaderModule s_create_sm = NULL;
            PFN_vkDestroyShaderModule s_destroy_sm = NULL;
            VkPhysicalDevice s_chosen = NULL;
            uint32_t s_qf_idx = 0, s_dev_type = 0;
            int s_is_sws = 0;
            if (vk_init_instance_from_lib(sws_lib, &s_gipa, &s_inst, &s_destroy_inst, &s_get_props,
                                          &s_create_dev, &s_destroy_dev, &s_create_sm, &s_destroy_sm,
                                          &s_chosen, &s_qf_idx, &s_dev_type, &s_is_sws)) {
                if (ok && destroy_inst) destroy_inst(inst, NULL);
                if (lib) vk_dlclose(lib);
                lib = sws_lib;
                gipa = s_gipa;
                inst = s_inst;
                destroy_inst = s_destroy_inst;
                get_props = s_get_props;
                create_dev = s_create_dev;
                destroy_dev = s_destroy_dev;
                create_sm = s_create_sm;
                destroy_sm = s_destroy_sm;
                chosen = s_chosen;
                qf_idx = s_qf_idx;
                dev_type = s_dev_type;
                ok = 1;
            } else {
                vk_dlclose(sws_lib);
            }
        }
    }
    if (!ok) {
#ifdef _WIN32
        if (g_vk_trace) fprintf(stderr, "[vk-init] failed: lib=%p ok=%d\n", (void *)lib, ok);
#else
        if (g_vk_trace) fprintf(stderr, "[vk-init] failed: lib=%p ok=%d dlerr=%s\n", (void *)lib, ok, dlerror() ? dlerror() : "(none)");
#endif
        return NULL;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qf_idx,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    uint32_t avail_features[64] = {0};
    PFN_vkGetPhysicalDeviceFeatures get_feats = (PFN_vkGetPhysicalDeviceFeatures)gipa(inst, "vkGetPhysicalDeviceFeatures");
    if (get_feats) get_feats(chosen, avail_features);
    uint32_t enabled_features[64] = {0};
    enabled_features[0] = avail_features[0] ? 1u : 0u;   /* robustBufferAccess: matches Metal bounds-checked buffer semantics */
    enabled_features[1] = avail_features[1] ? 1u : 0u;   /* fullDrawIndexUint32 */
    enabled_features[2] = avail_features[2] ? 1u : 0u;   /* imageCubeArray */
    enabled_features[3] = avail_features[3] ? 1u : 0u;   /* VkPhysicalDeviceFeatures.independentBlend */
    enabled_features[4] = avail_features[4] ? 1u : 0u;   /* geometryShader (for Fragment BuiltIn PrimitiveId) */
    enabled_features[6] = avail_features[6] ? 1u : 0u;   /* sampleRateShading */
    enabled_features[7] = avail_features[7] ? 1u : 0u;   /* dualSrcBlend */
    enabled_features[11] = avail_features[11] ? 1u : 0u; /* depthClamp */
    enabled_features[12] = avail_features[12] ? 1u : 0u; /* depthBiasClamp */
    enabled_features[13] = avail_features[13] ? 1u : 0u; /* fillModeNonSolid */
    enabled_features[16] = avail_features[16] ? 1u : 0u; /* largePoints */
    enabled_features[17] = avail_features[17] ? 1u : 0u; /* alphaToOne */
    enabled_features[19] = avail_features[19] ? 1u : 0u; /* samplerAnisotropy */
    enabled_features[20] = avail_features[20] ? 1u : 0u; /* textureCompressionETC2 */
    enabled_features[21] = avail_features[21] ? 1u : 0u; /* textureCompressionASTC_LDR */
    enabled_features[22] = avail_features[22] ? 1u : 0u; /* textureCompressionBC */
    enabled_features[23] = avail_features[23] ? 1u : 0u; /* occlusionQueryPrecise */
    enabled_features[25] = avail_features[25] ? 1u : 0u; /* vertexPipelineStoresAndAtomics */
    enabled_features[26] = avail_features[26] ? 1u : 0u; /* VkPhysicalDeviceFeatures.fragmentStoresAndAtomics */
    enabled_features[32] = avail_features[32] ? 1u : 0u; /* VkPhysicalDeviceFeatures.shaderStorageImageWriteWithoutFormat */
    enabled_features[37] = avail_features[37] ? 1u : 0u; /* shaderClipDistance */
    int has_depth_clamp = enabled_features[11] ? 1 : 0;
    int has_depth_bias_clamp = enabled_features[12] ? 1 : 0;
    int has_fill_mode_non_solid = enabled_features[13] ? 1 : 0;
    int has_alpha_to_one = enabled_features[17] ? 1 : 0;
    int has_independent_blend = enabled_features[3] ? 1 : 0;
    int has_dual_src_blend = enabled_features[7] ? 1 : 0;
    int has_anisotropy = enabled_features[19] ? 1 : 0;
    int has_tex_etc2 = enabled_features[20] ? 1 : 0;
    int has_tex_astc_ldr = enabled_features[21] ? 1 : 0;
    int has_tex_bc = enabled_features[22] ? 1 : 0;
    int has_occ_precise = enabled_features[23] ? 1 : 0;
    int has_vtx_divisor = 0;
    int has_mirror_clamp = 0;
    static const char *const kExtsBoth[2] = {"VK_EXT_vertex_attribute_divisor", "VK_KHR_sampler_mirror_clamp_to_edge"};
#ifndef __ANDROID__
    static const char *const kExtDiv[1] = {"VK_EXT_vertex_attribute_divisor"};
    static const char *const kExtMirror[1] = {"VK_KHR_sampler_mirror_clamp_to_edge"};
#endif
    struct { uint32_t sType; void *pNext; uint32_t div; uint32_t zero_div; } div_feats = {
        1000190002u, NULL, 1u, 0u,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &div_feats,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = kExtsBoth,
        .pEnabledFeatures = enabled_features,
    };
#ifdef __ANDROID__
    static const char *const kAndroidAhbExts2[] = {
        "VK_ANDROID_external_memory_android_hardware_buffer",
        "VK_EXT_queue_family_foreign",
    };
    static const char *const kAndroidAhbExts1[] = {
        "VK_ANDROID_external_memory_android_hardware_buffer",
    };
    int has_ahb_ext = 0;
    int has_ahb_foreign = 0;
    dci.pNext = NULL;
    dci.enabledExtensionCount = 2;
    dci.ppEnabledExtensionNames = kAndroidAhbExts2;
#endif
    VkDevice dev = NULL;
    VkResult dev_rc = create_dev(chosen, &dci, NULL, &dev);
#ifdef __ANDROID__
    if (dev_rc == VK_SUCCESS && dev) {
        has_ahb_ext = 1;
        has_ahb_foreign = 1;
    } else {
        dci.pNext = NULL;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = kAndroidAhbExts1;
        dev_rc = create_dev(chosen, &dci, NULL, &dev);
        if (dev_rc == VK_SUCCESS && dev) {
            has_ahb_ext = 1;
        } else {
            dci.pNext = NULL;
            dci.enabledExtensionCount = 0;
            dci.ppEnabledExtensionNames = NULL;
            dev_rc = create_dev(chosen, &dci, NULL, &dev);
        }
    }
#else
    if (dev_rc == VK_SUCCESS && dev) {
        has_vtx_divisor = 1;
        has_mirror_clamp = 1;
    } else {
        dci.pNext = &div_feats;
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = kExtDiv;
        dev_rc = create_dev(chosen, &dci, NULL, &dev);
        if (dev_rc == VK_SUCCESS && dev) {
            has_vtx_divisor = 1;
        } else {
            dci.pNext = NULL;
            dci.enabledExtensionCount = 1;
            dci.ppEnabledExtensionNames = kExtMirror;
            dev_rc = create_dev(chosen, &dci, NULL, &dev);
            if (dev_rc == VK_SUCCESS && dev) {
                has_mirror_clamp = 1;
            } else {
                dci.enabledExtensionCount = 0;
                dci.ppEnabledExtensionNames = NULL;
                dev_rc = create_dev(chosen, &dci, NULL, &dev);
            }
        }
    }
#endif
    if (dev_rc != VK_SUCCESS || !dev) {
        has_depth_clamp = 0;
        has_depth_bias_clamp = 0;
        has_fill_mode_non_solid = 0;
        has_alpha_to_one = 0;
        has_independent_blend = 0;
        has_dual_src_blend = 0;
        has_anisotropy = 0;
        has_tex_etc2 = 0;
        has_tex_astc_ldr = 0;
        has_tex_bc = 0;
        has_occ_precise = 0;
        dci.pEnabledFeatures = NULL;
        dev_rc = create_dev(chosen, &dci, NULL, &dev);
        if (dev_rc != VK_SUCCESS || !dev) {
            if (g_vk_trace) fprintf(stderr, "[vk-init] vkCreateDevice failed: rc=%d\n", (int)dev_rc);
            if (destroy_inst) destroy_inst(inst, NULL);
            vk_dlclose(lib);
            return NULL;
        }
    }
    VkPhysicalDeviceProperties dp;
    memset(&dp, 0, sizeof(dp));
    if (get_props) get_props(chosen, &dp);
    int dev_is_sws = (is_sws || strstr(dp.deviceName, "SwiftShader") != NULL) ? 1 : 0;
    if (g_vk_trace) {
        fprintf(stderr, "[vk-init] ready: dev=%s type=%u qf=%u sws=%d\n", dp.deviceName, dev_type, qf_idx, dev_is_sws);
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
    c->get_fmt_props = (PFN_vkGetPhysicalDeviceFormatProperties)gipa(inst, "vkGetPhysicalDeviceFormatProperties");
    c->create_shader_module = create_sm;
    c->destroy_shader_module = destroy_sm;
    c->alloc_mem = (PFN_vkAllocateMemory)gipa(inst, "vkAllocateMemory");
    c->free_mem = (PFN_vkFreeMemory)gipa(inst, "vkFreeMemory");
    c->map_mem = (PFN_vkMapMemory)gipa(inst, "vkMapMemory");
    c->unmap_mem = (PFN_vkUnmapMemory)gipa(inst, "vkUnmapMemory");
    c->create_buf = (PFN_vkCreateBuffer)gipa(inst, "vkCreateBuffer");
    c->destroy_buf = (PFN_vkDestroyBuffer)gipa(inst, "vkDestroyBuffer");
    c->get_buf_mem_req = (PFN_vkGetBufferMemoryRequirements)gipa(inst, "vkGetBufferMemoryRequirements");
    c->bind_buf_mem = (PFN_vkBindBufferMemory)gipa(inst, "vkBindBufferMemory");
    c->create_img = (PFN_vkCreateImage)gipa(inst, "vkCreateImage");
    c->destroy_img = (PFN_vkDestroyImage)gipa(inst, "vkDestroyImage");
    c->get_img_mem_req = (PFN_vkGetImageMemoryRequirements)gipa(inst, "vkGetImageMemoryRequirements");
    c->bind_img_mem = (PFN_vkBindImageMemory)gipa(inst, "vkBindImageMemory");
    c->create_img_view = (PFN_vkCreateImageView)gipa(inst, "vkCreateImageView");
    c->destroy_img_view = (PFN_vkDestroyImageView)gipa(inst, "vkDestroyImageView");
    c->create_sampler = (PFN_vkCreateSampler)gipa(inst, "vkCreateSampler");
    c->destroy_sampler = (PFN_vkDestroySampler)gipa(inst, "vkDestroySampler");
    c->create_fb = (PFN_vkCreateFramebuffer)gipa(inst, "vkCreateFramebuffer");
    c->destroy_fb = (PFN_vkDestroyFramebuffer)gipa(inst, "vkDestroyFramebuffer");
    c->destroy_cmd_pool = (PFN_vkDestroyCommandPool)gipa(inst, "vkDestroyCommandPool");
    c->alloc_cmd_bufs = (PFN_vkAllocateCommandBuffers)gipa(inst, "vkAllocateCommandBuffers");
    c->free_cmd_bufs = (PFN_vkFreeCommandBuffers)gipa(inst, "vkFreeCommandBuffers");
    c->begin_cmd = (PFN_vkBeginCommandBuffer)gipa(inst, "vkBeginCommandBuffer");
    c->end_cmd = (PFN_vkEndCommandBuffer)gipa(inst, "vkEndCommandBuffer");
    c->destroy_pipeline_layout = (PFN_vkDestroyPipelineLayout)gipa(inst, "vkDestroyPipelineLayout");
    c->destroy_desc_layout = (PFN_vkDestroyDescriptorSetLayout)gipa(inst, "vkDestroyDescriptorSetLayout");
    c->create_desc_pool = (PFN_vkCreateDescriptorPool)gipa(inst, "vkCreateDescriptorPool");
    c->destroy_desc_pool = (PFN_vkDestroyDescriptorPool)gipa(inst, "vkDestroyDescriptorPool");
    c->alloc_desc_sets = (PFN_vkAllocateDescriptorSets)gipa(inst, "vkAllocateDescriptorSets");
    c->update_desc_sets = (PFN_vkUpdateDescriptorSets)gipa(inst, "vkUpdateDescriptorSets");
    c->cmd_bind_desc_sets = (PFN_vkCmdBindDescriptorSets)gipa(inst, "vkCmdBindDescriptorSets");
    c->cmd_push_constants = (PFN_vkCmdPushConstants)gipa(inst, "vkCmdPushConstants");
    c->cmd_bind_vbs = (PFN_vkCmdBindVertexBuffers)gipa(inst, "vkCmdBindVertexBuffers");
    c->cmd_bind_ib = (PFN_vkCmdBindIndexBuffer)gipa(inst, "vkCmdBindIndexBuffer");
    c->cmd_draw_indexed = (PFN_vkCmdDrawIndexed)gipa(inst, "vkCmdDrawIndexed");
    c->create_render_pass = (PFN_vkCreateRenderPass)gipa(inst, "vkCreateRenderPass");
    c->destroy_render_pass = (PFN_vkDestroyRenderPass)gipa(inst, "vkDestroyRenderPass");
    c->create_pipeline_cache = (PFN_vkCreatePipelineCache)gipa(inst, "vkCreatePipelineCache");
    c->destroy_pipeline_cache = (PFN_vkDestroyPipelineCache)gipa(inst, "vkDestroyPipelineCache");
    c->get_pipeline_cache_data = (PFN_vkGetPipelineCacheData)gipa(inst, "vkGetPipelineCacheData");
    c->create_gfx_pipelines = (PFN_vkCreateGraphicsPipelines)gipa(inst, "vkCreateGraphicsPipelines");
    c->create_comp_pipelines = (PFN_vkCreateComputePipelines)gipa(inst, "vkCreateComputePipelines");
    c->destroy_pipeline = (PFN_vkDestroyPipeline)gipa(inst, "vkDestroyPipeline");
    c->cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gipa(inst, "vkCmdBindPipeline");
    c->cmd_begin_rp = (PFN_vkCmdBeginRenderPass)gipa(inst, "vkCmdBeginRenderPass");
    c->cmd_end_rp = (PFN_vkCmdEndRenderPass)gipa(inst, "vkCmdEndRenderPass");
    c->cmd_clear_color_image = (PFN_vkCmdClearColorImage)gipa(inst, "vkCmdClearColorImage");
    c->cmd_clear_ds_image = (PFN_vkCmdClearDepthStencilImage)gipa(inst, "vkCmdClearDepthStencilImage");
    c->cmd_set_vp = (PFN_vkCmdSetViewport)gipa(inst, "vkCmdSetViewport");
    c->cmd_set_scissor = (PFN_vkCmdSetScissor)gipa(inst, "vkCmdSetScissor");
    c->cmd_draw = (PFN_vkCmdDraw)gipa(inst, "vkCmdDraw");
    c->cmd_dispatch = (PFN_vkCmdDispatch)gipa(inst, "vkCmdDispatch");
    c->cmd_draw_indirect = (PFN_vkCmdDrawIndirect)gipa(inst, "vkCmdDrawIndirect");
    c->cmd_draw_indexed_indirect = (PFN_vkCmdDrawIndexedIndirect)gipa(inst, "vkCmdDrawIndexedIndirect");
    c->cmd_dispatch_indirect = (PFN_vkCmdDispatchIndirect)gipa(inst, "vkCmdDispatchIndirect");
    c->cmd_set_stencil_ref = (PFN_vkCmdSetStencilReference)gipa(inst, "vkCmdSetStencilReference");
    c->cmd_set_blend_constants = (PFN_vkCmdSetBlendConstants)gipa(inst, "vkCmdSetBlendConstants");
    c->cmd_set_depth_bias = (PFN_vkCmdSetDepthBias)gipa(inst, "vkCmdSetDepthBias");
    c->cmd_fill_buf = (PFN_vkCmdFillBuffer)gipa(inst, "vkCmdFillBuffer");
    c->cmd_copy_buf = (PFN_vkCmdCopyBuffer)gipa(inst, "vkCmdCopyBuffer");
    c->create_query_pool = (PFN_vkCreateQueryPool)gipa(inst, "vkCreateQueryPool");
    c->destroy_query_pool = (PFN_vkDestroyQueryPool)gipa(inst, "vkDestroyQueryPool");
    c->cmd_reset_query_pool = (PFN_vkCmdResetQueryPool)gipa(inst, "vkCmdResetQueryPool");
    c->cmd_begin_query = (PFN_vkCmdBeginQuery)gipa(inst, "vkCmdBeginQuery");
    c->cmd_end_query = (PFN_vkCmdEndQuery)gipa(inst, "vkCmdEndQuery");
    c->cmd_copy_query_results = (PFN_vkCmdCopyQueryPoolResults)gipa(inst, "vkCmdCopyQueryPoolResults");
    c->has_depth_clamp = has_depth_clamp;
    c->has_mirror_clamp = has_mirror_clamp;
    c->has_anisotropy = has_anisotropy;
    c->has_tex_etc2 = has_tex_etc2;
    c->has_tex_astc_ldr = has_tex_astc_ldr;
    c->has_tex_bc = has_tex_bc;
    c->is_swiftshader = dev_is_sws;
    c->has_occ_precise = has_occ_precise;
    c->has_vtx_divisor = has_vtx_divisor;
    c->has_alpha_to_one = has_alpha_to_one;
    c->has_fill_mode_non_solid = has_fill_mode_non_solid;
    c->has_independent_blend = has_independent_blend;
    c->has_dual_src_blend = has_dual_src_blend;
    c->has_depth_bias_clamp = has_depth_bias_clamp;
    if (c->create_query_pool) {
        VkQueryPoolCreateInfo qpci = {
            .sType = 11u, // VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO
            .queryType = 0u, // VK_QUERY_TYPE_OCCLUSION
            .queryCount = 256u,
        };
        (void)c->create_query_pool(dev, &qpci, NULL, &c->occ_query_pool);
    }
    c->cmd_copy_img_to_buf = (PFN_vkCmdCopyImageToBuffer)gipa(inst, "vkCmdCopyImageToBuffer");
    c->cmd_copy_buf_to_img = (PFN_vkCmdCopyBufferToImage)gipa(inst, "vkCmdCopyBufferToImage");
    c->cmd_copy_img = (PFN_vkCmdCopyImage)gipa(inst, "vkCmdCopyImage");
    c->cmd_blit_img = (PFN_vkCmdBlitImage)gipa(inst, "vkCmdBlitImage");
    c->cmd_barrier = (PFN_vkCmdPipelineBarrier)gipa(inst, "vkCmdPipelineBarrier");
    c->queue_submit = (PFN_vkQueueSubmit)gipa(inst, "vkQueueSubmit");
    c->queue_wait_idle = (PFN_vkQueueWaitIdle)gipa(inst, "vkQueueWaitIdle");
    c->create_fence = (PFN_vkCreateFence)gipa(inst, "vkCreateFence");
    c->destroy_fence = (PFN_vkDestroyFence)gipa(inst, "vkDestroyFence");
    c->wait_fences = (PFN_vkWaitForFences)gipa(inst, "vkWaitForFences");
    c->reset_fences = (PFN_vkResetFences)gipa(inst, "vkResetFences");
    if (c->create_fence) {
        VkFenceCreateInfo fci = {.sType = 8 /* VK_STRUCTURE_TYPE_FENCE_CREATE_INFO */, .flags = 0};
        (void)c->create_fence(dev, &fci, NULL, &c->async_render_fence);
        (void)c->create_fence(dev, &fci, NULL, &c->async_ahb_fence);
        (void)c->create_fence(dev, &fci, NULL, &c->sync_submit_fence);
    }
#ifndef _WIN32
    pthread_mutex_init(&c->tex_mu, NULL);
#ifdef __ANDROID__
    c->has_ahb_ext = has_ahb_ext;
    c->has_ahb_foreign = has_ahb_foreign;
    c->ahb_sock = -1;
    if (has_ahb_ext)
        c->get_ahb_props = (void *)gipa(inst, "vkGetAndroidHardwareBufferPropertiesANDROID");
#endif
#endif
    g_last_vk_ctx = c;

    PFN_vkGetPhysicalDeviceMemoryProperties get_mp =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    if (get_mp) get_mp(chosen, &c->mem_props);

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
        for (uint32_t f = 0; f < VMIA_VK_FRAME_SLOTS; ++f) {
            if (create_cp(dev, &cpci, NULL, &c->frame_slots[f].cmd_pool) == VK_SUCCESS &&
                c->frame_slots[f].cmd_pool && c->alloc_cmd_bufs) {
                VkCommandBufferAllocateInfo cbai = {
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                    .commandPool = c->frame_slots[f].cmd_pool,
                    .level = 0,
                    .commandBufferCount = 1,
                };
                (void)c->alloc_cmd_bufs(dev, &cbai, &c->frame_slots[f].cb);
            }
        }
    }
    if (c->create_pipeline_cache) {
        void *init_data = NULL;
        size_t init_size = 0;
        if (g_vk_cache_dir[0]) {
            char ppath[600];
            if (snprintf(ppath, sizeof(ppath), "%s/vk_pipeline.cache", g_vk_cache_dir) < (int)sizeof(ppath)) {
                FILE *pf = fopen(ppath, "rb");
                if (pf) {
                    if (fseek(pf, 0, SEEK_END) == 0) {
                        long sz = ftell(pf);
                        if (sz > 0 && sz <= 64 * 1024 * 1024 && fseek(pf, 0, SEEK_SET) == 0) {
                            init_data = malloc((size_t)sz);
                            if (init_data && fread(init_data, 1, (size_t)sz, pf) == (size_t)sz) {
                                init_size = (size_t)sz;
                            } else {
                                free(init_data);
                                init_data = NULL;
                            }
                        }
                    }
                    (void)fclose(pf);
                }
            }
        }
        VkPipelineCacheCreateInfo pcci = {
            .sType = 17, // VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO
            .initialDataSize = init_size,
            .pInitialData = init_data,
        };
        (void)c->create_pipeline_cache(dev, &pcci, NULL, &c->pipeline_cache);
        free(init_data);
    }

    PFN_vkCreateDescriptorSetLayout create_dsl =
        (PFN_vkCreateDescriptorSetLayout)gipa(inst, "vkCreateDescriptorSetLayout");
    if (create_dsl) {
        // Unified 3-Set Descriptor Set Layouts (exact contract in air_spirv.h):
        //   Set 0 (VERTEX):   0..15 SSBO, 16..31 SAMPLED_IMAGE, 32..39 SAMPLER (40 bindings)
        //   Set 1 (FRAGMENT): 0..15 SSBO, 16..31 SAMPLED_IMAGE, 32..39 SAMPLER (40 bindings)
        //   Set 2 (COMPUTE):  0..15 SSBO, 16..31 SAMPLED_IMAGE, 32..39 STORAGE_IMAGE, 40..47 SAMPLER (48 bindings)
        const VkFlags stage_flags[VMIA_VK_SET_COUNT] = {
            VK_SHADER_STAGE_VERTEX_BIT,
            VK_SHADER_STAGE_FRAGMENT_BIT,
            VK_SHADER_STAGE_COMPUTE_BIT,
        };
        int all_layouts_ok = 1;
        for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
            VkDescriptorSetLayoutBinding bindings[96];
            uint32_t nb = 0;
            for (uint32_t i = 0; i < VMIA_VK_MAX_BUFFERS; ++i) {
                bindings[nb++] = (VkDescriptorSetLayoutBinding){
                    .binding = VMIA_VK_BIND_BUF_BASE + i,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                    .descriptorCount = 1,
                    .stageFlags = stage_flags[set],
                };
            }
            for (uint32_t i = 0; i < VMIA_VK_MAX_TEXTURES; ++i) {
                bindings[nb++] = (VkDescriptorSetLayoutBinding){
                    .binding = VMIA_VK_BIND_TEX_BASE + i,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                    .descriptorCount = 1,
                    .stageFlags = stage_flags[set],
                };
            }
            if (set == VMIA_VK_SET_COMPUTE) {
                for (uint32_t i = 0; i < VMIA_VK_MAX_STORAGE_IMAGES; ++i) {
                    bindings[nb++] = (VkDescriptorSetLayoutBinding){
                        .binding = VMIA_VK_BIND_COMP_IMG_BASE + i,
                        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                        .descriptorCount = 1,
                        .stageFlags = stage_flags[set],
                    };
                }
                for (uint32_t i = 0; i < VMIA_VK_MAX_SAMPLERS; ++i) {
                    bindings[nb++] = (VkDescriptorSetLayoutBinding){
                        .binding = VMIA_VK_BIND_COMP_SMP_BASE + i,
                        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                        .descriptorCount = 1,
                        .stageFlags = stage_flags[set],
                    };
                }
            } else {
                for (uint32_t i = 0; i < VMIA_VK_MAX_SAMPLERS; ++i) {
                    bindings[nb++] = (VkDescriptorSetLayoutBinding){
                        .binding = VMIA_VK_BIND_SMP_BASE + i,
                        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                        .descriptorCount = 1,
                        .stageFlags = stage_flags[set],
                    };
                }
                if (set == VMIA_VK_SET_FRAGMENT) {
                    for (uint32_t i = 0; i < 4u; ++i) {
                        bindings[nb++] = (VkDescriptorSetLayoutBinding){
                            .binding = VMIA_VK_BIND_FRAG_IN_BASE + i,
                            .descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
                            .descriptorCount = 1,
                            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                        };
                    }
                    for (uint32_t i = 0; i < VMIA_VK_MAX_STORAGE_IMAGES; ++i) {
                        bindings[nb++] = (VkDescriptorSetLayoutBinding){
                            .binding = VMIA_VK_BIND_FRAG_IMG_BASE + i,
                            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                            .descriptorCount = 1,
                            .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
                        };
                    }
                }
            }
            VkDescriptorSetLayoutCreateInfo dslci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                .bindingCount = nb,
                .pBindings = bindings,
            };
            if (create_dsl(dev, &dslci, NULL, &c->desc_layouts[set]) != VK_SUCCESS || !c->desc_layouts[set]) {
                all_layouts_ok = 0;
            }
        }
        (void)all_layouts_ok;
    }

    PFN_vkCreatePipelineLayout create_pl = (PFN_vkCreatePipelineLayout)gipa(inst, "vkCreatePipelineLayout");
    if (create_pl) {
        VkPushConstantRange pcr = {
            .stageFlags = VK_SHADER_STAGE_ALL,
            .offset = 0,
            .size = (uint32_t)sizeof(VmiaVkPushConst),
        };
        int have_all_sets = (c->desc_layouts[0] && c->desc_layouts[1] && c->desc_layouts[2]);
        VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = have_all_sets ? VMIA_VK_SET_COUNT : 0u,
            .pSetLayouts = have_all_sets ? c->desc_layouts : NULL,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pcr,
        };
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
            .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        VkAttachmentReference color_ref = {
            .attachment = 0,
            .layout = VK_IMAGE_LAYOUT_GENERAL,
        };
        VkSubpassDescription subpass = {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .inputAttachmentCount = 1,
            .pInputAttachments = &color_ref,
            .colorAttachmentCount = 1,
            .pColorAttachments = &color_ref,
        };
        VkSubpassDependency deps[3] = {
            {
                .srcSubpass = 0,
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
                .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
            },
            {
                .srcSubpass = ~0u, // VK_SUBPASS_EXTERNAL
                .dstSubpass = 0,
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_READ_BIT,
                .dependencyFlags = 0,
            },
            {
                .srcSubpass = 0,
                .dstSubpass = ~0u, // VK_SUBPASS_EXTERNAL
                .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                VK_PIPELINE_STAGE_TRANSFER_BIT,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_READ_BIT,
                .dependencyFlags = 0,
            },
        };
        VkRenderPassCreateInfo rpci = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = 1,
            .pAttachments = &color_att,
            .subpassCount = 1,
            .pSubpasses = &subpass,
            .dependencyCount = 3,
            .pDependencies = deps,
        };
        (void)create_rp(dev, &rpci, NULL, &c->default_rp);
        color_att.loadOp = 0; // VK_ATTACHMENT_LOAD_OP_LOAD
        color_att.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
        (void)create_rp(dev, &rpci, NULL, &c->load_rp);
    }

    // Create 256 KiB host-visible buffer (first 4 KiB zeroed dummy + 252 KiB inline bytes staging),
    // 1x1 image+view, and sampler to pre-populate DescriptorSet 0 and vertex buffer slots 0..3.
    if (c->create_buf && c->get_buf_mem_req && c->alloc_mem && c->bind_buf_mem) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = 65536,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        };
        if (c->create_buf(dev, &bci, NULL, &c->dummy_buf) == VK_SUCCESS && c->dummy_buf) {
            VkMemoryRequirements req = {0};
            c->get_buf_mem_req(dev, c->dummy_buf, &req);
            uint32_t mt = 0;
            int ok_mt = (vk_find_mem_type(c, req.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt) ||
                         vk_find_mem_type(c, req.memoryTypeBits, 0, &mt));
            if (ok_mt) {
                VkMemoryAllocateInfo mai = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .allocationSize = req.size ? req.size : 65536,
                    .memoryTypeIndex = mt,
                };
                if (c->alloc_mem(dev, &mai, NULL, &c->dummy_buf_mem) == VK_SUCCESS && c->dummy_buf_mem) {
                    (void)c->bind_buf_mem(dev, c->dummy_buf, c->dummy_buf_mem, 0);
                    void *p = NULL;
                    if (c->map_mem && c->unmap_mem &&
                        c->map_mem(dev, c->dummy_buf_mem, 0, 65536, 0, &p) == VK_SUCCESS && p) {
                        memset(p, 0, 65536);
                        static const float kIdent[16] = {
                            1.0f, 0.0f, 0.0f, 0.0f,
                            0.0f, 1.0f, 0.0f, 0.0f,
                            0.0f, 0.0f, 1.0f, 0.0f,
                            0.0f, 0.0f, 0.0f, 1.0f,
                        };
                        memcpy(p, kIdent, sizeof(kIdent));
                        // Offset 64: half4(1.0, 1.0, 1.0, 1.0) default vertex color for shaders without loc=3.
                        static const uint16_t kWhiteHalf4[4] = {0x3c00u, 0x3c00u, 0x3c00u, 0x3c00u};
                        memcpy((uint8_t *)p + 64, kWhiteHalf4, sizeof(kWhiteHalf4));
                        // Offset 80: solid white BGRA8 pixel for dummy_img.
                        static const uint8_t kWhitePx[4] = {255u, 255u, 255u, 255u};
                        memcpy((uint8_t *)p + 80, kWhitePx, sizeof(kWhitePx));
                        c->unmap_mem(dev, c->dummy_buf_mem);
                    }
                }
            }
        }
    }
    if (c->create_img && c->get_img_mem_req && c->alloc_mem && c->bind_img_mem && c->create_img_view) {
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = 1,
            .format = VK_FORMAT_B8G8R8A8_UNORM,
            .extent = {1, 1, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = 1,
            .tiling = 0,
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
        };
        if (c->create_img(dev, &ici, NULL, &c->dummy_img) == VK_SUCCESS && c->dummy_img) {
            VkMemoryRequirements req = {0};
            c->get_img_mem_req(dev, c->dummy_img, &req);
            uint32_t mt = 0;
            if (vk_find_mem_type(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt) ||
                vk_find_mem_type(c, req.memoryTypeBits, 0, &mt)) {
                VkMemoryAllocateInfo mai = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .allocationSize = req.size ? req.size : 4096,
                    .memoryTypeIndex = mt,
                };
                if (c->alloc_mem(dev, &mai, NULL, &c->dummy_img_mem) == VK_SUCCESS && c->dummy_img_mem) {
                    (void)c->bind_img_mem(dev, c->dummy_img, c->dummy_img_mem, 0);
                    VkImageViewCreateInfo ivci = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                        .image = c->dummy_img,
                        .viewType = 1,
                        .format = VK_FORMAT_B8G8R8A8_UNORM,
                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    };
                    (void)c->create_img_view(dev, &ivci, NULL, &c->dummy_img_view);
                    // Upload solid white (255,255,255,255) into dummy_img and transition to SHADER_READ_ONLY_OPTIMAL.
                    if (c->dummy_buf && c->cmd_pool && c->alloc_cmd_bufs && c->begin_cmd && c->end_cmd &&
                        c->cmd_barrier && c->cmd_copy_buf_to_img && c->queue_submit && c->queue_wait_idle) {
                        VkCommandBuffer cb = NULL;
                        VkCommandBufferAllocateInfo cbai = {
                            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                            .commandPool = c->cmd_pool, .commandBufferCount = 1,
                        };
                        if (c->alloc_cmd_bufs(dev, &cbai, &cb) == VK_SUCCESS && cb) {
                            VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = 0x1};
                            (void)c->begin_cmd(cb, &bi);
                            VkImageMemoryBarrier to_dst = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                                .image = c->dummy_img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           0, 0, NULL, 0, NULL, 1, &to_dst);
                            VkBufferImageCopy bic = {
                                .bufferOffset = 80,
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {1, 1, 1},
                            };
                            c->cmd_copy_buf_to_img(cb, c->dummy_buf, c->dummy_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
                            VkImageMemoryBarrier to_ro = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                                .image = c->dummy_img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                           0, 0, NULL, 0, NULL, 1, &to_ro);
                            (void)c->end_cmd(cb);
                            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                            if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) (void)c->queue_wait_idle(c->queue);
                            if (c->free_cmd_bufs) c->free_cmd_bufs(dev, c->cmd_pool, 1, &cb);
                        }
                    }
                }
            }
        }
    }
    if (c->create_sampler) {
        VkSamplerCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = 1, .minFilter = 1,
            .mipmapMode = 1, /* VK_SAMPLER_MIPMAP_MODE_LINEAR */
            .addressModeU = 2, .addressModeV = 2, .addressModeW = 2, /* CLAMP_TO_EDGE */
            .maxLod = 16.0f,
        };
        (void)c->create_sampler(dev, &sci, NULL, &c->dummy_sampler);
    }
    // Allocate the initial growable DescriptorSet pool page (256 sets/stage), pre-populated with fallbacks.
    (void)vk_desc_pool_grow(c);

    c->soft_ctx = kernel_gpu_soft_backend.context_create();

    snprintf(c->device_name, sizeof(c->device_name), "VMIA Vulkan (AIR->SPIR-V)");
    if (get_props) {
        VkPhysicalDeviceProperties props;
        memset(&props, 0, sizeof(props));
        get_props(chosen, &props);
        if (props.deviceName[0]) {
            snprintf(c->device_name, sizeof(c->device_name), "VMIA Vulkan (%s)", props.deviceName);
        }
        if (props.deviceType == 4u || strstr(props.deviceName, "SwiftShader") || strstr(props.deviceName, "llvmpipe")) {
            c->is_software = 1;
        }
        if (strstr(props.deviceName, "Adreno")) {
            c->is_adreno = 1;
            if (strstr(props.deviceName, "Adreno (TM) 5") || strstr(props.deviceName, "Adreno 5")) {
                c->is_adreno_5xx = 1;
            }
        }
        if (props.vendorID == 0x106Bu || strstr(props.deviceName, "Apple")) {
            c->is_apple_gpu = 1;
        }
    }
#ifndef _WIN32
    if (pthread_mutex_init(&c->submit_mu, NULL) == 0) {
        c->submit_mu_ready = 1;
    }
    if (pthread_mutex_init(&c->rp_mu, NULL) == 0) {
        c->rp_mu_ready = 1;
    }
    // On Adreno the submitting thread waits for the queue itself: that is the only way its drivers have
    // been run with (an Adreno 512).
    if (!c->is_adreno && pthread_mutex_init(&c->async_mu, NULL) == 0) {
        if (pthread_cond_init(&c->async_cv, NULL) == 0) {
            c->async_ready = 1;
        } else {
            (void)pthread_mutex_destroy(&c->async_mu);
        }
    }
#endif
    return c;
}

static void vk_pipeline_cache_save(VkGpuCtx *c) {
    if (!c || !c->device || !c->pipeline_cache || !c->get_pipeline_cache_data || !g_vk_cache_dir[0]) return;
    size_t sz = 0;
    if (c->get_pipeline_cache_data(c->device, c->pipeline_cache, &sz, NULL) != VK_SUCCESS ||
        sz == 0 || sz > 64 * 1024 * 1024) return;
    void *buf = malloc(sz);
    if (!buf) return;
    if (c->get_pipeline_cache_data(c->device, c->pipeline_cache, &sz, buf) == VK_SUCCESS && sz > 0) {
        char path[600], tmp[620];
        if (snprintf(path, sizeof(path), "%s/vk_pipeline.cache", g_vk_cache_dir) < (int)sizeof(path) &&
            snprintf(tmp, sizeof(tmp), "%s.tmp.%p", path, (void *)c) < (int)sizeof(tmp)) {
            FILE *f = fopen(tmp, "wb");
            if (f) {
                int ok = fwrite(buf, 1, sz, f) == sz;
                if (fclose(f) != 0) ok = 0; // a full disk may say so only here
                if (ok) (void)rename(tmp, path);
                else (void)remove(tmp);
            }
        }
    }
    free(buf);
}

static void vk_pipeline_cache_maybe_save(VkGpuCtx *c) {
    if (!c || !c->pipeline_cache || !g_vk_cache_dir[0]) return;
    if (++c->pipeline_cache_dirty < 32u) return;
    int64_t now = vk_now_ns();
    if (c->pipeline_cache_saved_ns && now - c->pipeline_cache_saved_ns < 30000000000LL) return;
    c->pipeline_cache_dirty = 0u;
    c->pipeline_cache_saved_ns = now;
#ifndef _WIN32
    if (c->async_ready == 2) {
        (void)pthread_mutex_lock(&c->async_mu);
        c->async_save_cache = 1;
        (void)pthread_cond_signal(&c->async_cv);
        (void)pthread_mutex_unlock(&c->async_mu);
        return;
    }
#endif
    vk_pipeline_cache_save(c);
}

static void vk_async_drain(VkGpuCtx *c);
static void vk_async_shutdown(VkGpuCtx *c);

static void vk_context_destroy(void *ctx) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    if (!c) return;
    if (g_last_vk_ctx == c) g_last_vk_ctx = NULL;
#ifdef __ANDROID__
    if (c->ahb_sock >= 0) { close(c->ahb_sock); c->ahb_sock = -1; }
    for (int i = 0; i < 2; ++i) {
        if (c->ahb_img[i] && c->device && c->destroy_img) c->destroy_img(c->device, c->ahb_img[i], NULL);
        if (c->ahb_mem[i] && c->device && c->free_mem) c->free_mem(c->device, c->ahb_mem[i], NULL);
    }
    if (c->ahb_dl) {
        void (*ahb_rel)(void *) = (void (*)(void *))vk_dlsym(c->ahb_dl, "AHardwareBuffer_release");
        if (ahb_rel) {
            if (c->ahb_buf[0]) ahb_rel(c->ahb_buf[0]);
            if (c->ahb_buf[1]) ahb_rel(c->ahb_buf[1]);
        }
        vk_dlclose(c->ahb_dl);
        c->ahb_dl = NULL;
    }
#endif
    vk_async_shutdown(c);
    free(c->pending_uploads);
    c->pending_uploads = NULL;
    c->pending_upload_count = 0;
    c->pending_upload_cap = 0;
#ifndef _WIN32
    if (c->submit_mu_ready) {
        (void)pthread_mutex_destroy(&c->submit_mu);
        c->submit_mu_ready = 0;
    }
    if (c->rp_mu_ready) {
        (void)pthread_mutex_destroy(&c->rp_mu);
        c->rp_mu_ready = 0;
    }
#endif
    vk_pipeline_cache_save(c);
    if (c->pipeline_cache && c->device && c->destroy_pipeline_cache)
        c->destroy_pipeline_cache(c->device, c->pipeline_cache, NULL);
    if (c->soft_ctx) kernel_gpu_soft_backend.context_destroy(c->soft_ctx);
    if (c->dummy_sampler && c->device && c->destroy_sampler) c->destroy_sampler(c->device, c->dummy_sampler, NULL);
    if (c->dummy_img_view && c->device && c->destroy_img_view) c->destroy_img_view(c->device, c->dummy_img_view, NULL);
    if (c->dummy_img && c->device && c->destroy_img) c->destroy_img(c->device, c->dummy_img, NULL);
    if (c->dummy_img_mem && c->device && c->free_mem) c->free_mem(c->device, c->dummy_img_mem, NULL);
    if (c->mega_img && c->device && c->destroy_img) c->destroy_img(c->device, c->mega_img, NULL);
    if (c->async_render_fence && c->device && c->destroy_fence)
        c->destroy_fence(c->device, c->async_render_fence, NULL);
    if (c->async_ahb_fence && c->device && c->destroy_fence)
        c->destroy_fence(c->device, c->async_ahb_fence, NULL);
    if (c->sync_submit_fence && c->device && c->destroy_fence)
        c->destroy_fence(c->device, c->sync_submit_fence, NULL);
    if (c->mega_mem && c->device && c->free_mem) c->free_mem(c->device, c->mega_mem, NULL);
    if (c->dummy_buf && c->device && c->destroy_buf) c->destroy_buf(c->device, c->dummy_buf, NULL);
    if (c->dummy_buf_mem && c->device && c->free_mem) c->free_mem(c->device, c->dummy_buf_mem, NULL);
    if (c->load_rp && c->device && c->destroy_render_pass) c->destroy_render_pass(c->device, c->load_rp, NULL);
    if (c->default_rp && c->device && c->destroy_render_pass) c->destroy_render_pass(c->device, c->default_rp, NULL);
    for (uint32_t i = 0; i < c->rp_cache_count; ++i) {
        if (c->rp_cache[i].rp && c->device && c->destroy_render_pass)
            c->destroy_render_pass(c->device, c->rp_cache[i].rp, NULL);
    }
    for (uint32_t f = 0; f < VMIA_VK_FRAME_SLOTS; ++f) {
        VkFrameSlot *fs = &c->frame_slots[f];
        for (uint32_t i = 0; i < fs->inline_page_count; ++i) {
            if (fs->inline_pages[i].mapped && fs->inline_pages[i].mem && c->device && c->unmap_mem)
                c->unmap_mem(c->device, fs->inline_pages[i].mem);
            if (fs->inline_pages[i].buf && c->device && c->destroy_buf)
                c->destroy_buf(c->device, fs->inline_pages[i].buf, NULL);
            if (fs->inline_pages[i].mem && c->device && c->free_mem)
                c->free_mem(c->device, fs->inline_pages[i].mem, NULL);
        }
        free(fs->inline_pages);
        for (uint32_t i = 0; i < fs->ds_page_count; ++i) {
            if (fs->ds_pages[i].pool && c->device && c->destroy_desc_pool)
                c->destroy_desc_pool(c->device, fs->ds_pages[i].pool, NULL);
            free(fs->ds_pages[i].shadows);
        }
        free(fs->ds_pages);
        if (fs->cmd_pool && c->device && c->destroy_cmd_pool)
            c->destroy_cmd_pool(c->device, fs->cmd_pool, NULL);
    }
    while (c->mem_slabs) {
        VkMemSlab *sl = c->mem_slabs;
        c->mem_slabs = sl->next;
        if (sl->mapped && sl->mem && c->device && c->unmap_mem) c->unmap_mem(c->device, sl->mem);
        if (sl->mem && c->device && c->free_mem) c->free_mem(c->device, sl->mem, NULL);
        free(sl);
    }
    if (c->empty_layout && c->device && c->destroy_pipeline_layout)
        c->destroy_pipeline_layout(c->device, c->empty_layout, NULL);
    free(c->ds_batch_ws);
    free(c->ds_batch_bis);
    free(c->ds_batch_iis);
    for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
        if (c->desc_layouts[set] && c->device && c->destroy_desc_layout)
            c->destroy_desc_layout(c->device, c->desc_layouts[set], NULL);
    }
    if (c->occ_query_pool && c->device && c->destroy_query_pool) c->destroy_query_pool(c->device, c->occ_query_pool, NULL);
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
        caps->flags |= 0x10u; // Desktop Vulkan GPU (no Apple Silicon TBDR programmable framebuffer fetch)
    }
}

static uint64_t vk_fnv1a(uint64_t h, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void *vk_library_create(void *ctx, const void *data, size_t size, int is_source) {
    (void)ctx;
    if (is_source) {
        // Vulkan backend consumes compiled AIR (.metallib), not raw MSL source; return NULL so
        // VMIAMetal.m compiles MSL in-process via MTLCompiler.framework and resubmits as AIR.
        return NULL;
    }
    VkGpuLibrary *lib = calloc(1, sizeof(*lib));
    if (!lib) return NULL;
    atomic_init(&lib->refs, 1u);
    if (!is_source && data && size >= 0x58) {
        const void *parse_data = data;
        int copy_buf = 1;
#ifndef _WIN32
        // For large metallibs (>256 KiB, e.g. QuartzCore/RenderBox/CoreUI default.metallib),
        // back them with a shared read-only file mmap in g_vk_cache_dir instead of malloc+memcpy
        // so all graphics processes share clean evictable page cache with 0 Private_Dirty heap.
        if (size > 262144u && g_vk_cache_dir[0]) {
            const uint8_t *bytes = (const uint8_t *)data;
            uint64_t sh = vk_fnv1a(UINT64_C(14695981039346656037), &size, sizeof(size));
            sh = vk_fnv1a(sh, bytes, 65536u);
            sh = vk_fnv1a(sh, bytes + (size / 2u) - 32768u, 65536u);
            sh = vk_fnv1a(sh, bytes + size - 65536u, 65536u);
            char path[600];
            if (snprintf(path, sizeof(path), "%s/mtlb_%016llx_%zu.bin",
                         g_vk_cache_dir, (unsigned long long)sh, size) < (int)sizeof(path)) {
                int fd = open(path, O_RDONLY | O_CLOEXEC);
                struct stat st;
                if (fd >= 0 && (fstat(fd, &st) != 0 || (size_t)st.st_size != size)) {
                    close(fd);
                    fd = -1;
                }
                if (fd < 0) {
                    char tmp[640];
                    if (snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%p", path, (long)getpid(), (void *)lib) < (int)sizeof(tmp)) {
                        int wfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                        if (wfd >= 0) {
                            size_t done = 0;
                            while (done < size) {
                                ssize_t n = write(wfd, bytes + done, size - done);
                                if (n <= 0) break;
                                done += (size_t)n;
                            }
                            close(wfd);
                            if (done == size && rename(tmp, path) == 0) {
                                fd = open(path, O_RDONLY | O_CLOEXEC);
                            } else {
                                (void)unlink(tmp);
                            }
                        }
                    }
                }
                if (fd >= 0) {
                    void *m = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
                    close(fd);
                    if (m != MAP_FAILED) {
                        lib->mmap_buf = m;
                        lib->mmap_size = size;
                        parse_data = m;
                        copy_buf = 0;
                    }
                }
            }
        }
#endif
        if (air_mtlb_parse(&lib->mtlb, parse_data, size, copy_buf) == 0) {
            lib->has_mtlb = 1;
            uint64_t h = vk_fnv1a(UINT64_C(14695981039346656037), &size, sizeof(size));
            h = vk_fnv1a(h, &lib->mtlb.func_count, sizeof(lib->mtlb.func_count));
            if (size <= 262144u) {
                lib->mtlb_hash = vk_fnv1a(h, data, size);
            } else {
                // Sample head, middle, and tail 64 KiB windows so 128 MiB system metallibs
                // (e.g. QuartzCore default.metallib) hash in <0.2ms instead of ~400ms.
                const uint8_t *bytes = (const uint8_t *)data;
                h = vk_fnv1a(h, bytes, 65536u);
                h = vk_fnv1a(h, bytes + (size / 2u) - 32768u, 65536u);
                lib->mtlb_hash = vk_fnv1a(h, bytes + size - 65536u, 65536u);
            }
        } else {
#ifndef _WIN32
            if (lib->mmap_buf && lib->mmap_size) {
                munmap(lib->mmap_buf, lib->mmap_size);
                lib->mmap_buf = NULL;
                lib->mmap_size = 0;
            }
#endif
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
    if (!lib || (!lib->has_mtlb && lib->stitched_count == 0) || !out_buf || out_cap == 0) {
        if (out_len) *out_len = 0;
        return 0;
    }
    size_t pos = 0;
    if (lib->has_mtlb) {
        for (size_t i = 0; i < lib->mtlb.func_count; ++i) {
            const char *name = lib->mtlb.funcs[i].name;
            if (!name) continue;
            size_t nlen = strlen(name);
            if (pos + nlen + 1 > out_cap) break;
            memcpy(out_buf + pos, name, nlen + 1);
            pos += nlen + 1;
        }
    }
    for (uint32_t i = 0; i < lib->stitched_count; ++i) {
        const char *name = lib->stitched_fns[i].name;
        if (!name[0]) continue;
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
    if (lib && name) {
        if (lib->stitched_count > 0) {
            for (uint32_t i = 0; i < lib->stitched_count; ++i) {
                if (strcmp(lib->stitched_fns[i].name, name) == 0) return 3u; // AIR_FUNC_KERNEL
            }
        }
        if (lib->has_mtlb) {
            const AirMtlbFunction *fn = air_mtlb_find(&lib->mtlb, name);
            if (fn) {
                if (fn->type == AIR_FUNC_VERTEX) return 1u;
                if (fn->type == AIR_FUNC_FRAGMENT) return 2u;
                if (fn->type == AIR_FUNC_KERNEL) return 3u;
                if (fn->type == AIR_FUNC_VISIBLE) return 5u;
            }
        }
    }
    return kernel_gpu_soft_backend.get_function_type(c ? c->soft_ctx : NULL, NULL, name);
}

void kernel_gpu_vulkan_set_air_mode(int mode) {
    (void)mode; // Vulkan backend always uses host libLLVM (air_llvm.c); no pure-C skeleton fallback.
}

void kernel_gpu_vulkan_set_trace(int level) {
    if (level < 0) {
        g_vk_perf = 1;
        g_vk_trace = 0;
    } else {
        g_vk_trace = level;
        g_vk_perf = (level >= 1) ? 1 : 0;
    }
}

void kernel_gpu_vulkan_set_cache_dir(const char *dir) {
    if (!dir || !dir[0]) {
        g_vk_cache_dir[0] = '\0';
        return;
    }
    snprintf(g_vk_cache_dir, sizeof(g_vk_cache_dir), "%s", dir);
}

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t word_count;
    uint32_t stage;
    uint32_t binding_count;
    uint32_t translated_insts;
    uint32_t lowered_intrinsics;
    uint32_t fallback_intrinsics;
    uint32_t inline_sampler_states[4];
    uint32_t inline_sampler_mask;
    uint32_t cube_read_mask;
    uint32_t frag_color_out_mask;
    uint32_t dref_sampler_mask;
    uint32_t argbuf_entry_count;
    uint32_t argbuf_encoded_len[16];
    uint32_t has_vp_idx_out;
    uint32_t patch_type;
    uint32_t patch_cp_count;
    uint32_t patch_cp_attr_count;
    uint8_t patch_cp_attr_locs[16];
    uint32_t tile_imgblk_mask;
    uint32_t comp_stage_in_count;
    uint8_t comp_stage_in_locs[16];
    uint32_t has_barycentric;
    uint32_t varying_count;
    char entry_name[128];
} VkSpvCacheHdr;

static int vk_spv_cache_load(uint64_t key, AirSpirvModule *out) {
    if (!g_vk_cache_dir[0] || !out) return -1;
    char path[600];
    if (snprintf(path, sizeof(path), "%s/spv_%016llx.bin", g_vk_cache_dir, (unsigned long long)key) >= (int)sizeof(path))
        return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    VkSpvCacheHdr hdr;
    int rc = -1;
    if (fread(&hdr, sizeof(hdr), 1, f) == 1 && hdr.magic == 0x56505356u && hdr.version == 15u &&
        hdr.word_count >= 5u && hdr.word_count <= (4u * 1024u * 1024u) && hdr.binding_count <= 64u &&
        hdr.argbuf_entry_count <= 32u && hdr.varying_count <= 16u) {
        AirSpirvBinding bindings[64];
        AirSpirvArgBufEntry argbufs[32];
        AirSpirvVarying varyings[16];
        memset(bindings, 0, sizeof(bindings));
        memset(argbufs, 0, sizeof(argbufs));
        memset(varyings, 0, sizeof(varyings));
        if ((hdr.binding_count == 0 || fread(bindings, sizeof(AirSpirvBinding), hdr.binding_count, f) == hdr.binding_count) &&
            (hdr.argbuf_entry_count == 0 || fread(argbufs, sizeof(AirSpirvArgBufEntry), hdr.argbuf_entry_count, f) == hdr.argbuf_entry_count) &&
            (hdr.varying_count == 0 || fread(varyings, sizeof(AirSpirvVarying), hdr.varying_count, f) == hdr.varying_count)) {
            uint32_t *words = malloc((size_t)hdr.word_count * sizeof(uint32_t));
            if (words && fread(words, sizeof(uint32_t), hdr.word_count, f) == hdr.word_count) {
                memset(out, 0, sizeof(*out));
                out->words = words;
                out->word_count = hdr.word_count;
                out->stage = (AirFuncType)hdr.stage;
                memcpy(out->entry_name, hdr.entry_name, sizeof(out->entry_name));
                out->entry_name[sizeof(out->entry_name) - 1] = '\0';
                if (hdr.binding_count) memcpy(out->bindings, bindings, hdr.binding_count * sizeof(AirSpirvBinding));
                out->binding_count = hdr.binding_count;
                if (hdr.argbuf_entry_count) memcpy(out->argbuf_entries, argbufs, hdr.argbuf_entry_count * sizeof(AirSpirvArgBufEntry));
                out->argbuf_entry_count = hdr.argbuf_entry_count;
                memcpy(out->argbuf_encoded_len, hdr.argbuf_encoded_len, sizeof(out->argbuf_encoded_len));
                if (hdr.varying_count) memcpy(out->varyings, varyings, hdr.varying_count * sizeof(AirSpirvVarying));
                out->varying_count = (uint8_t)hdr.varying_count;
                out->translated_insts = hdr.translated_insts;
                out->lowered_intrinsics = hdr.lowered_intrinsics;
                out->fallback_intrinsics = hdr.fallback_intrinsics;
                memcpy(out->inline_sampler_states, hdr.inline_sampler_states, sizeof(out->inline_sampler_states));
                out->inline_sampler_mask = (uint8_t)hdr.inline_sampler_mask;
                out->cube_read_mask = (uint16_t)hdr.cube_read_mask;
                out->frag_color_out_mask = (uint8_t)hdr.frag_color_out_mask;
                out->dref_sampler_mask = (uint16_t)hdr.dref_sampler_mask;
                out->has_vp_idx_out = (uint8_t)hdr.has_vp_idx_out;
                out->patch_type = (uint8_t)hdr.patch_type;
                out->patch_cp_count = (uint8_t)hdr.patch_cp_count;
                out->patch_cp_attr_count = (uint8_t)hdr.patch_cp_attr_count;
                memcpy(out->patch_cp_attr_locs, hdr.patch_cp_attr_locs, sizeof(out->patch_cp_attr_locs));
                out->tile_imgblk_mask = (uint8_t)hdr.tile_imgblk_mask;
                out->comp_stage_in_count = (uint8_t)hdr.comp_stage_in_count;
                memcpy(out->comp_stage_in_locs, hdr.comp_stage_in_locs, sizeof(out->comp_stage_in_locs));
                out->has_barycentric = (uint8_t)hdr.has_barycentric;
                rc = 0;
            } else {
                free(words);
            }
        }
    }
    (void)fclose(f);
    return rc;
}

static void vk_log_fallback_intrinsics(const char *fn_name, const AirSpirvModule *spv) {
    if (!spv || spv->fallback_intrinsics == 0u || g_vk_trace < 1) return;
    fprintf(stderr, "[vk-fallback] fn=%s count=%u", fn_name ? fn_name : "?", spv->fallback_intrinsics);
    for (uint8_t i = 0; i < spv->fallback_name_count; ++i) {
        fprintf(stderr, "%s%s", (i == 0u) ? " names=" : ",", spv->fallback_names[i]);
    }
    fprintf(stderr, "\n");
}

// Dump a self-contained AIR repro bundle (<cache_dir>/repros/<fn>_<hash>.{air,meta.txt})
// whenever shader translation, SPIR-V structural validation, or vkCreateShaderModule fails.
static void vk_dump_repro_bundle(const AirMtlb *mtlb, const char *fn_name, uint64_t key,
                                 const uint32_t *fc_ids, const char *const *fc_names,
                                 const AirLlvmFcVal *fc_raw, uint32_t fc_cnt,
                                 int tr_rc, int val_rc, VkResult vk_rc, const AirSpirvModule *spv) {
    if (!g_vk_cache_dir[0] || !fn_name || !fn_name[0]) return;
    char dir[560];
    if (snprintf(dir, sizeof(dir), "%s/repros", g_vk_cache_dir) >= (int)sizeof(dir)) return;
#ifndef _WIN32
    (void)mkdir(dir, 0755);
#endif
    char safe[64];
    size_t si = 0;
    for (size_t i = 0; fn_name[i] && si + 1 < sizeof(safe); ++i) {
        char ch = fn_name[i];
        safe[si++] = ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '_' || ch == '-') ? ch : '_';
    }
    safe[si] = '\0';
    char meta_path[640], air_path[640];
    if (snprintf(meta_path, sizeof(meta_path), "%s/%s_%016llx.meta.txt",
                 dir, safe, (unsigned long long)key) >= (int)sizeof(meta_path)) return;
    FILE *mf = fopen(meta_path, "w");
    if (mf) {
        fprintf(mf, "function=%s\ntr_rc=%d\nval_rc=%d\nvk_rc=%d\nword_count=%zu\nlowered=%u\nfallback=%u\n",
                fn_name, tr_rc, val_rc, (int)vk_rc,
                spv ? spv->word_count : 0u,
                spv ? spv->lowered_intrinsics : 0u,
                spv ? spv->fallback_intrinsics : 0u);
        if (spv) {
            for (uint8_t i = 0; i < spv->fallback_name_count; ++i)
                fprintf(mf, "fallback_name[%u]=%s\n", i, spv->fallback_names[i]);
        }
        for (uint32_t i = 0; i < fc_cnt; ++i) {
            uint32_t w0 = 0;
            if (fc_raw) memcpy(&w0, fc_raw[i].bytes, 4);
            fprintf(mf, "fc[%u]: id=%u name=%s val=%u\n",
                    i, fc_ids ? fc_ids[i] : 0u, (fc_names && fc_names[i]) ? fc_names[i] : "", w0);
        }
        (void)fclose(mf);
    }
    if (mtlb && snprintf(air_path, sizeof(air_path), "%s/%s_%016llx.air",
                         dir, safe, (unsigned long long)key) < (int)sizeof(air_path)) {
        const AirMtlbFunction *mfn = air_mtlb_find(mtlb, fn_name);
        if (mfn && mfn->bitcode_size > 0 && mfn->bitcode_offset + mfn->bitcode_size <= mtlb->slice_size) {
            FILE *af = fopen(air_path, "wb");
            if (af) {
                (void)fwrite(mtlb->slice + mfn->bitcode_offset, 1, (size_t)mfn->bitcode_size, af);
                (void)fclose(af);
            }
        }
    }
    fprintf(stderr, "[vk-repro] dumped %s (tr=%d val=%d vk=%d)\n", meta_path, tr_rc, val_rc, (int)vk_rc);
}

static void vk_spv_cache_save(uint64_t key, const AirSpirvModule *spv) {
    if (!g_vk_cache_dir[0] || !spv || !spv->words || spv->word_count < 5u || spv->binding_count > 64u) return;
    char path[600], tmp[620];
    if (snprintf(path, sizeof(path), "%s/spv_%016llx.bin", g_vk_cache_dir, (unsigned long long)key) >= (int)sizeof(path) ||
        snprintf(tmp, sizeof(tmp), "%s.tmp.%p", path, (const void *)spv) >= (int)sizeof(tmp)) return;
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    VkSpvCacheHdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = 0x56505356u;
    hdr.version = 15u;
    hdr.word_count = (uint32_t)spv->word_count;
    hdr.stage = (uint32_t)spv->stage;
    hdr.binding_count = spv->binding_count;
    hdr.translated_insts = spv->translated_insts;
    hdr.lowered_intrinsics = spv->lowered_intrinsics;
    hdr.fallback_intrinsics = spv->fallback_intrinsics;
    memcpy(hdr.inline_sampler_states, spv->inline_sampler_states, sizeof(hdr.inline_sampler_states));
    hdr.inline_sampler_mask = spv->inline_sampler_mask;
    hdr.cube_read_mask = spv->cube_read_mask;
    hdr.frag_color_out_mask = spv->frag_color_out_mask;
    hdr.dref_sampler_mask = spv->dref_sampler_mask;
    hdr.argbuf_entry_count = spv->argbuf_entry_count;
    memcpy(hdr.argbuf_encoded_len, spv->argbuf_encoded_len, sizeof(hdr.argbuf_encoded_len));
    hdr.has_vp_idx_out = spv->has_vp_idx_out;
    hdr.patch_type = spv->patch_type;
    hdr.patch_cp_count = spv->patch_cp_count;
    hdr.patch_cp_attr_count = spv->patch_cp_attr_count;
    memcpy(hdr.patch_cp_attr_locs, spv->patch_cp_attr_locs, sizeof(hdr.patch_cp_attr_locs));
    hdr.tile_imgblk_mask = spv->tile_imgblk_mask;
    hdr.comp_stage_in_count = spv->comp_stage_in_count;
    memcpy(hdr.comp_stage_in_locs, spv->comp_stage_in_locs, sizeof(hdr.comp_stage_in_locs));
    hdr.has_barycentric = spv->has_barycentric;
    hdr.varying_count = spv->varying_count;
    memcpy(hdr.entry_name, spv->entry_name, sizeof(hdr.entry_name));
    int ok = fwrite(&hdr, sizeof(hdr), 1, f) == 1 &&
             (spv->binding_count == 0 || fwrite(spv->bindings, sizeof(AirSpirvBinding), spv->binding_count, f) == spv->binding_count) &&
             (spv->argbuf_entry_count == 0 || fwrite(spv->argbuf_entries, sizeof(AirSpirvArgBufEntry), spv->argbuf_entry_count, f) == spv->argbuf_entry_count) &&
             (spv->varying_count == 0 || fwrite(spv->varyings, sizeof(AirSpirvVarying), spv->varying_count, f) == spv->varying_count) &&
             fwrite(spv->words, sizeof(uint32_t), spv->word_count, f) == spv->word_count;
    if (fclose(f) != 0) ok = 0; // a full disk may say so only here
    if (ok) (void)rename(tmp, path);
    else (void)remove(tmp);
}

static void *vk_function_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuFunctionDesc *desc,
                                size_t desc_bytes, uint32_t *out_func_type) {
    (void)desc_bytes;
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuLibrary *lib = (gctx && desc)
                            ? (VkGpuLibrary *)kernel_gpu_lookup(gctx, desc->library, VMIA_GPU_OBJ_LIBRARY)
                            : NULL;
    // Match real Metal semantics: return NULL (nil) when the requested function name is not in
    // this library so callers like CoreImage probe their fallback metallibs (e.g. ci_filters_stitchable).
    if (lib && desc && desc->name[0]) {
        if (lib->stitched_count > 0) {
            int found = 0;
            for (uint32_t si = 0; si < lib->stitched_count; ++si) {
                if (strcmp(lib->stitched_fns[si].name, desc->name) == 0) { found = 1; break; }
            }
            if (!found) return NULL;
        } else if (lib->has_mtlb && !air_mtlb_find(&lib->mtlb, desc->name)) {
            return NULL;
        }
    }
    VkGpuFunction *fn = calloc(1, sizeof(*fn));
    if (!fn) return NULL;
    atomic_init(&fn->refs, 1u);
    if (lib) {
        fn->lib_ref = lib;
        vk_library_retain(lib);
    }
    if (desc && desc->name[0]) {
        snprintf(fn->fn_name, sizeof(fn->fn_name), "%s", desc->name);
    }
    if (out_func_type) *out_func_type = vk_get_function_type(ctx, lib, desc ? desc->name : NULL);
    // Pitfall 7: Capture MTLFunctionConstantValues -> Vulkan VkSpecializationInfo + Route B compile-time folding.
    uint32_t fc_ids[256];
    const char *fc_names[256];
    AirLlvmFcVal fc_raw[256];
    uint32_t fc_cnt = 0;
    if (desc && desc->const_count > 0 &&
        desc_bytes >= sizeof(VmiaGpuFunctionDesc) + (size_t)desc->const_count * sizeof(VmiaGpuFuncConst)) {
        uint32_t nc = desc->const_count < 256 ? desc->const_count : 256;
        const VmiaGpuFuncConst *fcs = (const VmiaGpuFuncConst *)(desc + 1);
        fn->spec_entries = calloc((size_t)nc * 2u, sizeof(VkSpecializationMapEntry));
        fn->spec_data = calloc((size_t)nc * 2u, sizeof(uint32_t));
        if (fn->spec_entries && fn->spec_data) {
            uint32_t ne = 0;
            for (uint32_t i = 0; i < nc; ++i) {
                uint32_t v = 0;
                uint32_t clen = fcs[i].data_len < 4u ? fcs[i].data_len : 4u;
                if (clen) memcpy(&v, fcs[i].data, clen);
                fc_ids[fc_cnt] = fcs[i].index;
                fc_names[fc_cnt] = (fcs[i].is_named && fcs[i].name[0]) ? fcs[i].name : NULL;
                memset(&fc_raw[fc_cnt], 0, sizeof(fc_raw[fc_cnt]));
                uint32_t rlen = fcs[i].data_len < 16u ? fcs[i].data_len : 16u;
                if (rlen) memcpy(fc_raw[fc_cnt].bytes, fcs[i].data, rlen);
                fc_raw[fc_cnt].len = rlen;
                fc_cnt++;
                if (!fcs[i].is_named) {
                    fn->spec_data[ne] = v;
                    fn->spec_entries[ne] = (VkSpecializationMapEntry){
                        .constantID = fcs[i].index, .offset = ne * 4u, .size = 4u,
                    };
                    ne++;
                    fn->spec_data[ne] = 1u; // VkBool32 true for is_function_constant_defined
                    fn->spec_entries[ne] = (VkSpecializationMapEntry){
                        .constantID = VMIA_VK_SPEC_DEFINED_BASE + fcs[i].index, .offset = ne * 4u, .size = 4u,
                    };
                    ne++;
                }
            }
            if (ne > 0) {
                fn->spec_info = (VkSpecializationInfo){
                    .mapEntryCount = ne,
                    .pMapEntries = fn->spec_entries,
                    .dataSize = (size_t)ne * sizeof(uint32_t),
                    .pData = fn->spec_data,
                };
            }
        }
    }
    if (fc_cnt > 0) {
        fn->fc_ids = malloc((size_t)fc_cnt * sizeof(uint32_t));
        fn->fc_names = calloc((size_t)fc_cnt, sizeof(char *));
        fn->fc_raw = malloc((size_t)fc_cnt * sizeof(AirLlvmFcVal));
        if (fn->fc_ids && fn->fc_names && fn->fc_raw) {
            fn->fc_cnt = fc_cnt;
            for (uint32_t fi = 0; fi < fc_cnt; ++fi) {
                fn->fc_ids[fi] = fc_ids[fi];
                fn->fc_raw[fi] = fc_raw[fi];
                if (fc_names[fi]) fn->fc_names[fi] = strdup(fc_names[fi]);
            }
        } else {
            free(fn->fc_ids); free(fn->fc_names); free(fn->fc_raw);
            fn->fc_ids = NULL; fn->fc_names = NULL; fn->fc_raw = NULL;
        }
    }
    if (lib && lib->stitched_count > 0 && desc && desc->name[0]) {
        for (uint32_t si = 0; si < lib->stitched_count; ++si) {
            if (strcmp(lib->stitched_fns[si].name, desc->name) != 0) continue;
            const AirSpirvModule *src = &lib->stitched_fns[si].spv;
            if (src->words && src->word_count >= 5u) {
                fn->spv = *src;
                fn->spv.words = malloc(src->word_count * sizeof(uint32_t));
                if (fn->spv.words) {
                    memcpy(fn->spv.words, src->words, src->word_count * sizeof(uint32_t));
                    fn->has_spv = 1;
                    if (c && c->device && c->create_shader_module) {
                        VkShaderModuleCreateInfo smci = {
                            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                            .codeSize = fn->spv.word_count * sizeof(uint32_t),
                            .pCode = fn->spv.words,
                        };
                        (void)c->create_shader_module(c->device, &smci, NULL, &fn->shader_module);
                    }
                } else {
                    memset(&fn->spv, 0, sizeof(fn->spv));
                }
            }
            break;
        }
    } else if (lib && lib->has_mtlb && desc && desc->name[0]) {
        uint64_t spv_key = vk_fnv1a(UINT64_C(14695981039346656037), "vmia-spv-v4", 11);
        spv_key = vk_fnv1a(spv_key, &lib->mtlb_hash, sizeof(lib->mtlb_hash));
        spv_key = vk_fnv1a(spv_key, desc->name, strlen(desc->name) + 1u);
        for (uint32_t fi = 0; fi < fc_cnt; ++fi) {
            spv_key = vk_fnv1a(spv_key, &fc_ids[fi], sizeof(fc_ids[fi]));
            if (fc_names[fi]) spv_key = vk_fnv1a(spv_key, fc_names[fi], strlen(fc_names[fi]) + 1u);
            spv_key = vk_fnv1a(spv_key, &fc_raw[fi].len, sizeof(fc_raw[fi].len));
            if (fc_raw[fi].len) spv_key = vk_fnv1a(spv_key, fc_raw[fi].bytes, fc_raw[fi].len);
        }
        int tr_rc = vk_spv_cache_load(spv_key, &fn->spv);
        int from_cache = (tr_rc == 0);
        if (!from_cache) {
            if (air_llvm_available()) {
                if (g_vk_trace >= 2) {
                    fprintf(stderr, "[vk-fn] %s fc_cnt=%u:", desc->name, fc_cnt);
                    for (uint32_t fi = 0; fi < fc_cnt; ++fi) {
                        uint32_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
                        memcpy(&w0, fc_raw[fi].bytes + 0, 4);
                        memcpy(&w1, fc_raw[fi].bytes + 4, 4);
                        memcpy(&w2, fc_raw[fi].bytes + 8, 4);
                        memcpy(&w3, fc_raw[fi].bytes + 12, 4);
                        if (fc_names[fi]) fprintf(stderr, " %s=%u", fc_names[fi], w0);
                        else if (fc_raw[fi].len > 4u) fprintf(stderr, " #%u=(%u,%u,%u,%u)[%uB]", fc_ids[fi], w0, w1, w2, w3, fc_raw[fi].len);
                        else fprintf(stderr, " #%u=%u", fc_ids[fi], w0);
                    }
                    fprintf(stderr, "\n");
                }
                tr_rc = air_llvm_mtlb_translate_to_spirv_linked(&lib->mtlb, desc->name,
                                                                fc_ids, fc_names, fc_raw, fc_cnt,
                                                                NULL, 0, &fn->spv);
                if (g_vk_trace >= 2) {
                    fprintf(stderr, "[vk-fn-spv] %s rc=%d words=%zu lowered=%u fb=%u\n",
                            desc->name, tr_rc, fn->spv.word_count, fn->spv.lowered_intrinsics, fn->spv.fallback_intrinsics);
                }
            } else {
                static _Atomic int warned_no_llvm = 0;
                if (!atomic_exchange_explicit(&warned_no_llvm, 1, memory_order_relaxed)) {
                    fprintf(stderr,
                            "vmia: vulkan: host libLLVM not found (install libLLVM / llvm); "
                            "cannot translate Metal AIR shaders to SPIR-V (no pure-C skeleton fallback)\n");
                }
            }
        }
        int val_rc = (tr_rc == 0) ? air_spirv_validate_basic(fn->spv.words, fn->spv.word_count) : -1;
        if (tr_rc == 0 && val_rc == 0) {
            vk_log_fallback_intrinsics(desc->name, &fn->spv);
            if (!from_cache) vk_spv_cache_save(spv_key, &fn->spv);
            fn->has_spv = 1;
            if (c && c->device && c->create_shader_module) {
                VkShaderModuleCreateInfo smci = {
                    .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                    .codeSize = fn->spv.word_count * sizeof(uint32_t),
                    .pCode = fn->spv.words,
                };
                VkResult sm_rc = c->create_shader_module(c->device, &smci, NULL, &fn->shader_module);
                if (sm_rc != VK_SUCCESS) {
                    vk_dump_repro_bundle(&lib->mtlb, desc->name, spv_key, fc_ids, fc_names, fc_raw, fc_cnt,
                                         tr_rc, val_rc, sm_rc, &fn->spv);
                }
            }
        } else if (air_llvm_available()) {
            vk_dump_repro_bundle(&lib->mtlb, desc->name, spv_key, fc_ids, fc_names, fc_raw, fc_cnt,
                                 tr_rc, val_rc, VK_SUCCESS, &fn->spv);
        }
    }
    return fn;
}

static int vk_find_mem_type(const VkGpuCtx *c, uint32_t type_bits, uint32_t req_flags, uint32_t *out_idx) {
    for (uint32_t i = 0; i < c->mem_props.memoryTypeCount && i < 32; ++i) {
        if ((type_bits & (1u << i)) != 0 && (c->mem_props.memoryTypes[i].propertyFlags & req_flags) == req_flags) {
            *out_idx = i;
            return 1;
        }
    }
    return 0;
}

static void vk_desc_shadow_invalidate_buf(VkGpuCtx *c, VkBuffer buf) {
    if (!c || !buf) return;
    for (uint32_t f = 0; f < VMIA_VK_FRAME_SLOTS; ++f) {
        VkFrameSlot *fs = &c->frame_slots[f];
        for (uint32_t p = 0; p < fs->ds_page_count; ++p) {
            VkDescPoolPage *pg = &fs->ds_pages[p];
            VkDescSetShadow *arr = pg->shadows;
            if (!arr) continue;
            for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
                uint32_t used = pg->ds_used[set];
                VkDescSetShadow *base = arr + set * VMIA_VK_DS_PAGE_SIZE;
                for (uint32_t s = 0; s < used; ++s) {
                    uint32_t m = base[s].buf_mask;
                    while (m) {
                        uint32_t i = (uint32_t)__builtin_ctz(m);
                        m &= m - 1u;
                        if (base[s].bufs[i].buffer == buf) {
                            base[s].bufs[i].buffer = 0;
                            base[s].buf_mask &= ~(1u << i);
                        }
                    }
                }
            }
        }
    }
}

static void vk_desc_shadow_invalidate_views(VkGpuCtx *c, const VkImageView *views, uint32_t nviews) {
    if (!c || !views || !nviews) return;
    for (uint32_t f = 0; f < VMIA_VK_FRAME_SLOTS; ++f) {
        VkFrameSlot *fs = &c->frame_slots[f];
        for (uint32_t p = 0; p < fs->ds_page_count; ++p) {
            VkDescPoolPage *pg = &fs->ds_pages[p];
            VkDescSetShadow *arr = pg->shadows;
            if (!arr) continue;
            for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
                uint32_t used = pg->ds_used[set];
                VkDescSetShadow *base = arr + set * VMIA_VK_DS_PAGE_SIZE;
                for (uint32_t s = 0; s < used; ++s) {
                    VkDescSetShadow *sh = &base[s];
                    uint32_t im = sh->img_mask;
                    while (im) {
                        uint32_t i = (uint32_t)__builtin_ctz(im);
                        im &= im - 1u;
                        VkImageView cur = sh->imgs[i].imageView;
                        for (uint32_t v = 0; v < nviews; ++v) {
                            if (cur == views[v]) {
                                sh->imgs[i].imageView = 0;
                                sh->img_mask &= ~(1u << i);
                                break;
                            }
                        }
                    }
                    uint32_t am = sh->in_att_mask;
                    while (am) {
                        uint32_t i = (uint32_t)__builtin_ctz(am);
                        am &= am - 1u;
                        VkImageView cur = sh->in_atts[i].imageView;
                        for (uint32_t v = 0; v < nviews; ++v) {
                            if (cur == views[v]) {
                                sh->in_atts[i].imageView = 0;
                                sh->in_att_mask &= (uint8_t)~(1u << i);
                                break;
                            }
                        }
                    }
                    uint32_t sm = sh->simg_mask;
                    while (sm) {
                        uint32_t i = (uint32_t)__builtin_ctz(sm);
                        sm &= sm - 1u;
                        VkImageView cur = sh->simgs[i].imageView;
                        for (uint32_t v = 0; v < nviews; ++v) {
                            if (cur == views[v]) {
                                sh->simgs[i].imageView = 0;
                                sh->simg_mask &= (uint8_t)~(1u << i);
                                break;
                            }
                        }
                    }
                }
            }
        }
    }
}

static void vk_desc_shadow_invalidate_sampler(VkGpuCtx *c, VkSampler smp) {
    if (!c || !smp) return;
    for (uint32_t f = 0; f < VMIA_VK_FRAME_SLOTS; ++f) {
        VkFrameSlot *fs = &c->frame_slots[f];
        for (uint32_t p = 0; p < fs->ds_page_count; ++p) {
            VkDescPoolPage *pg = &fs->ds_pages[p];
            VkDescSetShadow *arr = pg->shadows;
            if (!arr) continue;
            for (uint32_t set = 0; set < VMIA_VK_SET_COUNT; ++set) {
                uint32_t used = pg->ds_used[set];
                VkDescSetShadow *base = arr + set * VMIA_VK_DS_PAGE_SIZE;
                for (uint32_t s = 0; s < used; ++s) {
                    uint32_t m = base[s].smp_mask;
                    while (m) {
                        uint32_t i = (uint32_t)__builtin_ctz(m);
                        m &= m - 1u;
                        if (base[s].smps[i].sampler == smp) {
                            base[s].smps[i].sampler = 0;
                            base[s].smp_mask &= ~(1u << i);
                        }
                    }
                }
            }
        }
    }
}

static int vk_slab_alloc(VkGpuCtx *c, uint32_t mem_type, int kind, uint64_t size, uint64_t align,
                         VkMemSlab **out_slab, uint64_t *out_off) {
    if (!c || !c->device || !c->alloc_mem || !out_slab || !out_off) return 0;
    if (size == 0 || size > 2ull * 1024ull * 1024ull) return 0;
    if (align < 256u) align = 256u;
    if ((align & (align - 1u)) != 0u) {
        uint64_t p2 = 256u;
        while (p2 < align && p2 < (1ull << 30)) p2 <<= 1;
        align = p2;
    }
#ifndef _WIN32
    pthread_mutex_lock(&c->tex_mu);
#endif
    for (VkMemSlab *sl = c->mem_slabs; sl; sl = sl->next) {
        if (sl->mem_type != mem_type || sl->kind != kind) continue;
        uint64_t off = (sl->used + align - 1u) & ~(align - 1u);
        if (off + size <= sl->size) {
            sl->used = off + size;
            sl->refcount++;
            *out_slab = sl;
            *out_off = off;
#ifndef _WIN32
            pthread_mutex_unlock(&c->tex_mu);
#endif
            return 1;
        }
    }
    uint64_t slab_size = (kind == 1) ? (16ull * 1024ull * 1024ull) : (8ull * 1024ull * 1024ull);
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = slab_size,
        .memoryTypeIndex = mem_type,
    };
    VkDeviceMemory mem = 0;
    if (c->alloc_mem(c->device, &mai, NULL, &mem) != VK_SUCCESS || !mem) {
#ifndef _WIN32
        pthread_mutex_unlock(&c->tex_mu);
#endif
        return 0;
    }
    void *mapped = NULL;
    if (kind == 0 && c->map_mem) {
        if (c->map_mem(c->device, mem, 0, slab_size, 0, &mapped) != VK_SUCCESS) mapped = NULL;
    }
    VkMemSlab *sl = calloc(1, sizeof(*sl));
    if (!sl) {
        if (mapped && c->unmap_mem) c->unmap_mem(c->device, mem);
        if (c->free_mem) c->free_mem(c->device, mem, NULL);
#ifndef _WIN32
        pthread_mutex_unlock(&c->tex_mu);
#endif
        return 0;
    }
    sl->mem = mem;
    sl->mapped = mapped;
    sl->size = slab_size;
    sl->used = size;
    sl->mem_type = mem_type;
    sl->refcount = 1u;
    sl->kind = kind;
    sl->next = c->mem_slabs;
    c->mem_slabs = sl;
    *out_slab = sl;
    *out_off = 0u;
#ifndef _WIN32
    pthread_mutex_unlock(&c->tex_mu);
#endif
    return 1;
}

static void vk_slab_free(VkGpuCtx *c, VkMemSlab *sl) {
    if (!c || !sl) return;
#ifndef _WIN32
    pthread_mutex_lock(&c->tex_mu);
#endif
    if (sl->refcount > 0u) sl->refcount--;
    if (sl->refcount == 0u) {
        // Retain one empty slab per (mem_type, kind) so transient per-frame allocations
        // reuse its pre-mapped, pre-faulted pages without vkAllocateMemory/mmap/page-fault churn.
        int has_other_empty = 0;
        for (VkMemSlab *o = c->mem_slabs; o; o = o->next) {
            if (o != sl && o->refcount == 0u && o->mem_type == sl->mem_type && o->kind == sl->kind) {
                has_other_empty = 1;
                break;
            }
        }
        if (!has_other_empty) {
            sl->used = 0u;
        } else {
            VkMemSlab **pp = &c->mem_slabs;
            while (*pp) {
                if (*pp == sl) { *pp = sl->next; break; }
                pp = &(*pp)->next;
            }
            if (sl->mapped && sl->mem && c->device && c->unmap_mem) c->unmap_mem(c->device, sl->mem);
            if (sl->mem && c->device && c->free_mem) c->free_mem(c->device, sl->mem, NULL);
            free(sl);
        }
    }
#ifndef _WIN32
    pthread_mutex_unlock(&c->tex_mu);
#endif
}

static void vk_get_fmt_props(VkGpuCtx *c, uint32_t vk_fmt, VkFormatProperties *out) {
    *out = (VkFormatProperties){0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    if (!c || !c->get_fmt_props || !c->phys) return;
    if (vk_fmt < 256u) {
        if (__atomic_load_n(&c->fmt_props_valid[vk_fmt], __ATOMIC_ACQUIRE)) {
            *out = c->fmt_props_cache[vk_fmt];
            return;
        }
        VkFormatProperties fp = {0, 0, 0};
        c->get_fmt_props(c->phys, vk_fmt, &fp);
        c->fmt_props_cache[vk_fmt] = fp;
        __atomic_store_n(&c->fmt_props_valid[vk_fmt], 1u, __ATOMIC_RELEASE);
        *out = fp;
        return;
    }
#ifndef _WIN32
    pthread_mutex_lock(&c->tex_mu);
#endif
    for (uint32_t i = 0; i < c->fmt_props_ext_n; ++i) {
        if (c->fmt_props_ext[i].fmt == vk_fmt) {
            *out = c->fmt_props_ext[i].props;
#ifndef _WIN32
            pthread_mutex_unlock(&c->tex_mu);
#endif
            return;
        }
    }
#ifndef _WIN32
    pthread_mutex_unlock(&c->tex_mu);
#endif
    VkFormatProperties fp = {0, 0, 0};
    c->get_fmt_props(c->phys, vk_fmt, &fp);
#ifndef _WIN32
    pthread_mutex_lock(&c->tex_mu);
#endif
    int exists = 0;
    for (uint32_t i = 0; i < c->fmt_props_ext_n; ++i) {
        if (c->fmt_props_ext[i].fmt == vk_fmt) { exists = 1; break; }
    }
    if (!exists && c->fmt_props_ext_n < 32u) {
        c->fmt_props_ext[c->fmt_props_ext_n].fmt = vk_fmt;
        c->fmt_props_ext[c->fmt_props_ext_n].props = fp;
        c->fmt_props_ext_n++;
    }
#ifndef _WIN32
    pthread_mutex_unlock(&c->tex_mu);
#endif
    *out = fp;
}

static void vk_object_destroy_now(void *ctx, uint32_t kind, void *backend_obj) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    if (!backend_obj) return;
    if (kind == VMIA_GPU_OBJ_BUFFER) {
        VkGpuBuffer *b = (VkGpuBuffer *)backend_obj;
        if (b->buf) vk_desc_shadow_invalidate_buf(c, b->buf);
        if (b->buf && c && c->device && c->destroy_buf) c->destroy_buf(c->device, b->buf, NULL);
        if (b->slab) {
            b->mapped = NULL;
            vk_slab_free(c, b->slab);
        } else {
            if (b->mapped && b->mem && c && c->device && c->unmap_mem) {
                c->unmap_mem(c->device, b->mem);
                b->mapped = NULL;
            }
            if (b->mem && c && c->device && c->free_mem) c->free_mem(c->device, b->mem, NULL);
        }
        if (b->soft_buf) kernel_gpu_soft_backend.object_destroy(c ? c->soft_ctx : NULL, kind, b->soft_buf);
        free(b);
        return;
    }
    if (kind == VMIA_GPU_OBJ_TEXTURE) {
        VkGpuTexture *t = (VkGpuTexture *)backend_obj;
#ifndef _WIN32
        if (c) {
            pthread_mutex_lock(&c->tex_mu);
            VkGpuTexture **pp = (VkGpuTexture **)&c->tex_head;
            while (*pp) {
                if (*pp == t) { *pp = (VkGpuTexture *)t->next_tex; break; }
                pp = (VkGpuTexture **)&(*pp)->next_tex;
            }
            pthread_mutex_unlock(&c->tex_mu);
        }
#endif
        VkImageView dead_views[20];
        uint32_t ndead_views = 0;
        for (uint32_t lv = 0; lv < 16u; ++lv) {
            if (t->mip_fbs[lv] && t->mip_fbs[lv] != t->fb && c && c->device && c->destroy_fb)
                c->destroy_fb(c->device, t->mip_fbs[lv], NULL);
            if (t->mip_views[lv] && t->mip_views[lv] != t->view && c && c->device && c->destroy_img_view)
                dead_views[ndead_views++] = t->mip_views[lv];
        }
        if (t->fb && c && c->device && c->destroy_fb) c->destroy_fb(c->device, t->fb, NULL);
        if (t->storage_view && t->storage_view != t->view && c && c->device && c->destroy_img_view)
            dead_views[ndead_views++] = t->storage_view;
        if (t->depth_sample_view && t->depth_sample_view != t->view && c && c->device && c->destroy_img_view)
            dead_views[ndead_views++] = t->depth_sample_view;
        if (t->ds_1x_view && c && c->device && c->destroy_img_view)
            dead_views[ndead_views++] = t->ds_1x_view;
        if (t->view && c && c->device && c->destroy_img_view)
            dead_views[ndead_views++] = t->view;
        if (ndead_views) {
            vk_desc_shadow_invalidate_views(c, dead_views, ndead_views);
            for (uint32_t v = 0; v < ndead_views; ++v)
                c->destroy_img_view(c->device, dead_views[v], NULL);
        }
        if (t->ds_1x_img && c && c->device && c->destroy_img) c->destroy_img(c->device, t->ds_1x_img, NULL);
        if (t->ds_1x_slab) {
            vk_slab_free(c, t->ds_1x_slab);
        } else if (t->ds_1x_mem && c && c->device && c->free_mem) {
            c->free_mem(c->device, t->ds_1x_mem, NULL);
        }
        if (!t->is_view) {
            if (t->img && c && c->device && c->destroy_img) c->destroy_img(c->device, t->img, NULL);
            if (t->img_slab) {
                vk_slab_free(c, t->img_slab);
            } else if (t->img_mem && c && c->device && c->free_mem) {
                c->free_mem(c->device, t->img_mem, NULL);
            }
        }
        if (t->readback_buf && c && c->device && c->destroy_buf) c->destroy_buf(c->device, t->readback_buf, NULL);
        if (t->readback_slab) {
            t->readback_mapped = NULL;
            t->readback_mem = 0;
            vk_slab_free(c, t->readback_slab);
            t->readback_slab = NULL;
        } else {
            if (t->readback_mapped && t->readback_mem && c && c->device && c->unmap_mem) {
                c->unmap_mem(c->device, t->readback_mem);
                t->readback_mapped = NULL;
            }
            if (t->readback_mem && c && c->device && c->free_mem) c->free_mem(c->device, t->readback_mem, NULL);
        }
        if (t->soft_tex) kernel_gpu_soft_backend.object_destroy(c ? c->soft_ctx : NULL, kind, t->soft_tex);
        free(t);
        return;
    }
    if (kind == VMIA_GPU_OBJ_SAMPLER) {
        VkGpuSampler *s = (VkGpuSampler *)backend_obj;
        if (s->sampler) vk_desc_shadow_invalidate_sampler(c, s->sampler);
        if (s->sampler && c && c->device && c->destroy_sampler) c->destroy_sampler(c->device, s->sampler, NULL);
        if (s->cmp_sampler && c && c->device && c->destroy_sampler) c->destroy_sampler(c->device, s->cmp_sampler, NULL);
        if (s->lod_vars) {
            for (uint32_t vi = 0; vi < s->lod_var_count; ++vi) {
                if (s->lod_vars[vi].sampler && c && c->device && c->destroy_sampler)
                    c->destroy_sampler(c->device, s->lod_vars[vi].sampler, NULL);
                if (s->lod_vars[vi].cmp_sampler && c && c->device && c->destroy_sampler)
                    c->destroy_sampler(c->device, s->lod_vars[vi].cmp_sampler, NULL);
            }
            free(s->lod_vars);
        }
        free(s);
        return;
    }
    if (kind == VMIA_GPU_OBJ_DEPTH_STENCIL) {
        VkGpuDepthStencil *ds = (VkGpuDepthStencil *)backend_obj;
        if (ds->soft_ds) kernel_gpu_soft_backend.object_destroy(c ? c->soft_ctx : NULL, kind, ds->soft_ds);
        free(ds);
        return;
    }
    if (kind == VMIA_GPU_OBJ_LIBRARY) {
        vk_library_release((VkGpuLibrary *)backend_obj);
        return;
    }
    if (kind == VMIA_GPU_OBJ_FUNCTION) {
        vk_function_release(c, (VkGpuFunction *)backend_obj);
        return;
    }
    if (kind == VMIA_GPU_OBJ_RENDER_PIPELINE || kind == VMIA_GPU_OBJ_COMPUTE_PIPELINE) {
        VkGpuPipeline *pso = (VkGpuPipeline *)backend_obj;
        if (c && c->device && c->destroy_pipeline) {
            for (int ti = 0; ti < 5; ++ti) {
                if (pso->topo_pipes[ti] && pso->topo_pipes[ti] != pso->pipeline) {
                    c->destroy_pipeline(c->device, pso->topo_pipes[ti], NULL);
                }
            }
            for (uint32_t di = 0; di < pso->ds_variant_count; ++di) {
                if (pso->ds_variants[di].pipe && pso->ds_variants[di].pipe != pso->pipeline) {
                    c->destroy_pipeline(c->device, pso->ds_variants[di].pipe, NULL);
                }
            }
            if (pso->pipeline) c->destroy_pipeline(c->device, pso->pipeline, NULL);
        }
        free(pso->ds_variants);
        if (pso->owned_vmod && c && c->device && c->destroy_shader_module) {
            c->destroy_shader_module(c->device, pso->owned_vmod, NULL);
        }
        if (pso->owned_fmod && c && c->device && c->destroy_shader_module) {
            c->destroy_shader_module(c->device, pso->owned_fmod, NULL);
        }
        if (c && c->device && c->destroy_sampler) {
            for (uint32_t k = 0; k < 4u; ++k) {
                if (pso->fs_inline_smps[k] && pso->fs_inline_smps[k] != c->dummy_sampler)
                    c->destroy_sampler(c->device, pso->fs_inline_smps[k], NULL);
                if (pso->vs_inline_smps[k] && pso->vs_inline_smps[k] != c->dummy_sampler)
                    c->destroy_sampler(c->device, pso->vs_inline_smps[k], NULL);
            }
        }
        vk_function_release(c, pso->vfn_ref);
        vk_function_release(c, pso->ffn_ref);
        free(pso);
        return;
    }
    if (kind == VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE) {
        VkGpuVft *vft = (VkGpuVft *)backend_obj;
        if (vft->buf && c && c->device && c->destroy_buf) c->destroy_buf(c->device, vft->buf, NULL);
        if (vft->mapped && vft->mem && c && c->device && c->unmap_mem) c->unmap_mem(c->device, vft->mem);
        if (vft->mem && c && c->device && c->free_mem) c->free_mem(c->device, vft->mem, NULL);
        free(vft);
        return;
    }
    if (kind == VMIA_GPU_OBJ_FUNC_HANDLE) {
        free(backend_obj);
        return;
    }
    kernel_gpu_soft_backend.object_destroy(c ? c->soft_ctx : NULL, kind, backend_obj);
}

static void *vk_buffer_create(void *ctx, void *va, uint64_t len, uint32_t opts) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuBuffer *b = calloc(1, sizeof(*b));
    if (!b) return NULL;
    b->soft_buf = kernel_gpu_soft_backend.buffer_create(c ? c->soft_ctx : NULL, va, len, opts);
    b->host_va = va;
    b->length = len;
    if (c && c->device && c->create_buf && c->get_buf_mem_req && c->alloc_mem && c->bind_buf_mem && len > 0) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = len,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
        };
        if (c->create_buf(c->device, &bci, NULL, &b->buf) == VK_SUCCESS && b->buf) {
            VkMemoryRequirements req;
            memset(&req, 0, sizeof(req));
            c->get_buf_mem_req(c->device, b->buf, &req);
            uint32_t mt = 0;
            if (vk_find_mem_type(c, req.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &mt) ||
                vk_find_mem_type(c, req.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt)) {
                VkMemSlab *sl = NULL;
                uint64_t sl_off = 0;
                if (vk_slab_alloc(c, mt, 0, req.size, req.alignment, &sl, &sl_off)) {
                    b->slab = sl;
                    b->mem = sl->mem;
                    (void)c->bind_buf_mem(c->device, b->buf, sl->mem, sl_off);
                    if (sl->mapped) b->mapped = (uint8_t *)sl->mapped + sl_off;
                } else {
                    VkMemoryAllocateInfo mai = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                        .allocationSize = req.size,
                        .memoryTypeIndex = mt,
                    };
                    if (c->alloc_mem(c->device, &mai, NULL, &b->mem) == VK_SUCCESS && b->mem) {
                        (void)c->bind_buf_mem(c->device, b->buf, b->mem, 0);
                        if (c->map_mem) {
                            void *p = NULL;
                            if (c->map_mem(c->device, b->mem, 0, len, 0, &p) == VK_SUCCESS && p) {
                                b->mapped = p;
                            }
                        }
                    }
                }
            }
        }
    }
    return b;
}

// Pitfall 6: Dynamic MRT (+ optional D32_SFLOAT depth) RenderPass cache.
static VkRenderPass vk_get_render_pass_mrt(VkGpuCtx *c, const uint32_t *vk_fmts,
                                           const uint32_t *load_ops, uint32_t count,
                                           uint32_t depth_fmt, uint32_t depth_load_op,
                                           uint32_t stencil_load_op, uint32_t samples,
                                           uint32_t resolve_mask) {
    if (!c || !c->device || (count == 0u && depth_fmt == 0u)) return 0;
    if (count > 8u) count = 8u;
    if (!samples) samples = 1u;
    if (samples == 1u) resolve_mask = 0u;
    uint32_t has_depth = depth_fmt ? 1u : 0u;
    if (!has_depth && samples == 1u && count == 1u && vk_fmts[0] == VK_FORMAT_B8G8R8A8_UNORM) {
        if (load_ops[0] == 0u && c->load_rp) return c->load_rp;
        if (load_ops[0] != 0u && c->default_rp) return c->default_rp;
    }
#ifndef _WIN32
    if (c->rp_mu_ready) (void)pthread_mutex_lock(&c->rp_mu);
#endif
    for (uint32_t i = 0; i < c->rp_cache_count; ++i) {
        if (c->rp_cache[i].count != count || c->rp_cache[i].depth_fmt != depth_fmt ||
            c->rp_cache[i].samples != samples || c->rp_cache[i].resolve_mask != resolve_mask ||
            (has_depth && (c->rp_cache[i].depth_load_op != depth_load_op ||
                           c->rp_cache[i].stencil_load_op != stencil_load_op))) continue;
        int eq = 1;
        for (uint32_t k = 0; k < count; ++k) {
            if (c->rp_cache[i].vk_formats[k] != vk_fmts[k] || c->rp_cache[i].load_ops[k] != load_ops[k]) {
                eq = 0;
                break;
            }
        }
        if (eq) {
            VkRenderPass hit = c->rp_cache[i].rp;
#ifndef _WIN32
            if (c->rp_mu_ready) (void)pthread_mutex_unlock(&c->rp_mu);
#endif
            return hit;
        }
    }
    if (!c->create_render_pass || c->rp_cache_count >= 512u) {
        VkRenderPass fb_rp = (load_ops[0] == 0u && c->load_rp) ? c->load_rp : c->default_rp;
#ifndef _WIN32
        if (c->rp_mu_ready) (void)pthread_mutex_unlock(&c->rp_mu);
#endif
        return fb_rp;
    }
    VkAttachmentDescription atts[17];
    VkAttachmentReference refs[8];
    VkAttachmentReference res_refs[8];
    uint32_t att_idx = 0;
    for (uint32_t k = 0; k < count; ++k) {
        atts[att_idx] = (VkAttachmentDescription){
            .format = vk_fmts[k],
            .samples = samples,
            .loadOp = load_ops[k],
            .storeOp = 0, // STORE
            .stencilLoadOp = 2,
            .stencilStoreOp = 1,
            .initialLayout = (load_ops[k] == 0u) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        refs[k] = (VkAttachmentReference){.attachment = att_idx, .layout = VK_IMAGE_LAYOUT_GENERAL};
        res_refs[k] = (VkAttachmentReference){.attachment = ~0u /* VK_ATTACHMENT_UNUSED */, .layout = VK_IMAGE_LAYOUT_GENERAL};
        att_idx++;
    }
    VkAttachmentReference dref = {.attachment = att_idx, .layout = 3u}; // DEPTH_STENCIL_ATTACHMENT_OPTIMAL
    if (has_depth) {
        uint32_t has_st = (depth_fmt == 130u) ? 1u : 0u;
        uint32_t need_init = (depth_load_op == 0u || (has_st && stencil_load_op == 0u)) ? 1u : 0u;
        atts[att_idx] = (VkAttachmentDescription){
            .format = depth_fmt,
            .samples = samples,
            .loadOp = depth_load_op,
            .storeOp = 0, // STORE
            .stencilLoadOp = has_st ? stencil_load_op : 2u,
            .stencilStoreOp = has_st ? 0u : 1u,
            .initialLayout = need_init ? 3u : VK_IMAGE_LAYOUT_UNDEFINED,
            .finalLayout = 3u,
        };
        att_idx++;
    }
    int has_resolve = 0;
    if (resolve_mask) {
        for (uint32_t k = 0; k < count; ++k) {
            if (resolve_mask & (1u << k)) {
                atts[att_idx] = (VkAttachmentDescription){
                    .format = vk_fmts[k],
                    .samples = 1u,
                    .loadOp = 2u, // DONT_CARE
                    .storeOp = 0u, // STORE
                    .stencilLoadOp = 2u,
                    .stencilStoreOp = 1u,
                    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                    .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
                };
                res_refs[k] = (VkAttachmentReference){.attachment = att_idx, .layout = VK_IMAGE_LAYOUT_GENERAL};
                att_idx++;
                has_resolve = 1;
            }
        }
    }
    VkSubpassDescription sp = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .inputAttachmentCount = (count > 0u) ? (count < 4u ? count : 4u) : 0u,
        .pInputAttachments = (count > 0u) ? refs : NULL,
        .colorAttachmentCount = count,
        .pColorAttachments = count ? refs : NULL,
        .pResolveAttachments = has_resolve ? res_refs : NULL,
        .pDepthStencilAttachment = has_depth ? &dref : NULL,
    };
    VkSubpassDependency deps[3] = {
        {
            .srcSubpass = 0,
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
            .dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT,
        },
        {
            .srcSubpass = ~0u, // VK_SUBPASS_EXTERNAL
            .dstSubpass = 0,
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_TRANSFER_BIT | 0x300u,
            .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | 0x300u,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT | 0x400u,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT | 0x200u | 0x400u,
            .dependencyFlags = 0,
        },
        {
            .srcSubpass = 0,
            .dstSubpass = ~0u, // VK_SUBPASS_EXTERNAL
            .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | 0x200u,
            .dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_TRANSFER_BIT | 0x300u,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | 0x400u,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | 0x200u | 0x400u,
            .dependencyFlags = 0,
        },
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = att_idx,
        .pAttachments = atts,
        .subpassCount = 1,
        .pSubpasses = &sp,
        .dependencyCount = 3,
        .pDependencies = deps,
    };
    VkRenderPass rp = 0;
    if (c->create_render_pass(c->device, &rpci, NULL, &rp) == VK_SUCCESS && rp) {
        VkRpCacheEntry e;
        memset(&e, 0, sizeof(e));
        e.count = count;
        e.depth_fmt = depth_fmt;
        e.depth_load_op = depth_load_op;
        e.stencil_load_op = stencil_load_op;
        e.samples = samples;
        e.resolve_mask = resolve_mask;
        for (uint32_t k = 0; k < count; ++k) {
            e.vk_formats[k] = vk_fmts[k];
            e.load_ops[k] = load_ops[k];
        }
        e.rp = rp;
        c->rp_cache[c->rp_cache_count++] = e;
#ifndef _WIN32
        if (c->rp_mu_ready) (void)pthread_mutex_unlock(&c->rp_mu);
#endif
        return rp;
    }
#ifndef _WIN32
    if (c->rp_mu_ready) (void)pthread_mutex_unlock(&c->rp_mu);
#endif
    return c->default_rp;
}

static VkRenderPass vk_get_render_pass(VkGpuCtx *c, uint32_t vk_fmt, uint32_t load_op) {
    return vk_get_render_pass_mrt(c, &vk_fmt, &load_op, 1u, 0u, 1u, 2u, 1u, 0u);
}

static inline uint32_t vk_tex_layout(const VkGpuTexture *t) {
    if (!t) return VK_IMAGE_LAYOUT_UNDEFINED;
    const VkGpuTexture *owner = (t->is_view && t->parent_tex) ? t->parent_tex : t;
    return owner->cur_layout;
}

static inline void vk_tex_set_layout(VkGpuTexture *t, uint32_t lay) {
    if (!t) return;
    t->cur_layout = lay;
    if (t->is_view && t->parent_tex) ((VkGpuTexture *)t->parent_tex)->cur_layout = lay;
}

static int vk_ensure_readback_buf(VkGpuCtx *c, VkGpuTexture *t) {
    if (!c || !t || !t->img || t->is_view || t->sample_count > 1u) return 0;
    if (t->readback_buf && t->readback_mem) return 1;
    if (!c->create_buf || !c->get_buf_mem_req || !c->alloc_mem || !c->bind_buf_mem) return 0;
    uint32_t img_depth = (t->texture_type == 7u && t->depth) ? t->depth : 1u;
    uint32_t bw = t->block_w ? t->block_w : 1u;
    uint32_t bh = t->block_h ? t->block_h : 1u;
    uint32_t bbytes = t->block_bytes ? t->block_bytes : (t->bpp ? t->bpp : 4u);
    uint64_t bx = ((uint64_t)t->width + bw - 1u) / bw;
    uint64_t by = ((uint64_t)t->height + bh - 1u) / bh;
    uint64_t rb_size = bx * by * (uint64_t)img_depth * (uint64_t)bbytes;
    if (rb_size == 0 || rb_size > 64ull * 1024ull * 1024ull) return 0;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = rb_size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    if (c->create_buf(c->device, &bci, NULL, &t->readback_buf) != VK_SUCCESS || !t->readback_buf) {
        t->readback_buf = 0;
        return 0;
    }
    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    c->get_buf_mem_req(c->device, t->readback_buf, &req);
    uint32_t mt = 0;
    if (!vk_find_mem_type(c, req.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                              VK_MEMORY_PROPERTY_HOST_CACHED_BIT, &mt) &&
        !vk_find_mem_type(c, req.memoryTypeBits,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt)) {
        if (c->destroy_buf) c->destroy_buf(c->device, t->readback_buf, NULL);
        t->readback_buf = 0;
        return 0;
    }
    VkMemSlab *rsl = NULL;
    uint64_t rsl_off = 0;
    if (vk_slab_alloc(c, mt, 0, req.size, req.alignment, &rsl, &rsl_off)) {
        t->readback_slab = rsl;
        t->readback_mem = rsl->mem;
        t->readback_alloc_size = req.size;
        t->readback_mapped = rsl->mapped ? (uint8_t *)rsl->mapped + rsl_off : NULL;
        (void)c->bind_buf_mem(c->device, t->readback_buf, rsl->mem, rsl_off);
        return 1;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = mt,
    };
    if (c->alloc_mem(c->device, &mai, NULL, &t->readback_mem) != VK_SUCCESS || !t->readback_mem) {
        if (c->destroy_buf) c->destroy_buf(c->device, t->readback_buf, NULL);
        t->readback_buf = 0;
        t->readback_mem = 0;
        return 0;
    }
    t->readback_alloc_size = req.size;
    (void)c->bind_buf_mem(c->device, t->readback_buf, t->readback_mem, 0);
    return 1;
}

static inline void vk_sync_stage_img_layouts(VkGpuTexture **stage_texs, VkDescriptorImageInfo *imgs,
                                             int *dirty, uint16_t tex_mask) {
    uint32_t tm = (uint32_t)tex_mask;
    while (tm) {
        uint32_t i = (uint32_t)__builtin_ctz(tm);
        tm &= tm - 1u;
        VkGpuTexture *t = stage_texs[i];
        if (!t || !t->view) continue;
        uint32_t lay = vk_tex_layout(t);
        uint32_t want = (lay == VK_IMAGE_LAYOUT_GENERAL) ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkImageView sv = t->depth_sample_view ? t->depth_sample_view : t->view;
        if ((imgs[i].imageView == t->view || imgs[i].imageView == sv) && imgs[i].imageLayout != want) {
            imgs[i].imageLayout = want;
            *dirty = 1;
        }
    }
}

// Pitfall 6: Automatic VkImage layout tracker & barrier emitter.
static void vk_transition_image(const VkGpuCtx *c, VkCommandBuffer cb, VkGpuTexture *t, uint32_t new_layout) {
    if (!c || !cb || !t || !t->img || !c->cmd_barrier) return;
    VkGpuTexture *owner = (t->is_view && t->parent_tex) ? t->parent_tex : t;
    uint32_t old_layout = owner->cur_layout;
    if (old_layout == new_layout) {
        t->cur_layout = new_layout;
        return;
    }
    uint32_t src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    uint32_t dst_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkFlags src_acc = 0, dst_acc = 0;
    if (old_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || old_layout == VK_IMAGE_LAYOUT_GENERAL) {
        src_stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | 0x800u |
                    (owner->is_depth ? (0x100u | 0x200u) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) |
                    (old_layout == VK_IMAGE_LAYOUT_GENERAL ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0u);
        src_acc = (owner->is_depth ? (0x200u | 0x400u)
                                   : (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT)) |
                  VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT |
                  (old_layout == VK_IMAGE_LAYOUT_GENERAL
                       ? (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0u);
    } else if (old_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        src_acc = VK_ACCESS_TRANSFER_WRITE_BIT;
    } else if (old_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        src_acc = VK_ACCESS_TRANSFER_READ_BIT;
    } else if (old_layout == 3u) { // VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
        src_stage = 0x100u | 0x200u; // EARLY_FRAGMENT_TESTS | LATE_FRAGMENT_TESTS
        src_acc = 0x200u | 0x400u;   // DEPTH_STENCIL_ATTACHMENT_READ | WRITE
    } else if (old_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | 0x800u;
        src_acc = VK_ACCESS_SHADER_READ_BIT;
    }
    if (new_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || new_layout == VK_IMAGE_LAYOUT_GENERAL) {
        dst_stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | 0x800u |
                    (owner->is_depth ? (0x100u | 0x200u) : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT) |
                    (new_layout == VK_IMAGE_LAYOUT_GENERAL ? VK_PIPELINE_STAGE_TRANSFER_BIT : 0u);
        dst_acc = (owner->is_depth ? (0x200u | 0x400u)
                                   : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                      VK_ACCESS_INPUT_ATTACHMENT_READ_BIT)) |
                  VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                  (new_layout == VK_IMAGE_LAYOUT_GENERAL
                       ? (VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT) : 0u);
    } else if (new_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        dst_acc = VK_ACCESS_TRANSFER_WRITE_BIT;
    } else if (new_layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        dst_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        dst_acc = VK_ACCESS_TRANSFER_READ_BIT;
    } else if (new_layout == 3u) { // VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
        dst_stage = 0x100u | 0x200u; // EARLY_FRAGMENT_TESTS | LATE_FRAGMENT_TESTS
        dst_acc = 0x200u | 0x400u;   // DEPTH_STENCIL_ATTACHMENT_READ | WRITE
    } else if (new_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        dst_stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | 0x800u;
        dst_acc = VK_ACCESS_SHADER_READ_BIT;
    }
    VkImageMemoryBarrier bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = src_acc,
        .dstAccessMask = dst_acc,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = ~0u,
        .dstQueueFamilyIndex = ~0u,
        .image = t->img,
        .subresourceRange = {owner->has_stencil ? (0x2u | 0x4u) : (owner->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT), 0,
                             owner->mip_levels ? owner->mip_levels : 1u, 0,
                             owner->array_layers ? owner->array_layers : 1u},
    };
    c->cmd_barrier(cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &bar);
    t->cur_layout = new_layout;
    owner->cur_layout = new_layout;
    if (new_layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL || new_layout == VK_IMAGE_LAYOUT_GENERAL) {
        owner->rt_initialized = 1;
    }
}

static int vk_is_planar_mtl_format(uint32_t mtl_fmt) {
    return (mtl_fmt >= 500u && mtl_fmt < 550u) || mtl_fmt == 560u;
}

static int vk_mtl_compressed_format(uint32_t mtl_fmt, uint32_t *out_vk_fmt,
                                    uint32_t *out_bw, uint32_t *out_bh, uint32_t *out_bbytes,
                                    uint32_t out_swiz[4]) {
    uint32_t vk = 0, bw = 4u, bh = 4u, bb = 16u;
    switch (mtl_fmt) {
    /* BC1-BC7 (4x4 blocks) */
    case 130u: vk = 133u; bb = 8u; break;  /* MTLPixelFormatBC1_RGBA -> VK_FORMAT_BC1_RGBA_UNORM_BLOCK */
    case 131u: vk = 134u; bb = 8u; break;  /* MTLPixelFormatBC1_RGBA_sRGB -> VK_FORMAT_BC1_RGBA_SRGB_BLOCK */
    case 132u: vk = 135u; bb = 16u; break; /* MTLPixelFormatBC2_RGBA -> VK_FORMAT_BC2_UNORM_BLOCK */
    case 133u: vk = 136u; bb = 16u; break; /* MTLPixelFormatBC2_RGBA_sRGB -> VK_FORMAT_BC2_SRGB_BLOCK */
    case 134u: vk = 137u; bb = 16u; break; /* MTLPixelFormatBC3_RGBA -> VK_FORMAT_BC3_UNORM_BLOCK */
    case 135u: vk = 138u; bb = 16u; break; /* MTLPixelFormatBC3_RGBA_sRGB -> VK_FORMAT_BC3_SRGB_BLOCK */
    case 140u: vk = 139u; bb = 8u;         /* MTLPixelFormatBC4_RUnorm -> VK_FORMAT_BC4_UNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 141u: vk = 140u; bb = 8u;         /* MTLPixelFormatBC4_RSnorm -> VK_FORMAT_BC4_SNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 142u: vk = 141u; bb = 16u;        /* MTLPixelFormatBC5_RGUnorm -> VK_FORMAT_BC5_UNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 143u: vk = 142u; bb = 16u;        /* MTLPixelFormatBC5_RGSnorm -> VK_FORMAT_BC5_SNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 150u: vk = 144u; bb = 16u; break; /* MTLPixelFormatBC6H_RGBFloat -> VK_FORMAT_BC6H_SFLOAT_BLOCK */
    case 151u: vk = 143u; bb = 16u; break; /* MTLPixelFormatBC6H_RGBUfloat -> VK_FORMAT_BC6H_UFLOAT_BLOCK */
    case 152u: vk = 145u; bb = 16u; break; /* MTLPixelFormatBC7_RGBAUnorm -> VK_FORMAT_BC7_UNORM_BLOCK */
    case 153u: vk = 146u; bb = 16u; break; /* MTLPixelFormatBC7_RGBAUnorm_sRGB -> VK_FORMAT_BC7_SRGB_BLOCK */
    /* EAC / ETC2 (4x4 blocks) */
    case 170u: vk = 153u; bb = 8u;         /* MTLPixelFormatEAC_R11Unorm -> VK_FORMAT_EAC_R11_UNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 172u: vk = 154u; bb = 8u;         /* MTLPixelFormatEAC_R11Snorm -> VK_FORMAT_EAC_R11_SNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 174u: vk = 155u; bb = 16u;        /* MTLPixelFormatEAC_RG11Unorm -> VK_FORMAT_EAC_R11G11_UNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 176u: vk = 156u; bb = 16u;        /* MTLPixelFormatEAC_RG11Snorm -> VK_FORMAT_EAC_R11G11_SNORM_BLOCK */
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; } break;
    case 178u: vk = 151u; bb = 16u; break; /* MTLPixelFormatEAC_RGBA8 -> VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK */
    case 179u: vk = 152u; bb = 16u; break; /* MTLPixelFormatEAC_RGBA8_sRGB -> VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK */
    case 180u: vk = 147u; bb = 8u; break;  /* MTLPixelFormatETC2_RGB8 -> VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK */
    case 181u: vk = 148u; bb = 8u; break;  /* MTLPixelFormatETC2_RGB8_sRGB -> VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK */
    case 182u: vk = 149u; bb = 8u; break;  /* MTLPixelFormatETC2_RGB8A1 -> VK_FORMAT_ETC2_R8G8B8A1_UNORM_BLOCK */
    case 183u: vk = 150u; bb = 8u; break;  /* MTLPixelFormatETC2_RGB8A1_sRGB -> VK_FORMAT_ETC2_R8G8B8A1_SRGB_BLOCK */
    /* ASTC sRGB (16B blocks) */
    case 186u: vk = 158u; bw = 4u; bh = 4u; break;
    case 187u: vk = 160u; bw = 5u; bh = 4u; break;
    case 188u: vk = 162u; bw = 5u; bh = 5u; break;
    case 189u: vk = 164u; bw = 6u; bh = 5u; break;
    case 190u: vk = 166u; bw = 6u; bh = 6u; break;
    case 192u: vk = 168u; bw = 8u; bh = 5u; break;
    case 193u: vk = 170u; bw = 8u; bh = 6u; break;
    case 194u: vk = 172u; bw = 8u; bh = 8u; break;
    case 195u: vk = 174u; bw = 10u; bh = 5u; break;
    case 196u: vk = 176u; bw = 10u; bh = 6u; break;
    case 197u: vk = 178u; bw = 10u; bh = 8u; break;
    case 198u: vk = 180u; bw = 10u; bh = 10u; break;
    case 199u: vk = 182u; bw = 12u; bh = 10u; break;
    case 200u: vk = 184u; bw = 12u; bh = 12u; break;
    /* ASTC LDR (16B blocks) */
    case 204u: vk = 157u; bw = 4u; bh = 4u; break;
    case 205u: vk = 159u; bw = 5u; bh = 4u; break;
    case 206u: vk = 161u; bw = 5u; bh = 5u; break;
    case 207u: vk = 163u; bw = 6u; bh = 5u; break;
    case 208u: vk = 165u; bw = 6u; bh = 6u; break;
    case 210u: vk = 167u; bw = 8u; bh = 5u; break;
    case 211u: vk = 169u; bw = 8u; bh = 6u; break;
    case 212u: vk = 171u; bw = 8u; bh = 8u; break;
    case 213u: vk = 173u; bw = 10u; bh = 5u; break;
    case 214u: vk = 175u; bw = 10u; bh = 6u; break;
    case 215u: vk = 177u; bw = 10u; bh = 8u; break;
    case 216u: vk = 179u; bw = 10u; bh = 10u; break;
    case 217u: vk = 181u; bw = 12u; bh = 10u; break;
    case 218u: vk = 183u; bw = 12u; bh = 12u; break;
    default: return 0;
    }
    if (out_vk_fmt) *out_vk_fmt = vk;
    if (out_bw) *out_bw = bw;
    if (out_bh) *out_bh = bh;
    if (out_bbytes) *out_bbytes = bb;
    return 1;
}

static uint32_t vk_mtl_pixel_format(uint32_t mtl_fmt, uint32_t *out_bpp, uint32_t out_swiz[4]) {
    if (out_swiz) { out_swiz[0] = 0; out_swiz[1] = 0; out_swiz[2] = 0; out_swiz[3] = 0; } // IDENTITY
    uint32_t comp_vk = 0, comp_bw = 1, comp_bh = 1, comp_bb = 0;
    if (vk_mtl_compressed_format(mtl_fmt, &comp_vk, &comp_bw, &comp_bh, &comp_bb, out_swiz)) {
        if (out_bpp) *out_bpp = comp_bb;
        return comp_vk;
    }
    if (mtl_fmt == 1u) { // MTLPixelFormatA8Unorm
        if (out_bpp) *out_bpp = 1u;
        if (out_swiz) { out_swiz[0] = 1; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 3; } // ZERO, ZERO, ZERO, R
        return VK_FORMAT_R8_UNORM;
    }
    if (mtl_fmt == 10u) { // MTLPixelFormatR8Unorm
        if (out_bpp) *out_bpp = 1u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; } // R, ZERO, ZERO, ONE
        return VK_FORMAT_R8_UNORM;
    }
    if (mtl_fmt == 11u) { // MTLPixelFormatR8Unorm_sRGB
        if (out_bpp) *out_bpp = 1u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; } // R, ZERO, ZERO, ONE
        return 15u; // VK_FORMAT_R8_SRGB
    }
    if (mtl_fmt == 30u) { // MTLPixelFormatRG8Unorm
        if (out_bpp) *out_bpp = 2u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; } // R, G, ZERO, ONE
        return 16u; // VK_FORMAT_R8G8_UNORM
    }
    if (mtl_fmt == 31u) { // MTLPixelFormatRG8Unorm_sRGB
        if (out_bpp) *out_bpp = 2u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; } // R, G, ZERO, ONE
        return 22u; // VK_FORMAT_R8G8_SRGB
    }
    if (mtl_fmt == 40u) { if (out_bpp) *out_bpp = 2u; return 4u; } // MTLPixelFormatB5G6R5Unorm -> VK_FORMAT_R5G6B5_UNORM_PACK16
    if (mtl_fmt == 41u) { if (out_bpp) *out_bpp = 2u; return 6u; } // MTLPixelFormatA1BGR5Unorm -> VK_FORMAT_R5G5B5A1_UNORM_PACK16
    if (mtl_fmt == 42u) { if (out_bpp) *out_bpp = 2u; return 2u; } // MTLPixelFormatABGR4Unorm -> VK_FORMAT_R4G4B4A4_UNORM_PACK16
    if (mtl_fmt == 43u) { if (out_bpp) *out_bpp = 2u; return 8u; } // MTLPixelFormatBGR5A1Unorm -> VK_FORMAT_A1R5G5B5_UNORM_PACK16
    if (mtl_fmt == 20u) { // MTLPixelFormatR16Unorm
        if (out_bpp) *out_bpp = 2u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; }
        return 70u; // VK_FORMAT_R16_UNORM
    }
    if (mtl_fmt == 25u) { // MTLPixelFormatR16Float
        if (out_bpp) *out_bpp = 2u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; }
        return 76u; // VK_FORMAT_R16_SFLOAT
    }
    if (mtl_fmt == 55u) { // MTLPixelFormatR32Float
        if (out_bpp) *out_bpp = 4u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 1; out_swiz[2] = 1; out_swiz[3] = 2; }
        return 100u; // VK_FORMAT_R32_SFLOAT
    }
    if (mtl_fmt == 60u) { // MTLPixelFormatRG16Unorm
        if (out_bpp) *out_bpp = 4u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; }
        return 77u; // VK_FORMAT_R16G16_UNORM
    }
    if (mtl_fmt == 62u) { // MTLPixelFormatRG16Snorm
        if (out_bpp) *out_bpp = 4u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; }
        return 78u; // VK_FORMAT_R16G16_SNORM
    }
    if (mtl_fmt == 65u) { // MTLPixelFormatRG16Float (RenderBox signed winding/coverage buffer!)
        if (out_bpp) *out_bpp = 4u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; }
        return 83u; // VK_FORMAT_R16G16_SFLOAT
    }
    if (mtl_fmt == 105u) { // MTLPixelFormatRG32Float
        if (out_bpp) *out_bpp = 8u;
        if (out_swiz) { out_swiz[0] = 3; out_swiz[1] = 4; out_swiz[2] = 1; out_swiz[3] = 2; }
        return 103u; // VK_FORMAT_R32G32_SFLOAT
    }
    if (mtl_fmt == 94u) { // MTLPixelFormatBGR10A2Unorm
        if (out_bpp) *out_bpp = 4u;
        return 58u; // VK_FORMAT_A2R10G10B10_UNORM_PACK32
    }
    if (mtl_fmt == 110u) { // MTLPixelFormatRGBA16Unorm
        if (out_bpp) *out_bpp = 8u;
        return 91u; // VK_FORMAT_R16G16B16A16_UNORM
    }
    if (mtl_fmt == 112u) { // MTLPixelFormatRGBA16Snorm
        if (out_bpp) *out_bpp = 8u;
        return 92u; // VK_FORMAT_R16G16B16A16_SNORM
    }
    if (mtl_fmt == 113u) { // MTLPixelFormatRGBA16Uint
        if (out_bpp) *out_bpp = 8u;
        return 95u; // VK_FORMAT_R16G16B16A16_UINT
    }
    if (mtl_fmt == 114u) { // MTLPixelFormatRGBA16Sint
        if (out_bpp) *out_bpp = 8u;
        return 96u; // VK_FORMAT_R16G16B16A16_SINT
    }
    if (mtl_fmt == 115u || mtl_fmt == 550u || mtl_fmt == 552u || mtl_fmt == 553u || mtl_fmt == 554u || mtl_fmt == 555u) {
        // MTLPixelFormatRGBA16Float and extended-range BGRA10_XR(_sRGB) / BGR10_XR(_sRGB) (preserve values outside [0,1])
        if (out_bpp) *out_bpp = 8u;
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    }
    if (mtl_fmt == 13u) { if (out_bpp) *out_bpp = 1u; return 13u; } // R8Uint -> VK_FORMAT_R8_UINT
    if (mtl_fmt == 14u) { if (out_bpp) *out_bpp = 1u; return 14u; } // R8Sint -> VK_FORMAT_R8_SINT
    if (mtl_fmt == 23u) { if (out_bpp) *out_bpp = 2u; return 74u; } // R16Uint -> VK_FORMAT_R16_UINT
    if (mtl_fmt == 24u) { if (out_bpp) *out_bpp = 2u; return 75u; } // R16Sint -> VK_FORMAT_R16_SINT
    if (mtl_fmt == 33u) { if (out_bpp) *out_bpp = 2u; return 20u; } // RG8Uint -> VK_FORMAT_R8G8_UINT
    if (mtl_fmt == 34u) { if (out_bpp) *out_bpp = 2u; return 21u; } // RG8Sint -> VK_FORMAT_R8G8_SINT
    if (mtl_fmt == 12u) { if (out_bpp) *out_bpp = 1u; return 10u; } // R8Snorm -> VK_FORMAT_R8_SNORM
    if (mtl_fmt == 22u) { if (out_bpp) *out_bpp = 2u; return 71u; } // R16Snorm -> VK_FORMAT_R16_SNORM
    if (mtl_fmt == 32u) { if (out_bpp) *out_bpp = 2u; return 17u; } // RG8Snorm -> VK_FORMAT_R8G8_SNORM
    if (mtl_fmt == 62u) { if (out_bpp) *out_bpp = 4u; return 78u; } // RG16Snorm -> VK_FORMAT_R16G16_SNORM
    if (mtl_fmt == 72u) { if (out_bpp) *out_bpp = 4u; return 38u; } // RGBA8Snorm -> VK_FORMAT_R8G8B8A8_SNORM
    if (mtl_fmt == 112u) { if (out_bpp) *out_bpp = 8u; return 92u; } // RGBA16Snorm -> VK_FORMAT_R16G16B16A16_SNORM
    if (mtl_fmt == 53u) { if (out_bpp) *out_bpp = 4u; return 98u; } // R32Uint -> VK_FORMAT_R32_UINT
    if (mtl_fmt == 54u) { if (out_bpp) *out_bpp = 4u; return 99u; } // R32Sint -> VK_FORMAT_R32_SINT
    if (mtl_fmt == 63u) { if (out_bpp) *out_bpp = 4u; return 81u; } // RG16Uint -> VK_FORMAT_R16G16_UINT
    if (mtl_fmt == 64u) { if (out_bpp) *out_bpp = 4u; return 82u; } // RG16Sint -> VK_FORMAT_R16G16_SINT
    if (mtl_fmt == 73u) { if (out_bpp) *out_bpp = 4u; return 41u; } // RGBA8Uint -> VK_FORMAT_R8G8B8A8_UINT
    if (mtl_fmt == 74u) { if (out_bpp) *out_bpp = 4u; return 42u; } // RGBA8Sint -> VK_FORMAT_R8G8B8A8_SINT
    if (mtl_fmt == 103u) { if (out_bpp) *out_bpp = 8u; return 101u; } // RG32Uint -> VK_FORMAT_R32G32_UINT
    if (mtl_fmt == 104u) { if (out_bpp) *out_bpp = 8u; return 102u; } // RG32Sint -> VK_FORMAT_R32G32_SINT
    if (mtl_fmt == 123u) { if (out_bpp) *out_bpp = 16u; return 107u; } // RGBA32Uint -> VK_FORMAT_R32G32B32A32_UINT
    if (mtl_fmt == 124u) { if (out_bpp) *out_bpp = 16u; return 108u; } // RGBA32Sint -> VK_FORMAT_R32G32B32A32_SINT
    if (mtl_fmt == 125u) { // MTLPixelFormatRGBA32Float
        if (out_bpp) *out_bpp = 16u;
        return 109u; // VK_FORMAT_R32G32B32A32_SFLOAT
    }
    if (out_bpp) *out_bpp = 4u;
    if (mtl_fmt == 90u) return 64u; // MTLPixelFormatRGB10A2Unorm -> VK_FORMAT_A2B10G10R10_UNORM_PACK32
    if (mtl_fmt == 91u) return 68u; // MTLPixelFormatRGB10A2Uint -> VK_FORMAT_A2B10G10R10_UINT_PACK32
    if (mtl_fmt == 92u) return 122u; // MTLPixelFormatRG11B10Float -> VK_FORMAT_B10G11R11_UFLOAT_PACK32
    if (mtl_fmt == 93u) return 123u; // MTLPixelFormatRGB9E5Float -> VK_FORMAT_E5B9G9R9_UFLOAT_PACK32
    if (mtl_fmt == 70u) return VK_FORMAT_R8G8B8A8_UNORM;
    if (mtl_fmt == 71u) return 43u; // MTLPixelFormatRGBA8Unorm_sRGB -> VK_FORMAT_R8G8B8A8_SRGB
    if (mtl_fmt == 81u) return 50u; // MTLPixelFormatBGRA8Unorm_sRGB -> VK_FORMAT_B8G8R8A8_SRGB
    return VK_FORMAT_B8G8R8A8_UNORM;
}

static void vk_flush_pending_uploads(VkGpuCtx *c);

static void *vk_texture_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *d, void *va) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuTexture *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->host_pixels = (uint8_t *)va;
    t->host_pixels_size = (va && d) ? d->pixels_size : 0u;
    t->cur_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    t->bpp = 4u;
    if (d) {
        t->width = d->width ? d->width : 1;
        t->height = d->height ? d->height : 1;
        t->depth = d->depth ? d->depth : 1;
        t->bytes_per_row = d->bytes_per_row ? d->bytes_per_row : t->width * 4u;
        t->pixel_format = d->pixel_format;
        t->surface_pixel_format = d->surface_pixel_format;
        t->surface_plane = d->surface_plane;
        t->plane_count = d->plane_count <= 4u ? d->plane_count : 4u;
        for (uint32_t pi = 0; pi < t->plane_count; ++pi) t->planes[pi] = d->planes[pi];
        if (!t->host_pixels && d->backing_buffer && gctx) {
            VkGpuBuffer *bb = (VkGpuBuffer *)kernel_gpu_lookup(gctx, d->backing_buffer, VMIA_GPU_OBJ_BUFFER);
            if (bb && bb->host_va && d->buffer_offset < bb->length) {
                t->host_pixels = (uint8_t *)bb->host_va + d->buffer_offset;
                t->host_pixels_size = bb->length - d->buffer_offset;
            }
        }
        if (!t->host_pixels && d->parent_texture && gctx) {
            VkGpuTexture *pt = (VkGpuTexture *)kernel_gpu_lookup(gctx, d->parent_texture, VMIA_GPU_OBJ_TEXTURE);
            if (pt && pt->host_pixels) {
                t->host_pixels = pt->host_pixels;
                t->host_pixels_size = pt->host_pixels_size;
                if (pt->skip_readback) t->skip_readback = 1;
                if (!d->bytes_per_row && pt->bytes_per_row) t->bytes_per_row = pt->bytes_per_row;
            }
        }
    }
    // Pass NULL gctx so soft_texture_create never casts Vulkan backend objects (VkGpuBuffer /
    // VkGpuTexture) to SoftBuffer / SoftTexture; t->host_pixels already resolves backing_buffer /
    // parent_texture safely above.
    t->soft_tex = kernel_gpu_soft_backend.texture_create(c ? c->soft_ctx : NULL, NULL, d, t->host_pixels);
#ifdef __ANDROID__
    if (c && c->ahb_va_count && t->host_pixels && t->width == c->ahb_w && t->height == c->ahb_h) {
        for (uint32_t ai = 0; ai < c->ahb_va_count; ++ai) {
            if (c->ahb_vas[ai] == t->host_pixels) {
                t->skip_readback = 1;
                break;
            }
        }
    }
#endif
    if (c && c->device && c->create_img && c->get_img_mem_req && c->alloc_mem && c->bind_img_mem &&
        c->create_img_view && d && t->width <= 8192 && t->height <= 8192) {
        uint32_t swiz[4] = {0, 0, 0, 0};
        uint32_t vk_fmt = vk_mtl_pixel_format(d->pixel_format, &t->bpp, swiz);
        t->block_w = 1u;
        t->block_h = 1u;
        t->block_bytes = t->bpp ? t->bpp : 4u;
        uint32_t cbw = 1u, cbh = 1u, cbb = 0u;
        if (vk_mtl_compressed_format(d->pixel_format, NULL, &cbw, &cbh, &cbb, NULL)) {
            t->block_w = cbw;
            t->block_h = cbh;
            t->block_bytes = cbb;
        }
        int is_stencil_view = (d->pixel_format == 261u || d->pixel_format == 262u); // X32_Stencil8 / X24_Stencil8
        int has_stencil = (d->pixel_format == 253u || d->pixel_format == 255u || d->pixel_format == 260u || is_stencil_view);
        int is_depth = (d->pixel_format == 250u || d->pixel_format == 252u || has_stencil);
        if (is_depth) {
            t->is_depth = 1;
            t->has_stencil = has_stencil;
            uint32_t dbpp = (d->pixel_format == 250u) ? 2u : 4u;
            t->bpp = dbpp;
            t->block_w = 1u;
            t->block_h = 1u;
            t->block_bytes = dbpp;
            vk_fmt = has_stencil ? 130u : ((d->pixel_format == 250u) ? 124u : 126u); // D32_SFLOAT_S8_UINT : D16_UNORM : D32_SFLOAT
        }
        if (!d->bytes_per_row) {
            t->bytes_per_row = ((t->width + t->block_w - 1u) / t->block_w) * t->block_bytes;
        }
        if (d->has_swizzle) {
            uint32_t base[4] = {
                swiz[0] ? swiz[0] : 3u,
                swiz[1] ? swiz[1] : 4u,
                swiz[2] ? swiz[2] : 5u,
                swiz[3] ? swiz[3] : 6u,
            };
            for (int si = 0; si < 4; ++si) {
                uint8_t ms = d->swizzle[si];
                if (ms == 0u) swiz[si] = 1u;      // ZERO
                else if (ms == 1u) swiz[si] = 2u; // ONE
                else if (ms >= 2u && ms <= 5u) swiz[si] = base[ms - 2u];
            }
        }
        t->vk_format = vk_fmt;
        t->texture_type = d->texture_type;
        uint32_t sc = d->sample_count;
        if (sc == 2u) sc = 4u; // Vulkan 1.1 only mandates 1 & 4 samples (SwiftShader SIGFPEs on 2)
        if (sc != 4u && sc != 8u) sc = 1u;
        t->sample_count = sc;
        t->mip_levels = (sc == 1u && d->mipmap_level_count > 1u && d->mipmap_level_count <= 16u) ? d->mipmap_level_count : 1u;
        uint32_t max_dim = t->width > t->height ? t->width : t->height;
        if (d->texture_type == 7u && t->depth > max_dim) max_dim = t->depth;
        uint32_t max_mips = 1u;
        while ((max_dim >> max_mips) > 0u) max_mips++;
        if (t->mip_levels > max_mips) t->mip_levels = max_mips;
        uint32_t view_type = 1u; // VK_IMAGE_VIEW_TYPE_2D
        uint32_t img_type = 1u;  // VK_IMAGE_TYPE_2D
        uint32_t img_depth = 1u;
        VkFlags img_flags = 0u;
        if (d->texture_type == 5u && t->width == t->height) { // MTLTextureTypeCube
            t->array_layers = 6u;
            img_flags = 0x10u; // VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
            view_type = 3u;    // VK_IMAGE_VIEW_TYPE_CUBE
        } else if (d->texture_type == 6u && t->width == t->height) { // MTLTextureTypeCubeArray
            uint32_t arr = (d->array_length > 0u && d->array_length <= 64u) ? d->array_length : 1u;
            t->array_layers = arr * 6u;
            img_flags = 0x10u;
            view_type = 6u; // VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
        } else if (d->texture_type == 1u) { // MTLTextureType1DArray (backed by 2D array with height=1)
            t->array_layers = (d->array_length > 1u && d->array_length <= 256u) ? d->array_length : 1u;
            view_type = 5u; // VK_IMAGE_VIEW_TYPE_2D_ARRAY
        } else if (d->texture_type == 3u) { // MTLTextureType2DArray
            t->array_layers = (d->array_length > 1u && d->array_length <= 256u) ? d->array_length : 1u;
            view_type = 5u; // VK_IMAGE_VIEW_TYPE_2D_ARRAY
            if (t->array_layers >= 6u && t->width == t->height) img_flags = 0x10u; // VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
        } else if (d->texture_type == 8u) { // MTLTextureType2DMultisampleArray
            t->array_layers = (d->array_length > 1u && d->array_length <= 256u) ? d->array_length : 1u;
            view_type = 5u; // VK_IMAGE_VIEW_TYPE_2D_ARRAY
        } else if (d->texture_type == 7u) { // MTLTextureType3D
            t->array_layers = 1u;
            img_type = 2u;  // VK_IMAGE_TYPE_3D
            view_type = 2u; // VK_IMAGE_VIEW_TYPE_3D
            img_flags = 0x20u; // VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT
            img_depth = t->depth ? t->depth : 1u;
        } else {
            t->array_layers = 1u;
        }
        int is_planar = vk_is_planar_mtl_format(d->pixel_format);
        VkGpuTexture *pt_view = (d->parent_texture && gctx)
                                    ? (VkGpuTexture *)kernel_gpu_lookup(gctx, d->parent_texture, VMIA_GPU_OBJ_TEXTURE)
                                    : NULL;
        // SwiftShader decompresses compressed VkImages on upload using the base VkImage format,
        // ignoring sRGB<->UNORM format reinterpretation on VkImageViews. Materialize a dedicated
        // VkImage of the view's format and vkCmdCopyImage the compressed blocks so SwiftShader
        // decodes with the requested sRGB/UNORM transfer function (zero-copy on real GPUs).
        VkGpuTexture *sws_copy_src = NULL;
        if (pt_view && pt_view->img && c->is_swiftshader && pt_view->block_w > 1u && vk_fmt != pt_view->vk_format) {
            sws_copy_src = pt_view;
            pt_view = NULL;
        }
        if (pt_view && pt_view->img) {
            VkGpuTexture *root_pt = (pt_view->is_view && pt_view->parent_tex)
                                        ? (VkGpuTexture *)pt_view->parent_tex
                                        : pt_view;
            t->img = pt_view->img;
            t->is_view = 1;
            t->parent_tex = root_pt;
            t->cur_layout = root_pt->cur_layout;
            VkFormatProperties vfp;
            vk_get_fmt_props(c, vk_fmt, &vfp);
            int v_can_color = (!is_depth && root_pt->has_color_att_usage && (vfp.optimalTilingFeatures & 0x80u) != 0u) ? 1 : 0;
            int v_can_input = (!is_depth && root_pt->has_input_att_usage && v_can_color) ? 1 : 0;
            int v_can_storage = (!is_depth && root_pt->has_storage_usage && (vfp.optimalTilingFeatures & 0x2u) != 0u) ? 1 : 0;
            t->has_storage_usage = v_can_storage;
            t->has_color_att_usage = v_can_color;
            t->has_input_att_usage = v_can_input;
            t->has_non_ident_swiz = (swiz[0] || swiz[1] || swiz[2] || swiz[3]) ? 1 : 0;
            uint32_t rel_bl = d->base_level < pt_view->mip_levels ? d->base_level : 0u;
            uint32_t bl = pt_view->base_level + rel_bl;
            if (bl >= root_pt->mip_levels) bl = 0u;
            uint32_t lc = d->level_count ? d->level_count : (pt_view->mip_levels - rel_bl);
            if (bl + lc > root_pt->mip_levels) lc = root_pt->mip_levels - bl;
            uint32_t rel_bs = d->base_slice < pt_view->array_layers ? d->base_slice : 0u;
            uint32_t bs = pt_view->base_slice + rel_bs;
            if (bs >= root_pt->array_layers) bs = 0u;
            uint32_t sc_l = d->slice_count ? d->slice_count : (pt_view->array_layers - rel_bs);
            if (bs + sc_l > root_pt->array_layers) sc_l = root_pt->array_layers - bs;
            t->base_level = bl;
            t->base_slice = bs;
            t->mip_levels = lc ? lc : 1u;
            t->array_layers = sc_l ? sc_l : 1u;
            t->width = (root_pt->width >> bl) ? (root_pt->width >> bl) : 1u;
            t->height = (root_pt->height >> bl) ? (root_pt->height >> bl) : 1u;
            t->depth = (root_pt->depth >> bl) ? (root_pt->depth >> bl) : 1u;
            VkImageViewUsageCreateInfo vuci = {
                .sType = 1000117002u, // VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO
                .pNext = NULL,
                .usage = is_depth
                             ? (0x20u | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                             : (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                (v_can_color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0u) |
                                (v_can_input ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0u) |
                                (v_can_storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u)),
            };
            int need_usage_restrict = (!is_depth && ((root_pt->has_storage_usage && !v_can_storage) ||
                                                     (root_pt->has_color_att_usage && !v_can_color) ||
                                                     (root_pt->has_input_att_usage && !v_can_input)));
            VkImageViewCreateInfo vci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = need_usage_restrict ? &vuci : NULL,
                .image = t->img,
                .viewType = view_type,
                .format = vk_fmt,
                .components = {swiz[0], swiz[1], swiz[2], swiz[3]},
                .subresourceRange = {is_stencil_view ? 0x4u : (has_stencil ? (0x2u | 0x4u) : (is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT)), bl, lc ? lc : 1u, bs, sc_l ? sc_l : 1u},
            };
            if (c->create_img_view(c->device, &vci, NULL, &t->view) == VK_SUCCESS && t->view) {
                if (has_stencil && !is_stencil_view) {
                    VkImageViewCreateInfo dvci = vci;
                    dvci.subresourceRange.aspectMask = 0x2u; // VK_IMAGE_ASPECT_DEPTH_BIT for SAMPLED_IMAGE
                    (void)c->create_img_view(c->device, &dvci, NULL, &t->depth_sample_view);
                }
                if (t->has_storage_usage && (view_type == 3u || view_type == 6u || t->has_non_ident_swiz || vci.subresourceRange.levelCount > 1u)) {
                    VkImageViewCreateInfo svci = vci;
                    if (view_type == 3u || view_type == 6u) svci.viewType = 5u;
                    svci.subresourceRange.levelCount = 1u;
                    memset(svci.components, 0, sizeof(svci.components));
                    (void)c->create_img_view(c->device, &svci, NULL, &t->storage_view);
                }
                if (!is_depth && t->sample_count == 1u && t->has_color_att_usage && !t->has_non_ident_swiz &&
                    view_type == 1u && lc == 1u && sc_l == 1u && t->array_layers == 1u) {
                    t->mip_views[0] = t->view;
                }
            }
        } else {
        if (!is_depth && !is_planar) img_flags |= 0x8u; // VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT
        VkFormatProperties fmt_props;
        vk_get_fmt_props(c, vk_fmt, &fmt_props);
        int fmt_can_color = (!is_depth && (fmt_props.optimalTilingFeatures & 0x80u) != 0u) ? 1 : 0;
        int fmt_can_storage = (!is_depth && !is_planar && t->sample_count == 1u && (fmt_props.optimalTilingFeatures & 0x2u) != 0u) ? 1 : 0;
        t->has_non_ident_swiz = (swiz[0] || swiz[1] || swiz[2] || swiz[3]) ? 1 : 0;
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .flags = img_flags,
            .imageType = img_type,
            .format = vk_fmt,
            .extent = {t->width, t->height, img_depth},
            .mipLevels = t->mip_levels,
            .arrayLayers = t->array_layers,
            .samples = t->sample_count,
            .tiling = 0, // OPTIMAL
            .usage = is_depth
                         ? (0x20u /* DEPTH_STENCIL_ATTACHMENT */ | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                         : ((fmt_can_color ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : 0u) |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            ((fmt_can_color && !is_planar) ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0u) |
                            (fmt_can_storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u)),
        };
        VkResult ir = c->create_img(c->device, &ici, NULL, &t->img);
        if (ir == VK_SUCCESS && t->img) {
            t->has_storage_usage = fmt_can_storage;
            t->has_color_att_usage = fmt_can_color;
            t->has_input_att_usage = (fmt_can_color && !is_planar) ? 1 : 0;
        } else {
            t->img = 0;
            ici.usage &= ~VK_IMAGE_USAGE_STORAGE_BIT;
            ir = c->create_img(c->device, &ici, NULL, &t->img);
            if (ir == VK_SUCCESS && t->img) {
                t->has_color_att_usage = fmt_can_color;
                t->has_input_att_usage = (fmt_can_color && !is_planar) ? 1 : 0;
            }
        }
        if (ir == VK_SUCCESS && t->img) {
            VkMemoryRequirements req;
            memset(&req, 0, sizeof(req));
            c->get_img_mem_req(c->device, t->img, &req);
            uint32_t mt = 0;
            if (vk_find_mem_type(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt) ||
                vk_find_mem_type(c, req.memoryTypeBits, 0, &mt)) {
                int bound_img = 0;
                VkMemSlab *isl = NULL;
                uint64_t isl_off = 0;
                if (vk_slab_alloc(c, mt, 1, req.size, req.alignment, &isl, &isl_off)) {
                    t->img_slab = isl;
                    t->img_mem = isl->mem;
                    (void)c->bind_img_mem(c->device, t->img, isl->mem, isl_off);
                    bound_img = 1;
                } else {
                    VkMemoryAllocateInfo mai = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                        .allocationSize = req.size,
                        .memoryTypeIndex = mt,
                    };
                    if (c->alloc_mem(c->device, &mai, NULL, &t->img_mem) == VK_SUCCESS && t->img_mem) {
                        (void)c->bind_img_mem(c->device, t->img, t->img_mem, 0);
                        bound_img = 1;
                    }
                }
                if (bound_img) {
                    VkImageViewCreateInfo vci = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                        .image = t->img,
                        .viewType = view_type,
                        .format = vk_fmt,
                        .components = {swiz[0], swiz[1], swiz[2], swiz[3]},
                        .subresourceRange = {has_stencil ? (0x2u | 0x4u) : (is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT), 0, t->mip_levels, 0, t->array_layers},
                    };
                    if (c->create_img_view(c->device, &vci, NULL, &t->view) == VK_SUCCESS && t->view) {
                        if (has_stencil && !is_stencil_view) {
                            VkImageViewCreateInfo dvci = vci;
                            dvci.subresourceRange.aspectMask = 0x2u; // VK_IMAGE_ASPECT_DEPTH_BIT for SAMPLED_IMAGE
                            (void)c->create_img_view(c->device, &dvci, NULL, &t->depth_sample_view);
                        }
                        if (t->has_storage_usage && (view_type == 3u || view_type == 6u || t->has_non_ident_swiz || vci.subresourceRange.levelCount > 1u)) {
                            VkImageViewCreateInfo svci = vci;
                            if (view_type == 3u || view_type == 6u) svci.viewType = 5u; // VK_IMAGE_VIEW_TYPE_2D_ARRAY for cube/cube-array storage writes
                            svci.subresourceRange.levelCount = 1u; // VUID-VkDescriptorImageInfo-imageView-01976: STORAGE_IMAGE requires levelCount == 1
                            memset(svci.components, 0, sizeof(svci.components));
                            (void)c->create_img_view(c->device, &svci, NULL, &t->storage_view);
                        }
                    }
                    if (sws_copy_src && sws_copy_src->img && c->cmd_pool && c->alloc_cmd_bufs && c->begin_cmd &&
                        c->end_cmd && c->cmd_barrier && c->cmd_copy_img && c->queue_submit && c->queue_wait_idle) {
                        if (sws_copy_src->upload_pending) vk_flush_pending_uploads(c);
                        if (sws_copy_src->rt_initialized || vk_tex_layout(sws_copy_src) != VK_IMAGE_LAYOUT_UNDEFINED) {
                            VkCommandBuffer cb = NULL;
                            VkCommandBufferAllocateInfo cbai = {
                                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                .commandPool = c->cmd_pool, .commandBufferCount = 1,
                            };
                            if (c->alloc_cmd_bufs(c->device, &cbai, &cb) == VK_SUCCESS && cb) {
                                VkCommandBufferBeginInfo bi = {
                                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = 0x1,
                                };
                                (void)c->begin_cmd(cb, &bi);
                                vk_transition_image(c, cb, sws_copy_src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                                vk_transition_image(c, cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                                uint32_t bl = d->base_level < sws_copy_src->mip_levels ? d->base_level : 0u;
                                uint32_t bs = d->base_slice < sws_copy_src->array_layers ? d->base_slice : 0u;
                                uint32_t nl = t->mip_levels;
                                if (bl + nl > sws_copy_src->mip_levels) nl = sws_copy_src->mip_levels - bl;
                                uint32_t ns = t->array_layers;
                                if (bs + ns > sws_copy_src->array_layers) ns = sws_copy_src->array_layers - bs;
                                for (uint32_t li = 0; li < nl; ++li) {
                                    uint32_t mw = (t->width >> li) ? (t->width >> li) : 1u;
                                    uint32_t mh = (t->height >> li) ? (t->height >> li) : 1u;
                                    VkImageCopy ic = {
                                        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, bl + li, bs, ns},
                                        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, li, 0u, ns},
                                        .extent = {mw, mh, 1u},
                                    };
                                    c->cmd_copy_img(cb, sws_copy_src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                    t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
                                }
                                vk_transition_image(c, cb, sws_copy_src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                                vk_transition_image(c, cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                                t->rt_initialized = 1;
                                (void)c->end_cmd(cb);
                                VkSubmitInfo si = {
                                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                                    .commandBufferCount = 1, .pCommandBuffers = &cb,
                                };
                                if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) {
                                    (void)c->queue_wait_idle(c->queue);
                                }
                                if (c->free_cmd_bufs) c->free_cmd_bufs(c->device, c->cmd_pool, 1, &cb);
                            }
                        }
                    }
                    if (t->view &&
                        !is_depth && t->sample_count == 1u && t->has_color_att_usage && t->has_input_att_usage &&
                        t->array_layers == 1u && img_type != 2u) {
                        if (t->mip_levels == 1u && !t->has_non_ident_swiz) {
                            t->mip_views[0] = t->view;
                        } else {
                            // Create single-mip identity-swizzle ImageViews so render passes can target any mip level
                            // (e.g. QuartzCore variable_blur_downsample_frag_lpf building mip pyramids for Liquid Glass).
                            // Framebuffers are created lazily on first render-pass use to avoid RPC churn on read-only textures.
                            uint32_t max_lv = t->mip_levels < 16u ? t->mip_levels : 16u;
                            for (uint32_t lv = 0; lv < max_lv; ++lv) {
                                VkImageViewCreateInfo mvci = vci;
                                memset(mvci.components, 0, sizeof(mvci.components));
                                mvci.subresourceRange.baseMipLevel = lv;
                                mvci.subresourceRange.levelCount = 1u;
                                mvci.subresourceRange.baseArrayLayer = 0u;
                                mvci.subresourceRange.layerCount = 1u;
                                (void)c->create_img_view(c->device, &mvci, NULL, &t->mip_views[lv]);
                            }
                        }
                    }
                }
            }
        }
        // Staging buffer (readback_buf/readback_mem) is allocated lazily via vk_ensure_readback_buf()
        // on upload/readback to stay well below VkPhysicalDeviceLimits::maxMemoryAllocationCount.
        }
    }
#ifndef _WIN32
    if (c) {
        pthread_mutex_lock(&c->tex_mu);
        t->next_tex = (struct VkGpuTextureNode *)c->tex_head;
        c->tex_head = t;
        pthread_mutex_unlock(&c->tex_mu);
    }
#endif
    return t;
}

static uint32_t vk_mtl_vertex_format(uint32_t mtl_fmt) {
    switch (mtl_fmt) {
    case 1:  return 20u;                             // MTLVertexFormatUChar2 -> R8G8_UINT
    case 2:  return 41u;                             // MTLVertexFormatUChar3 -> R8G8B8A8_UINT (R8G8B8_UINT not mandatory for VB; shader reads .xyz)
    case 3:  return 41u;                             // MTLVertexFormatUChar4 -> R8G8B8A8_UINT
    case 4:  return 21u;                             // MTLVertexFormatChar2 -> R8G8_SINT
    case 5:  return 42u;                             // MTLVertexFormatChar3 -> R8G8B8A8_SINT (R8G8B8_SINT not mandatory for VB; shader reads .xyz)
    case 6:  return 42u;                             // MTLVertexFormatChar4 -> R8G8B8A8_SINT
    case 7:  return 16u;                             // MTLVertexFormatUChar2Normalized -> R8G8_UNORM
    case 8:  return VK_FORMAT_R8G8B8A8_UNORM;        // MTLVertexFormatUChar3Normalized (R8G8B8_UNORM not mandatory for VB; shader reads .xyz)
    case 9:  return VK_FORMAT_R8G8B8A8_UNORM;        // MTLVertexFormatUChar4Normalized
    case 10: return 17u;                             // MTLVertexFormatChar2Normalized -> R8G8_SNORM
    case 11: return 38u;                             // MTLVertexFormatChar3Normalized -> R8G8B8A8_SNORM (R8G8B8_SNORM not mandatory for VB)
    case 12: return 38u;                             // MTLVertexFormatChar4Normalized -> R8G8B8A8_SNORM
    case 13: return 81u;                             // MTLVertexFormatUShort2 -> R16G16_UINT
    case 14: return 95u;                             // MTLVertexFormatUShort3 -> R16G16B16A16_UINT (R16G16B16_UINT not mandatory for VB)
    case 15: return 95u;                             // MTLVertexFormatUShort4 -> R16G16B16A16_UINT
    case 16: return 82u;                             // MTLVertexFormatShort2 -> R16G16_SINT
    case 17: return 96u;                             // MTLVertexFormatShort3 -> R16G16B16A16_SINT (R16G16B16_SINT not mandatory for VB)
    case 18: return 96u;                             // MTLVertexFormatShort4 -> R16G16B16A16_SINT
    case 19: return 77u;                             // MTLVertexFormatUShort2Normalized -> R16G16_UNORM
    case 20: return 91u;                             // MTLVertexFormatUShort3Normalized -> R16G16B16A16_UNORM (R16G16B16_UNORM not mandatory for VB)
    case 21: return 91u;                             // MTLVertexFormatUShort4Normalized -> R16G16B16A16_UNORM
    case 22: return 78u;                             // MTLVertexFormatShort2Normalized -> R16G16_SNORM
    case 23: return 92u;                             // MTLVertexFormatShort3Normalized -> R16G16B16A16_SNORM (R16G16B16_SNORM not mandatory for VB)
    case 24: return 92u;                             // MTLVertexFormatShort4Normalized -> R16G16B16A16_SNORM
    case 25: return VK_FORMAT_R16G16_SFLOAT;         // MTLVertexFormatHalf2
    case 26: return VK_FORMAT_R16G16B16A16_SFLOAT;   // MTLVertexFormatHalf3 (R16G16B16_SFLOAT unsupported as VB on SwiftShader; shader reads .xyz)
    case 27: return VK_FORMAT_R16G16B16A16_SFLOAT;   // MTLVertexFormatHalf4
    case 28: return VK_FORMAT_R32_SFLOAT;            // MTLVertexFormatFloat
    case 29: return VK_FORMAT_R32G32_SFLOAT;         // MTLVertexFormatFloat2
    case 30: return VK_FORMAT_R32G32B32_SFLOAT;      // MTLVertexFormatFloat3
    case 31: return VK_FORMAT_R32G32B32A32_SFLOAT;   // MTLVertexFormatFloat4
    case 32: return 99u;                             // MTLVertexFormatInt -> R32_SINT
    case 33: return 102u;                            // MTLVertexFormatInt2 -> R32G32_SINT
    case 34: return 105u;                            // MTLVertexFormatInt3 -> R32G32B32_SINT
    case 35: return 108u;                            // MTLVertexFormatInt4 -> R32G32B32A32_SINT
    case 36: return 98u;                             // MTLVertexFormatUInt -> R32_UINT
    case 37: return 101u;                            // MTLVertexFormatUInt2 -> R32G32_UINT
    case 38: return 104u;                            // MTLVertexFormatUInt3 -> R32G32B32_UINT
    case 39: return 107u;                            // MTLVertexFormatUInt4 -> R32G32B32A32_UINT
    case 40: return 65u;                             // MTLVertexFormatInt1010102Normalized -> A2B10G10R10_SNORM_PACK32
    case 41: return 64u;                             // MTLVertexFormatUInt1010102Normalized -> A2B10G10R10_UNORM_PACK32
    case 42: return VK_FORMAT_B8G8R8A8_UNORM;        // MTLVertexFormatUChar4Normalized_BGRA
    case 43: return 122u;                            // MTLVertexFormatFloatRG11B10 -> B10G11R11_UFLOAT_PACK32
    case 44: return 123u;                            // MTLVertexFormatFloatRGB9E5 -> E5B9G9R9_UFLOAT_PACK32
    case 45: return 13u;                             // MTLVertexFormatUChar -> R8_UINT
    case 46: return 14u;                             // MTLVertexFormatChar -> R8_SINT
    case 47: return 9u;                              // MTLVertexFormatUCharNormalized -> R8_UNORM
    case 48: return 10u;                             // MTLVertexFormatCharNormalized -> R8_SNORM
    case 49: return 74u;                             // MTLVertexFormatUShort -> R16_UINT
    case 50: return 75u;                             // MTLVertexFormatShort -> R16_SINT
    case 51: return 70u;                             // MTLVertexFormatUShortNormalized -> R16_UNORM
    case 52: return 71u;                             // MTLVertexFormatShortNormalized -> R16_SNORM
    case 53: return 76u;                             // MTLVertexFormatHalf -> R16_SFLOAT
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static uint32_t vk_mtl_blend_factor(uint32_t mf, int has_dual_src_blend) {
    switch (mf) {
    case 0: return 0;   // Zero
    case 1: return 1;   // One
    case 2: return 2;   // SourceColor
    case 3: return 3;   // OneMinusSourceColor
    case 4: return 6;   // SourceAlpha
    case 5: return 7;   // OneMinusSourceAlpha
    case 6: return 4;   // DestinationColor
    case 7: return 5;   // OneMinusDestinationColor
    case 8: return 8;   // DestinationAlpha
    case 9: return 9;   // OneMinusDestinationAlpha
    case 10: return 14; // SourceAlphaSaturated
    case 11: return 10; // BlendColor -> ConstantColor
    case 12: return 11; // OneMinusBlendColor
    case 13: return 12; // BlendAlpha -> ConstantAlpha
    case 14: return 13; // OneMinusBlendAlpha
    case 15: return has_dual_src_blend ? 15u : 1u; // Source1Color -> VK_BLEND_FACTOR_SRC1_COLOR
    case 16: return has_dual_src_blend ? 16u : 0u; // OneMinusSource1Color -> VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR
    case 17: return has_dual_src_blend ? 17u : 1u; // Source1Alpha -> VK_BLEND_FACTOR_SRC1_ALPHA
    case 18: return has_dual_src_blend ? 18u : 0u; // OneMinusSource1Alpha -> VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA
    default: return 1;
    }
}

// Patch a SPIR-V fragment shader that reads SubpassData (MS=0) so it legally reads sample 0
// from a multisampled (MS=1) input attachment without requiring SampleRateShading.
static int vk_spv_patch_msaa_subpass(const uint32_t *words, size_t wc, uint32_t **out_words, size_t *out_wc) {
    if (!words || wc < 5u || !out_words || !out_wc) return 0;
    uint32_t id_u32 = 0u, id_u32_zero = 0u, id_subpass = 0u;
    uint32_t ld_sps[16];
    uint32_t ld_cnt = 0u;
    size_t extra = 0u;
    for (size_t i = 5u; i < wc;) {
        uint32_t op = words[i] & 0xFFFFu;
        uint32_t len = words[i] >> 16;
        if (len == 0u || i + len > wc) return 0;
        if (op == 21u /* OpTypeInt */ && len == 4u && words[i + 2] == 32u && words[i + 3] == 0u) {
            id_u32 = words[i + 1];
        } else if (op == 43u /* OpConstant */ && len == 4u && id_u32 && words[i + 1] == id_u32 && words[i + 3] == 0u) {
            id_u32_zero = words[i + 2];
        } else if (op == 25u /* OpTypeImage */ && len == 9u && words[i + 3] == 6u /* SubpassData */ && words[i + 6] == 0u) {
            id_subpass = words[i + 1];
        } else if (op == 61u /* OpLoad */ && len >= 4u && id_subpass && words[i + 1] == id_subpass && ld_cnt < 16u) {
            ld_sps[ld_cnt++] = words[i + 2];
        } else if (op == 98u /* OpImageRead */ && len == 5u && ld_cnt > 0u) {
            for (uint32_t k = 0u; k < ld_cnt; ++k) {
                if (words[i + 3] == ld_sps[k]) { extra += 2u; break; }
            }
        }
        i += len;
    }
    if (!id_subpass || !id_u32_zero || extra == 0u) return 0;
    uint32_t *dst = malloc((wc + extra) * sizeof(uint32_t));
    if (!dst) return 0;
    memcpy(dst, words, 5u * sizeof(uint32_t));
    size_t o = 5u;
    for (size_t i = 5u; i < wc;) {
        uint32_t op = words[i] & 0xFFFFu;
        uint32_t len = words[i] >> 16;
        if (op == 25u && len == 9u && words[i + 1] == id_subpass && words[i + 3] == 6u && words[i + 6] == 0u) {
            memcpy(dst + o, words + i, len * sizeof(uint32_t));
            dst[o + 6] = 1u; // MS = 1
            o += len;
        } else if (op == 98u && len == 5u) {
            int match = 0;
            for (uint32_t k = 0u; k < ld_cnt; ++k) {
                if (words[i + 3] == ld_sps[k]) { match = 1; break; }
            }
            if (match) {
                dst[o++] = (7u << 16) | 98u;
                dst[o++] = words[i + 1];
                dst[o++] = words[i + 2];
                dst[o++] = words[i + 3];
                dst[o++] = words[i + 4];
                dst[o++] = 0x40u; // ImageOperands::Sample
                dst[o++] = id_u32_zero;
            } else {
                memcpy(dst + o, words + i, len * sizeof(uint32_t));
                o += len;
            }
        } else {
            memcpy(dst + o, words + i, len * sizeof(uint32_t));
            o += len;
        }
        i += len;
    }
    *out_words = dst;
    *out_wc = o;
    return 1;
}

static uint32_t vk_mtl_blend_op(uint32_t op) {
    return (op <= 4u) ? op : 0u; // MTLBlendOperation Add/Sub/RevSub/Min/Max == VkBlendOp 0..4
}

static uint32_t vk_mtl_color_write_mask(uint32_t m) {
    // MTLColorWriteMask: Red=0x8, Green=0x4, Blue=0x2, Alpha=0x1, None=0x0
    // VkColorComponentFlagBits: R=0x1, G=0x2, B=0x4, A=0x8
    uint32_t out = 0u;
    if (m & 0x8u) out |= 0x1u;
    if (m & 0x4u) out |= 0x2u;
    if (m & 0x2u) out |= 0x4u;
    if (m & 0x1u) out |= 0x8u;
    return out;
}

static uint32_t vk_air_inline_addr(uint32_t a) {
    switch (a & 7u) {
    case 0u: return 3u; // clamp_to_zero -> VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER (transparent black)
    case 1u: return 2u; // clamp_to_edge -> VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
    case 2u: return 0u; // repeat -> VK_SAMPLER_ADDRESS_MODE_REPEAT
    case 3u: return 1u; // mirrored_repeat -> VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
    default: return 2u;
    }
}

static VkSampler vk_create_inline_sampler(VkGpuCtx *c, uint32_t bits) {
    if (!c || !c->device || !c->create_sampler) return c ? c->dummy_sampler : 0;
    uint32_t mip = (bits >> 13) & 3u;
    uint32_t cmp_en = (bits >> 16) & 1u;
    uint32_t cmp_op = (bits >> 17) & 7u;
    uint32_t bc = (bits >> 20) & 3u;
    uint32_t vk_bc = (bc == 1u) ? 2u : ((bc == 2u) ? 4u : 0u); // 0=TRANSPARENT_BLACK, 2=OPAQUE_BLACK, 4=OPAQUE_WHITE
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = ((bits >> 9) & 3u) ? 1u : 0u,
        .minFilter = ((bits >> 11) & 3u) ? 1u : 0u,
        .mipmapMode = (mip == 2u) ? 1u : 0u,
        .addressModeU = vk_air_inline_addr(bits & 7u),
        .addressModeV = vk_air_inline_addr((bits >> 3) & 7u),
        .addressModeW = vk_air_inline_addr((bits >> 6) & 7u),
        .compareEnable = cmp_en,
        .compareOp = cmp_op,
        .minLod = 0.0f,
        .maxLod = (mip == 0u) ? 0.0f : 16.0f,
        .borderColor = vk_bc,
    };
    VkSampler s = 0;
    if (c->create_sampler(c->device, &sci, NULL, &s) == VK_SUCCESS && s) return s;
    return c->dummy_sampler;
}

static uint8_t vk_spv_writes_ssbo(const uint32_t *words, size_t word_count) {
    if (!words || word_count < 5u || words[0] != 0x07230203u) return 0u;
    uint32_t bound = words[3];
    if (bound == 0u || bound > (1u << 20)) return 1u;
    uint8_t stack_tags[2048];
    uint8_t *tags = bound <= sizeof(stack_tags) ? stack_tags : (uint8_t *)calloc(bound, 1u);
    if (!tags) return 1u;
    if (tags == stack_tags) memset(stack_tags, 0, bound);
    uint8_t writes = 0u;
    for (size_t i = 5u; i < word_count;) {
        uint32_t w0 = words[i];
        uint32_t wc = w0 >> 16;
        uint32_t op = w0 & 0xFFFFu;
        if (wc == 0u || i + wc > word_count) break;
        if (op == 32u /* OpTypePointer */ && wc >= 4u) {
            if (words[i + 3u] == 12u /* StorageBuffer */ && words[i + 1u] < bound)
                tags[words[i + 1u]] = 1u;
        } else if (op == 62u /* OpStore */ && wc >= 3u) {
            if (words[i + 1u] < bound && tags[words[i + 1u]] == 2u) { writes = 1u; break; }
        } else if (op == 228u /* OpAtomicStore */ && wc >= 5u) {
            if (words[i + 1u] < bound && tags[words[i + 1u]] == 2u) { writes = 1u; break; }
        } else if (((op >= 229u && op <= 242u) || op == 5614u || op == 5615u || op == 6035u) && wc >= 4u) {
            if (words[i + 3u] < bound && tags[words[i + 3u]] == 2u) { writes = 1u; break; }
        } else if (op != 5u && op != 6u && op != 71u && op != 72u && op != 73u && op != 74u &&
                   wc >= 3u && words[i + 1u] < bound && tags[words[i + 1u]] == 1u &&
                   words[i + 2u] < bound) {
            tags[words[i + 2u]] = 2u;
        }
        i += wc;
    }
    if (tags != stack_tags) free(tags);
    return writes;
}

static uint8_t vk_spv_uses_input_att(const uint32_t *words, size_t word_count) {
    if (!words || word_count < 5u || words[0] != 0x07230203u) return 0u;
    for (size_t i = 5u; i < word_count;) {
        uint32_t wc = words[i] >> 16;
        uint32_t op = words[i] & 0xFFFFu;
        if (wc == 0u || i + wc > word_count) break;
        if (op == 25u /* OpTypeImage */ && wc >= 4u && words[i + 3u] == 6u /* SubpassData */) {
            return 1u;
        }
        i += wc;
    }
    return 0u;
}

static void vk_spv_collect_used_masks(const uint32_t *words, size_t word_count, uint32_t set,
                                      uint32_t *out_bm, uint16_t *out_tm, uint16_t *out_sm) {
    if (!words || word_count < 5u || words[0] != 0x07230203u) {
        if (out_bm) *out_bm = 0xFFFFFFFFu;
        if (out_tm) *out_tm = 0xFFFFu;
        if (out_sm) *out_sm = 0xFFFFu;
        return;
    }
    uint32_t bm = 0u;
    uint16_t tm = 0u, sm = 0u;
    uint32_t smp_base = (set == VMIA_VK_SET_COMPUTE) ? VMIA_VK_BIND_COMP_SMP_BASE : VMIA_VK_BIND_SMP_BASE;
    for (size_t i = 5u; i < word_count;) {
        uint32_t wc = words[i] >> 16;
        uint32_t op = words[i] & 0xFFFFu;
        if (wc == 0u || i + wc > word_count) break;
        if (op == 71u /* OpDecorate */ && wc >= 4u && words[i + 2u] == 33u /* Binding */) {
            uint32_t b = words[i + 3u];
            if (b >= VMIA_VK_BIND_BUF_BASE && b < VMIA_VK_BIND_BUF_BASE + VMIA_VK_MAX_BUFFERS) {
                bm |= (1u << (b - VMIA_VK_BIND_BUF_BASE));
            } else if (b >= VMIA_VK_BIND_TEX_BASE && b < VMIA_VK_BIND_TEX_BASE + VMIA_VK_MAX_TEXTURES) {
                tm |= (uint16_t)(1u << (b - VMIA_VK_BIND_TEX_BASE));
            } else if (b >= smp_base && b < smp_base + VMIA_VK_MAX_SAMPLERS) {
                sm |= (uint16_t)(1u << (b - smp_base));
            }
        }
        i += wc;
    }
    if (out_bm) *out_bm = bm;
    if (out_tm) *out_tm = tm;
    if (out_sm) *out_sm = sm;
}

static void vk_record_ssbo_readbacks(VkGpuBuffer **dst, uint32_t *dst_n, VkGpuBuffer *const *src) {
    for (uint32_t bi = 0; bi < VMIA_VK_MAX_BUFFERS; ++bi) {
        VkGpuBuffer *b = src[bi];
        if (!b) continue;
        b->has_synced = 0;
        int dup = 0;
        for (uint32_t ri = 0; ri < *dst_n; ++ri)
            if (dst[ri] == b) { dup = 1; break; }
        if (!dup && *dst_n < 64u) dst[(*dst_n)++] = b;
    }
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
        if (vfn && vfn->shader_module && ((ffn && ffn->shader_module) || d->depth_format != 0u || d->rasterization_enabled == 2u)) {
            snprintf(pso->vname, sizeof(pso->vname), "%s", vfn->spv.entry_name);
            snprintf(pso->fname, sizeof(pso->fname), "%s", (ffn && ffn->spv.entry_name[0]) ? ffn->spv.entry_name : "");
            if (vfn->has_spv) {
                pso->vs_writes_ssbo = vk_spv_writes_ssbo(vfn->spv.words, vfn->spv.word_count);
                vk_spv_collect_used_masks(vfn->spv.words, vfn->spv.word_count, VMIA_VK_SET_VERTEX,
                                          &pso->vs_buf_mask, &pso->vs_tex_mask, &pso->vs_smp_mask);
            } else {
                pso->vs_buf_mask = 0xFFFFFFFFu;
                pso->vs_tex_mask = 0xFFFFu;
                pso->vs_smp_mask = 0xFFFFu;
            }
            if (ffn && ffn->has_spv) {
                pso->fs_writes_ssbo = vk_spv_writes_ssbo(ffn->spv.words, ffn->spv.word_count);
                pso->fs_uses_input_att = vk_spv_uses_input_att(ffn->spv.words, ffn->spv.word_count);
                vk_spv_collect_used_masks(ffn->spv.words, ffn->spv.word_count, VMIA_VK_SET_FRAGMENT,
                                          &pso->fs_buf_mask, &pso->fs_tex_mask, &pso->fs_smp_mask);
                for (uint32_t bi = 0; bi < ffn->spv.binding_count; ++bi) {
                    if (ffn->spv.bindings[bi].kind == AIR_RES_STORAGE_IMAGE_2D &&
                        ffn->spv.bindings[bi].metal_index < 8u) {
                        pso->fs_simg_mask |= (uint8_t)(1u << ffn->spv.bindings[bi].metal_index);
                        c->has_any_fs_simg = 1;
                    }
                }
                pso->fs_inline_smp_mask = ffn->spv.inline_sampler_mask;
                pso->fs_cube_read_mask = ffn->spv.cube_read_mask;
                pso->fs_dref_smp_mask = ffn->spv.dref_sampler_mask;
                for (uint32_t k = 0; k < 4u; ++k) {
                    if (pso->fs_inline_smp_mask & (1u << k)) {
                        pso->fs_inline_smps[k] = vk_create_inline_sampler(c, ffn->spv.inline_sampler_states[k]);
                    }
                }
            }
            pso->vs_dref_smp_mask = vfn->has_spv ? vfn->spv.dref_sampler_mask : 0u;
            pso->vs_inline_smp_mask = vfn->has_spv ? vfn->spv.inline_sampler_mask : 0u;
            for (uint32_t k = 0; k < 4u; ++k) {
                if (pso->vs_inline_smp_mask & (1u << k)) {
                    pso->vs_inline_smps[k] = vk_create_inline_sampler(c, vfn->spv.inline_sampler_states[k]);
                }
            }
            pso->vs_has_vp_idx = vfn->has_spv ? vfn->spv.has_vp_idx_out : 0u;
            if (vfn->has_spv && vfn->spv.patch_type) {
                pso->patch_type = vfn->spv.patch_type;
                pso->patch_cp_count = vfn->spv.patch_cp_count;
                pso->patch_cp_attr_count = vfn->spv.patch_cp_attr_count;
                memcpy(pso->patch_cp_attr_locs, vfn->spv.patch_cp_attr_locs, sizeof(pso->patch_cp_attr_locs));
            }
            pso->max_tess_factor = d->max_tessellation_factor ? d->max_tessellation_factor : 16u;
            pso->tess_scale_enabled = d->tessellation_factor_scale_enabled;
            pso->tess_cp_index_type = d->tessellation_control_point_index_type;
            pso->tess_step_fn = d->tessellation_factor_step_function;
            pso->tess_winding = d->tessellation_output_winding_order;
            pso->tess_partition_mode = d->tessellation_partition_mode;
            pso->raw_vattr_count = d->vertex_attr_count < 16u ? d->vertex_attr_count : 16u;
            pso->raw_vlayout_count = d->vertex_layout_count < 16u ? d->vertex_layout_count : 16u;
            if (pso->raw_vattr_count) memcpy(pso->raw_vattrs, d->vertex_attrs, pso->raw_vattr_count * sizeof(VmiaGpuVertexAttrDesc));
            if (pso->raw_vlayout_count) memcpy(pso->raw_vlayouts, d->vertex_layouts, pso->raw_vlayout_count * sizeof(VmiaGpuVertexLayoutDesc));
            pso->na = d->vertex_attr_count;
            pso->nb = d->vertex_layout_count;
            VkShaderModule eff_vmod = vfn->shader_module;
            VkShaderModule eff_fmod = ffn ? ffn->shader_module : 0;
            if (d->linked_function_count > 0 && air_llvm_available() && c->create_shader_module) {
                AirLlvmLinkedFn vlfns[16];
                uint32_t vlcnt = 0;
                uint64_t vlkey = vk_fnv1a(UINT64_C(14695981039346656037), "vmia-spv-v5-vlinked", 19);
                if (vfn->lib_ref && vfn->lib_ref->has_mtlb && vfn->fn_name[0]) {
                    vlkey = vk_fnv1a(vlkey, &vfn->lib_ref->mtlb_hash, sizeof(vfn->lib_ref->mtlb_hash));
                    vlkey = vk_fnv1a(vlkey, vfn->fn_name, strlen(vfn->fn_name) + 1u);
                    for (uint32_t fi = 0; fi < vfn->fc_cnt; ++fi) {
                        vlkey = vk_fnv1a(vlkey, &vfn->fc_ids[fi], sizeof(vfn->fc_ids[fi]));
                        if (vfn->fc_names && vfn->fc_names[fi])
                            vlkey = vk_fnv1a(vlkey, vfn->fc_names[fi], strlen(vfn->fc_names[fi]) + 1u);
                        vlkey = vk_fnv1a(vlkey, &vfn->fc_raw[fi].len, sizeof(vfn->fc_raw[fi].len));
                        if (vfn->fc_raw[fi].len) vlkey = vk_fnv1a(vlkey, vfn->fc_raw[fi].bytes, vfn->fc_raw[fi].len);
                    }
                    uint32_t nl = d->linked_function_count < 16u ? d->linked_function_count : 16u;
                    for (uint32_t li = 0; li < nl; ++li) {
                        VkGpuFunction *lf = d->linked_functions[li]
                                                ? (VkGpuFunction *)kernel_gpu_lookup(gctx, d->linked_functions[li], VMIA_GPU_OBJ_FUNCTION)
                                                : NULL;
                        if (!lf || !lf->lib_ref || !lf->lib_ref->has_mtlb || !lf->fn_name[0]) continue;
                        const AirMtlbFunction *mf = air_mtlb_find(&lf->lib_ref->mtlb, lf->fn_name);
                        if (!mf || mf->bitcode_offset > lf->lib_ref->mtlb.slice_size ||
                            mf->bitcode_size > lf->lib_ref->mtlb.slice_size - mf->bitcode_offset) continue;
                        snprintf(pso->linked_fn_names[vlcnt], sizeof(pso->linked_fn_names[vlcnt]), "%s", mf->name);
                        vlfns[vlcnt++] = (AirLlvmLinkedFn){
                            .bc_data = lf->lib_ref->mtlb.slice + mf->bitcode_offset,
                            .bc_size = (size_t)mf->bitcode_size,
                            .name = mf->name,
                        };
                        pso->linked_fn_count = vlcnt;
                        vlkey = vk_fnv1a(vlkey, &lf->lib_ref->mtlb_hash, sizeof(lf->lib_ref->mtlb_hash));
                        vlkey = vk_fnv1a(vlkey, mf->name, strlen(mf->name) + 1u);
                    }
                    if (vlcnt > 0) {
                        AirSpirvModule vspv;
                        memset(&vspv, 0, sizeof(vspv));
                        int tr_rc = vk_spv_cache_load(vlkey, &vspv);
                        int from_cache = (tr_rc == 0);
                        if (!from_cache) {
                            tr_rc = air_llvm_mtlb_translate_to_spirv_linked(
                                &vfn->lib_ref->mtlb, vfn->fn_name,
                                vfn->fc_ids, (const char *const *)vfn->fc_names, vfn->fc_raw, vfn->fc_cnt,
                                vlfns, vlcnt, &vspv);
                        }
                        if (tr_rc == 0 && air_spirv_validate_basic(vspv.words, vspv.word_count) == 0) {
                            if (!from_cache) vk_spv_cache_save(vlkey, &vspv);
                            VkShaderModuleCreateInfo smci = {
                                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                .codeSize = vspv.word_count * sizeof(uint32_t),
                                .pCode = vspv.words,
                            };
                            if (c->create_shader_module(c->device, &smci, NULL, &pso->owned_vmod) == VK_SUCCESS && pso->owned_vmod) {
                                eff_vmod = pso->owned_vmod;
                                uint32_t lbm = 0u;
                                uint16_t ltm = 0u, lsm = 0u;
                                vk_spv_collect_used_masks(vspv.words, vspv.word_count, VMIA_VK_SET_VERTEX, &lbm, &ltm, &lsm);
                                pso->vs_buf_mask |= lbm;
                                pso->vs_tex_mask |= ltm;
                                pso->vs_smp_mask |= lsm;
                            }
                        }
                        air_spirv_destroy(&vspv);
                    }
                }
            }
            if (ffn && d->linked_function_count > 0 && ffn->lib_ref && ffn->lib_ref->has_mtlb && ffn->fn_name[0] &&
                air_llvm_available() && c->create_shader_module) {
                AirLlvmLinkedFn lfns[16];
                uint32_t lcnt = 0;
                uint64_t lkey = vk_fnv1a(UINT64_C(14695981039346656037), "vmia-spv-v5-linked", 18);
                lkey = vk_fnv1a(lkey, &ffn->lib_ref->mtlb_hash, sizeof(ffn->lib_ref->mtlb_hash));
                lkey = vk_fnv1a(lkey, ffn->fn_name, strlen(ffn->fn_name) + 1u);
                for (uint32_t fi = 0; fi < ffn->fc_cnt; ++fi) {
                    lkey = vk_fnv1a(lkey, &ffn->fc_ids[fi], sizeof(ffn->fc_ids[fi]));
                    if (ffn->fc_names && ffn->fc_names[fi])
                        lkey = vk_fnv1a(lkey, ffn->fc_names[fi], strlen(ffn->fc_names[fi]) + 1u);
                    lkey = vk_fnv1a(lkey, &ffn->fc_raw[fi].len, sizeof(ffn->fc_raw[fi].len));
                    if (ffn->fc_raw[fi].len) lkey = vk_fnv1a(lkey, ffn->fc_raw[fi].bytes, ffn->fc_raw[fi].len);
                }
                uint32_t nl = d->linked_function_count < 16u ? d->linked_function_count : 16u;
                for (uint32_t li = 0; li < nl; ++li) {
                    VkGpuFunction *lf = d->linked_functions[li]
                                            ? (VkGpuFunction *)kernel_gpu_lookup(gctx, d->linked_functions[li], VMIA_GPU_OBJ_FUNCTION)
                                            : NULL;
                    if (!lf || !lf->lib_ref || !lf->lib_ref->has_mtlb || !lf->fn_name[0]) continue;
                    const AirMtlbFunction *mf = air_mtlb_find(&lf->lib_ref->mtlb, lf->fn_name);
                    if (!mf || mf->bitcode_offset > lf->lib_ref->mtlb.slice_size ||
                        mf->bitcode_size > lf->lib_ref->mtlb.slice_size - mf->bitcode_offset) continue;
                    snprintf(pso->linked_fn_names[lcnt], sizeof(pso->linked_fn_names[lcnt]), "%s", mf->name);
                    lfns[lcnt++] = (AirLlvmLinkedFn){
                        .bc_data = lf->lib_ref->mtlb.slice + mf->bitcode_offset,
                        .bc_size = (size_t)mf->bitcode_size,
                        .name = mf->name,
                    };
                    pso->linked_fn_count = lcnt;
                    lkey = vk_fnv1a(lkey, &lf->lib_ref->mtlb_hash, sizeof(lf->lib_ref->mtlb_hash));
                    lkey = vk_fnv1a(lkey, mf->name, strlen(mf->name) + 1u);
                }
                if (lcnt > 0) {
                    AirSpirvModule lspv;
                    memset(&lspv, 0, sizeof(lspv));
                    int tr_rc = vk_spv_cache_load(lkey, &lspv);
                    int from_cache = (tr_rc == 0);
                    if (!from_cache) {
                        tr_rc = air_llvm_mtlb_translate_to_spirv_linked(
                            &ffn->lib_ref->mtlb, ffn->fn_name,
                            ffn->fc_ids, (const char *const *)ffn->fc_names, ffn->fc_raw, ffn->fc_cnt,
                            lfns, lcnt, &lspv);
                    }
                    if (g_vk_trace >= 2) {
                        fprintf(stderr, "[vk-link] fs=%s linked=%u(%s) rc=%d cache=%d words=%zu low=%u fb=%u\n",
                                ffn->fn_name, lcnt, lfns[0].name, tr_rc, from_cache,
                                lspv.word_count, lspv.lowered_intrinsics, lspv.fallback_intrinsics);
                    }
                    if (tr_rc == 0 && air_spirv_validate_basic(lspv.words, lspv.word_count) == 0) {
                        if (!from_cache) vk_spv_cache_save(lkey, &lspv);
                        VkShaderModuleCreateInfo smci = {
                            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                            .codeSize = lspv.word_count * sizeof(uint32_t),
                            .pCode = lspv.words,
                        };
                        if (c->create_shader_module(c->device, &smci, NULL, &pso->owned_fmod) == VK_SUCCESS && pso->owned_fmod) {
                            eff_fmod = pso->owned_fmod;
                            for (uint32_t bi = 0; bi < lspv.binding_count; ++bi) {
                                if (lspv.bindings[bi].kind == AIR_RES_STORAGE_IMAGE_2D &&
                                    lspv.bindings[bi].metal_index < 8u) {
                                    pso->fs_simg_mask |= (uint8_t)(1u << lspv.bindings[bi].metal_index);
                                    c->has_any_fs_simg = 1;
                                }
                            }
                            if (lspv.inline_sampler_mask) {
                                pso->fs_inline_smp_mask |= lspv.inline_sampler_mask;
                                for (uint32_t k = 0; k < 4u; ++k) {
                                    if ((lspv.inline_sampler_mask & (1u << k)) && !pso->fs_inline_smps[k]) {
                                        pso->fs_inline_smps[k] = vk_create_inline_sampler(c, lspv.inline_sampler_states[k]);
                                    }
                                }
                            }
                            pso->fs_cube_read_mask |= lspv.cube_read_mask;
                            pso->fs_writes_ssbo = vk_spv_writes_ssbo(lspv.words, lspv.word_count);
                            pso->fs_uses_input_att = vk_spv_uses_input_att(lspv.words, lspv.word_count);
                            {
                                uint32_t lbm = 0u;
                                uint16_t ltm = 0u, lsm = 0u;
                                vk_spv_collect_used_masks(lspv.words, lspv.word_count, VMIA_VK_SET_FRAGMENT, &lbm, &ltm, &lsm);
                                pso->fs_buf_mask |= lbm;
                                pso->fs_tex_mask |= ltm;
                                pso->fs_smp_mask |= lsm;
                            }
                            pso->fs_dref_smp_mask |= lspv.dref_sampler_mask;
                            pso->fs_has_barycentric |= lspv.has_barycentric;
                        }
                    }
                    air_spirv_destroy(&lspv);
                }
            }
            uint32_t pso_samples_early = (d->sample_count == 2u) ? 4u : ((d->sample_count == 4u || d->sample_count == 8u) ? d->sample_count : 1u);
            if (pso_samples_early > 1u && ffn && ffn->has_spv && ffn->spv.words && !pso->owned_fmod && c->create_shader_module) {
                uint32_t *msaa_words = NULL;
                size_t msaa_wc = 0u;
                if (vk_spv_patch_msaa_subpass(ffn->spv.words, ffn->spv.word_count, &msaa_words, &msaa_wc)) {
                    VkShaderModuleCreateInfo smci = {
                        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                        .codeSize = msaa_wc * sizeof(uint32_t),
                        .pCode = msaa_words,
                    };
                    if (c->create_shader_module(c->device, &smci, NULL, &pso->owned_fmod) == VK_SUCCESS && pso->owned_fmod) {
                        eff_fmod = pso->owned_fmod;
                        pso->fmod_msaa_patched = 1u;
                    }
                    free(msaa_words);
                }
            }
            if (ffn && ffn->has_spv) pso->fs_has_barycentric |= ffn->spv.has_barycentric;
            if (pso->fs_has_barycentric && !pso->owned_vmod && vfn && vfn->lib_ref && vfn->lib_ref->has_mtlb &&
                vfn->fn_name[0] && c->create_shader_module) {
                const AirMtlbFunction *vmf = air_mtlb_find(&vfn->lib_ref->mtlb, vfn->fn_name);
                if (vmf && vmf->bitcode_offset <= vfn->lib_ref->mtlb.slice_size &&
                    vmf->bitcode_size <= vfn->lib_ref->mtlb.slice_size - vmf->bitcode_offset) {
                    const uint8_t *vbc = vfn->lib_ref->mtlb.slice + vmf->bitcode_offset;
                    AirBcModule bmod;
                    memset(&bmod, 0, sizeof(bmod));
                    int prc = air_llvm_available()
                                  ? air_llvm_bc_parse(&bmod, vbc, (size_t)vmf->bitcode_size, vmf->name)
                                  : -1;
                    if (prc != 0) {
                        air_bc_destroy(&bmod);
                        memset(&bmod, 0, sizeof(bmod));
                        prc = air_bc_parse(&bmod, vbc, (size_t)vmf->bitcode_size);
                    }
                    if (prc == 0) {
                        bmod.emit_bary_mask = pso->fs_has_barycentric;
                        AirSpirvModule bspv;
                        memset(&bspv, 0, sizeof(bspv));
                        if (air_spirv_emit(&bspv, &bmod, AIR_FUNC_VERTEX, vmf->name) == 0 &&
                            air_spirv_validate_basic(bspv.words, bspv.word_count) == 0) {
                            VkShaderModuleCreateInfo smci = {
                                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                .codeSize = bspv.word_count * sizeof(uint32_t),
                                .pCode = bspv.words,
                            };
                            if (c->create_shader_module(c->device, &smci, NULL, &pso->owned_vmod) == VK_SUCCESS && pso->owned_vmod) {
                                eff_vmod = pso->owned_vmod;
                                uint32_t lbm = 0u;
                                uint16_t ltm = 0u, lsm = 0u;
                                vk_spv_collect_used_masks(bspv.words, bspv.word_count, VMIA_VK_SET_VERTEX, &lbm, &ltm, &lsm);
                                pso->vs_buf_mask |= lbm;
                                pso->vs_tex_mask |= ltm;
                                pso->vs_smp_mask |= lsm;
                            }
                        }
                        air_spirv_destroy(&bspv);
                    }
                    air_bc_destroy(&bmod);
                }
            }
            VkPipelineShaderStageCreateInfo stages[2] = {
                {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 .stage = VK_SHADER_STAGE_VERTEX_BIT,
                 .module = eff_vmod,
                 .pName = vfn->spv.entry_name[0] ? vfn->spv.entry_name : "main",
                 .pSpecializationInfo = vfn->spec_info.mapEntryCount ? &vfn->spec_info : NULL},
                {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                 .module = eff_fmod,
                 .pName = (ffn && ffn->spv.entry_name[0]) ? ffn->spv.entry_name : "main",
                 .pSpecializationInfo = (ffn && ffn->spec_info.mapEntryCount) ? &ffn->spec_info : NULL},
            };
            VkVertexInputBindingDescription vbinds[16];
            VkVertexInputAttributeDescription vattrs[16];
            struct { uint32_t binding; uint32_t divisor; } vdivs[16];
            uint32_t vdiv_strides[16] = {0};
            uint32_t ndiv = 0;
            uint32_t nb = d->vertex_layout_count < 16 ? d->vertex_layout_count : 16;
            uint32_t na = d->vertex_attr_count < 16 ? d->vertex_attr_count : 16;
            uint32_t used_mask = 0;
            uint32_t out_nb = 0;
            int need_remap = 0;
            for (uint32_t i = 0; i < nb; ++i) {
                if (d->vertex_layouts[i].index >= 16u) need_remap = 1;
            }
            for (uint32_t i = 0; i < na; ++i) {
                if (d->vertex_attrs[i].buffer_index >= 16u) need_remap = 1;
            }
            int8_t m2v[32];
            memset(m2v, -1, sizeof(m2v));
            pso->vb_needs_remap = (uint8_t)need_remap;
            pso->vb_count = 0;
            for (uint32_t i = 0; i < nb; ++i) {
                uint32_t mslot = d->vertex_layouts[i].index & 31u;
                uint32_t bi;
                if (need_remap) {
                    if (m2v[mslot] >= 0) continue;
                    if (pso->vb_count >= 16u) continue;
                    bi = pso->vb_count++;
                    m2v[mslot] = (int8_t)bi;
                    pso->vb_metal_slot[bi] = (uint8_t)mslot;
                } else {
                    bi = mslot & 15u;
                    if (used_mask & (1u << bi)) continue;
                }
                used_mask |= (1u << bi);
                uint32_t sf = d->vertex_layouts[i].step_function;
                uint32_t sr = d->vertex_layouts[i].step_rate;
                uint32_t eff_stride = (sf == 0u) ? 0u : d->vertex_layouts[i].stride;
                uint32_t eff_rate = (sf == 2u) ? 1u : 0u;
                if (sf == 2u && sr > 1u && ndiv < 16u) {
                    vdivs[ndiv].binding = bi;
                    vdivs[ndiv].divisor = sr;
                    vdiv_strides[ndiv] = eff_stride;
                    ndiv++;
                    if (!c->has_vtx_divisor) eff_stride = 0u;
                }
                if (sf >= 3u) {
                    eff_stride = 0u;
                    eff_rate = 0u;
                }
                vbinds[out_nb++] = (VkVertexInputBindingDescription){
                    .binding = bi,
                    .stride = eff_stride,
                    .inputRate = eff_rate,
                };
            }
            nb = out_nb;
            for (uint32_t i = 0; i < na; ++i) {
                uint32_t mslot = d->vertex_attrs[i].buffer_index & 31u;
                uint32_t bi;
                if (need_remap) {
                    if (m2v[mslot] >= 0) {
                        bi = (uint32_t)m2v[mslot];
                    } else if (pso->vb_count < 16u && nb < 16u) {
                        bi = pso->vb_count++;
                        m2v[mslot] = (int8_t)bi;
                        pso->vb_metal_slot[bi] = (uint8_t)mslot;
                        used_mask |= (1u << bi);
                        vbinds[nb++] = (VkVertexInputBindingDescription){.binding = bi, .stride = 0, .inputRate = 0};
                    } else {
                        bi = 0u;
                    }
                } else {
                    bi = mslot & 15u;
                    if (!(used_mask & (1u << bi)) && nb < 16u) {
                        used_mask |= (1u << bi);
                        vbinds[nb++] = (VkVertexInputBindingDescription){.binding = bi, .stride = 0, .inputRate = 0};
                    }
                }
                vattrs[i] = (VkVertexInputAttributeDescription){
                    .location = d->vertex_attrs[i].index & 15u,
                    .binding = bi,
                    .format = vk_mtl_vertex_format(d->vertex_attrs[i].format),
                    .offset = d->vertex_attrs[i].offset,
                };
            }
            if (na == 0) {
                vbinds[0] = (VkVertexInputBindingDescription){.binding = 1, .stride = 48, .inputRate = 0};
                nb = 1;
                vattrs[0] = (VkVertexInputAttributeDescription){.location = 0, .binding = 1, .format = VK_FORMAT_R32G32B32A32_SFLOAT, .offset = 0};
                vattrs[1] = (VkVertexInputAttributeDescription){.location = 1, .binding = 1, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 16};
                vattrs[2] = (VkVertexInputAttributeDescription){.location = 2, .binding = 1, .format = VK_FORMAT_R32G32_SFLOAT, .offset = 24};
                vattrs[3] = (VkVertexInputAttributeDescription){.location = 3, .binding = 1, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .offset = 32};
                na = 4;
            } else {
                uint32_t loc_mask = 0;
                for (uint32_t i = 0; i < na; ++i) loc_mask |= (1u << vattrs[i].location);
                if (!(loc_mask & (1u << 3)) && na < 16) {
                    uint32_t fb_bi = 0u;
                    if (need_remap) {
                        if (m2v[0] >= 0) {
                            fb_bi = (uint32_t)m2v[0];
                        } else if (pso->vb_count < 16u && nb < 16u) {
                            fb_bi = pso->vb_count++;
                            m2v[0] = (int8_t)fb_bi;
                            pso->vb_metal_slot[fb_bi] = 0u;
                            vbinds[nb++] = (VkVertexInputBindingDescription){.binding = fb_bi, .stride = 0, .inputRate = 0};
                        }
                    } else if (!(used_mask & 1u) && nb < 16) {
                        vbinds[nb++] = (VkVertexInputBindingDescription){.binding = 0, .stride = 0, .inputRate = 0};
                    }
                    vattrs[na++] = (VkVertexInputAttributeDescription){.location = 3, .binding = fb_bi, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .offset = 64};
                }
            }
            struct { uint32_t sType; const void *pNext; uint32_t count; const void *pDivs; } vi_div = {
                1000190001u, NULL, ndiv, vdivs,
            };
            VkPipelineVertexInputStateCreateInfo vi = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                .pNext = (ndiv && c->has_vtx_divisor) ? &vi_div : NULL,
                .vertexBindingDescriptionCount = nb,
                .pVertexBindingDescriptions = nb ? vbinds : NULL,
                .vertexAttributeDescriptionCount = na,
                .pVertexAttributeDescriptions = na ? vattrs : NULL,
            };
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
            pso->raster_discard = (d->rasterization_enabled == 2u) ? 1u : 0u;
            VkPipelineRasterizationStateCreateInfo rs = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                .rasterizerDiscardEnable = pso->raster_discard,
                .depthBiasEnable = 1u,
                .lineWidth = 1.0f,
            };
            uint32_t pso_samples = (d->sample_count == 2u) ? 4u : ((d->sample_count == 4u || d->sample_count == 8u) ? d->sample_count : 1u);
            pso->sample_count = pso_samples;
            pso->alpha_to_coverage = d->alpha_to_coverage ? 1u : 0u;
            pso->alpha_to_one = (d->alpha_to_one && c->has_alpha_to_one) ? 1u : 0u;
            VkPipelineMultisampleStateCreateInfo ms = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                .rasterizationSamples = pso_samples,
                .alphaToCoverageEnable = pso->alpha_to_coverage,
                .alphaToOneEnable = pso->alpha_to_one,
            };
            // Pitfall 8: Per-PSO BlendState from VmiaGpuRenderPipelineDesc.colors[0..7] + matching MRT RenderPass.
            VkPipelineColorBlendAttachmentState cbas[8];
            uint32_t pso_vk_fmts[8] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
                                       VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
                                       VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM,
                                       VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM};
            uint32_t pso_lops[8] = {1u, 1u, 1u, 1u, 1u, 1u, 1u, 1u};
            uint32_t natt = 0;
            uint32_t dcnt = d->color_count < 8u ? d->color_count : 8u;
            uint8_t fs_out_mask = (ffn && ffn->has_spv) ? ffn->spv.frag_color_out_mask : 0u;
            for (uint32_t ci = 0; ci < dcnt; ++ci) {
                const VmiaGpuColorAttachmentDesc *ca = &d->colors[ci];
                if (ca->pixel_format == 0u && (ci > 0 || d->depth_format != 0u)) continue;
                pso_vk_fmts[natt] = vk_mtl_pixel_format(ca->pixel_format, NULL, NULL);
                uint32_t wm = ca->pixel_format ? vk_mtl_color_write_mask(ca->write_mask) : 0xFu;
                // In Metal, a fragment shader that does not declare [[color(ci)]] leaves attachment ci unmodified.
                // In Vulkan, a non-zero colorWriteMask on an undeclared output writes undefined values (e.g. 0).
                if (fs_out_mask && !(fs_out_mask & (1u << ci))) wm = 0u;
                cbas[natt] = (VkPipelineColorBlendAttachmentState){
                    .blendEnable = ca->blending_enabled ? 1u : 0u,
                    .srcColorBlendFactor = ca->blending_enabled ? vk_mtl_blend_factor(ca->src_rgb_factor, c->has_dual_src_blend) : 1u,
                    .dstColorBlendFactor = ca->blending_enabled ? vk_mtl_blend_factor(ca->dst_rgb_factor, c->has_dual_src_blend) : 0u,
                    .colorBlendOp = ca->blending_enabled ? vk_mtl_blend_op(ca->rgb_blend_op) : 0u,
                    .srcAlphaBlendFactor = ca->blending_enabled ? vk_mtl_blend_factor(ca->src_alpha_factor, c->has_dual_src_blend) : 1u,
                    .dstAlphaBlendFactor = ca->blending_enabled ? vk_mtl_blend_factor(ca->dst_alpha_factor, c->has_dual_src_blend) : 0u,
                    .alphaBlendOp = ca->blending_enabled ? vk_mtl_blend_op(ca->alpha_blend_op) : 0u,
                    .colorWriteMask = wm,
                };
                natt++;
            }
            if (natt == 0u && d->depth_format == 0u) {
                natt = 1u;
                cbas[0] = (VkPipelineColorBlendAttachmentState){
                    .blendEnable = 0, .srcColorBlendFactor = 1, .dstColorBlendFactor = 0,
                    .colorBlendOp = 0, .srcAlphaBlendFactor = 1, .dstAlphaBlendFactor = 0,
                    .alphaBlendOp = 0, .colorWriteMask = 0xFu,
                };
            }
            if (!c->has_independent_blend && natt > 1u) {
                for (uint32_t ci = 1u; ci < natt; ++ci) cbas[ci] = cbas[0];
            }
            uint32_t pso_has_stencil = (d->stencil_format != 0u || d->depth_format == 255u || d->depth_format == 260u) ? 1u : 0u;
            uint32_t pso_depth_fmt = pso_has_stencil ? 130u : (d->depth_format == 250u ? 124u : (d->depth_format != 0u ? 126u : 0u));
            uint32_t pso_has_depth = pso_depth_fmt ? 1u : 0u;
            VkRenderPass pso_rp = vk_get_render_pass_mrt(c, pso_vk_fmts, pso_lops, natt, pso_depth_fmt, 1u, pso_has_stencil ? 1u : 2u, pso_samples, 0u);
            VkPipelineDepthStencilStateCreateInfo dss = {
                .sType = 25u, // VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO
                .depthTestEnable = pso_has_depth ? 1u : 0u,
                .depthWriteEnable = pso_has_depth ? 1u : 0u,
                .depthCompareOp = 3u, // VK_COMPARE_OP_LESS_OR_EQUAL
            };
            VkPipelineColorBlendStateCreateInfo cb = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .attachmentCount = natt,
                .pAttachments = natt ? cbas : NULL,
            };
            static const uint32_t kDynStates[4] = {
                VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                3u /* DEPTH_BIAS */, 4u /* BLEND_CONSTANTS */,
            };
            VkPipelineDynamicStateCreateInfo ds = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                .dynamicStateCount = 4,
                .pDynamicStates = kDynStates,
            };
            VkGraphicsPipelineCreateInfo gpci = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .stageCount = eff_fmod ? 2u : 1u,
                .pStages = stages,
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vps,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pDepthStencilState = &dss,
                .pColorBlendState = &cb,
                .pDynamicState = &ds,
                .layout = c->empty_layout,
                .renderPass = pso_rp ? pso_rp : c->default_rp,
                .basePipelineIndex = -1,
            };
            // Metal matches VS->FS varyings by name (air.arg_name), not by subset index.
            // If a VS and FS have different varying subsets (e.g. SpriteKit Mask_VertexFunc + Mask_FragFunc
            // where FS declares an unused v_color_mix alongside v_tex_coord), patch FS Location decorations
            // to match the VS output locations by name.
            if (!pso->owned_fmod && vfn && ffn && vfn->has_spv && ffn->has_spv &&
                vfn->spv.varying_count > 0 && ffn->spv.varying_count > 0 &&
                ffn->spv.words && ffn->spv.word_count >= 5u && c->create_shader_module) {
                uint32_t remap_loc[16];
                uint8_t matched[16] = {0};
                uint32_t used_locs = 0u;
                int need_remap = 0;
                uint8_t fn_vc = ffn->spv.varying_count < 16u ? ffn->spv.varying_count : 16u;
                uint8_t vn_vc = vfn->spv.varying_count < 16u ? vfn->spv.varying_count : 16u;
                for (uint8_t fi = 0u; fi < fn_vc; ++fi) {
                    remap_loc[fi] = ffn->spv.varyings[fi].loc;
                    if (!ffn->spv.varyings[fi].name[0]) continue;
                    for (uint8_t vi = 0u; vi < vn_vc; ++vi) {
                        if (vfn->spv.varyings[vi].name[0] &&
                            strcmp(ffn->spv.varyings[fi].name, vfn->spv.varyings[vi].name) == 0) {
                            remap_loc[fi] = vfn->spv.varyings[vi].loc;
                            matched[fi] = 1u;
                            if (remap_loc[fi] < 32u) used_locs |= (1u << remap_loc[fi]);
                            if (remap_loc[fi] != ffn->spv.varyings[fi].loc) need_remap = 1;
                            break;
                        }
                    }
                }
                if (need_remap) {
                    for (uint8_t fi = 0u; fi < fn_vc; ++fi) {
                        if (matched[fi]) continue;
                        if (remap_loc[fi] < 32u && !(used_locs & (1u << remap_loc[fi]))) {
                            used_locs |= (1u << remap_loc[fi]);
                            continue;
                        }
                        for (int cand = 15; cand >= 0; --cand) {
                            if (!(used_locs & (1u << (uint32_t)cand))) {
                                remap_loc[fi] = (uint32_t)cand;
                                used_locs |= (1u << (uint32_t)cand);
                                break;
                            }
                        }
                    }
                    uint32_t *pw = malloc(ffn->spv.word_count * sizeof(uint32_t));
                    if (pw) {
                        memcpy(pw, ffn->spv.words, ffn->spv.word_count * sizeof(uint32_t));
                        size_t wi = 5u;
                        while (wi < ffn->spv.word_count) {
                            uint32_t ins_wc = pw[wi] >> 16;
                            uint32_t op = pw[wi] & 0xFFFFu;
                            if (ins_wc == 0u || wi + ins_wc > ffn->spv.word_count) break;
                            if (op == 71u /* OpDecorate */ && ins_wc == 4u && pw[wi + 2u] == 30u /* Location */) {
                                uint32_t tid = pw[wi + 1u];
                                for (uint8_t fi = 0u; fi < fn_vc; ++fi) {
                                    if (ffn->spv.varyings[fi].var_id == tid) {
                                        pw[wi + 3u] = remap_loc[fi];
                                        break;
                                    }
                                }
                            }
                            wi += ins_wc;
                        }
                        VkShaderModuleCreateInfo smci = {
                            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                            .codeSize = ffn->spv.word_count * sizeof(uint32_t),
                            .pCode = pw,
                        };
                        if (c->create_shader_module(c->device, &smci, NULL, &pso->owned_fmod) == VK_SUCCESS && pso->owned_fmod) {
                            eff_fmod = pso->owned_fmod;
                        }
                        free(pw);
                    }
                }
            }
            pso->vmod = eff_vmod;
            pso->fmod = eff_fmod;
            pso->vfn_ref = vfn;
            pso->ffn_ref = ffn;
            vk_function_retain(vfn);
            if (ffn) vk_function_retain(ffn);
            pso->na = na;
            pso->nb = nb;
            pso->ndiv = ndiv;
            memcpy(pso->vbinds, vbinds, sizeof(vbinds));
            memcpy(pso->vattrs, vattrs, sizeof(vattrs));
            memcpy(pso->vdivs, vdivs, sizeof(vdivs));
            memcpy(pso->vdiv_strides, vdiv_strides, sizeof(vdiv_strides));
            pso->natt = natt;
            memcpy(pso->cbas, cbas, sizeof(cbas));
            pso->rp = pso_rp ? pso_rp : c->default_rp;
            pso->fwords = ffn ? ffn->spv.word_count : 0u;
            pso->has_depth = pso_has_depth;
            pso->vspec_info = vfn->spec_info;
            if (ffn) pso->fspec_info = ffn->spec_info;
            if (g_vk_trace) {
                fprintf(stderr, "[vk-pso] vs=%s fs=%s natt=%u na=%u nb=%u ndiv=%u hdiv=%d (lazy)",
                        pso->vname, pso->fname, natt, na, nb, ndiv, c->has_vtx_divisor);
                for (uint32_t ci = 0; ci < dcnt; ++ci) {
                    const VmiaGpuColorAttachmentDesc *ca = &d->colors[ci];
                    if (ci > 0 && ca->pixel_format == 0u) continue;
                    fprintf(stderr, " att%u(fmt=%u,bl=%u,rgb=%u/%u/%u,a=%u/%u/%u,wm=0x%x)",
                            ci, ca->pixel_format, ca->blending_enabled,
                            ca->src_rgb_factor, ca->dst_rgb_factor, ca->rgb_blend_op,
                            ca->src_alpha_factor, ca->dst_alpha_factor, ca->alpha_blend_op,
                            ca->write_mask);
                }
                fprintf(stderr, "\n");
            }
            // Defer VkPipeline compilation until first draw with the actual primitive topology,
            // render pass, and depth/stencil state (avoids compiling unused PSOs and duplicate
            // TRIANGLE_LIST + TRIANGLE_STRIP builds for 2D/CoreImage/CoreAnimation pipelines).
            (void)gpci;
            pso->pipeline = 0;
            pso->topo_pipes[3] = 0;
        }
    }
    return pso;
}

static VkPipeline vk_pso_for_prim(const VkGpuCtx *c, VkGpuPipeline *pso, uint32_t prim_type) {
    if (!pso) return 0;
    uint32_t topo = (prim_type < 5u) ? prim_type : 3u;
    if (pso->topo_pipes[topo]) return pso->topo_pipes[topo];
    if (!c || !c->device || !c->create_gfx_pipelines || !pso->vmod || (!pso->fmod && !pso->has_depth && !pso->raster_discard) || !pso->rp) return pso->pipeline;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = pso->vmod, .pName = pso->vname[0] ? pso->vname : "main",
         .pSpecializationInfo = pso->vspec_info.mapEntryCount ? &pso->vspec_info : NULL},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = pso->fmod, .pName = pso->fname[0] ? pso->fname : "main",
         .pSpecializationInfo = pso->fspec_info.mapEntryCount ? &pso->fspec_info : NULL},
    };
    struct { uint32_t sType; const void *pNext; uint32_t count; const void *pDivs; } vi_div = {
        1000190001u, NULL, pso->ndiv, pso->vdivs,
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = (pso->ndiv && c->has_vtx_divisor) ? &vi_div : NULL,
        .vertexBindingDescriptionCount = pso->nb, .pVertexBindingDescriptions = pso->nb ? pso->vbinds : NULL,
        .vertexAttributeDescriptionCount = pso->na, .pVertexAttributeDescriptions = pso->na ? pso->vattrs : NULL,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo,
        .primitiveRestartEnable = (topo == 2u || topo == 4u) ? 1u : 0u,
    };
    VkViewport vp = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    VkRect2D sc = {0, 0, 1, 1};
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .rasterizerDiscardEnable = pso->raster_discard,
        .depthBiasEnable = 1u,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = pso->sample_count ? pso->sample_count : 1u,
        .alphaToCoverageEnable = pso->alpha_to_coverage,
        .alphaToOneEnable = pso->alpha_to_one,
    };
    VkPipelineDepthStencilStateCreateInfo dss = {
        .sType = 25u,
        .depthTestEnable = pso->has_depth ? 1u : 0u,
        .depthWriteEnable = pso->has_depth ? 1u : 0u,
        .depthCompareOp = 3u, // VK_COMPARE_OP_LESS_OR_EQUAL
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = pso->natt, .pAttachments = pso->natt ? pso->cbas : NULL,
    };
    static const uint32_t kDynStates[4] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        3u /* DEPTH_BIAS */, 4u /* BLEND_CONSTANTS */,
    };
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 4, .pDynamicStates = kDynStates,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = pso->fmod ? 2u : 1u, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &dss,
        .pColorBlendState = pso->natt ? &cb : NULL, .pDynamicState = &ds, .layout = c->empty_layout,
        .renderPass = pso->rp, .basePipelineIndex = -1,
    };
    (void)c->create_gfx_pipelines(c->device, c->pipeline_cache, 1, &gpci, NULL, &pso->topo_pipes[topo]);
    return pso->topo_pipes[topo] ? pso->topo_pipes[topo] : pso->pipeline;
}

static VkPipeline vk_pso_for_state(VkGpuCtx *c, VkGpuPipeline *pso, uint32_t prim_type,
                                   const VkGpuDepthStencil *cur_ds,
                                   uint32_t cur_cull, uint32_t cur_front, uint32_t cur_fill,
                                   uint32_t cur_depth_clamp,
                                   VkRenderPass active_rp, uint32_t has_resolve, uint32_t force_1x) {
    if (!pso) return 0;
    uint32_t topo = (prim_type < 5u) ? prim_type : 3u;
    uint32_t cull = (cur_cull < 3u) ? cur_cull : 0u;
    uint32_t front = cur_front ? 1u : 0u;
    uint32_t fill = (cur_fill && c && c->has_fill_mode_non_solid) ? 1u : 0u;
    uint32_t dclamp = (cur_depth_clamp && c && c->has_depth_clamp) ? 1u : 0u;
    uint32_t res_bit = has_resolve ? 1u : 0u;
    uint32_t f1x_bit = (force_1x && pso->sample_count > 1u) ? 1u : 0u;
    if ((!cur_ds || !pso->has_depth) && cull == 0u && front == 1u && fill == 0u && !dclamp && !res_bit && !f1x_bit) {
        return vk_pso_for_prim(c, pso, topo);
    }
    VmiaGpuDepthStencilDesc def_dsd;
    memset(&def_dsd, 0, sizeof(def_dsd));
    def_dsd.depth_compare = 7u; // ALWAYS
    const VmiaGpuDepthStencilDesc *dsd = (cur_ds && pso->has_depth) ? &cur_ds->desc : &def_dsd;
    uint32_t dcmp = (dsd->depth_compare < 8u) ? dsd->depth_compare : 7u;
    uint32_t dwrite = dsd->depth_write_enabled ? 1u : 0u;
    uint32_t dtest = (pso->has_depth && (dcmp != 7u || dwrite)) ? 1u : 0u;
    uint32_t stest = (pso->has_depth && (dsd->front_stencil.enabled || dsd->back_stencil.enabled)) ? 1u : 0u;
    uint64_t key = ((uint64_t)topo) | ((uint64_t)dcmp << 4) | ((uint64_t)dwrite << 8) |
                   ((uint64_t)dtest << 9) | ((uint64_t)stest << 10) |
                   ((uint64_t)(dsd->front_stencil.stencil_compare & 7u) << 12) |
                   ((uint64_t)(dsd->front_stencil.stencil_failure_op & 7u) << 15) |
                   ((uint64_t)(dsd->front_stencil.depth_failure_op & 7u) << 18) |
                   ((uint64_t)(dsd->front_stencil.depth_stencil_pass_op & 7u) << 21) |
                   ((uint64_t)(dsd->front_stencil.read_mask & 0xFFu) << 24) |
                   ((uint64_t)(dsd->front_stencil.write_mask & 0xFFu) << 32) |
                   ((uint64_t)cull << 40) | ((uint64_t)front << 42) | ((uint64_t)fill << 43) |
                   ((uint64_t)res_bit << 44) | ((uint64_t)dclamp << 45) | ((uint64_t)f1x_bit << 46);
    uint64_t key2 = ((uint64_t)(dsd->back_stencil.enabled ? 1u : 0u)) |
                    ((uint64_t)(dsd->back_stencil.stencil_compare & 7u) << 1) |
                    ((uint64_t)(dsd->back_stencil.stencil_failure_op & 7u) << 4) |
                    ((uint64_t)(dsd->back_stencil.depth_failure_op & 7u) << 7) |
                    ((uint64_t)(dsd->back_stencil.depth_stencil_pass_op & 7u) << 10) |
                    ((uint64_t)(dsd->back_stencil.read_mask & 0xFFu) << 16) |
                    ((uint64_t)(dsd->back_stencil.write_mask & 0xFFu) << 24);
    if (pso->last_ds_pipe && pso->last_ds_key == key && pso->last_ds_key2 == key2) {
        return pso->last_ds_pipe;
    }
    for (uint32_t i = 0; i < pso->ds_variant_count; ++i) {
        if (pso->ds_variants[i].key == key && pso->ds_variants[i].key2 == key2) {
            pso->last_ds_key = key;
            pso->last_ds_key2 = key2;
            pso->last_ds_pipe = pso->ds_variants[i].pipe;
            return pso->ds_variants[i].pipe;
        }
    }
    if (!c || !c->device || !c->create_gfx_pipelines || !pso->vmod || (!pso->fmod && !pso->has_depth && !pso->raster_discard) || !pso->rp ||
        pso->ds_variant_count >= 1024u) {
        return pso->pipeline;
    }
    VkShaderModule var_fmod = (f1x_bit && pso->fmod_msaa_patched && pso->ffn_ref && pso->ffn_ref->shader_module)
                                  ? pso->ffn_ref->shader_module
                                  : pso->fmod;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = pso->vmod, .pName = pso->vname[0] ? pso->vname : "main",
         .pSpecializationInfo = pso->vspec_info.mapEntryCount ? &pso->vspec_info : NULL},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = var_fmod, .pName = pso->fname[0] ? pso->fname : "main",
         .pSpecializationInfo = pso->fspec_info.mapEntryCount ? &pso->fspec_info : NULL},
    };
    struct { uint32_t sType; const void *pNext; uint32_t count; const void *pDivs; } vi_div = {
        1000190001u, NULL, pso->ndiv, pso->vdivs,
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = (pso->ndiv && c->has_vtx_divisor) ? &vi_div : NULL,
        .vertexBindingDescriptionCount = pso->nb, .pVertexBindingDescriptions = pso->nb ? pso->vbinds : NULL,
        .vertexAttributeDescriptionCount = pso->na, .pVertexAttributeDescriptions = pso->na ? pso->vattrs : NULL,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = topo,
        .primitiveRestartEnable = (topo == 2u || topo == 4u) ? 1u : 0u,
    };
    VkViewport vp = {0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f};
    VkRect2D sc = {0, 0, 1, 1};
    VkPipelineViewportStateCreateInfo vps = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = (dclamp && c->has_depth_clamp) ? 1u : 0u,
        .rasterizerDiscardEnable = pso->raster_discard,
        .polygonMode = fill ? 1u : 0u, // 0=FILL, 1=LINE
        .cullMode = cull,              // 0=NONE, 1=FRONT, 2=BACK
        .frontFace = (front == 0u) ? 1u : 0u, // Metal CW(0)->VK_CW(1), Metal CCW(1)->VK_CCW(0)
        .depthBiasEnable = 1u,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = f1x_bit ? 1u : (pso->sample_count ? pso->sample_count : 1u),
        .alphaToCoverageEnable = pso->alpha_to_coverage,
        .alphaToOneEnable = pso->alpha_to_one,
    };
    VkPipelineDepthStencilStateCreateInfo dss = {
        .sType = 25u,
        .depthTestEnable = dtest,
        .depthWriteEnable = dwrite,
        .depthCompareOp = dcmp,
        .stencilTestEnable = stest,
        .front = {
            .failOp = dsd->front_stencil.stencil_failure_op & 7u,
            .passOp = dsd->front_stencil.depth_stencil_pass_op & 7u,
            .depthFailOp = dsd->front_stencil.depth_failure_op & 7u,
            .compareOp = dsd->front_stencil.stencil_compare & 7u,
            .compareMask = dsd->front_stencil.read_mask ? dsd->front_stencil.read_mask : 0xFFu,
            .writeMask = dsd->front_stencil.write_mask,
            .reference = 0u,
        },
        .back = {
            .failOp = dsd->back_stencil.enabled ? (dsd->back_stencil.stencil_failure_op & 7u) : (dsd->front_stencil.stencil_failure_op & 7u),
            .passOp = dsd->back_stencil.enabled ? (dsd->back_stencil.depth_stencil_pass_op & 7u) : (dsd->front_stencil.depth_stencil_pass_op & 7u),
            .depthFailOp = dsd->back_stencil.enabled ? (dsd->back_stencil.depth_failure_op & 7u) : (dsd->front_stencil.depth_failure_op & 7u),
            .compareOp = dsd->back_stencil.enabled ? (dsd->back_stencil.stencil_compare & 7u) : (dsd->front_stencil.stencil_compare & 7u),
            .compareMask = dsd->back_stencil.enabled ? dsd->back_stencil.read_mask : (dsd->front_stencil.read_mask ? dsd->front_stencil.read_mask : 0xFFu),
            .writeMask = dsd->back_stencil.enabled ? dsd->back_stencil.write_mask : dsd->front_stencil.write_mask,
            .reference = 0u,
        },
        .maxDepthBounds = 1.0f,
    };
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = pso->natt, .pAttachments = pso->natt ? pso->cbas : NULL,
    };
    static const uint32_t kDynStatesDs[5] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        3u /* DEPTH_BIAS */, 4u /* BLEND_CONSTANTS */, 8u /* STENCIL_REFERENCE */,
    };
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = stest ? 5u : 4u, .pDynamicStates = kDynStatesDs,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = pso->fmod ? 2u : 1u, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pDepthStencilState = &dss, .pColorBlendState = pso->natt ? &cb : NULL, .pDynamicState = &ds,
        .layout = c->empty_layout, .renderPass = ((res_bit || f1x_bit) && active_rp) ? active_rp : pso->rp, .basePipelineIndex = -1,
    };
    VkPipeline np = 0;
    VkResult prc = c->create_gfx_pipelines(c->device, c->pipeline_cache, 1, &gpci, NULL, &np);
    if (prc == VK_SUCCESS && np) {
        if (pso->ds_variant_count == pso->ds_variant_cap) {
            uint32_t ncap = pso->ds_variant_cap ? pso->ds_variant_cap * 2u : 16u;
            VkGpuPsoDsVariant *nv = realloc(pso->ds_variants, (size_t)ncap * sizeof(*nv));
            if (nv) { pso->ds_variants = nv; pso->ds_variant_cap = ncap; }
        }
        if (pso->ds_variant_count < pso->ds_variant_cap) {
            pso->ds_variants[pso->ds_variant_count++] = (VkGpuPsoDsVariant){key, key2, np};
            vk_pipeline_cache_maybe_save(c);
        }
        return np;
    }
    if (g_vk_trace) fprintf(stderr, "[vk-pso-var] create_gfx_pipelines failed rc=%d natt=%u fmod=%p rp=%p\n", (int)prc, pso->natt, (void *)(uintptr_t)pso->fmod, (void *)(uintptr_t)gpci.renderPass);
    return pso->pipeline;
}

static void *vk_tile_pipeline_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTilePipelineDesc *d,
                                     VmiaGpuPipelineInfo *info) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuPipeline *pso = calloc(1, sizeof(*pso));
    if (!pso) return NULL;
    pso->is_tile = 1u;
    if (info) {
        info->max_total_threads = 256u;
        info->thread_execution_width = 32u;
        info->static_tg_mem_or_imageblock = 0u;
    }
    if (c && c->device && c->create_comp_pipelines && c->empty_layout && gctx && d && d->tile_function_handle) {
        VkGpuFunction *tfn = (VkGpuFunction *)kernel_gpu_lookup(gctx, d->tile_function_handle, VMIA_GPU_OBJ_FUNCTION);
        if (tfn && tfn->shader_module) {
            pso->vfn_ref = tfn;
            vk_function_retain(tfn);
            pso->vmod = tfn->shader_module;
            snprintf(pso->vname, sizeof(pso->vname), "%s", tfn->spv.entry_name[0] ? tfn->spv.entry_name : "main");
            pso->vspec_info = tfn->spec_info;
            pso->fs_cube_read_mask = tfn->spv.cube_read_mask;
            pso->fs_dref_smp_mask = tfn->spv.dref_sampler_mask;
            pso->tile_imgblk_mask = tfn->spv.tile_imgblk_mask;
            if (d->linked_function_count > 0 && tfn->lib_ref && tfn->lib_ref->has_mtlb && tfn->fn_name[0] &&
                air_llvm_available() && c->create_shader_module) {
                AirLlvmLinkedFn lfns[16];
                uint32_t lcnt = 0;
                uint64_t lkey = vk_fnv1a(UINT64_C(14695981039346656037), "vmia-spv-v5-tlinked", 19);
                lkey = vk_fnv1a(lkey, &tfn->lib_ref->mtlb_hash, sizeof(tfn->lib_ref->mtlb_hash));
                lkey = vk_fnv1a(lkey, tfn->fn_name, strlen(tfn->fn_name) + 1u);
                for (uint32_t fi = 0; fi < tfn->fc_cnt; ++fi) {
                    lkey = vk_fnv1a(lkey, &tfn->fc_ids[fi], sizeof(tfn->fc_ids[fi]));
                    if (tfn->fc_names && tfn->fc_names[fi])
                        lkey = vk_fnv1a(lkey, tfn->fc_names[fi], strlen(tfn->fc_names[fi]) + 1u);
                    lkey = vk_fnv1a(lkey, &tfn->fc_raw[fi].len, sizeof(tfn->fc_raw[fi].len));
                    if (tfn->fc_raw[fi].len) lkey = vk_fnv1a(lkey, tfn->fc_raw[fi].bytes, tfn->fc_raw[fi].len);
                }
                uint32_t nl = d->linked_function_count < 16u ? d->linked_function_count : 16u;
                for (uint32_t li = 0; li < nl; ++li) {
                    VkGpuFunction *lf = d->linked_functions[li]
                                            ? (VkGpuFunction *)kernel_gpu_lookup(gctx, d->linked_functions[li], VMIA_GPU_OBJ_FUNCTION)
                                            : NULL;
                    if (!lf || !lf->lib_ref || !lf->lib_ref->has_mtlb || !lf->fn_name[0]) continue;
                    const AirMtlbFunction *mf = air_mtlb_find(&lf->lib_ref->mtlb, lf->fn_name);
                    if (!mf || mf->bitcode_offset > lf->lib_ref->mtlb.slice_size ||
                        mf->bitcode_size > lf->lib_ref->mtlb.slice_size - mf->bitcode_offset) continue;
                    snprintf(pso->linked_fn_names[lcnt], sizeof(pso->linked_fn_names[lcnt]), "%s", mf->name);
                    lfns[lcnt++] = (AirLlvmLinkedFn){
                        .bc_data = lf->lib_ref->mtlb.slice + mf->bitcode_offset,
                        .bc_size = (size_t)mf->bitcode_size,
                        .name = mf->name,
                    };
                    pso->linked_fn_count = lcnt;
                    lkey = vk_fnv1a(lkey, &lf->lib_ref->mtlb_hash, sizeof(lf->lib_ref->mtlb_hash));
                    lkey = vk_fnv1a(lkey, mf->name, strlen(mf->name) + 1u);
                }
                if (lcnt > 0) {
                    AirSpirvModule lspv;
                    memset(&lspv, 0, sizeof(lspv));
                    int tr_rc = vk_spv_cache_load(lkey, &lspv);
                    int from_cache = (tr_rc == 0);
                    if (!from_cache) {
                        tr_rc = air_llvm_mtlb_translate_to_spirv_linked(
                            &tfn->lib_ref->mtlb, tfn->fn_name,
                            tfn->fc_ids, (const char *const *)tfn->fc_names, tfn->fc_raw, tfn->fc_cnt,
                            lfns, lcnt, &lspv);
                    }
                    if (tr_rc == 0 && air_spirv_validate_basic(lspv.words, lspv.word_count) == 0) {
                        if (!from_cache) vk_spv_cache_save(lkey, &lspv);
                        VkShaderModuleCreateInfo smci = {
                            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                            .codeSize = lspv.word_count * sizeof(uint32_t),
                            .pCode = lspv.words,
                        };
                        if (c->create_shader_module(c->device, &smci, NULL, &pso->owned_fmod) == VK_SUCCESS && pso->owned_fmod) {
                            pso->vmod = pso->owned_fmod;
                            pso->fs_cube_read_mask |= lspv.cube_read_mask;
                            pso->fs_dref_smp_mask |= lspv.dref_sampler_mask;
                            uint32_t lbm = 0u;
                            uint16_t ltm = 0u, lsm = 0u;
                            vk_spv_collect_used_masks(lspv.words, lspv.word_count, VMIA_VK_SET_COMPUTE, &lbm, &ltm, &lsm);
                            pso->vs_buf_mask |= lbm;
                            pso->vs_tex_mask |= ltm;
                            pso->vs_smp_mask |= lsm;
                            pso->tile_imgblk_mask |= lspv.tile_imgblk_mask;
                        }
                    }
                    air_spirv_destroy(&lspv);
                }
            }
            if (tfn->has_spv) {
                uint32_t tbm = 0u;
                uint16_t ttm = 0u, tsm = 0u;
                vk_spv_collect_used_masks(tfn->spv.words, tfn->spv.word_count, VMIA_VK_SET_COMPUTE, &tbm, &ttm, &tsm);
                pso->vs_buf_mask |= tbm;
                pso->vs_tex_mask |= ttm;
                pso->vs_smp_mask |= tsm;
                pso->fs_inline_smp_mask = tfn->spv.inline_sampler_mask;
                for (uint32_t k = 0; k < 4u; ++k) {
                    if (pso->fs_inline_smp_mask & (1u << k)) {
                        pso->fs_inline_smps[k] = vk_create_inline_sampler(c, tfn->spv.inline_sampler_states[k]);
                    }
                }
            } else {
                pso->vs_buf_mask = 0xFFFFFFFFu;
                pso->vs_tex_mask = 0xFFFFu;
                pso->vs_smp_mask = 0xFFFFu;
            }
        }
    }
    return pso;
}

static void *vk_compute_pipeline_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuComputePipelineDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuPipeline *pso = calloc(1, sizeof(*pso));
    if (!pso) return NULL;
    if (c && c->device && c->create_comp_pipelines && c->empty_layout && gctx && d && d->function_handle) {
        VkGpuFunction *cfn = (VkGpuFunction *)kernel_gpu_lookup(gctx, d->function_handle, VMIA_GPU_OBJ_FUNCTION);
        if (cfn && cfn->shader_module) {
            pso->vfn_ref = cfn;
            vk_function_retain(cfn);
            pso->vmod = cfn->shader_module;
            snprintf(pso->vname, sizeof(pso->vname), "%s", cfn->spv.entry_name[0] ? cfn->spv.entry_name : "main");
            pso->vspec_info = cfn->spec_info;
            pso->fs_cube_read_mask = cfn->spv.cube_read_mask;
            pso->fs_dref_smp_mask = cfn->spv.dref_sampler_mask;
            if (cfn->has_spv) {
                vk_spv_collect_used_masks(cfn->spv.words, cfn->spv.word_count, VMIA_VK_SET_COMPUTE,
                                          &pso->vs_buf_mask, &pso->vs_tex_mask, &pso->vs_smp_mask);
            } else {
                pso->vs_buf_mask = 0xFFFFFFFFu;
                pso->vs_tex_mask = 0xFFFFu;
                pso->vs_smp_mask = 0xFFFFu;
            }
            pso->fs_inline_smp_mask = cfn->has_spv ? cfn->spv.inline_sampler_mask : 0u;
            for (uint32_t k = 0; k < 4u; ++k) {
                if (pso->fs_inline_smp_mask & (1u << k)) {
                    pso->fs_inline_smps[k] = vk_create_inline_sampler(c, cfn->spv.inline_sampler_states[k]);
                }
            }
            if (cfn->has_spv && cfn->spv.comp_stage_in_count > 0u) {
                pso->comp_stage_in_count = cfn->spv.comp_stage_in_count;
                memcpy(pso->comp_stage_in_locs, cfn->spv.comp_stage_in_locs, sizeof(pso->comp_stage_in_locs));
            }
            pso->stage_index_type = d->stage_index_type;
            pso->stage_index_buffer_index = d->stage_index_buffer_index;
            pso->raw_vattr_count = d->stage_attr_count < 16u ? d->stage_attr_count : 16u;
            pso->raw_vlayout_count = d->stage_layout_count < 16u ? d->stage_layout_count : 16u;
            if (pso->raw_vattr_count) memcpy(pso->raw_vattrs, d->stage_attrs, pso->raw_vattr_count * sizeof(VmiaGpuVertexAttrDesc));
            if (pso->raw_vlayout_count) memcpy(pso->raw_vlayouts, d->stage_layouts, pso->raw_vlayout_count * sizeof(VmiaGpuVertexLayoutDesc));
            if (d->linked_function_count > 0 && cfn->lib_ref && cfn->lib_ref->has_mtlb && cfn->fn_name[0] &&
                air_llvm_available() && c->create_shader_module) {
                AirLlvmLinkedFn lfns[16];
                uint32_t lcnt = 0;
                uint64_t lkey = vk_fnv1a(UINT64_C(14695981039346656037), "vmia-spv-v5-clinked", 19);
                lkey = vk_fnv1a(lkey, &cfn->lib_ref->mtlb_hash, sizeof(cfn->lib_ref->mtlb_hash));
                lkey = vk_fnv1a(lkey, cfn->fn_name, strlen(cfn->fn_name) + 1u);
                uint32_t nl = d->linked_function_count < 16u ? d->linked_function_count : 16u;
                for (uint32_t li = 0; li < nl; ++li) {
                    VkGpuFunction *lf = d->linked_functions[li]
                                            ? (VkGpuFunction *)kernel_gpu_lookup(gctx, d->linked_functions[li], VMIA_GPU_OBJ_FUNCTION)
                                            : NULL;
                    if (!lf || !lf->lib_ref || !lf->lib_ref->has_mtlb || !lf->fn_name[0]) continue;
                    const AirMtlbFunction *mf = air_mtlb_find(&lf->lib_ref->mtlb, lf->fn_name);
                    if (!mf || mf->bitcode_offset > lf->lib_ref->mtlb.slice_size ||
                        mf->bitcode_size > lf->lib_ref->mtlb.slice_size - mf->bitcode_offset) continue;
                    snprintf(pso->linked_fn_names[lcnt], sizeof(pso->linked_fn_names[lcnt]), "%s", mf->name);
                    lfns[lcnt++] = (AirLlvmLinkedFn){
                        .bc_data = lf->lib_ref->mtlb.slice + mf->bitcode_offset,
                        .bc_size = (size_t)mf->bitcode_size,
                        .name = mf->name,
                    };
                    pso->linked_fn_count = lcnt;
                    lkey = vk_fnv1a(lkey, &lf->lib_ref->mtlb_hash, sizeof(lf->lib_ref->mtlb_hash));
                    lkey = vk_fnv1a(lkey, mf->name, strlen(mf->name) + 1u);
                }
                if (lcnt > 0) {
                    AirSpirvModule lspv;
                    memset(&lspv, 0, sizeof(lspv));
                    int tr_rc = vk_spv_cache_load(lkey, &lspv);
                    int from_cache = (tr_rc == 0);
                    if (!from_cache) {
                        tr_rc = air_llvm_mtlb_translate_to_spirv_linked(
                            &cfn->lib_ref->mtlb, cfn->fn_name,
                            cfn->fc_ids, (const char *const *)cfn->fc_names, cfn->fc_raw, cfn->fc_cnt,
                            lfns, lcnt, &lspv);
                    }
                    if (tr_rc == 0 && air_spirv_validate_basic(lspv.words, lspv.word_count) == 0) {
                        if (!from_cache) vk_spv_cache_save(lkey, &lspv);
                        VkShaderModuleCreateInfo smci = {
                            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                            .codeSize = lspv.word_count * sizeof(uint32_t),
                            .pCode = lspv.words,
                        };
                        if (c->create_shader_module(c->device, &smci, NULL, &pso->owned_fmod) == VK_SUCCESS && pso->owned_fmod) {
                            pso->vmod = pso->owned_fmod;
                            pso->fs_cube_read_mask |= lspv.cube_read_mask;
                            pso->fs_dref_smp_mask |= lspv.dref_sampler_mask;
                            uint32_t lbm = 0u;
                            uint16_t ltm = 0u, lsm = 0u;
                            vk_spv_collect_used_masks(lspv.words, lspv.word_count, VMIA_VK_SET_COMPUTE, &lbm, &ltm, &lsm);
                            pso->vs_buf_mask |= lbm;
                            pso->vs_tex_mask |= ltm;
                            pso->vs_smp_mask |= lsm;
                            if (lspv.inline_sampler_mask) {
                                pso->fs_inline_smp_mask |= lspv.inline_sampler_mask;
                                for (uint32_t k = 0; k < 4u; ++k) {
                                    if ((lspv.inline_sampler_mask & (1u << k)) && !pso->fs_inline_smps[k]) {
                                        pso->fs_inline_smps[k] = vk_create_inline_sampler(c, lspv.inline_sampler_states[k]);
                                    }
                                }
                            }
                        }
                    }
                    air_spirv_destroy(&lspv);
                }
            }
            // Defer compute VkPipeline creation until first dispatch with the actual workgroup size.
            pso->pipeline = 0;
        }
    }
    return pso;
}

static VkPipeline vk_compute_pso_for_wg(const VkGpuCtx *c, VkGpuPipeline *pso, uint32_t tx, uint32_t ty, uint32_t tz) {
    if (!pso) return 0;
    if (!tx) tx = 8u;
    if (!ty) ty = 8u;
    if (!tz) tz = 1u;
    if (tx == 8u && ty == 8u && tz == 1u) {
        if (!pso->pipeline && c && c->device && c->create_comp_pipelines && c->empty_layout && pso->vmod) {
            VkComputePipelineCreateInfo cpci = {
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = pso->vmod,
                    .pName = pso->vname[0] ? pso->vname : "main",
                    .pSpecializationInfo = pso->vspec_info.mapEntryCount ? &pso->vspec_info : NULL,
                },
                .layout = c->empty_layout,
                .basePipelineIndex = -1,
            };
            (void)c->create_comp_pipelines(c->device, c->pipeline_cache, 1, &cpci, NULL, &pso->pipeline);
        }
        return pso->pipeline;
    }
    uint64_t key = ((uint64_t)(tx & 0xFFFFu)) | ((uint64_t)(ty & 0xFFFFu) << 16) | ((uint64_t)(tz & 0xFFFFu) << 32);
    uint64_t key2 = 0u;
    if (pso->last_ds_pipe && pso->last_ds_key == key && pso->last_ds_key2 == key2) {
        return pso->last_ds_pipe;
    }
    for (uint32_t i = 0; i < pso->ds_variant_count; ++i) {
        if (pso->ds_variants[i].key == key && pso->ds_variants[i].key2 == key2) {
            pso->last_ds_key = key;
            pso->last_ds_key2 = key2;
            pso->last_ds_pipe = pso->ds_variants[i].pipe;
            return pso->ds_variants[i].pipe;
        }
    }
    if (!c || !c->device || !c->create_comp_pipelines || !pso->vmod || pso->ds_variant_count >= 1024u) {
        return pso->pipeline;
    }
    uint32_t base_cnt = pso->vspec_info.mapEntryCount;
    size_t base_sz = pso->vspec_info.dataSize;
    VkSpecializationMapEntry entries[132];
    uint8_t sdata[1024];
    if (base_cnt > 128u || base_sz + 12u > sizeof(sdata)) return pso->pipeline;
    if (base_cnt && pso->vspec_info.pMapEntries) {
        memcpy(entries, pso->vspec_info.pMapEntries, base_cnt * sizeof(VkSpecializationMapEntry));
    }
    if (base_sz && pso->vspec_info.pData) {
        memcpy(sdata, pso->vspec_info.pData, base_sz);
    }
    uint32_t wg[3] = {tx, ty, tz};
    memcpy(sdata + base_sz, wg, 12u);
    entries[base_cnt + 0] = (VkSpecializationMapEntry){0x20000u, (uint32_t)(base_sz + 0u), 4u};
    entries[base_cnt + 1] = (VkSpecializationMapEntry){0x20001u, (uint32_t)(base_sz + 4u), 4u};
    entries[base_cnt + 2] = (VkSpecializationMapEntry){0x20002u, (uint32_t)(base_sz + 8u), 4u};
    VkSpecializationInfo si = {
        .mapEntryCount = base_cnt + 3u,
        .pMapEntries = entries,
        .dataSize = base_sz + 12u,
        .pData = sdata,
    };
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = pso->vmod,
            .pName = pso->vname[0] ? pso->vname : "main",
            .pSpecializationInfo = &si,
        },
        .layout = c->empty_layout,
        .basePipelineIndex = -1,
    };
    VkPipeline np = 0;
    if (c->create_comp_pipelines(c->device, c->pipeline_cache, 1, &cpci, NULL, &np) == VK_SUCCESS && np) {
        if (pso->ds_variant_count == pso->ds_variant_cap) {
            uint32_t ncap = pso->ds_variant_cap ? pso->ds_variant_cap * 2u : 16u;
            VkGpuPsoDsVariant *nv = realloc(pso->ds_variants, (size_t)ncap * sizeof(*nv));
            if (nv) { pso->ds_variants = nv; pso->ds_variant_cap = ncap; }
        }
        if (pso->ds_variant_count < pso->ds_variant_cap) {
            pso->ds_variants[pso->ds_variant_count++] = (VkGpuPsoDsVariant){key, key2, np};
        }
        return np;
    }
    return pso->pipeline;
}

static void vk_pipeline_get_info(void *ctx, uint32_t kind, void *pso, VmiaGpuPipelineInfo *info) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    kernel_gpu_soft_backend.pipeline_get_info(c ? c->soft_ctx : NULL, kind, pso, info);
}

static uint32_t vk_mtl_address_mode(const VkGpuCtx *c, uint32_t mtl_mode) {
    switch (mtl_mode) {
    case 0u: return 2u; // ClampToEdge -> VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
    case 1u: return (c && c->has_mirror_clamp) ? 4u : 2u; // MirrorClampToEdge requires VK_KHR_sampler_mirror_clamp_to_edge
    case 2u: return 0u; // Repeat -> VK_SAMPLER_ADDRESS_MODE_REPEAT
    case 3u: return 1u; // MirrorRepeat -> VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
    case 4u: return 3u; // ClampToZero -> VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
    case 5u: return 3u; // ClampToBorderColor -> VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
    default: return 2u; // ClampToEdge
    }
}

static void *vk_sampler_create(void *ctx, const VmiaGpuSamplerDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuSampler *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    if (c && c->device && c->create_sampler && d) {
        uint32_t vk_bc = 0u; // VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
        int uses_border_color = (d->s_address == 5u || d->t_address == 5u || d->r_address == 5u);
        if (uses_border_color) {
            if (d->border_color == 1u) vk_bc = 2u;      // VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
            else if (d->border_color == 2u) vk_bc = 4u; // VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
        }
        VkSamplerCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = d->mag_filter ? 1u : 0u,
            .minFilter = d->min_filter ? 1u : 0u,
            .mipmapMode = (d->mip_filter == 2u) ? 1u : 0u,
            .addressModeU = vk_mtl_address_mode(c, d->s_address),
            .addressModeV = vk_mtl_address_mode(c, d->t_address),
            .addressModeW = vk_mtl_address_mode(c, d->r_address),
            .minLod = d->has_lod_clamp ? d->lod_min_clamp : 0.0f,
            .maxLod = (d->mip_filter == 0u) ? 0.0f : (d->has_lod_clamp ? d->lod_max_clamp : 16.0f),
            .anisotropyEnable = (c->has_anisotropy && d->mip_filter != 0u && d->max_anisotropy > 1u) ? 1u : 0u,
            .maxAnisotropy = (c->has_anisotropy && d->mip_filter != 0u && d->max_anisotropy > 1u)
                                 ? (float)(d->max_anisotropy > 16u ? 16u : d->max_anisotropy) : 1.0f,
            .compareEnable = (d->compare_function != 0u) ? 1u : 0u,
            .compareOp = (d->compare_function <= 7u) ? d->compare_function : 0u,
            .borderColor = vk_bc,
        };
        s->normalized_coords = (int)d->normalized_coords;
        s->has_mip = (d->mip_filter != 0u) ? 1 : 0;
        s->base_sci = sci;
        (void)c->create_sampler(c->device, &sci, NULL, &s->sampler);
        if (d->compare_function == 0u && d->normalized_coords) {
            sci.compareEnable = 1u;
            sci.compareOp = 0u; // VK_COMPARE_OP_NEVER for depth2d::sample_compare / gather_compare
            (void)c->create_sampler(c->device, &sci, NULL, &s->cmp_sampler);
        }
    }
    return s;
}

static void vk_sampler_resolve_lod(VkGpuCtx *c, VkGpuSampler *smp, float lod_min, float lod_max,
                                   VkSampler *out_smp, VkSampler *out_cmp) {
    *out_smp = smp->sampler;
    *out_cmp = smp->cmp_sampler;
    if (!c || !c->device || !c->create_sampler || !smp->has_mip) return;
    if (lod_min < 0.0f) lod_min = 0.0f;
    if (lod_max > 1000.0f) lod_max = 1000.0f;
    if (lod_max < lod_min) lod_max = lod_min;
    if (lod_min == smp->base_sci.minLod && lod_max == smp->base_sci.maxLod) return;
    for (uint32_t i = 0; i < smp->lod_var_count; ++i) {
        if (smp->lod_vars[i].lod_min == lod_min && smp->lod_vars[i].lod_max == lod_max) {
            *out_smp = smp->lod_vars[i].sampler;
            *out_cmp = smp->lod_vars[i].cmp_sampler;
            return;
        }
    }
    VkSamplerCreateInfo sci = smp->base_sci;
    sci.minLod = lod_min;
    sci.maxLod = lod_max;
    VkSampler vs = 0, vcs = 0;
    if (c->create_sampler(c->device, &sci, NULL, &vs) != VK_SUCCESS || !vs) return;
    if (smp->cmp_sampler) {
        sci.compareEnable = 1u;
        sci.compareOp = 0u;
        (void)c->create_sampler(c->device, &sci, NULL, &vcs);
    }
    if (smp->lod_var_count == smp->lod_var_cap) {
        uint32_t ncap = smp->lod_var_cap ? smp->lod_var_cap * 2u : 8u;
        VkGpuSamplerLodVariant *nv = realloc(smp->lod_vars, (size_t)ncap * sizeof(*nv));
        if (!nv) {
            if (c->destroy_sampler) {
                c->destroy_sampler(c->device, vs, NULL);
                if (vcs) c->destroy_sampler(c->device, vcs, NULL);
            }
            return;
        }
        smp->lod_vars = nv;
        smp->lod_var_cap = ncap;
    }
    smp->lod_vars[smp->lod_var_count++] = (VkGpuSamplerLodVariant){lod_min, lod_max, vs, vcs};
    *out_smp = vs;
    *out_cmp = vcs;
}

static void *vk_depth_stencil_create(void *ctx, const VmiaGpuDepthStencilDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuDepthStencil *ds = calloc(1, sizeof(*ds));
    if (!ds) return NULL;
    if (d) ds->desc = *d;
    else ds->desc.depth_compare = 7u; // Always
    ds->soft_ds = kernel_gpu_soft_backend.depth_stencil_create(c ? c->soft_ctx : NULL, d);
    return ds;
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
    (void)gctx; (void)pso; (void)kind;
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuVft *vft = calloc(1, sizeof(*vft));
    if (!vft) return NULL;
    uint32_t n = cnt < 64u ? 64u : (cnt > 256u ? 256u : cnt);
    vft->count = n;
    uint64_t bytes = (uint64_t)n * sizeof(uint32_t);
    if (c && c->device && c->create_buf && c->get_buf_mem_req && c->alloc_mem && c->bind_buf_mem) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = bytes,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = 0,
        };
        if (c->create_buf(c->device, &bci, NULL, &vft->buf) == VK_SUCCESS && vft->buf) {
            VkMemoryRequirements req;
            memset(&req, 0, sizeof(req));
            c->get_buf_mem_req(c->device, vft->buf, &req);
            uint32_t mt = 0;
            if (vk_find_mem_type(c, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt)) {
                VkMemoryAllocateInfo mai = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .allocationSize = req.size,
                    .memoryTypeIndex = mt,
                };
                if (c->alloc_mem(c->device, &mai, NULL, &vft->mem) == VK_SUCCESS && vft->mem) {
                    (void)c->bind_buf_mem(c->device, vft->buf, vft->mem, 0);
                    void *mp = NULL;
                    if (c->map_mem && c->map_mem(c->device, vft->mem, 0, bytes, 0, &mp) == VK_SUCCESS && mp) {
                        memset(mp, 0, (size_t)bytes);
                        vft->mapped = (uint32_t *)mp;
                    }
                }
            }
        }
    }
    return vft;
}

static void *vk_func_handle_get(void *ctx, const KernelGpuContext *gctx, uint32_t pso_h, uint32_t kind, uint32_t fn_h) {
    (void)ctx;
    VkGpuFuncHandle *fh = calloc(1, sizeof(*fh));
    if (!fh) return NULL;
    VkGpuPipeline *pso = gctx ? (VkGpuPipeline *)kernel_gpu_lookup(gctx, pso_h, kind) : NULL;
    VkGpuFunction *fn = gctx ? (VkGpuFunction *)kernel_gpu_lookup(gctx, fn_h, VMIA_GPU_OBJ_FUNCTION) : NULL;
    if (pso && fn && fn->fn_name[0]) {
        for (uint32_t i = 0; i < pso->linked_fn_count && i < 16u; ++i) {
            if (strcmp(pso->linked_fn_names[i], fn->fn_name) == 0) {
                fh->fn_id = i + 1u;
                break;
            }
        }
    }
    return fh;
}

static int vk_vft_set_func(void *ctx, const KernelGpuContext *gctx, uint32_t vft_h, uint32_t fh_h, uint32_t idx) {
    (void)ctx;
    if (!gctx) return -1;
    VkGpuVft *vft = (VkGpuVft *)kernel_gpu_lookup(gctx, vft_h, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE);
    if (!vft || !vft->mapped || idx >= vft->count) return 0;
    VkGpuFuncHandle *fh = fh_h ? (VkGpuFuncHandle *)kernel_gpu_lookup(gctx, fh_h, VMIA_GPU_OBJ_FUNC_HANDLE) : NULL;
    vft->mapped[idx] = fh ? fh->fn_id : 0u;
    return 0;
}

static void *vk_icb_create(void *ctx, const VmiaGpuIcbDesc *d) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.icb_create(c ? c->soft_ctx : NULL, d);
}

static void vk_ctx_lock(VkGpuCtx *c) {
    if (!c) return;
#ifndef _WIN32
    if (c->submit_mu_ready) {
        (void)pthread_mutex_lock(&c->submit_mu);
        return;
    }
#endif
    while (atomic_exchange_explicit(&c->submit_lock, 1, memory_order_acquire) != 0) {}
}

static void vk_ctx_unlock(VkGpuCtx *c) {
    if (!c) return;
#ifndef _WIN32
    if (c->submit_mu_ready) {
        (void)pthread_mutex_unlock(&c->submit_mu);
        return;
    }
#endif
    atomic_store_explicit(&c->submit_lock, 0, memory_order_release);
}

static void *vk_tex_readback_ptr(const VkGpuCtx *c, VkGpuTexture *t) {
    if (!c || !t || !t->readback_mem) return NULL;
    if (t->readback_mapped) return t->readback_mapped;
    if (!c->map_mem || !t->readback_alloc_size) return NULL;
    void *mapped = NULL;
    if (c->map_mem(c->device, t->readback_mem, 0, t->readback_alloc_size, 0, &mapped) != VK_SUCCESS || !mapped) {
        return NULL;
    }
    t->readback_mapped = mapped;
    return mapped;
}

static void vk_copy_rt_pixels_out(const VkGpuTexture *rbt, const uint8_t *src) {
    uint32_t bw = rbt->block_w ? rbt->block_w : 1u;
    uint32_t bh = rbt->block_h ? rbt->block_h : 1u;
    uint32_t bbytes = rbt->block_bytes ? rbt->block_bytes : (rbt->bpp ? rbt->bpp : 4u);
    uint32_t bx = (rbt->width + bw - 1u) / bw;
    uint32_t by = (rbt->height + bh - 1u) / bh;
    uint32_t row_bytes = bx * bbytes;
    uint32_t dst_stride = rbt->bytes_per_row ? rbt->bytes_per_row : row_bytes;
    uint32_t copy_bytes = dst_stride < row_bytes ? dst_stride : row_bytes;
    uint64_t total_bytes = (uint64_t)row_bytes * (uint64_t)by;
    if (dst_stride == row_bytes && (!rbt->host_pixels_size || total_bytes <= rbt->host_pixels_size)) {
        memcpy(rbt->host_pixels, src, (size_t)total_bytes);
        return;
    }
    for (uint32_t y = 0; y < by; ++y) {
        uint64_t dst_off = (uint64_t)y * dst_stride;
        if (rbt->host_pixels_size && dst_off + copy_bytes > rbt->host_pixels_size) break;
        memcpy(rbt->host_pixels + dst_off, src + (uint64_t)y * row_bytes, copy_bytes);
    }
}

#ifndef _WIN32
static void vk_readback_rts(VkGpuCtx *c, void *const *rts, uint32_t n) {
    for (uint32_t ri = 0; ri < n; ++ri) {
        VkGpuTexture *rbt = (VkGpuTexture *)rts[ri];
        if (!rbt || !rbt->readback_mem || !rbt->host_pixels || rbt->skip_readback) continue;
        void *mapped = vk_tex_readback_ptr(c, rbt);
        if (mapped) {
            vk_copy_rt_pixels_out(rbt, (const uint8_t *)mapped);
        }
    }
}

static inline int vk_is_ahb_compositor(const VkGpuCtx *c);

static void *vk_async_worker(void *arg) {
    VkGpuCtx *c = (VkGpuCtx *)arg;
    for (;;) {
        (void)pthread_mutex_lock(&c->async_mu);
        while (!c->async_busy && !c->async_ahb_pending && !c->async_save_cache && !c->async_stop)
            (void)pthread_cond_wait(&c->async_cv, &c->async_mu);
        if (c->async_stop && !c->async_busy && !c->async_ahb_pending) {
            (void)pthread_mutex_unlock(&c->async_mu);
            break;
        }
        int do_render = c->async_busy && c->async_cb != NULL;
        VkCommandBuffer cb = do_render ? c->async_cb : NULL;
        void *rts[64];
        uint32_t rn = do_render ? c->async_rb_n : 0u;
        if (rn > 64u) rn = 64u;
        if (rn) memcpy(rts, c->async_rb_rts, (size_t)rn * sizeof(void *));
        uint64_t fval = c->async_pending_fence;
        int do_ahb = !do_render && c->async_ahb_pending && c->async_ahb_cb != NULL;
        VkCommandBuffer ahb_cb = do_ahb ? c->async_ahb_cb : NULL;
        uint32_t ahb_slot = c->async_ahb_slot;
        int do_save_cache = !do_render && !do_ahb && c->async_save_cache;
        if (do_save_cache) c->async_save_cache = 0;
#ifdef __ANDROID__
        int ahb_sock = c->ahb_sock;
#endif
        (void)pthread_mutex_unlock(&c->async_mu);

        if (do_render) {
            int defer_wait = (rn == 0u && vk_is_ahb_compositor(c));
            VkSubmitInfo si = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1,
                .pCommandBuffers = &cb,
            };
            VkFence rf = (c->async_render_fence && c->reset_fences && c->wait_fences) ? c->async_render_fence : 0;
            if (rf) (void)c->reset_fences(c->device, 1, &rf);
            if (c->queue_submit(c->queue, 1, &si, rf) == VK_SUCCESS) {
                if (!defer_wait) {
                    if (rf) (void)c->wait_fences(c->device, 1, &rf, 1u, UINT64_MAX);
                    else (void)c->queue_wait_idle(c->queue);
                    vk_readback_rts(c, rts, rn);
                }
            } else {
                defer_wait = 0;
            }
            (void)pthread_mutex_lock(&c->async_mu);
            if (defer_wait) c->async_gpu_unsynced = 1;
            else c->async_gpu_unsynced = 0;
            if (fval > c->async_done_fence) c->async_done_fence = fval;
            c->async_busy = 0;
            (void)pthread_cond_broadcast(&c->async_cv);
            (void)pthread_mutex_unlock(&c->async_mu);
        } else if (do_ahb) {
            VkSubmitInfo si = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1,
                .pCommandBuffers = &ahb_cb,
            };
            int ok = 0;
            VkFence af = (c->async_ahb_fence && c->reset_fences && c->wait_fences) ? c->async_ahb_fence : 0;
            if (af) (void)c->reset_fences(c->device, 1, &af);
            if (c->queue_submit(c->queue, 1, &si, af) == VK_SUCCESS) {
                if (af) (void)c->wait_fences(c->device, 1, &af, 1u, UINT64_MAX);
                else (void)c->queue_wait_idle(c->queue);
                ok = 1;
            }
#ifdef __ANDROID__
            if (ok && ahb_sock >= 0) {
                if (send(ahb_sock, &ahb_slot, sizeof(ahb_slot), MSG_NOSIGNAL) != (ssize_t)sizeof(ahb_slot)) {
                    (void)ahb_slot;
                }
            }
#else
            (void)ok; (void)ahb_slot;
#endif
            (void)pthread_mutex_lock(&c->async_mu);
            c->async_gpu_unsynced = 0;
            c->async_ahb_done_cb = ahb_cb;
            c->async_ahb_cb = NULL;
            c->async_ahb_pending = 0;
            (void)pthread_cond_broadcast(&c->async_cv);
            (void)pthread_mutex_unlock(&c->async_mu);
        } else if (do_save_cache) {
            vk_pipeline_cache_save(c);
        }
    }
    return NULL;
}

static void vk_async_drain(VkGpuCtx *c) {
    if (!c || !c->async_ready) return;
    (void)pthread_mutex_lock(&c->async_mu);
    while (c->async_busy || c->async_ahb_pending) (void)pthread_cond_wait(&c->async_cv, &c->async_mu);
    int need_wait = c->async_gpu_unsynced;
    c->async_gpu_unsynced = 0;
    VkCommandBuffer cb = c->async_cb;
    VkCommandPool cb_pool = c->async_cb_pool ? c->async_cb_pool : c->cmd_pool;
    int cb_reused = c->async_cb_reused;
    VkFramebuffer *fbs = c->async_tmp_fbs;
    uint32_t fbc = c->async_tmp_fb_count;
    VkImageView *views = c->async_tmp_views;
    uint32_t viewc = c->async_tmp_view_count;
    c->async_cb = NULL;
    c->async_cb_pool = 0;
    c->async_cb_reused = 0;
    c->async_inflight_seq = 0;
    c->async_ahb_done_cb = NULL;
    c->async_tmp_fbs = NULL;
    c->async_tmp_fb_count = 0;
    c->async_tmp_views = NULL;
    c->async_tmp_view_count = 0;
    c->async_rb_n = 0;
    uint32_t rc = c->retired_count;
    void *ret_copy = NULL;
    if (rc) {
        ret_copy = c->retired;
        c->retired = NULL;
        c->retired_count = 0;
        c->retired_cap = 0;
    }
    (void)pthread_mutex_unlock(&c->async_mu);

    if (need_wait) {
        if (c->async_render_fence && c->wait_fences)
            (void)c->wait_fences(c->device, 1, &c->async_render_fence, 1u, UINT64_MAX);
        else if (c->queue_wait_idle)
            (void)c->queue_wait_idle(c->queue);
    }
    if (cb && !cb_reused && c->free_cmd_bufs) c->free_cmd_bufs(c->device, cb_pool, 1, &cb);
    if (fbs) {
        if (c->destroy_fb) {
            for (uint32_t fi = 0; fi < fbc; ++fi) c->destroy_fb(c->device, fbs[fi], NULL);
        }
        free(fbs);
    }
    if (views) {
        if (c->destroy_img_view) {
            for (uint32_t vi = 0; vi < viewc; ++vi) c->destroy_img_view(c->device, views[vi], NULL);
        }
        free(views);
    }
    if (ret_copy) {
        struct { uint32_t kind; void *obj; } *arr = ret_copy;
        for (uint32_t i = 0; i < rc; ++i) vk_object_destroy_now(c, arr[i].kind, arr[i].obj);
        free(ret_copy);
    }
}

static void vk_async_shutdown(VkGpuCtx *c) {
    if (!c || !c->async_ready) return;
    vk_async_drain(c);
    if (c->async_ready == 2) {
        (void)pthread_mutex_lock(&c->async_mu);
        c->async_stop = 1;
        (void)pthread_cond_broadcast(&c->async_cv);
        (void)pthread_mutex_unlock(&c->async_mu);
        (void)pthread_join(c->async_thread, NULL);
    }
    (void)pthread_cond_destroy(&c->async_cv);
    (void)pthread_mutex_destroy(&c->async_mu);
    c->async_ready = 0;
}

// Clear a never-initialized VkImage (allocated from a recycled VkMemSlab) to transparent black
// before a partial sub-region upload/copy so atlas gutters and untouched corners never leak
// stale VRAM pixels from previously destroyed textures.
static void vk_clear_uninit_before_partial_copy(const VkGpuCtx *c, VkCommandBuffer cb, VkGpuTexture *t,
                                                int full_cover) {
    if (!c || !cb || !t || !t->img || full_cover || !c->cmd_clear_color_image || !c->cmd_barrier) return;
    VkGpuTexture *ow = (t->is_view && t->parent_tex) ? (VkGpuTexture *)t->parent_tex : t;
    if (vk_tex_layout(t) != VK_IMAGE_LAYOUT_UNDEFINED || ow->rt_initialized ||
        ow->is_depth || ow->block_w > 1u || ow->sample_count > 1u) {
        return;
    }
    vk_transition_image(c, cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkClearValue zero_clr = {.uint32 = {0u, 0u, 0u, 0u}};
    VkImageSubresourceRange rng = {
        VK_IMAGE_ASPECT_COLOR_BIT, 0u, ow->mip_levels ? ow->mip_levels : 1u,
        0u, ow->array_layers ? ow->array_layers : 1u,
    };
    c->cmd_clear_color_image(cb, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero_clr, 1u, &rng);
    VkImageMemoryBarrier bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = ~0u,
        .dstQueueFamilyIndex = ~0u,
        .image = t->img,
        .subresourceRange = rng,
    };
    c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   0, 0, NULL, 0, NULL, 1, &bar);
}

static void vk_record_pending_uploads(VkGpuCtx *c, VkCommandBuffer cb) {
    if (!c || !cb || !c->pending_upload_count || !c->cmd_barrier || !c->cmd_copy_buf_to_img) return;
    for (uint32_t i = 0; i < c->pending_upload_count; ++i) {
        VkGpuTexture *t = (VkGpuTexture *)c->pending_uploads[i].tex;
        if (!t || !t->img || !t->readback_buf) continue;
        const VkBufferImageCopy *bic = &c->pending_uploads[i].bic;
        uint32_t tdepth = (t->texture_type == 7u && t->depth) ? t->depth : 1u;
        int full_cover = (t->mip_levels <= 1u && t->array_layers <= 1u &&
                          bic->imageOffset.x == 0 && bic->imageOffset.y == 0 && bic->imageOffset.z == 0 &&
                          bic->imageExtent.width == t->width && bic->imageExtent.height == t->height &&
                          bic->imageExtent.depth == tdepth);
        vk_clear_uninit_before_partial_copy(c, cb, t, full_cover);
        vk_transition_image(c, cb, t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        c->cmd_copy_buf_to_img(cb, t->readback_buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, bic);
        vk_transition_image(c, cb, t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        t->rt_initialized = 1;
        t->last_upload_seq = c->submit_seq;
        t->upload_pending = 0;
    }
    c->pending_upload_count = 0;
}

static void vk_flush_pending_uploads(VkGpuCtx *c) {
    if (!c || !c->pending_upload_count) return;
    vk_async_drain(c);
    if (!c->device || !c->queue || !c->cmd_pool || !c->alloc_cmd_bufs || !c->begin_cmd || !c->end_cmd ||
        !c->cmd_barrier || !c->cmd_copy_buf_to_img || !c->queue_submit || !c->queue_wait_idle) {
        for (uint32_t i = 0; i < c->pending_upload_count; ++i) {
            VkGpuTexture *t = (VkGpuTexture *)c->pending_uploads[i].tex;
            if (t) t->upload_pending = 0;
        }
        c->pending_upload_count = 0;
        return;
    }
    VkCommandBuffer cb = NULL;
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = c->cmd_pool,
        .commandBufferCount = 1,
    };
    if (c->alloc_cmd_bufs(c->device, &cbai, &cb) == VK_SUCCESS && cb) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = 0x1,
        };
        (void)c->begin_cmd(cb, &bi);
        vk_record_pending_uploads(c, cb);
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
    } else {
        for (uint32_t i = 0; i < c->pending_upload_count; ++i) {
            VkGpuTexture *t = (VkGpuTexture *)c->pending_uploads[i].tex;
            if (t) t->upload_pending = 0;
        }
        c->pending_upload_count = 0;
    }
}

static void vk_object_destroy(void *ctx, uint32_t kind, void *backend_obj) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    if (!backend_obj) return;
    if (c && kind == VMIA_GPU_OBJ_TEXTURE && ((VkGpuTexture *)backend_obj)->upload_pending) {
        vk_ctx_lock(c);
        uint32_t w = 0;
        for (uint32_t i = 0; i < c->pending_upload_count; ++i) {
            if (c->pending_uploads[i].tex != backend_obj) {
                c->pending_uploads[w++] = c->pending_uploads[i];
            }
        }
        c->pending_upload_count = w;
        ((VkGpuTexture *)backend_obj)->upload_pending = 0;
        vk_ctx_unlock(c);
    }
    if (c && c->async_ready) {
        (void)pthread_mutex_lock(&c->async_mu);
        if (c->async_busy) {
            // Textures and buffers borrow guest VAs (host_pixels / host_va) that the guest may
            // munmap immediately after destroy returns. Wait for any in-flight async readback to
            // finish before returning so vk_readback_rts never writes to unmapped guest memory.
            if (kind == VMIA_GPU_OBJ_TEXTURE || kind == VMIA_GPU_OBJ_BUFFER) {
                while (c->async_busy) (void)pthread_cond_wait(&c->async_cv, &c->async_mu);
            } else {
                if (c->retired_count == c->retired_cap) {
                    uint32_t ncap = c->retired_cap ? c->retired_cap * 2u : 32u;
                    void *nr = realloc(c->retired, (size_t)ncap * sizeof(*c->retired));
                    if (nr) {
                        c->retired = nr;
                        c->retired_cap = ncap;
                    }
                }
                if (c->retired_count < c->retired_cap) {
                    c->retired[c->retired_count].kind = kind;
                    c->retired[c->retired_count].obj = backend_obj;
                    c->retired_count++;
                    (void)pthread_mutex_unlock(&c->async_mu);
                    return;
                }
                while (c->async_busy) (void)pthread_cond_wait(&c->async_cv, &c->async_mu);
            }
        }
        int need_drain = c->async_busy || c->async_gpu_unsynced || c->async_cb != NULL || c->async_tmp_fbs != NULL;
        (void)pthread_mutex_unlock(&c->async_mu);
        if (need_drain) vk_async_drain(c);
    }
    vk_object_destroy_now(ctx, kind, backend_obj);
}
#else
static void vk_async_drain(VkGpuCtx *c) { (void)c; }
static void vk_async_shutdown(VkGpuCtx *c) { (void)c; }
static void vk_object_destroy(void *ctx, uint32_t kind, void *backend_obj) {
    vk_object_destroy_now(ctx, kind, backend_obj);
}
#endif

static void vk_hash_buf_128(const uint8_t *p, uint64_t len, uint64_t *out_h0, uint64_t *out_h1) {
    uint64_t h0 = UINT64_C(0x9e3779b97f4a7c15) ^ len;
    uint64_t h1 = UINT64_C(0xbf58476d1ce4e5b9) ^ (len << 17);
    uint64_t i = 0;
    for (; i + 32ull <= len; i += 32ull) {
        uint64_t a, b, c, d;
        memcpy(&a, p + i, 8);
        memcpy(&b, p + i + 8, 8);
        memcpy(&c, p + i + 16, 8);
        memcpy(&d, p + i + 24, 8);
        h0 = (h0 ^ a) * UINT64_C(0x100000001b3) + c;
        h1 = (h1 ^ b) * UINT64_C(0x100000001b3) + d;
    }
    for (; i + 8ull <= len; i += 8ull) {
        uint64_t v;
        memcpy(&v, p + i, 8);
        h0 = (h0 ^ v) * UINT64_C(0x100000001b3);
        h1 = (h1 ^ (v >> 32)) * UINT64_C(0x100000001b3);
    }
    for (; i < len; ++i) {
        h0 = (h0 ^ p[i]) * UINT64_C(0x100000001b3);
        h1 = (h1 ^ ((uint64_t)p[i] << 8)) * UINT64_C(0x100000001b3);
    }
    *out_h0 = h0;
    *out_h1 = h1;
}

static void vk_sync_buffer_host_to_dev(VkGpuCtx *c, VkGpuBuffer *b) {
    if (!c || !b || !b->mem || !b->host_va || b->length == 0) return;
    if (c->submit_seq && b->last_sync_seq == c->submit_seq) return;
    uint64_t h0 = 0, h1 = 0;
    int can_hash = (b->mapped != NULL && b->length <= (16ull * 1024ull * 1024ull));
    if (can_hash) {
        vk_hash_buf_128((const uint8_t *)b->host_va, b->length, &h0, &h1);
        if (b->has_synced && h0 == b->last_sync_h0 && h1 == b->last_sync_h1) {
            b->last_sync_seq = c->submit_seq;
            return;
        }
    }
    if (c->async_inflight_seq && b->last_sync_seq == c->async_inflight_seq) vk_async_drain(c);
    b->last_sync_seq = c->submit_seq;
    int64_t t0 = g_vk_perf ? vk_now_ns() : 0;
    if (b->mapped) {
        memcpy(b->mapped, b->host_va, (size_t)b->length);
        if (can_hash) {
            b->last_sync_h0 = h0;
            b->last_sync_h1 = h1;
            b->has_synced = 1;
        }
        if (g_vk_perf) { g_vk_perf_h2d_ns += vk_now_ns() - t0; g_vk_perf_h2d_bytes += b->length; }
        return;
    }
    if (!c->map_mem || !c->unmap_mem) return;
    void *mapped = NULL;
    if (c->map_mem(c->device, b->mem, 0, b->length, 0, &mapped) == VK_SUCCESS && mapped) {
        memcpy(mapped, b->host_va, (size_t)b->length);
        c->unmap_mem(c->device, b->mem);
        if (g_vk_perf) { g_vk_perf_h2d_ns += vk_now_ns() - t0; g_vk_perf_h2d_bytes += b->length; }
    }
}

static void vk_sync_buffer_dev_to_host(const VkGpuCtx *c, VkGpuBuffer *b) {
    if (!c || !b || !b->mem || !b->host_va || b->length == 0) return;
    b->has_synced = 0;
    if (b->mapped) {
        memcpy(b->host_va, b->mapped, (size_t)b->length);
        return;
    }
    if (!c->map_mem || !c->unmap_mem) return;
    void *mapped = NULL;
    if (c->map_mem(c->device, b->mem, 0, b->length, 0, &mapped) == VK_SUCCESS && mapped) {
        memcpy(b->host_va, mapped, (size_t)b->length);
        c->unmap_mem(c->device, b->mem);
    }
}

static inline int vk_buf_info_eq(VkDescriptorBufferInfo a, VkDescriptorBufferInfo b) {
    return a.buffer == b.buffer && a.offset == b.offset && a.range == b.range;
}

static inline int vk_img_info_eq(VkDescriptorImageInfo a, VkDescriptorImageInfo b) {
    return a.sampler == b.sampler && a.imageView == b.imageView && a.imageLayout == b.imageLayout;
}

static inline int vk_is_ahb_compositor(const VkGpuCtx *c) {
#ifdef __ANDROID__
    return c && c->ahb_sock >= 0;
#else
    (void)c;
    return 0;
#endif
}

static void vk_pc_set_sub_words(VmiaVkPushConst *pc, uint32_t set, uint32_t slot, uint32_t sub_words) {
    if (!pc || slot >= VMIA_VK_MAX_BUFFERS) return;
    uint32_t *arr = (set == VMIA_VK_SET_VERTEX) ? pc->v_sub_words
                                                : ((set == VMIA_VK_SET_COMPUTE) ? pc->c_sub_words : pc->f_sub_words);
    uint32_t idx = slot >> 2;
    uint32_t shift = (slot & 3u) * 8u;
    uint32_t val8 = sub_words & 0xFFu;
    arr[idx] = (arr[idx] & ~(0xFFu << shift)) | (val8 << shift);
}

static void vk_pc_set_sampler_unnorm(VmiaVkPushConst *pc, uint32_t set, uint32_t slot, int is_unnorm, int is_nearest) {
    if (!pc || slot >= 8u) return;
    uint32_t shift = (set == VMIA_VK_SET_VERTEX) ? 0u : ((set == VMIA_VK_SET_COMPUTE) ? 16u : 8u);
    uint32_t bit = 1u << (shift + slot);
    if (is_unnorm) pc->unnorm_sampler_mask |= bit;
    else pc->unnorm_sampler_mask &= ~bit;
    if (set == VMIA_VK_SET_COMPUTE) {
        uint32_t nbit = 1u << (24u + slot);
        if (is_unnorm && is_nearest) pc->unnorm_sampler_mask |= nbit;
        else pc->unnorm_sampler_mask &= ~nbit;
    }
}

typedef struct {
    VkDescriptorBufferInfo bufs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_BUFFERS];
    VkDescriptorImageInfo imgs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_TEXTURES];
    VkDescriptorImageInfo smps[VMIA_VK_SET_COUNT][VMIA_VK_MAX_SAMPLERS];
    VkDescriptorImageInfo simgs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_STORAGE_IMAGES];
    VkDescriptorImageInfo in_atts[4];
    uint8_t simg_mask[VMIA_VK_SET_COUNT];
    uint8_t set_valid[VMIA_VK_SET_COUNT];
    VmiaVkPushConst pc;
    uint8_t pc_valid;
    uint32_t checked_draws;
    uint32_t checked_dispatches;
    uint32_t mismatches;
} VkShadowCache;

// Shadow state-cache verifier (active when --debug darwin-gpu-trace=3):
// Verifies that whenever desc_dirty[set]==0 (or pc_dirty==0), the live stage bindings and push
// constants match the last flushed state byte-for-byte; flags & force-flushes any stale cache.
static int vk_img_infos_diff(const VkDescriptorImageInfo *a, const VkDescriptorImageInfo *b, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) {
        if (a[i].sampler != b[i].sampler || a[i].imageView != b[i].imageView ||
            a[i].imageLayout != b[i].imageLayout) return 1;
    }
    return 0;
}

static void vk_shadow_verify_set(VkShadowCache *sc, uint32_t set, int *dirty,
                                 const VkDescriptorBufferInfo *bufs,
                                 const VkDescriptorImageInfo *imgs,
                                 const VkDescriptorImageInfo *smps,
                                 const VkDescriptorImageInfo *in_atts,
                                 const VkDescriptorImageInfo *simgs, uint8_t simg_mask) {
    if (!sc || set >= VMIA_VK_SET_COUNT) return;
    if (!*dirty && sc->set_valid[set]) {
        int bad = (memcmp(sc->bufs[set], bufs, sizeof(sc->bufs[set])) != 0) ||
                  vk_img_infos_diff(sc->imgs[set], imgs, VMIA_VK_MAX_TEXTURES) ||
                  vk_img_infos_diff(sc->smps[set], smps, VMIA_VK_MAX_SAMPLERS) ||
                  (sc->simg_mask[set] != simg_mask) ||
                  (simgs && simg_mask && vk_img_infos_diff(sc->simgs[set], simgs, VMIA_VK_MAX_STORAGE_IMAGES)) ||
                  (set == VMIA_VK_SET_FRAGMENT && in_atts && vk_img_infos_diff(sc->in_atts, in_atts, 4u));
        if (bad) {
            sc->mismatches++;
            fprintf(stderr, "[vk-cache-MISMATCH] set=%u stale descriptor state (desc_dirty=0)\n", set);
            *dirty = 1;
        }
    }
}

static void vk_shadow_record_set(VkShadowCache *sc, uint32_t set,
                                 const VkDescriptorBufferInfo *bufs,
                                 const VkDescriptorImageInfo *imgs,
                                 const VkDescriptorImageInfo *smps,
                                 const VkDescriptorImageInfo *in_atts,
                                 const VkDescriptorImageInfo *simgs, uint8_t simg_mask) {
    if (!sc || set >= VMIA_VK_SET_COUNT) return;
    memcpy(sc->bufs[set], bufs, sizeof(sc->bufs[set]));
    memcpy(sc->imgs[set], imgs, sizeof(sc->imgs[set]));
    memcpy(sc->smps[set], smps, sizeof(sc->smps[set]));
    sc->simg_mask[set] = simg_mask;
    if (simgs) memcpy(sc->simgs[set], simgs, sizeof(sc->simgs[set]));
    if (set == VMIA_VK_SET_FRAGMENT && in_atts) memcpy(sc->in_atts, in_atts, sizeof(sc->in_atts));
    sc->set_valid[set] = 1;
}

static void vk_shadow_verify_pc(VkShadowCache *sc, int *pc_dirty, const VmiaVkPushConst *pc) {
    if (!sc || !pc) return;
    if (!*pc_dirty && sc->pc_valid && memcmp(&sc->pc, pc, sizeof(*pc)) != 0) {
        sc->mismatches++;
        fprintf(stderr, "[vk-cache-MISMATCH] stale push_constants (pc_dirty=0)\n");
        *pc_dirty = 1;
    }
}

static void vk_desc_batch_flush(VkGpuCtx *c) {
    if (!c || !c->ds_batch_nw || !c->device || !c->update_desc_sets) {
        if (c) c->ds_batch_nw = c->ds_batch_nbi = c->ds_batch_nii = 0;
        return;
    }
    for (uint32_t i = 0; i < c->ds_batch_nw; ++i) {
        VkWriteDescriptorSet *w = &c->ds_batch_ws[i];
        if (w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            w->pBufferInfo = &c->ds_batch_bis[(uintptr_t)w->pBufferInfo];
        } else {
            w->pImageInfo = &c->ds_batch_iis[(uintptr_t)w->pImageInfo];
        }
    }
    int64_t t0 = g_vk_perf ? vk_now_ns() : 0;
    c->update_desc_sets(c->device, c->ds_batch_nw, c->ds_batch_ws, 0, NULL);
    if (g_vk_perf) { g_vk_perf_desc_ns += vk_now_ns() - t0; g_vk_perf_desc_nw += c->ds_batch_nw; }
    c->ds_batch_nw = 0;
    c->ds_batch_nbi = 0;
    c->ds_batch_nii = 0;
}

static int vk_desc_batch_push_buf(VkGpuCtx *c, VkDescriptorSet ds, uint32_t binding, VkDescriptorBufferInfo bi) {
    if (c->ds_batch_nw == c->ds_batch_wcap) {
        uint32_t ncap = c->ds_batch_wcap ? c->ds_batch_wcap * 2u : 256u;
        VkWriteDescriptorSet *nw = realloc(c->ds_batch_ws, (size_t)ncap * sizeof(*nw));
        if (!nw) return 0;
        c->ds_batch_ws = nw;
        c->ds_batch_wcap = ncap;
    }
    if (c->ds_batch_nbi == c->ds_batch_bicap) {
        uint32_t ncap = c->ds_batch_bicap ? c->ds_batch_bicap * 2u : 256u;
        VkDescriptorBufferInfo *nb = realloc(c->ds_batch_bis, (size_t)ncap * sizeof(*nb));
        if (!nb) return 0;
        c->ds_batch_bis = nb;
        c->ds_batch_bicap = ncap;
    }
    uint32_t bidx = c->ds_batch_nbi++;
    c->ds_batch_bis[bidx] = bi;
    c->ds_batch_ws[c->ds_batch_nw++] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds, .dstBinding = binding, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = (const VkDescriptorBufferInfo *)(uintptr_t)bidx,
    };
    return 1;
}

static int vk_desc_batch_push_img(VkGpuCtx *c, VkDescriptorSet ds, uint32_t binding, uint32_t dtype,
                                  VkDescriptorImageInfo ii) {
    if (c->ds_batch_nw == c->ds_batch_wcap) {
        uint32_t ncap = c->ds_batch_wcap ? c->ds_batch_wcap * 2u : 256u;
        VkWriteDescriptorSet *nw = realloc(c->ds_batch_ws, (size_t)ncap * sizeof(*nw));
        if (!nw) return 0;
        c->ds_batch_ws = nw;
        c->ds_batch_wcap = ncap;
    }
    if (c->ds_batch_nii == c->ds_batch_iicap) {
        uint32_t ncap = c->ds_batch_iicap ? c->ds_batch_iicap * 2u : 256u;
        VkDescriptorImageInfo *ni = realloc(c->ds_batch_iis, (size_t)ncap * sizeof(*ni));
        if (!ni) return 0;
        c->ds_batch_iis = ni;
        c->ds_batch_iicap = ncap;
    }
    uint32_t iidx = c->ds_batch_nii++;
    c->ds_batch_iis[iidx] = ii;
    c->ds_batch_ws[c->ds_batch_nw++] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds, .dstBinding = binding, .descriptorCount = 1,
        .descriptorType = dtype,
        .pImageInfo = (const VkDescriptorImageInfo *)(uintptr_t)iidx,
    };
    return 1;
}

static VkDescriptorSet vk_collect_stage_writes(VkGpuCtx *c, uint32_t set, uint32_t *ds_cursor,
                                               const VkDescriptorBufferInfo *bufs,
                                               const VkDescriptorImageInfo *imgs,
                                               const VkDescriptorImageInfo *smps,
                                               const VkDescriptorImageInfo *in_atts,
                                               const VkDescriptorImageInfo *simgs, uint8_t simg_mask,
                                               uint16_t cube_read_mask,
                                               const VkSampler *cmp_smps, uint16_t dref_smp_mask,
                                               uint32_t buf_mask, uint16_t tex_mask, uint16_t smp_mask,
                                               int use_in_att) {
    if (!c || set >= VMIA_VK_SET_COUNT || !ds_cursor) return 0;
    uint32_t idx = *ds_cursor;
    uint32_t page_idx = idx / VMIA_VK_DS_PAGE_SIZE;
    uint32_t slot_idx = idx % VMIA_VK_DS_PAGE_SIZE;
    VkFrameSlot *fs = &c->frame_slots[c->frame_slot];
    while (page_idx >= fs->ds_page_count) {
        if (!vk_desc_pool_grow(c)) return 0;
    }
    VkDescPoolPage *pg = &fs->ds_pages[page_idx];
    if (slot_idx + 1u > pg->ds_used[set]) pg->ds_used[set] = (uint16_t)(slot_idx + 1u);
    VkDescriptorSet ds = pg->sets[set][slot_idx];
    VkDescSetShadow *sh = pg->shadows
        ? &pg->shadows[set * VMIA_VK_DS_PAGE_SIZE + slot_idx]
        : NULL;
    int force_all = (!sh);
    (*ds_cursor)++;
    uint32_t bm = buf_mask;
    while (bm) {
        uint32_t i = (uint32_t)__builtin_ctz(bm);
        bm &= bm - 1u;
        if (bufs[i].buffer && (force_all ||
            sh->bufs[i].buffer != bufs[i].buffer ||
            sh->bufs[i].offset != bufs[i].offset ||
            sh->bufs[i].range != bufs[i].range)) {
            if (vk_desc_batch_push_buf(c, ds, VMIA_VK_BIND_BUF_BASE + i, bufs[i]) && sh) {
                sh->bufs[i] = bufs[i];
                sh->buf_mask |= (1u << i);
            }
        }
    }
    uint32_t tm = (uint32_t)tex_mask;
    while (tm) {
        uint32_t i = (uint32_t)__builtin_ctz(tm);
        tm &= tm - 1u;
        VkDescriptorImageInfo img_eff = imgs[i];
        if ((cube_read_mask & (1u << i)) && i < VMIA_VK_MAX_STORAGE_IMAGES && simgs && simgs[i].imageView) {
            img_eff.imageView = simgs[i].imageView;
        }
        if (img_eff.imageView && (force_all ||
            sh->imgs[i].imageView != img_eff.imageView ||
            sh->imgs[i].imageLayout != img_eff.imageLayout ||
            sh->imgs[i].sampler != img_eff.sampler)) {
            if (vk_desc_batch_push_img(c, ds, VMIA_VK_BIND_TEX_BASE + i,
                                       VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, img_eff) && sh) {
                sh->imgs[i] = img_eff;
                sh->img_mask |= (1u << i);
            }
        }
    }
    uint32_t smp_base = (set == VMIA_VK_SET_COMPUTE) ? VMIA_VK_BIND_COMP_SMP_BASE : VMIA_VK_BIND_SMP_BASE;
    uint32_t sm = (uint32_t)smp_mask;
    while (sm) {
        uint32_t i = (uint32_t)__builtin_ctz(sm);
        sm &= sm - 1u;
        VkDescriptorImageInfo smp_eff = smps[i];
        if ((dref_smp_mask & (1u << i)) && cmp_smps && cmp_smps[i]) {
            smp_eff.sampler = cmp_smps[i];
        }
        if (smp_eff.sampler && (force_all || sh->smps[i].sampler != smp_eff.sampler)) {
            if (vk_desc_batch_push_img(c, ds, smp_base + i,
                                       VK_DESCRIPTOR_TYPE_SAMPLER, smp_eff) && sh) {
                sh->smps[i] = smp_eff;
                sh->smp_mask |= (1u << i);
            }
        }
    }
    if (set == VMIA_VK_SET_FRAGMENT && in_atts && use_in_att) {
        for (uint32_t i = 0; i < 4u; ++i) {
            if (in_atts[i].imageView && (force_all ||
                sh->in_atts[i].imageView != in_atts[i].imageView ||
                sh->in_atts[i].imageLayout != in_atts[i].imageLayout)) {
                if (vk_desc_batch_push_img(c, ds, VMIA_VK_BIND_FRAG_IN_BASE + i,
                                           VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, in_atts[i]) && sh) {
                    sh->in_atts[i] = in_atts[i];
                    sh->in_att_mask |= (uint8_t)(1u << i);
                }
            }
        }
    }
    if ((set == VMIA_VK_SET_FRAGMENT || set == VMIA_VK_SET_COMPUTE) && simgs && simg_mask) {
        uint32_t simg_base = (set == VMIA_VK_SET_COMPUTE) ? VMIA_VK_BIND_COMP_IMG_BASE : VMIA_VK_BIND_FRAG_IMG_BASE;
        for (uint32_t i = 0; i < VMIA_VK_MAX_STORAGE_IMAGES; ++i) {
            if ((simg_mask & (1u << i)) && simgs[i].imageView && (force_all ||
                sh->simgs[i].imageView != simgs[i].imageView ||
                sh->simgs[i].imageLayout != simgs[i].imageLayout)) {
                if (vk_desc_batch_push_img(c, ds, simg_base + i,
                                           VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, simgs[i]) && sh) {
                    sh->simgs[i] = simgs[i];
                    sh->simg_mask |= (uint8_t)(1u << i);
                }
            }
        }
    }
    return ds;
}

static void vk_flush_stage_set(VkGpuCtx *c, VkCommandBuffer cb, uint32_t bind_point, uint32_t set,
                               uint32_t *ds_cursor, const VkDescriptorBufferInfo *bufs,
                               const VkDescriptorImageInfo *imgs, const VkDescriptorImageInfo *smps,
                               const VkDescriptorImageInfo *in_atts,
                               const VkDescriptorImageInfo *simgs, uint8_t simg_mask,
                               uint16_t cube_read_mask,
                               const VkSampler *cmp_smps, uint16_t dref_smp_mask,
                               uint32_t buf_mask, uint16_t tex_mask, uint16_t smp_mask) {
    if (!c || !cb || set >= VMIA_VK_SET_COUNT || !ds_cursor ||
        !c->empty_layout || !c->cmd_bind_desc_sets || !c->update_desc_sets) {
        return;
    }
    VkDescriptorSet ds = vk_collect_stage_writes(c, set, ds_cursor, bufs, imgs, smps, in_atts, simgs, simg_mask,
                                                 cube_read_mask, cmp_smps, dref_smp_mask,
                                                 buf_mask, tex_mask, smp_mask, 1);
    if (!ds) return;
    c->cmd_bind_desc_sets(cb, bind_point, c->empty_layout, set, 1, &ds, 0, NULL);
}

static void vk_flush_gfx_sets(VkGpuCtx *c, VkCommandBuffer cb, int dirty_v, int dirty_f,
                              uint32_t ds_cursor[VMIA_VK_SET_COUNT],
                              const VkDescriptorBufferInfo bufs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_BUFFERS],
                              const VkDescriptorImageInfo imgs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_TEXTURES],
                              const VkDescriptorImageInfo smps[VMIA_VK_SET_COUNT][VMIA_VK_MAX_SAMPLERS],
                              const VkDescriptorImageInfo *in_atts,
                              const VkDescriptorImageInfo *fs_simgs,
                              const VkSampler cmp_smps[VMIA_VK_SET_COUNT][VMIA_VK_MAX_SAMPLERS],
                              const VkGpuPipeline *pso) {
    if (!c || !cb || (!dirty_v && !dirty_f) || !c->empty_layout || !c->cmd_bind_desc_sets || !c->update_desc_sets)
        return;
    int full_masks = (!pso || g_vk_trace >= 3);
    uint32_t vbm = full_masks ? 0xFFFFFFFFu : pso->vs_buf_mask;
    uint16_t vtm = full_masks ? 0xFFFFu : pso->vs_tex_mask;
    uint16_t vsm = full_masks ? 0xFFFFu : pso->vs_smp_mask;
    uint32_t fbm = full_masks ? 0xFFFFFFFFu : pso->fs_buf_mask;
    uint16_t ftm = full_masks ? 0xFFFFu : pso->fs_tex_mask;
    uint16_t fsm = full_masks ? 0xFFFFu : pso->fs_smp_mask;
    int f_in_att = full_masks ? 1 : (pso->fs_uses_input_att ? 1 : 0);
    uint8_t fs_simg = pso ? pso->fs_simg_mask : 0u;
    VkDescriptorSet ds_v = (dirty_v && (vbm || vtm || vsm))
        ? vk_collect_stage_writes(c, VMIA_VK_SET_VERTEX, &ds_cursor[VMIA_VK_SET_VERTEX],
                                  bufs[VMIA_VK_SET_VERTEX], imgs[VMIA_VK_SET_VERTEX], smps[VMIA_VK_SET_VERTEX],
                                  NULL, NULL, 0, 0, cmp_smps[VMIA_VK_SET_VERTEX],
                                  pso ? pso->vs_dref_smp_mask : 0u, vbm, vtm, vsm, 0)
        : 0;
    VkDescriptorSet ds_f = (dirty_f && (fbm || ftm || fsm || f_in_att || fs_simg))
        ? vk_collect_stage_writes(c, VMIA_VK_SET_FRAGMENT, &ds_cursor[VMIA_VK_SET_FRAGMENT],
                                  bufs[VMIA_VK_SET_FRAGMENT], imgs[VMIA_VK_SET_FRAGMENT], smps[VMIA_VK_SET_FRAGMENT],
                                  in_atts, fs_simgs, fs_simg,
                                  pso ? pso->fs_cube_read_mask : 0u,
                                  cmp_smps[VMIA_VK_SET_FRAGMENT], pso ? pso->fs_dref_smp_mask : 0u,
                                  fbm, ftm, fsm, f_in_att)
        : 0;
    if (ds_v && ds_f) {
        VkDescriptorSet both[2] = {ds_v, ds_f};
        c->cmd_bind_desc_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->empty_layout, 0, 2, both, 0, NULL);
    } else if (ds_v) {
        c->cmd_bind_desc_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->empty_layout, VMIA_VK_SET_VERTEX, 1, &ds_v, 0, NULL);
    } else if (ds_f) {
        c->cmd_bind_desc_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->empty_layout, VMIA_VK_SET_FRAGMENT, 1, &ds_f, 0, NULL);
    }
}

static uint64_t vk_hash_host_pixels(const uint8_t *p, uint32_t w, uint32_t h, uint32_t bpp,
                                    uint32_t src_stride, uint64_t max_size) {
    uint64_t h0 = 14695981039346656037ull;
    uint64_t h1 = 0x9e3779b97f4a7c15ull;
    uint64_t h2 = 0xbf58476d1ce4e5b9ull;
    uint64_t h3 = 0x94d049bb133111ebull;
    uint32_t row_bytes = w * bpp;
    uint32_t copy_w = row_bytes < src_stride ? row_bytes : src_stride;
    uint64_t total = (uint64_t)copy_w * (uint64_t)h;
    uint32_t x_step = (total > 262144u) ? 256u : ((total > 65536u) ? 128u : ((total > 4096u) ? 32u : 8u));
    uint32_t y_step = (total > 2097152u) ? 8u : ((total > 262144u) ? 4u : ((total > 65536u) ? 2u : ((total > 4096u) ? 2u : 1u)));
    uint32_t x_step4 = x_step * 4u;
    for (uint32_t y = 0; y < h; ) {
        uint64_t row_off = (uint64_t)y * src_stride;
        if (max_size && row_off + copy_w > max_size) break;
        const uint8_t *row = p + row_off;
        if (copy_w < 8u) {
            for (uint32_t x = 0; x < copy_w; ++x) {
                h0 = (h0 ^ row[x]) * 1099511628211ull;
            }
        } else {
            uint32_t x = 0;
            for (; x + x_step * 3u + 8u <= copy_w; x += x_step4) {
                uint64_t v0, v1, v2, v3;
                memcpy(&v0, row + x, 8);
                memcpy(&v1, row + x + x_step, 8);
                memcpy(&v2, row + x + x_step * 2u, 8);
                memcpy(&v3, row + x + x_step * 3u, 8);
                h0 = (h0 ^ v0) * 1099511628211ull;
                h1 = (h1 ^ v1) * 1099511628211ull;
                h2 = (h2 ^ v2) * 1099511628211ull;
                h3 = (h3 ^ v3) * 1099511628211ull;
            }
            for (; x + 8u <= copy_w; x += x_step) {
                uint64_t v;
                memcpy(&v, row + x, 8);
                h0 = (h0 ^ v) * 1099511628211ull;
            }
            if ((x_step > 8u || (copy_w & 7u) != 0u) && copy_w >= 8u) {
                uint64_t tail;
                memcpy(&tail, row + copy_w - 8u, 8);
                h1 = (h1 ^ tail) * 1099511628211ull;
            }
        }
        if (y + y_step >= h && y < h - 1u) {
            y = h - 1u;
        } else {
            y += y_step;
        }
    }
    return h0 ^ (h1 * 0x100000001b3ull) ^ (h2 * 0x9e3779b97f4a7c15ull) ^ (h3 >> 17);
}

static inline uint8_t vk_clamp_u8(int32_t v) {
    if (v < 0) return 0u;
    if (v > 255) return 255u;
    return (uint8_t)v;
}

static void vk_convert_planar_ycbcr_to_bgra8(const VkGpuTexture *tex, uint8_t *dst_bgra) {
    assert(tex->host_pixels); // vk_upload_single_iosurface_tex uploads no texture without them
    uint32_t w = tex->width;
    uint32_t h = tex->height;
    const VmiaGpuSurfacePlane *p0 = &tex->planes[0];
    const VmiaGpuSurfacePlane *p1 = &tex->planes[1];
    // Detect 10/16-bit bi-planar YCbCr ('x420', 'xf20', 'x422', 'xf22', 'x444', 'xf44', 'p420', or bpe >= 2)
    uint32_t pf = tex->surface_pixel_format;
    int is_16bit = (p0->bytes_per_element >= 2u ||
                    pf == 0x78343230u || pf == 0x78663230u ||
                    pf == 0x78343232u || pf == 0x78663232u ||
                    pf == 0x78343434u || pf == 0x78663434u ||
                    pf == 0x70343230u);
    uint32_t bpr0 = p0->bytes_per_row ? p0->bytes_per_row : (w * (is_16bit ? 2u : 1u));
    uint32_t bpr1 = p1->bytes_per_row ? p1->bytes_per_row : (w * (is_16bit ? 4u : 2u));
    uint64_t off0 = p0->offset;
    uint64_t off1 = p1->offset;
    uint32_t cw = p1->width ? p1->width : w;
    uint32_t ch = p1->height ? p1->height : h;
    uint32_t x_shift = (cw > 0u && cw * 2u <= w + 1u) ? 1u : 0u;
    uint32_t y_shift = (ch > 0u && ch * 2u <= h + 1u) ? 1u : 0u;
    // Detect video-range ('420v', '444v', '2vuy', 'x420', 'x422', 'x444') vs full-range ('444f', '420f', 'xf20', etc.)
    int video_range = (pf == 0x34323076u || pf == 0x34343476u || pf == 0x32767579u ||
                       pf == 0x78343230u || pf == 0x78343232u || pf == 0x78343434u);
    uint64_t max_sz = tex->host_pixels_size;
    uint64_t y_row_bytes = (uint64_t)w * (is_16bit ? 2u : 1u);
    uint64_t c_row_bytes = (uint64_t)cw * (is_16bit ? 4u : 2u);
    for (uint32_t y = 0; y < h; ++y) {
        uint64_t y_row = off0 + (uint64_t)y * bpr0;
        uint32_t cy0 = 0u, cy1 = 0u, wy1 = 0u;
        if (y_shift) {
            // Bilinear 4:2:0 chroma center: ((y + 0.5) / 2) - 0.5
            if (y == 0u) { cy0 = 0u; cy1 = 0u; wy1 = 0u; }
            else {
                cy0 = (y - 1u) >> 1;
                cy1 = cy0 + 1u;
                wy1 = (y & 1u) ? 1u : 3u; // out of 4
            }
            if (cy0 >= ch) cy0 = ch - 1u;
            if (cy1 >= ch) cy1 = ch - 1u;
        } else {
            cy0 = (y < ch) ? y : (ch - 1u);
            cy1 = cy0;
            wy1 = 0u;
        }
        uint64_t c_row0 = off1 + (uint64_t)cy0 * bpr1;
        uint64_t c_row1 = off1 + (uint64_t)cy1 * bpr1;
        uint8_t *out = dst_bgra + (uint64_t)y * (uint64_t)w * 4u;
        int y_ok = (!max_sz || y_row + y_row_bytes <= max_sz);
        int c_ok = (!max_sz || (c_row0 + c_row_bytes <= max_sz && c_row1 + c_row_bytes <= max_sz));
        if (!y_ok) {
            memset(out, 0, (size_t)w * 4u);
            continue;
        }
        const uint8_t *yp = tex->host_pixels + y_row;
        const uint8_t *cp0 = c_ok ? (tex->host_pixels + c_row0) : NULL;
        const uint8_t *cp1 = c_ok ? (tex->host_pixels + c_row1) : NULL;
        uint32_t wy0 = 4u - wy1;
        for (uint32_t x = 0; x < w; ++x) {
            int32_t Y;
            int32_t Cb = 128, Cr = 128;
            uint32_t cx0 = 0u, cx1 = 0u, wx1 = 0u;
            if (x_shift) {
                if (x == 0u) { cx0 = 0u; cx1 = 0u; wx1 = 0u; }
                else {
                    cx0 = (x - 1u) >> 1;
                    cx1 = cx0 + 1u;
                    wx1 = (x & 1u) ? 1u : 3u;
                }
                if (cx0 >= cw) cx0 = cw - 1u;
                if (cx1 >= cw) cx1 = cw - 1u;
            } else {
                cx0 = (x < cw) ? x : (cw - 1u);
                cx1 = cx0;
                wx1 = 0u;
            }
            uint32_t wx0 = 4u - wx1;
            if (is_16bit) {
                uint16_t y16;
                memcpy(&y16, yp + (size_t)x * 2u, 2);
                Y = (int32_t)(y16 >> 8);
                if (cp0 && cp1) {
                    uint16_t cb00, cr00, cb01, cr01, cb10, cr10, cb11, cr11;
                    memcpy(&cb00, cp0 + (size_t)cx0 * 4u, 2); memcpy(&cr00, cp0 + (size_t)cx0 * 4u + 2u, 2);
                    memcpy(&cb01, cp0 + (size_t)cx1 * 4u, 2); memcpy(&cr01, cp0 + (size_t)cx1 * 4u + 2u, 2);
                    memcpy(&cb10, cp1 + (size_t)cx0 * 4u, 2); memcpy(&cr10, cp1 + (size_t)cx0 * 4u + 2u, 2);
                    memcpy(&cb11, cp1 + (size_t)cx1 * 4u, 2); memcpy(&cr11, cp1 + (size_t)cx1 * 4u + 2u, 2);
                    Cb = (int32_t)((((cb00 >> 8) * wx0 + (cb01 >> 8) * wx1) * wy0 +
                                    ((cb10 >> 8) * wx0 + (cb11 >> 8) * wx1) * wy1 + 8u) >> 4);
                    Cr = (int32_t)((((cr00 >> 8) * wx0 + (cr01 >> 8) * wx1) * wy0 +
                                    ((cr10 >> 8) * wx0 + (cr11 >> 8) * wx1) * wy1 + 8u) >> 4);
                }
            } else {
                Y = (int32_t)yp[x];
                if (cp0 && cp1) {
                    uint32_t cb00 = cp0[cx0 * 2u], cr00 = cp0[cx0 * 2u + 1u];
                    uint32_t cb01 = cp0[cx1 * 2u], cr01 = cp0[cx1 * 2u + 1u];
                    uint32_t cb10 = cp1[cx0 * 2u], cr10 = cp1[cx0 * 2u + 1u];
                    uint32_t cb11 = cp1[cx1 * 2u], cr11 = cp1[cx1 * 2u + 1u];
                    Cb = (int32_t)(((cb00 * wx0 + cb01 * wx1) * wy0 + (cb10 * wx0 + cb11 * wx1) * wy1 + 8u) >> 4);
                    Cr = (int32_t)(((cr00 * wx0 + cr01 * wx1) * wy0 + (cr10 * wx0 + cr11 * wx1) * wy1 + 8u) >> 4);
                }
            }
            int32_t cb = Cb - 128;
            int32_t cr = Cr - 128;
            int32_t r, g, b;
            // macOS CoreVideo/QuartzCore defaults untagged SD (<720p) YCbCr to BT.601 and HD (>=720p) to BT.709.
            int is_hd = (w >= 1280u || h >= 720u);
            if (video_range) {
                int32_t yv = 76309 * (Y - 16);
                if (is_hd) {
                    // BT.709 video range: Y in [16..235], Cb/Cr in [16..240]
                    r = (yv + 117489 * cr + 32768) >> 16;
                    g = (yv - 13975 * cb - 34925 * cr + 32768) >> 16;
                    b = (yv + 138438 * cb + 32768) >> 16;
                } else {
                    // BT.601 video range: Y in [16..235], Cb/Cr in [16..240]
                    r = (yv + 104597 * cr + 32768) >> 16;
                    g = (yv - 25675 * cb - 53279 * cr + 32768) >> 16;
                    b = (yv + 132201 * cb + 32768) >> 16;
                }
            } else {
                int32_t yv = Y << 16;
                if (is_hd) {
                    // BT.709 full range: Y, Cb, Cr in [0..255]
                    r = (yv + 103206 * cr + 32768) >> 16;
                    g = (yv - 12277 * cb - 30679 * cr + 32768) >> 16;
                    b = (yv + 121608 * cb + 32768) >> 16;
                } else {
                    // BT.601 full range: Y, Cb, Cr in [0..255]
                    r = (yv + 91881 * cr + 32768) >> 16;
                    g = (yv - 22553 * cb - 46802 * cr + 32768) >> 16;
                    b = (yv + 116130 * cb + 32768) >> 16;
                }
            }
            out[x * 4u + 0u] = vk_clamp_u8(b);
            out[x * 4u + 1u] = vk_clamp_u8(g);
            out[x * 4u + 2u] = vk_clamp_u8(r);
            out[x * 4u + 3u] = 255u;
        }
    }
}

static int vk_upload_single_iosurface_tex(VkGpuCtx *c, VkCommandBuffer cb, VkGpuTexture *tex,
                                          uint32_t target_layout) {
    if (!c || !cb || !tex || !tex->img || tex->is_view || tex->sample_count > 1u || !tex->host_pixels ||
        !tex->width || !tex->height || !c->cmd_barrier || !c->cmd_copy_buf_to_img) {
        return 0;
    }
    uint32_t bw = tex->block_w ? tex->block_w : 1u;
    uint32_t bh = tex->block_h ? tex->block_h : 1u;
    uint32_t bbytes = tex->block_bytes ? tex->block_bytes : (tex->bpp ? tex->bpp : 4u);
    uint32_t bx = (tex->width + bw - 1u) / bw;
    uint32_t by = (tex->height + bh - 1u) / bh;
    uint64_t up_bytes = (uint64_t)bx * (uint64_t)by * (uint64_t)bbytes;
    if (up_bytes == 0u || up_bytes > 64ull * 1024ull * 1024ull) return 0;

    // Stage through the texture's slab-backed readback_buf (bufferOffset=0) rather than
    // sharing VkInlinePage with uniform/vertex bytes at non-zero offsets, which causes
    // icon aliasing and wrong-stride corruption on gfxstream/MoltenVK.
    if (!vk_ensure_readback_buf(c, tex)) return 0;
    if (c->async_inflight_seq && tex->last_upload_seq == c->async_inflight_seq) vk_async_drain(c);
    tex->last_upload_seq = c->submit_seq;
    void *mapped = vk_tex_readback_ptr(c, tex);
    if (!mapped) return 0;
    VkBuffer stage_buf = tex->readback_buf;
    if (vk_is_planar_mtl_format(tex->pixel_format) && tex->plane_count >= 2u) {
        vk_convert_planar_ycbcr_to_bgra8(tex, (uint8_t *)mapped);
    } else if (tex->pixel_format == 240u /* MTLPixelFormatGBGR422 */ ||
               tex->pixel_format == 241u /* MTLPixelFormatBGRG422 */) {
        // Unpack 4:2:2 macropixels (2 bytes/pixel) into RGBA8 per Metal spec (matches CoreImage swizzle_gbra -> (Y,Cr,Cb,1)):
        //   GBGR422 (240, 'yuvs' YUY2): [G0=Y0, R=Cb, G1=Y1, B=Cr]
        //   BGRG422 (241, '2vuy' UYVY): [R=Cb, G0=Y0, B=Cr, G1=Y1]
        uint32_t src_stride = tex->bytes_per_row ? tex->bytes_per_row : (tex->width * 2u);
        uint32_t dst_stride = tex->width * 4u;
        int is_bgrg = (tex->pixel_format == 241u);
        for (uint32_t y = 0; y < tex->height; ++y) {
            uint64_t src_off = (uint64_t)y * src_stride;
            uint8_t *dst = (uint8_t *)mapped + (uint64_t)y * dst_stride;
            if (tex->host_pixels_size && src_off + (uint64_t)tex->width * 2u > tex->host_pixels_size) {
                memset(dst, 0, dst_stride);
                continue;
            }
            const uint8_t *src = tex->host_pixels + src_off;
            for (uint32_t x = 0; x < tex->width; x += 2u) {
                uint8_t b0 = src[x * 2u + 0u];
                uint8_t b1 = src[x * 2u + 1u];
                uint8_t b2 = (x + 1u < tex->width) ? src[x * 2u + 2u] : b0;
                uint8_t b3 = (x + 1u < tex->width) ? src[x * 2u + 3u] : b1;
                uint8_t g0 = is_bgrg ? b1 : b0;
                uint8_t r  = is_bgrg ? b0 : b1;
                uint8_t b  = is_bgrg ? b2 : b3;
                uint8_t g1 = is_bgrg ? b3 : b2;
                dst[x * 4u + 0u] = r;
                dst[x * 4u + 1u] = g0;
                dst[x * 4u + 2u] = b;
                dst[x * 4u + 3u] = 255u;
                if (x + 1u < tex->width) {
                    dst[(x + 1u) * 4u + 0u] = r;
                    dst[(x + 1u) * 4u + 1u] = g1;
                    dst[(x + 1u) * 4u + 2u] = b;
                    dst[(x + 1u) * 4u + 3u] = 255u;
                }
            }
        }
    } else {
        uint32_t dst_stride = bx * bbytes;
        uint32_t src_stride = tex->bytes_per_row ? tex->bytes_per_row : dst_stride;
        uint32_t copy_w = dst_stride < src_stride ? dst_stride : src_stride;
        if (src_stride == dst_stride && (!tex->host_pixels_size || up_bytes <= tex->host_pixels_size)) {
            memcpy(mapped, tex->host_pixels, (size_t)up_bytes);
        } else {
            for (uint32_t y = 0; y < by; ++y) {
                uint64_t src_off = (uint64_t)y * src_stride;
                if (tex->host_pixels_size && src_off + copy_w > tex->host_pixels_size) break;
                memcpy((uint8_t *)mapped + (uint64_t)y * dst_stride,
                       tex->host_pixels + src_off, copy_w);
            }
        }
    }
    vk_transition_image(c, cb, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy bic = {
        .imageSubresource = {tex->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {tex->width, tex->height, 1},
    };
    c->cmd_copy_buf_to_img(cb, stage_buf, tex->img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    vk_transition_image(c, cb, tex, target_layout);
    return 1;
}

static uint32_t vk_upload_iosurface_textures(VkGpuCtx *c, const KernelGpuContext *gctx, VkCommandBuffer cb,
                                             const void *cmd, size_t len, const VkGpuTexture *skip_rt) {
    if (!c || !gctx || !cb || !cmd || !c->map_mem || !c->unmap_mem || !c->cmd_barrier || !c->cmd_copy_buf_to_img)
        return 0;
    // Pass 1: identify any textures written as fragment STORAGE_IMAGE (e.g. inplace_copy_lph)
    // so they are transitioned to VK_IMAGE_LAYOUT_GENERAL before the first RenderPass.
    uint32_t general_handles[64];
    uint32_t general_n = 0;
    if (c->has_any_fs_simg) {
        uint32_t ftex_h[VMIA_VK_MAX_TEXTURES] = {0};
        const VkGpuPipeline *scan_pso = NULL;
        const uint8_t *sp = (const uint8_t *)cmd;
        const uint8_t *send = sp + len;
        while (sp + sizeof(VmiaGpuCmdHeader) <= send && general_n < 64) {
            VmiaGpuCmdHeader sh;
            memcpy(&sh, sp, sizeof(sh));
            if (sh.size < sizeof(VmiaGpuCmdHeader) || sh.size > (size_t)(send - sp)) break;
            if (sh.op == VMIA_GPU_CMD_SET_RENDER_PIPELINE && sh.size >= sizeof(VmiaGpuCmdHandle)) {
                VmiaGpuCmdHandle h;
                memcpy(&h, sp, sizeof(h));
                scan_pso = (const VkGpuPipeline *)kernel_gpu_lookup(gctx, h.handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
            } else if (sh.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE && sh.size >= sizeof(VmiaGpuCmdBindSlot)) {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, sp, sizeof(bs));
                if (bs.index < VMIA_VK_MAX_TEXTURES) ftex_h[bs.index] = bs.handle;
            } else if ((sh.op == VMIA_GPU_CMD_DRAW_PRIMITIVES || sh.op == VMIA_GPU_CMD_DRAW_INDEXED) &&
                       scan_pso && scan_pso->fs_simg_mask) {
                for (uint32_t s = 0; s < VMIA_VK_MAX_STORAGE_IMAGES; ++s) {
                    if ((scan_pso->fs_simg_mask & (1u << s)) && ftex_h[s]) {
                        int dup = 0;
                        for (uint32_t j = 0; j < general_n; ++j)
                            if (general_handles[j] == ftex_h[s]) { dup = 1; break; }
                        if (!dup && general_n < 64) general_handles[general_n++] = ftex_h[s];
                    }
                }
            }
            sp += sh.size;
        }
    }
    uint32_t synced_handles[128];
    uint32_t synced_n = 0;
    const uint8_t *p = (const uint8_t *)cmd;
    const uint8_t *end = p + len;
    while (p + sizeof(VmiaGpuCmdHeader) <= end && synced_n < 128) {
        VmiaGpuCmdHeader hdr;
        memcpy(&hdr, p, sizeof(hdr));
        if (hdr.size < sizeof(VmiaGpuCmdHeader) || hdr.size > (size_t)(end - p)) break;
        if (((hdr.op == VMIA_GPU_CMD_SET_VERTEX_TEXTURE || hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE ||
              hdr.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE) && hdr.size >= sizeof(VmiaGpuCmdBindSlot)) ||
            (hdr.op == VMIA_GPU_CMD_USE_RESOURCE && hdr.size >= sizeof(VmiaGpuCmdUseResource))) {
            uint32_t thandle = 0u;
            int force_gen = 0;
            if (hdr.op == VMIA_GPU_CMD_USE_RESOURCE) {
                VmiaGpuCmdUseResource ur;
                memcpy(&ur, p, sizeof(ur));
                if (ur.resource_kind != VMIA_GPU_OBJ_TEXTURE) { p += hdr.size; continue; }
                thandle = ur.resource;
                if (ur.usage & 2u) force_gen = 1; // MTLResourceUsageWrite
            } else {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, p, sizeof(bs));
                thandle = bs.handle;
            }
            int seen = 0;
            for (uint32_t i = 0; i < synced_n; ++i)
                if (synced_handles[i] == thandle) { seen = 1; break; }
            if (!seen) {
                VkGpuTexture *tex = (VkGpuTexture *)kernel_gpu_lookup(gctx, thandle, VMIA_GPU_OBJ_TEXTURE);
                if (tex && tex != skip_rt && tex->img) {
                    int want_general = force_gen;
                    for (uint32_t gi = 0; gi < general_n; ++gi) {
                        if (general_handles[gi] == thandle) { want_general = 1; break; }
                    }
                    uint32_t target_layout = want_general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    VkGpuTexture *up = (tex->is_view && tex->parent_tex) ? (VkGpuTexture *)tex->parent_tex : tex;
                    if (up != skip_rt && !up->rt_initialized && !up->is_view && up->sample_count <= 1u &&
                        up->host_pixels && up->width > 0 && up->height > 0) {
                        int is_planar = (vk_is_planar_mtl_format(up->pixel_format) && up->plane_count >= 2u);
                        uint32_t bpp = up->bpp ? up->bpp : 4u;
                        uint32_t dst_stride = up->width * bpp;
                        uint32_t src_stride = up->bytes_per_row ? up->bytes_per_row : dst_stride;
                        int need_upload = 1;
                        uint64_t cur_hash = 0;
                        if (up->has_uploaded && c->frame_gen && up->uploaded_frame_gen == c->frame_gen) {
                            need_upload = 0;
                        } else if (!is_planar) {
                            cur_hash = vk_hash_host_pixels(up->host_pixels, up->width, up->height,
                                                           bpp, src_stride, up->host_pixels_size);
                            if (up->has_uploaded && cur_hash == up->uploaded_hash) {
                                up->uploaded_frame_gen = c->frame_gen;
                                need_upload = 0;
                            }
                        } else {
                            const VmiaGpuSurfacePlane *p0 = &up->planes[0];
                            const VmiaGpuSurfacePlane *p1 = &up->planes[1];
                            uint32_t pf = up->surface_pixel_format;
                            int is_16bit = (p0->bytes_per_element >= 2u ||
                                            pf == 0x78343230u || pf == 0x78663230u ||
                                            pf == 0x78343232u || pf == 0x78663232u ||
                                            pf == 0x78343434u || pf == 0x78663434u ||
                                            pf == 0x70343230u);
                            uint32_t bpe0 = is_16bit ? 2u : 1u;
                            uint32_t bpe1 = is_16bit ? 4u : 2u;
                            uint32_t bpr0 = p0->bytes_per_row ? p0->bytes_per_row : (up->width * bpe0);
                            uint32_t cw = p1->width ? p1->width : up->width;
                            uint32_t ch = p1->height ? p1->height : up->height;
                            uint32_t bpr1 = p1->bytes_per_row ? p1->bytes_per_row : (cw * bpe1);
                            uint64_t h_p0 = (!up->host_pixels_size || p0->offset < up->host_pixels_size)
                                                ? vk_hash_host_pixels(up->host_pixels + p0->offset, up->width, up->height,
                                                                      bpe0, bpr0,
                                                                      up->host_pixels_size ? (up->host_pixels_size - p0->offset) : 0u)
                                                : 0u;
                            uint64_t h_p1 = (cw > 0u && ch > 0u && (!up->host_pixels_size || p1->offset < up->host_pixels_size))
                                                ? vk_hash_host_pixels(up->host_pixels + p1->offset, cw, ch,
                                                                      bpe1, bpr1,
                                                                      up->host_pixels_size ? (up->host_pixels_size - p1->offset) : 0u)
                                                : 0u;
                            cur_hash = h_p0 ^ (h_p1 * 0x9e3779b97f4a7c15ull + 0xbf58476d1ce4e5b9ull);
                            if (up->has_uploaded && cur_hash == up->uploaded_hash) {
                                up->uploaded_frame_gen = c->frame_gen;
                                need_upload = 0;
                            }
                        }
                        if (!need_upload) {
                            if (want_general) up->rt_initialized = 1;
                            if (vk_tex_layout(up) != target_layout)
                                vk_transition_image(c, cb, up, target_layout);
                            synced_handles[synced_n++] = thandle;
                        } else if (vk_upload_single_iosurface_tex(c, cb, up, target_layout)) {
                            if (want_general) up->rt_initialized = 1;
                            up->uploaded_hash = cur_hash;
                            up->uploaded_frame_gen = c->frame_gen;
                            up->has_uploaded = 1;
                            if (g_vk_trace >= 3) {
                                fprintf(stderr, "[vk-up-ios] h=%u %ux%u mtl=%u vk=%u bpp=%u planes=%u\n",
                                        thandle, up->width, up->height, up->pixel_format, up->vk_format, bpp,
                                        up->plane_count);
                                fflush(stderr);
                            }
                            if (g_vk_trace >= 2 && up->width == 256 && up->height == 1) {
                                const uint16_t *h = (const uint16_t *)up->host_pixels;
                                fprintf(stderr, "[vk-ios-256x1] handle=%u fmt=%u bpp=%u h[0..7]=%04x %04x %04x %04x | %04x %04x %04x %04x h[512..515]=%04x %04x %04x %04x\n",
                                        thandle, up->pixel_format, bpp,
                                        h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7],
                                        h[512], h[513], h[514], h[515]);
                            }
                            synced_handles[synced_n++] = thandle;
                        }
                    } else {
                        VkGpuTexture *ow = (tex->is_view && tex->parent_tex) ? (VkGpuTexture *)tex->parent_tex : tex;
                        uint32_t cur_lay = vk_tex_layout(tex);
                        if (cur_lay == VK_IMAGE_LAYOUT_UNDEFINED && !ow->rt_initialized &&
                            !ow->host_pixels && !ow->upload_pending &&
                            !ow->is_depth && ow->block_w <= 1u && ow->sample_count <= 1u &&
                            c->cmd_clear_color_image) {
                            vk_transition_image(c, cb, tex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                            VkClearValue zero_clr = {.uint32 = {0u, 0u, 0u, 0u}};
                            VkImageSubresourceRange clr_rng = {
                                VK_IMAGE_ASPECT_COLOR_BIT, 0u, ow->mip_levels ? ow->mip_levels : 1u,
                                0u, ow->array_layers ? ow->array_layers : 1u,
                            };
                            c->cmd_clear_color_image(cb, tex->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                     &zero_clr, 1u, &clr_rng);
                            vk_transition_image(c, cb, tex, target_layout);
                            ow->rt_initialized = 1;
                            synced_handles[synced_n++] = thandle;
                        } else {
                            if (want_general) tex->rt_initialized = 1;
                            if (cur_lay != target_layout) {
                                // Pitfall 6: Offscreen RT or storage image -> transition to required layout.
                                vk_transition_image(c, cb, tex, target_layout);
                                synced_handles[synced_n++] = thandle;
                            }
                        }
                    }
                }
            }
        }
        p += hdr.size;
    }
    return synced_n;
}

static VkCommandBuffer vk_begin_submit_cb(VkGpuCtx *c, VkCommandPool sub_pool, int *out_reused) {
    VkCommandBuffer cb = NULL;
    int reused = 0;
    VkFrameSlot *fs = &c->frame_slots[c->frame_slot];
    if (sub_pool == fs->cmd_pool && fs->cb) {
        cb = fs->cb;
        reused = 1;
    } else if (c->alloc_cmd_bufs) {
        VkCommandBufferAllocateInfo cbai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = sub_pool,
            .commandBufferCount = 1,
        };
        if (c->alloc_cmd_bufs(c->device, &cbai, &cb) != VK_SUCCESS) cb = NULL;
    }
    if (cb) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = 0x1, // ONE_TIME_SUBMIT
        };
        if (c->begin_cmd(cb, &bi) != VK_SUCCESS) {
            if (!reused && c->free_cmd_bufs) c->free_cmd_bufs(c->device, sub_pool, 1, &cb);
            return NULL;
        }
    }
    if (out_reused) *out_reused = reused;
    return cb;
}

static void vk_apply_argbuf_stage(VkGpuCtx *c, const KernelGpuContext *gctx,
                                  const VkGpuFunction *fn, uint32_t set,
                                  VkGpuBuffer *const *cur_bs, const uint64_t *cur_boffs,
                                  VkDescriptorBufferInfo *s_bufs, VkDescriptorImageInfo *s_imgs,
                                  VkDescriptorImageInfo *s_simgs, VkDescriptorImageInfo *s_smps,
                                  VkSampler *s_cmp_smps, VkGpuTexture **s_texs,
                                  VkGpuTexture **comp_texs, VkGpuBuffer **readback_bufs, uint32_t *readback_buf_n,
                                  VmiaVkPushConst *pc, int *pc_dirty, int *desc_dirty) {
    if (!c || !gctx || !fn || !fn->has_spv || fn->spv.argbuf_entry_count == 0u) return;
    for (uint32_t i = 0; i < fn->spv.argbuf_entry_count; ++i) {
        const AirSpirvArgBufEntry *ae = &fn->spv.argbuf_entries[i];
        if (ae->kind == AIR_ARG_CONST || ae->argbuf_buf_slot >= VMIA_VK_MAX_BUFFERS) continue;
        VkGpuBuffer *ab = cur_bs[ae->argbuf_buf_slot];
        if (!ab || !ab->host_va) continue;
        uint64_t ab_off = cur_boffs[ae->argbuf_buf_slot];
        if (ab_off + ae->byte_offset + 8ull > ab->length) continue;
        uint64_t rec = 0;
        memcpy(&rec, (const uint8_t *)ab->host_va + ab_off + ae->byte_offset, sizeof(rec));
        uint32_t handle = (uint32_t)(rec & 0xFFFFFFFFu);
        uint32_t boff = (uint32_t)(rec >> 32);
        if (!handle) continue;
        if (ae->kind == AIR_ARG_BUFFER && ae->dst_slot < VMIA_VK_MAX_BUFFERS) {
            VkGpuBuffer *b = (VkGpuBuffer *)kernel_gpu_lookup(gctx, handle, VMIA_GPU_OBJ_BUFFER);
            if (b && b->buf && boff < b->length) {
                vk_sync_buffer_host_to_dev(c, b);
                int rb_dup = 0;
                for (uint32_t ri = 0; ri < *readback_buf_n; ++ri)
                    if (readback_bufs[ri] == b) { rb_dup = 1; break; }
                if (!rb_dup && *readback_buf_n < 64u) readback_bufs[(*readback_buf_n)++] = b;
                uint64_t aligned_off = (uint64_t)boff & ~255ull;
                uint32_t sub_words = (uint32_t)(((uint64_t)boff - aligned_off) >> 2);
                s_bufs[ae->dst_slot] = (VkDescriptorBufferInfo){b->buf, aligned_off, b->length - aligned_off};
                vk_pc_set_sub_words(pc, set, ae->dst_slot, sub_words);
                *pc_dirty = 1;
                *desc_dirty = 1;
            }
        } else if (ae->kind == AIR_ARG_TEXTURE && ae->dst_slot < VMIA_VK_MAX_TEXTURES) {
            VkGpuTexture *t = (VkGpuTexture *)kernel_gpu_lookup(gctx, handle, VMIA_GPU_OBJ_TEXTURE);
            if (t && t->view) {
                uint32_t img_lay = (vk_tex_layout(t) == VK_IMAGE_LAYOUT_GENERAL)
                                       ? VK_IMAGE_LAYOUT_GENERAL
                                       : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                VkImageView sample_v = t->depth_sample_view ? t->depth_sample_view : t->view;
                s_imgs[ae->dst_slot] = (VkDescriptorImageInfo){0, sample_v, img_lay};
                s_texs[ae->dst_slot] = t;
                if (ae->dst_slot < VMIA_VK_MAX_STORAGE_IMAGES && t->has_storage_usage) {
                    s_simgs[ae->dst_slot] = (VkDescriptorImageInfo){
                        0, t->storage_view ? t->storage_view : t->view, VK_IMAGE_LAYOUT_GENERAL
                    };
                    if (comp_texs && ae->is_storage) comp_texs[ae->dst_slot] = t;
                }
                *desc_dirty = 1;
            }
        } else if (ae->kind == AIR_ARG_SAMPLER && ae->dst_slot < VMIA_VK_MAX_SAMPLERS) {
            VkGpuSampler *smp = (VkGpuSampler *)kernel_gpu_lookup(gctx, handle, VMIA_GPU_OBJ_SAMPLER);
            if (smp && smp->sampler) {
                s_smps[ae->dst_slot] = (VkDescriptorImageInfo){smp->sampler, 0, 0};
                s_cmp_smps[ae->dst_slot] = smp->cmp_sampler;
                vk_pc_set_sampler_unnorm(pc, set, ae->dst_slot, !smp->normalized_coords,
                                         smp->base_sci.minFilter == 0u && smp->base_sci.magFilter == 0u);
                *pc_dirty = 1;
                *desc_dirty = 1;
            }
        }
    }
}

static float vk_f16_to_f32(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16;
    uint32_t e = (uint32_t)(h >> 10) & 0x1Fu;
    uint32_t m = (uint32_t)(h & 0x03FFu);
    uint32_t out = 0u;
    if (e == 0u) {
        if (m != 0u) {
            e = 113u;
            while ((m & 0x0400u) == 0u) { m <<= 1; e--; }
            m &= 0x03FFu;
            out = s | (e << 23) | (m << 13);
        } else {
            out = s;
        }
    } else if (e == 31u) {
        out = s | 0x7F800000u | (m << 13);
    } else {
        out = s | ((e + 112u) << 23) | (m << 13);
    }
    float f = 0.0f;
    memcpy(&f, &out, sizeof(f));
    return f;
}

typedef struct {
    float u, v, w;
    uint32_t patch_id;
    uint32_t instance_id;
    uint32_t cp_base_word;
} VkTessVert;

typedef struct {
    VkTessVert *verts;
    uint32_t count;
    uint32_t cap;
} VkTessStream;

static void vk_tess_push_tri(VkTessStream *st,
                             float u0, float v0, float w0,
                             float u1, float v1, float w1,
                             float u2, float v2, float w2,
                             uint32_t pid, uint32_t iid, uint32_t cp_base, int want_ccw) {
    float cross = (u1 - u0) * (v2 - v0) - (v1 - v0) * (u2 - u0);
    if (cross == 0.0f) return;
    if ((want_ccw && cross < 0.0f) || (!want_ccw && cross > 0.0f)) {
        float tu = u1, tv = v1, tw = w1;
        u1 = u2; v1 = v2; w1 = w2;
        u2 = tu; v2 = tv; w2 = tw;
    }
    if (st->count + 3u > st->cap) {
        uint32_t ncap = st->cap ? st->cap * 2u : 1024u;
        while (ncap < st->count + 3u) ncap *= 2u;
        VkTessVert *nv = realloc(st->verts, (size_t)ncap * sizeof(*nv));
        if (!nv) return;
        st->verts = nv;
        st->cap = ncap;
    }
    st->verts[st->count++] = (VkTessVert){u0, v0, w0, pid, iid, cp_base};
    st->verts[st->count++] = (VkTessVert){u1, v1, w1, pid, iid, cp_base};
    st->verts[st->count++] = (VkTessVert){u2, v2, w2, pid, iid, cp_base};
}

static uint32_t vk_tess_partition_pts(float f, uint32_t mode, float *pts) {
    if (f < 1.0f) f = 1.0f;
    if (f > 64.0f) f = 64.0f;
    if (mode == 0u) { // Pow2
        uint32_t n = 1u;
        while (n < 64u && (float)n < f) n <<= 1;
        for (uint32_t i = 0; i <= n; ++i) pts[i] = (float)i / (float)n;
        return n;
    } else if (mode == 1u) { // Integer
        uint32_t n = (uint32_t)f;
        if ((float)n < f) n++;
        if (n < 1u) n = 1u;
        if (n > 64u) n = 64u;
        for (uint32_t i = 0; i <= n; ++i) pts[i] = (float)i / (float)n;
        return n;
    } else if (mode == 2u) { // FractionalOdd
        if (f <= 1.0f) { pts[0] = 0.0f; pts[1] = 1.0f; return 1u; }
        if (f > 63.0f) f = 63.0f;
        uint32_t c = (uint32_t)f;
        if ((float)c < f) c++;
        uint32_t n = (c & 1u) ? c : (c + 1u);
        if (n < 3u) n = 3u;
        if (n > 63u) n = 63u;
        float step = 1.0f / f;
        pts[0] = 0.0f;
        pts[n] = 1.0f;
        uint32_t h = n / 2u;
        for (uint32_t i = 1u; i < h; ++i) {
            float t = (float)i * step;
            pts[i] = t;
            pts[n - i] = 1.0f - t;
        }
        {
            float th = 0.5f - 0.5f * step;
            pts[h] = th;
            pts[n - h] = 1.0f - th;
        }
        return n;
    } else { // FractionalEven
        if (f < 2.0f) f = 2.0f;
        if (f > 64.0f) f = 64.0f;
        uint32_t c = (uint32_t)f;
        if ((float)c < f) c++;
        uint32_t n = (c & 1u) ? (c + 1u) : c;
        if (n < 2u) n = 2u;
        if (n > 64u) n = 64u;
        float step = 1.0f / f;
        pts[0] = 0.0f;
        pts[n] = 1.0f;
        uint32_t h = n / 2u;
        for (uint32_t i = 1u; i < h; ++i) {
            float t = (float)i * step;
            pts[i] = t;
            pts[n - i] = 1.0f - t;
        }
        pts[h] = 0.5f;
        return n;
    }
}

static void vk_tess_stitch_strip(VkTessStream *st,
                                 const float (*outer)[3], uint32_t n_out,
                                 const float (*inner)[3], uint32_t n_in,
                                 uint32_t pid, uint32_t iid, uint32_t cp_base, int want_ccw) {
    uint32_t i = 0u, j = 0u;
    while (i < n_out || j < n_in) {
        int adv_out = 0;
        if (j == n_in) adv_out = 1;
        else if (i == n_out) adv_out = 0;
        else adv_out = ((uint64_t)(i * 2u + 1u) * (uint64_t)n_in <= (uint64_t)(j * 2u + 1u) * (uint64_t)n_out);
        if (adv_out) {
            vk_tess_push_tri(st,
                             outer[i][0], outer[i][1], outer[i][2],
                             outer[i + 1u][0], outer[i + 1u][1], outer[i + 1u][2],
                             inner[j][0], inner[j][1], inner[j][2],
                             pid, iid, cp_base, want_ccw);
            i++;
        } else {
            vk_tess_push_tri(st,
                             outer[i][0], outer[i][1], outer[i][2],
                             inner[j + 1u][0], inner[j + 1u][1], inner[j + 1u][2],
                             inner[j][0], inner[j][1], inner[j][2],
                             pid, iid, cp_base, want_ccw);
            j++;
        }
    }
}

static void vk_tess_emit_quad(VkTessStream *st, const float edge[4], const float inside[2],
                              uint32_t partition_mode, uint32_t pid, uint32_t iid, uint32_t cp_base, int want_ccw) {
    float ep[4][65], iu[65], iv[65];
    uint32_t ne[4];
    for (uint32_t k = 0; k < 4u; ++k) ne[k] = vk_tess_partition_pts(edge[k], partition_mode, ep[k]);
    uint32_t nu = vk_tess_partition_pts(inside[0], partition_mode, iu);
    uint32_t nv = vk_tess_partition_pts(inside[1], partition_mode, iv);
    if (ne[0] == 1u && ne[1] == 1u && ne[2] == 1u && ne[3] == 1u && nu == 1u && nv == 1u) {
        vk_tess_push_tri(st, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, pid, iid, cp_base, want_ccw);
        vk_tess_push_tri(st, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, pid, iid, cp_base, want_ccw);
        return;
    }
    if (nu < 2u) { iu[0] = 0.0f; iu[1] = 0.5f; iu[2] = 1.0f; nu = 2u; }
    if (nv < 2u) { iv[0] = 0.0f; iv[1] = 0.5f; iv[2] = 1.0f; nv = 2u; }
    for (uint32_t y = 1u; y + 1u < nv; ++y) {
        for (uint32_t x = 1u; x + 1u < nu; ++x) {
            float u0 = iu[x], u1 = iu[x + 1u], v0 = iv[y], v1 = iv[y + 1u];
            if ((x < nu / 2u) == (y < nv / 2u)) {
                vk_tess_push_tri(st, u0, v0, 0.0f, u1, v0, 0.0f, u1, v1, 0.0f, pid, iid, cp_base, want_ccw);
                vk_tess_push_tri(st, u0, v0, 0.0f, u1, v1, 0.0f, u0, v1, 0.0f, pid, iid, cp_base, want_ccw);
            } else {
                vk_tess_push_tri(st, u0, v0, 0.0f, u1, v0, 0.0f, u0, v1, 0.0f, pid, iid, cp_base, want_ccw);
                vk_tess_push_tri(st, u1, v0, 0.0f, u1, v1, 0.0f, u0, v1, 0.0f, pid, iid, cp_base, want_ccw);
            }
        }
    }
    float out_p[65][3], in_p[65][3];
    for (uint32_t i = 0; i <= ne[0]; ++i) { out_p[i][0] = 0.0f; out_p[i][1] = ep[0][i]; out_p[i][2] = 0.0f; }
    for (uint32_t j = 0; j <= nv - 2u; ++j) { in_p[j][0] = iu[1]; in_p[j][1] = iv[j + 1u]; in_p[j][2] = 0.0f; }
    vk_tess_stitch_strip(st, out_p, ne[0], in_p, nv - 2u, pid, iid, cp_base, want_ccw);
    for (uint32_t i = 0; i <= ne[1]; ++i) { out_p[i][0] = ep[1][i]; out_p[i][1] = 0.0f; out_p[i][2] = 0.0f; }
    for (uint32_t j = 0; j <= nu - 2u; ++j) { in_p[j][0] = iu[j + 1u]; in_p[j][1] = iv[1]; in_p[j][2] = 0.0f; }
    vk_tess_stitch_strip(st, out_p, ne[1], in_p, nu - 2u, pid, iid, cp_base, want_ccw);
    for (uint32_t i = 0; i <= ne[2]; ++i) { out_p[i][0] = 1.0f; out_p[i][1] = ep[2][i]; out_p[i][2] = 0.0f; }
    for (uint32_t j = 0; j <= nv - 2u; ++j) { in_p[j][0] = iu[nu - 1u]; in_p[j][1] = iv[j + 1u]; in_p[j][2] = 0.0f; }
    vk_tess_stitch_strip(st, out_p, ne[2], in_p, nv - 2u, pid, iid, cp_base, want_ccw);
    for (uint32_t i = 0; i <= ne[3]; ++i) { out_p[i][0] = ep[3][i]; out_p[i][1] = 1.0f; out_p[i][2] = 0.0f; }
    for (uint32_t j = 0; j <= nu - 2u; ++j) { in_p[j][0] = iu[j + 1u]; in_p[j][1] = iv[nv - 1u]; in_p[j][2] = 0.0f; }
    vk_tess_stitch_strip(st, out_p, ne[3], in_p, nu - 2u, pid, iid, cp_base, want_ccw);
}

static void vk_tess_tri_ring_pt(float r, float t, uint32_t side, float out[3]) {
    float c[3][3] = {
        {1.0f - (2.0f / 3.0f) * r, r / 3.0f, r / 3.0f},
        {r / 3.0f, 1.0f - (2.0f / 3.0f) * r, r / 3.0f},
        {r / 3.0f, r / 3.0f, 1.0f - (2.0f / 3.0f) * r},
    };
    uint32_t a = (side == 0u) ? 1u : ((side == 1u) ? 2u : 0u);
    uint32_t b = (side == 0u) ? 2u : ((side == 1u) ? 0u : 1u);
    for (uint32_t k = 0; k < 3u; ++k) out[k] = c[a][k] * (1.0f - t) + c[b][k] * t;
}

static void vk_tess_emit_tri(VkTessStream *st, const float edge[3], float inside,
                             uint32_t partition_mode, uint32_t pid, uint32_t iid, uint32_t cp_base, int want_ccw) {
    float ep[3][65], ip[65];
    uint32_t ne[3];
    for (uint32_t k = 0; k < 3u; ++k) ne[k] = vk_tess_partition_pts(edge[k], partition_mode, ep[k]);
    uint32_t ni = vk_tess_partition_pts(inside, partition_mode, ip);
    if (ne[0] == 1u && ne[1] == 1u && ne[2] == 1u && ni == 1u) {
        vk_tess_push_tri(st, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, pid, iid, cp_base, want_ccw);
        return;
    }
    if (ni < 2u) ni = 2u;
    uint32_t n_rings = ni / 2u;
    for (uint32_t r = 0u; r < n_rings; ++r) {
        float r_out = (float)r / (float)n_rings;
        float r_in = (float)(r + 1u) / (float)n_rings;
        if (ni & 1u) {
            float scale = (float)(ni - 1u) / (float)ni;
            r_out *= scale;
            r_in *= scale;
        }
        uint32_t seg_in = (ni > 2u * (r + 1u)) ? (ni - 2u * (r + 1u)) : 0u;
        float out_p[65][3], in_p[65][3];
        for (uint32_t s = 0u; s < 3u; ++s) {
            uint32_t seg_out = (r == 0u) ? ne[s] : (ni - 2u * r);
            for (uint32_t i = 0u; i <= seg_out; ++i) {
                float t = (r == 0u) ? ep[s][i] : ((float)i / (float)seg_out);
                vk_tess_tri_ring_pt(r_out, t, s, out_p[i]);
            }
            if (seg_in == 0u) {
                in_p[0][0] = 1.0f / 3.0f; in_p[0][1] = 1.0f / 3.0f; in_p[0][2] = 1.0f / 3.0f;
            } else {
                for (uint32_t j = 0u; j <= seg_in; ++j) {
                    vk_tess_tri_ring_pt(r_in, (float)j / (float)seg_in, s, in_p[j]);
                }
            }
            vk_tess_stitch_strip(st, out_p, seg_out, in_p, seg_in, pid, iid, cp_base, want_ccw);
        }
    }
    if (ni & 1u) {
        float r_inner = (float)(ni - 1u) / (float)ni;
        float p0[3], p1[3], p2[3];
        vk_tess_tri_ring_pt(r_inner, 0.0f, 2u, p0);
        vk_tess_tri_ring_pt(r_inner, 0.0f, 0u, p1);
        vk_tess_tri_ring_pt(r_inner, 0.0f, 1u, p2);
        vk_tess_push_tri(st, p0[0], p0[1], p0[2], p1[0], p1[1], p1[2], p2[0], p2[1], p2[2], pid, iid, cp_base, want_ccw);
    }
}

static void vk_tess_decode_attr(const uint8_t *src, uint32_t fmt, uint32_t dst[4]) {
    dst[0] = dst[1] = dst[2] = dst[3] = 0u;
    float f[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    switch (fmt) {
    case 28u: memcpy(&f[0], src, 4); memcpy(dst, f, 16); return; // Float
    case 29u: memcpy(f, src, 8); memcpy(dst, f, 16); return;     // Float2
    case 30u: memcpy(f, src, 12); memcpy(dst, f, 16); return;    // Float3
    case 31u: memcpy(f, src, 16); memcpy(dst, f, 16); return;    // Float4
    case 53u: {
        uint16_t h0 = 0u; memcpy(&h0, src, 2);
        f[0] = vk_f16_to_f32(h0); memcpy(dst, f, 16); return;    // Half
    }
    case 25u: { // Half2
        uint16_t h[2]; memcpy(h, src, 4);
        f[0] = vk_f16_to_f32(h[0]); f[1] = vk_f16_to_f32(h[1]);
        memcpy(dst, f, 16); return;
    }
    case 26u: { // Half3
        uint16_t h[3]; memcpy(h, src, 6);
        f[0] = vk_f16_to_f32(h[0]); f[1] = vk_f16_to_f32(h[1]); f[2] = vk_f16_to_f32(h[2]);
        memcpy(dst, f, 16); return;
    }
    case 27u: { // Half4
        uint16_t h[4]; memcpy(h, src, 8);
        for (int k = 0; k < 4; ++k) f[k] = vk_f16_to_f32(h[k]);
        memcpy(dst, f, 16); return;
    }
    case 7u: // UChar2Normalized
        for (int k = 0; k < 2; ++k) f[k] = (float)src[k] / 255.0f;
        memcpy(dst, f, 16); return;
    case 8u: // UChar3Normalized
        for (int k = 0; k < 3; ++k) f[k] = (float)src[k] / 255.0f;
        memcpy(dst, f, 16); return;
    case 9u: // UChar4Normalized
        for (int k = 0; k < 4; ++k) f[k] = (float)src[k] / 255.0f;
        memcpy(dst, f, 16); return;
    case 10u: // Char2Normalized
        for (int k = 0; k < 2; ++k) { float v = (float)(int8_t)src[k] / 127.0f; f[k] = v < -1.0f ? -1.0f : v; }
        memcpy(dst, f, 16); return;
    case 11u: // Char3Normalized
        for (int k = 0; k < 3; ++k) { float v = (float)(int8_t)src[k] / 127.0f; f[k] = v < -1.0f ? -1.0f : v; }
        memcpy(dst, f, 16); return;
    case 12u: // Char4Normalized
        for (int k = 0; k < 4; ++k) { float v = (float)(int8_t)src[k] / 127.0f; f[k] = v < -1.0f ? -1.0f : v; }
        memcpy(dst, f, 16); return;
    case 13u: { uint16_t u[2]; memcpy(u, src, 4); dst[0] = u[0]; dst[1] = u[1]; return; } // UShort2
    case 14u: { uint16_t u[3]; memcpy(u, src, 6); dst[0] = u[0]; dst[1] = u[1]; dst[2] = u[2]; return; } // UShort3
    case 15u: { uint16_t u[4]; memcpy(u, src, 8); for (int k = 0; k < 4; ++k) dst[k] = u[k]; return; } // UShort4
    case 16u: { int16_t s[2]; memcpy(s, src, 4); dst[0] = (uint32_t)(int32_t)s[0]; dst[1] = (uint32_t)(int32_t)s[1]; return; } // Short2
    case 17u: { int16_t s[3]; memcpy(s, src, 6); for (int k = 0; k < 3; ++k) dst[k] = (uint32_t)(int32_t)s[k]; return; } // Short3
    case 18u: { int16_t s[4]; memcpy(s, src, 8); for (int k = 0; k < 4; ++k) dst[k] = (uint32_t)(int32_t)s[k]; return; } // Short4
    case 45u: dst[0] = src[0]; return; // UChar
    case 46u: dst[0] = (uint32_t)(int32_t)(int8_t)src[0]; return; // Char
    case 47u: f[0] = (float)src[0] / 255.0f; memcpy(dst, f, 16); return; // UCharNormalized
    case 48u: { float v = (float)(int8_t)src[0] / 127.0f; f[0] = v < -1.0f ? -1.0f : v; memcpy(dst, f, 16); return; } // CharNormalized
    case 49u: { uint16_t u0 = 0u; memcpy(&u0, src, 2); dst[0] = u0; return; } // UShort
    case 50u: { int16_t s0 = 0; memcpy(&s0, src, 2); dst[0] = (uint32_t)(int32_t)s0; return; } // Short
    case 51u: { uint16_t u0 = 0u; memcpy(&u0, src, 2); f[0] = (float)u0 / 65535.0f; memcpy(dst, f, 16); return; } // UShortNormalized
    case 52u: { int16_t s0 = 0; memcpy(&s0, src, 2); float v = (float)s0 / 32767.0f; f[0] = v < -1.0f ? -1.0f : v; memcpy(dst, f, 16); return; } // ShortNormalized
    case 40u: { // Int1010102Normalized (X[9:0], Y[19:10], Z[29:20], W[31:30])
        uint32_t pk = 0u; memcpy(&pk, src, 4);
        int32_t sx = (int32_t)(pk << 22) >> 22;
        int32_t sy = (int32_t)(pk << 12) >> 22;
        int32_t sz = (int32_t)(pk << 2) >> 22;
        int32_t sw = (int32_t)pk >> 30;
        f[0] = (float)sx / 511.0f; if (f[0] < -1.0f) f[0] = -1.0f;
        f[1] = (float)sy / 511.0f; if (f[1] < -1.0f) f[1] = -1.0f;
        f[2] = (float)sz / 511.0f; if (f[2] < -1.0f) f[2] = -1.0f;
        f[3] = (float)sw; if (f[3] < -1.0f) f[3] = -1.0f;
        memcpy(dst, f, 16); return;
    }
    case 41u: { // UInt1010102Normalized (X[9:0], Y[19:10], Z[29:20], W[31:30])
        uint32_t pk = 0u; memcpy(&pk, src, 4);
        f[0] = (float)(pk & 1023u) / 1023.0f;
        f[1] = (float)((pk >> 10) & 1023u) / 1023.0f;
        f[2] = (float)((pk >> 20) & 1023u) / 1023.0f;
        f[3] = (float)((pk >> 30) & 3u) / 3.0f;
        memcpy(dst, f, 16); return;
    }
    case 42u: // UChar4Normalized_BGRA
        f[0] = (float)src[2] / 255.0f; f[1] = (float)src[1] / 255.0f;
        f[2] = (float)src[0] / 255.0f; f[3] = (float)src[3] / 255.0f;
        memcpy(dst, f, 16); return;
    case 19u: { // UShort2Normalized
        uint16_t u[2]; memcpy(u, src, 4);
        f[0] = (float)u[0] / 65535.0f; f[1] = (float)u[1] / 65535.0f;
        memcpy(dst, f, 16); return;
    }
    case 21u: { // UShort4Normalized
        uint16_t u[4]; memcpy(u, src, 8);
        for (int k = 0; k < 4; ++k) f[k] = (float)u[k] / 65535.0f;
        memcpy(dst, f, 16); return;
    }
    case 22u: { // Short2Normalized
        int16_t s[2]; memcpy(s, src, 4);
        for (int k = 0; k < 2; ++k) {
            float v = (float)s[k] / 32767.0f;
            f[k] = v < -1.0f ? -1.0f : v;
        }
        memcpy(dst, f, 16); return;
    }
    case 24u: { // Short4Normalized
        int16_t s[4]; memcpy(s, src, 8);
        for (int k = 0; k < 4; ++k) {
            float v = (float)s[k] / 32767.0f;
            f[k] = v < -1.0f ? -1.0f : v;
        }
        memcpy(dst, f, 16); return;
    }
    case 3u: // UChar4
        for (int k = 0; k < 4; ++k) dst[k] = src[k];
        return;
    case 32u: case 36u: memcpy(&dst[0], src, 4); return;
    case 33u: case 37u: memcpy(dst, src, 8); return;
    case 34u: case 38u: memcpy(dst, src, 12); return;
    case 35u: case 39u: memcpy(dst, src, 16); return;
    default:
        memcpy(f, src, 16); memcpy(dst, f, 16); return;
    }
}

static int vk_submit(void *ctx, const KernelGpuContext *gctx, const void *cmd, size_t len, uint64_t *fence) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    int vk_rendered = 0;
    int64_t t_start = g_vk_perf ? vk_now_ns() : 0;
    if (g_vk_perf) { g_vk_perf_h2d_ns = 0; g_vk_perf_ios_ns = 0; g_vk_perf_desc_ns = 0; g_vk_perf_h2d_bytes = 0; g_vk_perf_desc_nw = 0; }
    vk_ctx_lock(c);
    if (c) ++c->submit_seq;
    VkCommandPool sub_pool = (c && c->frame_slots[c->frame_slot].cmd_pool)
                                 ? c->frame_slots[c->frame_slot].cmd_pool
                                 : (c ? c->cmd_pool : 0);
    // Execute bound real Vulkan Graphics RenderPasses & Compute dispatches on the host VkQueue.
    if (c && c->device && c->queue && sub_pool && c->alloc_cmd_bufs && c->begin_cmd && c->end_cmd &&
        c->cmd_bind_pipeline && c->queue_submit && c->queue_wait_idle && cmd && len >= sizeof(VmiaGpuCmdHeader)) {
        const uint8_t *p = (const uint8_t *)cmd;
        const uint8_t *end = p + len;
        VkPipeline cur_comp = 0;
        VkGpuPipeline *cur_comp_pso = NULL;
        VkPipeline cur_gfx = 0;
        VkGpuPipeline *cur_pso = NULL;
        VkGpuDepthStencil *cur_ds = NULL;
        uint32_t cur_cull = 0u, cur_front = 0u, cur_fill = 0u, cur_depth_clamp = 0u;
        uint32_t cur_stencil_front = 0u, cur_stencil_back = 0u;
        VkGpuBuffer *cur_vis_buf = NULL;
        struct { uint32_t qidx; uint32_t mode; uint64_t offset; } occ_recs[256];
        uint32_t occ_count = 0;
        int occ_active = 0;
        uint32_t occ_cur_qidx = 0;
        struct { VkGpuBuffer *buf; uint64_t offset; } occ_bool_fixups[256];
        uint32_t occ_bool_fixup_n = 0;
        VkGpuBuffer *blit_out_bufs[16] = {0};
        uint32_t blit_out_n = 0;
        struct { void *obj; uint64_t value; } sig_evs[32];
        uint32_t sig_ev_n = 0;
        VkGpuBuffer *cur_vbs[32] = {0};
        VkBuffer cur_vb_h[32] = {0};
        VkDeviceSize cur_vb_offs[32] = {0};
        int vb_remapped_dirty = 0;
        VkGpuBuffer *cur_fbs[VMIA_VK_MAX_BUFFERS] = {0};
        VkGpuBuffer *cur_cbs[VMIA_VK_MAX_BUFFERS] = {0};
        uint64_t cur_stage_boffs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_BUFFERS] = {{0}};
        VkGpuBuffer *readback_bufs[64] = {0};
        uint32_t readback_buf_n = 0;
        VkGpuTexture *cur_comp_texs[VMIA_VK_MAX_STORAGE_IMAGES] = {0};
        VkGpuTexture *cur_rt = NULL;
    VkGpuTexture *cur_dt = NULL;
        VkGpuTexture *cur_resolve_rt = NULL;
        VkGpuTexture *cur_resolve_rts[8] = {0};
        uint32_t cur_resolve_lvs[8] = {0};
        uint32_t cur_resolve_slices[8] = {0};
        VkGpuTexture *readback_rts[64] = {0};
        uint32_t readback_rt_n = 0;
        VkGpuTexture *sampled_texs[64] = {0};
        size_t sampled_last_off[64] = {0};
        uint32_t sampled_tex_n = 0;
        VkGpuTexture *rt_write_texs[64] = {0};
        size_t rt_write_last_off[64] = {0};
        uint32_t rt_write_n = 0;
        int cur_rt_elided = 0;
        if (gctx && g_vk_trace < 2) {
            const uint8_t *sp = (const uint8_t *)cmd;
            const uint8_t *send = sp + len;
            while (sp + sizeof(VmiaGpuCmdHeader) <= send) {
                VmiaGpuCmdHeader sh;
                memcpy(&sh, sp, sizeof(sh));
                if (sh.size < sizeof(VmiaGpuCmdHeader) || sh.size > (size_t)(send - sp)) break;
                size_t cur_off = (size_t)(sp - (const uint8_t *)cmd);
                if ((sh.op == VMIA_GPU_CMD_SET_VERTEX_TEXTURE || sh.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE ||
                     sh.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE) && sh.size >= sizeof(VmiaGpuCmdBindSlot)) {
                    VmiaGpuCmdBindSlot bs;
                    memcpy(&bs, sp, sizeof(bs));
                    VkGpuTexture *st = (VkGpuTexture *)kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                    if (st) {
                        int found = 0;
                        for (uint32_t si = 0; si < sampled_tex_n; ++si) {
                            if (sampled_texs[si] == st) {
                                sampled_last_off[si] = cur_off;
                                found = 1;
                                break;
                            }
                        }
                        if (!found && sampled_tex_n < 64u) {
                            sampled_texs[sampled_tex_n] = st;
                            sampled_last_off[sampled_tex_n] = cur_off;
                            sampled_tex_n++;
                        }
                    }
                } else if (sh.op == VMIA_GPU_CMD_BEGIN_RENDER_PASS && sh.size >= sizeof(VmiaGpuCmdBeginRenderPass)) {
                    VmiaGpuCmdBeginRenderPass srp;
                    memcpy(&srp, sp, sizeof(srp));
                    uint32_t nc = srp.color_count < 8u ? srp.color_count : 8u;
                    for (uint32_t ci = 0; ci < nc; ++ci) {
                        uint32_t hs[2] = {srp.colors[ci].texture, srp.colors[ci].resolve_texture};
                        for (int hi = 0; hi < 2; ++hi) {
                            if (!hs[hi]) continue;
                            VkGpuTexture *wt = (VkGpuTexture *)kernel_gpu_lookup(gctx, hs[hi], VMIA_GPU_OBJ_TEXTURE);
                            if (!wt) continue;
                            int found = 0;
                            for (uint32_t wi = 0; wi < rt_write_n; ++wi) {
                                if (rt_write_texs[wi] == wt) {
                                    rt_write_last_off[wi] = cur_off;
                                    found = 1;
                                    break;
                                }
                            }
                            if (!found && rt_write_n < 64u) {
                                rt_write_texs[rt_write_n] = wt;
                                rt_write_last_off[rt_write_n] = cur_off;
                                rt_write_n++;
                            }
                        }
                    }
                }
                sp += sh.size;
            }
        }
        VkGpuTexture *cur_rts[8] = {0};
        VkGpuTexture *trace_rts[8] = {0};
        uint32_t trace_rt_n = 0;
        uint32_t cur_natt = 0;
        VkFramebuffer *tmp_fbs = NULL;
        uint32_t tmp_fb_count = 0;
        uint32_t tmp_fb_cap = 0;
        VkImageView *tmp_views = NULL;
        uint32_t tmp_view_count = 0;
        uint32_t tmp_view_cap = 0;
        VkImage *tmp_imgs = NULL;
        VkDeviceMemory *tmp_mems = NULL;
        uint32_t tmp_img_count = 0;
        uint32_t tmp_img_cap = 0;
        VkRenderPass cur_rp = 0;
        uint32_t cur_rp_has_resolve = 0;
        uint32_t cur_rp_force_1x = 0;
        int in_rp = 0;
        uint32_t rp_draw_count = 0;
        uint32_t rp_load_action = 0;
        VkViewport cur_vps[16];
        uint32_t cur_vp_count = 0;
        VkRect2D cur_scissors[16];
        uint32_t cur_scissor_count = 0;
        uint32_t cur_amp_count = 1u;
        uint32_t cur_amp_vp_idx[4] = {0, 0, 0, 0};
        uint32_t cur_amp_rt_idx[4] = {0, 0, 0, 0};
        int rp_mega_scaled = 0;
        uint32_t rp_mega_w = 0, rp_mega_h = 0;
        int desc_dirty[VMIA_VK_SET_COUNT] = {1, 1, 1};
        uint32_t ds_cursor[VMIA_VK_SET_COUNT] = {0, 0, 0};
        uint32_t inline_page_idx = 0;
        uint32_t inline_cursor = 0;
        uint32_t stat_draws = 0, stat_indexed = 0, stat_vbytes = 0, stat_fbytes = 0, stat_ftex = 0;
        VmiaVkPushConst pc;
        memset(&pc, 0, sizeof(pc));
        int pc_dirty = 1;
        VkShadowCache *shadow_cache = (g_vk_trace >= 3) ? calloc(1, sizeof(VkShadowCache)) : NULL;

        VkDescriptorBufferInfo stage_bufs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_BUFFERS];
        VkDescriptorImageInfo stage_imgs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_TEXTURES];
        VkGpuTexture *cur_stage_texs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_TEXTURES];
        memset(cur_stage_texs, 0, sizeof(cur_stage_texs));
        VkDescriptorImageInfo stage_simgs[VMIA_VK_SET_COUNT][VMIA_VK_MAX_STORAGE_IMAGES];
        VkDescriptorImageInfo stage_smps[VMIA_VK_SET_COUNT][VMIA_VK_MAX_SAMPLERS];
        VkSampler stage_cmp_smps[VMIA_VK_SET_COUNT][VMIA_VK_MAX_SAMPLERS];
        memset(stage_cmp_smps, 0, sizeof(stage_cmp_smps));
        VkDescriptorImageInfo stage_in_atts[4];
        memset(stage_simgs, 0, sizeof(stage_simgs));
        int ios_uploaded = 0;
        for (uint32_t i = 0; i < 4u; ++i) {
            stage_in_atts[i] = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        }
        for (uint32_t s = 0; s < VMIA_VK_SET_COUNT; ++s) {
            for (uint32_t i = 0; i < VMIA_VK_MAX_BUFFERS; ++i)
                stage_bufs[s][i] = (VkDescriptorBufferInfo){c->dummy_buf, 0, 65536};
            for (uint32_t i = 0; i < VMIA_VK_MAX_TEXTURES; ++i)
                stage_imgs[s][i] = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            for (uint32_t i = 0; i < VMIA_VK_MAX_SAMPLERS; ++i)
                stage_smps[s][i] = (VkDescriptorImageInfo){c->dummy_sampler, 0, 0};
        }
        VkCommandBuffer cb = NULL;
        int cb_reused = 0;
        int iosurface_uploaded = 0;
        if (c->pending_upload_count > 0 && c->cmd_barrier && c->cmd_copy_buf_to_img) {
            cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
            if (cb) vk_record_pending_uploads(c, cb);
        }

        const uint8_t *rp_layer_loop_p = NULL;
        uint32_t rp_layer_cur = 0u, rp_layer_total = 0u;
        VkGpuPipeline *cur_tile_pso = NULL;
        VkFramebuffer rp_resume_fb = 0;
        uint32_t rp_resume_w = 0u, rp_resume_h = 0u, rp_resume_natt = 0u, rp_resume_total_att = 0u;
        uint32_t rp_resume_tile_w = 32u, rp_resume_tile_h = 32u;
        uint32_t rp_resume_fmts[8] = {0};
        uint32_t rp_resume_depth_fmt = 0u, rp_resume_samples = 1u, rp_resume_resolve_mask = 0u;
        VkGpuBuffer *cur_tess_buf = NULL;
        uint64_t cur_tess_off = 0ull;
        uint32_t cur_tess_inst_stride = 0u;
        float cur_tess_scale = 1.0f;
        uint32_t cur_sin_orig[3] = {0u, 0u, 0u};
        uint32_t cur_sin_size[3] = {0u, 0u, 0u};
        int cur_sin_set = 0;
        int cur_comp_ran = 0;
        int cmd_has_patches = -1;
        while (p + sizeof(VmiaGpuCmdHeader) <= end) {
            VmiaGpuCmdHeader hdr;
            memcpy(&hdr, p, sizeof(hdr));
            if (hdr.size < sizeof(VmiaGpuCmdHeader) || hdr.size > (size_t)(end - p)) break;

            if (hdr.op == VMIA_GPU_CMD_BEGIN_RENDER_PASS && hdr.size >= sizeof(VmiaGpuCmdBeginRenderPass) && gctx &&
                c->cmd_begin_rp && c->default_rp) {
                if (cur_comp_ran && cb && !in_rp && cmd_has_patches < 0) {
                    cmd_has_patches = 0;
                    for (const uint8_t *sp = p; sp + sizeof(VmiaGpuCmdHeader) <= end; ) {
                        VmiaGpuCmdHeader sh;
                        memcpy(&sh, sp, sizeof(sh));
                        if (sh.size < sizeof(VmiaGpuCmdHeader) || sh.size > (size_t)(end - sp)) break;
                        if (sh.op == VMIA_GPU_CMD_DRAW_PATCHES || sh.op == VMIA_GPU_CMD_DRAW_INDEXED_PATCHES) {
                            cmd_has_patches = 1;
                            break;
                        }
                        sp += sh.size;
                    }
                }
                if (cur_comp_ran && cmd_has_patches > 0 && cb && !in_rp && c->end_cmd && c->queue_submit && c->queue_wait_idle) {
                    (void)c->end_cmd(cb);
                    vk_desc_batch_flush(c);
                    vk_async_drain(c);
                    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                    (void)c->queue_submit(c->queue, 1, &si, 0);
                    (void)c->queue_wait_idle(c->queue);
                    if (!cb_reused && c->free_cmd_bufs) c->free_cmd_bufs(c->device, sub_pool, 1, &cb);
                    cb = NULL;
                    cb_reused = 0;
                    cur_comp_ran = 0;
                    for (uint32_t s = 0; s < VMIA_VK_SET_COUNT; ++s) desc_dirty[s] = 1;
                    pc_dirty = 1;
                }
                VmiaGpuCmdBeginRenderPass rp;
                memcpy(&rp, p, sizeof(rp));
                if ((rp.color_count > 0 && rp.colors[0].texture) || rp.depth_texture || rp.stencil_texture) {
                    VkGpuTexture *rts[8] = {0};
                    VkGpuTexture *res_rts[8] = {0};
                    uint32_t rp_fmts[8] = {0}, rp_lops[8] = {0};
                    VkClearValue cvs[17];
                    VkImageView views[17];
                    uint32_t natt = 0;
                    uint32_t rcnt = rp.color_count < 8u ? rp.color_count : 8u;
                    uint32_t rp_lvs[8] = {0};
                    uint32_t res_lvs[8] = {0};
                    uint32_t res_slices[8] = {0};
                    uint32_t resolve_mask = 0u;
                    if (rp_layer_total == 0u && rp.render_target_array_length > 1u && rp.render_target_array_length <= 256u) {
                        rp_layer_loop_p = p;
                        rp_layer_cur = 0u;
                        rp_layer_total = rp.render_target_array_length;
                    }
                    uint32_t active_layer = rp_layer_total ? rp_layer_cur : 0u;
                    if (pc.rt_array_layer != active_layer) {
                        pc.rt_array_layer = active_layer;
                        pc_dirty = 1;
                    }
                    uint32_t eff_color_store[8];
                    for (uint32_t ci = 0; ci < 8u; ++ci) eff_color_store[ci] = rp.colors[ci].store_action;
                    uint32_t eff_depth_store = rp.depth_store_action;
                    uint32_t eff_stencil_store = rp.stencil_store_action;
                    {
                        // Look ahead to END_RENDER_PASS for deferred set*StoreAction calls (MTLStoreActionUnknown = 5).
                        const uint8_t *sp = p + hdr.size;
                        while (sp + sizeof(VmiaGpuCmdHeader) <= end) {
                            VmiaGpuCmdHeader sh;
                            memcpy(&sh, sp, sizeof(sh));
                            if (sh.size < sizeof(sh) || sp + sh.size > end) break;
                            if (sh.op == VMIA_GPU_CMD_END_RENDER_PASS || sh.op == VMIA_GPU_CMD_BEGIN_RENDER_PASS) break;
                            if (sh.op == VMIA_GPU_CMD_SET_COLOR_STORE_ACTION && sh.size >= sizeof(VmiaGpuCmdU32Pair)) {
                                VmiaGpuCmdU32Pair sa;
                                memcpy(&sa, sp, sizeof(sa));
                                if (sa.b < 8u) eff_color_store[sa.b] = sa.a;
                            } else if (sh.op == VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION && sh.size >= sizeof(VmiaGpuCmdU32)) {
                                VmiaGpuCmdU32 sa;
                                memcpy(&sa, sp, sizeof(sa));
                                eff_depth_store = sa.value;
                            } else if (sh.op == VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION && sh.size >= sizeof(VmiaGpuCmdU32)) {
                                VmiaGpuCmdU32 sa;
                                memcpy(&sa, sp, sizeof(sa));
                                eff_stencil_store = sa.value;
                            }
                            sp += sh.size;
                        }
                        (void)eff_depth_store;
                        (void)eff_stencil_store;
                    }
                    int has_slice_view = (rp_layer_total > 1u) ? 1 : 0;
                    for (uint32_t ci = 0; ci < rcnt; ++ci) {
                        if (!rp.colors[ci].texture) continue;
                        VkGpuTexture *t = (VkGpuTexture *)kernel_gpu_lookup(gctx, rp.colors[ci].texture, VMIA_GPU_OBJ_TEXTURE);
                        if (!t || !t->view) continue;
                        uint32_t lv = rp.colors[ci].level;
                        uint32_t t_lays = (t->texture_type == 7u)
                                              ? ((t->depth >> lv) ? (t->depth >> lv) : 1u)
                                              : (t->array_layers ? t->array_layers : 1u);
                        uint32_t sl = ((t->texture_type == 7u) ? rp.colors[ci].depth_plane : rp.colors[ci].slice) + active_layer;
                        if (sl >= t_lays) sl = t_lays - 1u;
                        uint32_t tw = t->width >> lv; if (!tw) tw = 1u;
                        uint32_t th = t->height >> lv; if (!th) th = 1u;
                        uint32_t r0w = natt ? (rts[0]->width >> rp_lvs[0]) : tw; if (!r0w) r0w = 1u;
                        uint32_t r0h = natt ? (rts[0]->height >> rp_lvs[0]) : th; if (!r0h) r0h = 1u;
                        if (natt > 0 && (tw != r0w || th != r0h)) continue;
                        VkImageView av = (lv < 16u && t->mip_views[lv]) ? t->mip_views[lv] : t->view;
                        if ((t->array_layers > 1u || t->texture_type == 7u || sl > 0u || (av == t->view && t->has_non_ident_swiz)) && c->create_img_view) {
                            VkImageViewCreateInfo svci = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = t->img,
                                .viewType = 1u, // VK_IMAGE_VIEW_TYPE_2D
                                .format = t->vk_format ? t->vk_format : VK_FORMAT_B8G8R8A8_UNORM,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, lv, 1u, sl, 1u},
                            };
                            VkImageView sv = 0;
                            if (c->create_img_view(c->device, &svci, NULL, &sv) == VK_SUCCESS && sv) {
                                av = sv;
                                has_slice_view = 1;
                                if (tmp_view_count == tmp_view_cap) {
                                    uint32_t ncap = tmp_view_cap ? tmp_view_cap * 2u : 32u;
                                    VkImageView *nv = realloc(tmp_views, (size_t)ncap * sizeof(*nv));
                                    if (nv) { tmp_views = nv; tmp_view_cap = ncap; }
                                }
                                if (tmp_view_count < tmp_view_cap) tmp_views[tmp_view_count++] = sv;
                            }
                        }
                        if (t->sample_count > 1u && rp.colors[ci].resolve_texture &&
                            (eff_color_store[ci] == 2u || eff_color_store[ci] == 3u)) {
                            VkGpuTexture *rtgt = (VkGpuTexture *)kernel_gpu_lookup(gctx, rp.colors[ci].resolve_texture, VMIA_GPU_OBJ_TEXTURE);
                            if (rtgt && rtgt->view && rtgt->sample_count == 1u) {
                                uint32_t rlv = rp.colors[ci].resolve_level;
                                uint32_t rsl = rp.colors[ci].resolve_slice;
                                uint32_t rw = (rtgt->width >> rlv) ? (rtgt->width >> rlv) : 1u;
                                uint32_t rh = (rtgt->height >> rlv) ? (rtgt->height >> rlv) : 1u;
                                uint32_t max_mips = rtgt->mip_levels ? rtgt->mip_levels : 1u;
                                uint32_t max_lays = rtgt->array_layers ? rtgt->array_layers : 1u;
                                if (rw == tw && rh == th && rlv < max_mips && rsl < max_lays) {
                                    res_rts[natt] = rtgt;
                                    res_lvs[natt] = rlv;
                                    res_slices[natt] = rsl;
                                    resolve_mask |= (1u << natt);
                                }
                            }
                        }
                        rts[natt] = t;
                        rp_lvs[natt] = lv;
                        views[natt] = av;
                        rp_fmts[natt] = t->vk_format ? t->vk_format : VK_FORMAT_B8G8R8A8_UNORM;
                        int is_clear = (rp.colors[ci].load_action == 2u);
                        int use_load = (rp.colors[ci].load_action == 1u && t->rt_initialized);
                        rp_lops[natt] = use_load ? 0u : 1u;
                        // When load_action is DontCare(0) or Load(1) on a fresh texture, clearColor is unused
                        // (defaults to Metal's (0,0,0,1) opaque black); clear to transparent (0,0,0,0) instead!
                        if (!is_clear) {
                            cvs[natt] = (VkClearValue){.uint32 = {0u, 0u, 0u, 0u}};
                        } else {
                            uint32_t cf = rp_fmts[natt];
                            int is_uint_fmt = (cf == 13u || cf == 20u || cf == 41u || cf == 68u || cf == 74u ||
                                               cf == 81u || cf == 95u || cf == 98u || cf == 101u || cf == 107u);
                            int is_sint_fmt = (cf == 14u || cf == 21u || cf == 42u || cf == 75u ||
                                               cf == 82u || cf == 96u || cf == 99u || cf == 102u || cf == 108u);
                            if (is_uint_fmt) {
                                cvs[natt] = (VkClearValue){.uint32 = {
                                    (uint32_t)(rp.colors[ci].clear_r >= 0.0 ? rp.colors[ci].clear_r : 0.0),
                                    (uint32_t)(rp.colors[ci].clear_g >= 0.0 ? rp.colors[ci].clear_g : 0.0),
                                    (uint32_t)(rp.colors[ci].clear_b >= 0.0 ? rp.colors[ci].clear_b : 0.0),
                                    (uint32_t)(rp.colors[ci].clear_a >= 0.0 ? rp.colors[ci].clear_a : 0.0),
                                }};
                            } else if (is_sint_fmt) {
                                cvs[natt] = (VkClearValue){.int32 = {
                                    (int32_t)rp.colors[ci].clear_r, (int32_t)rp.colors[ci].clear_g,
                                    (int32_t)rp.colors[ci].clear_b, (int32_t)rp.colors[ci].clear_a,
                                }};
                            } else {
                                cvs[natt] = (VkClearValue){.float32 = {
                                    (float)rp.colors[ci].clear_r, (float)rp.colors[ci].clear_g,
                                    (float)rp.colors[ci].clear_b, (float)rp.colors[ci].clear_a,
                                }};
                            }
                        }
                        natt++;
                    }
                    VkGpuTexture *rt = natt ? rts[0] : NULL;
                    uint32_t rp_samples = (rt && rt->sample_count > 1u) ? rt->sample_count : 1u;
                    uint32_t rt_lv = natt ? rp_lvs[0] : 0u;
                    uint32_t rt_w = rt ? (rt->width >> rt_lv) : 0u; if (rt && !rt_w) rt_w = 1u;
                    uint32_t rt_h = rt ? (rt->height >> rt_lv) : 0u; if (rt && !rt_h) rt_h = 1u;
                    VkFramebuffer rt_fb = rt ? ((rt_lv > 0u) ? ((rt_lv < 16u) ? rt->mip_fbs[rt_lv] : 0)
                                                             : (rt->mip_fbs[0] ? rt->mip_fbs[0] : rt->fb))
                                             : 0;
                    uint32_t rp_force_1x = 0u;
                    if (c->is_apple_gpu && natt == 1u && rp_samples > 1u && resolve_mask == 1u && res_rts[0] &&
                        res_rts[0]->view && res_rts[0]->sample_count == 1u && res_rts[0]->has_color_att_usage &&
                        res_rts[0]->has_input_att_usage) {
                        int rp_has_inatt = 0;
                        const uint8_t *sp = p + hdr.size;
                        while (sp + sizeof(VmiaGpuCmdHeader) <= end) {
                            VmiaGpuCmdHeader shdr;
                            memcpy(&shdr, sp, sizeof(shdr));
                            if (shdr.size < sizeof(shdr) || sp + shdr.size > end) break;
                            if (shdr.op == VMIA_GPU_CMD_END_RENDER_PASS) break;
                            if (shdr.op == VMIA_GPU_CMD_SET_RENDER_PIPELINE && shdr.size >= sizeof(VmiaGpuCmdHandle)) {
                                VmiaGpuCmdHandle sh;
                                memcpy(&sh, sp, sizeof(sh));
                                VkGpuPipeline *spso = (VkGpuPipeline *)kernel_gpu_lookup(gctx, sh.handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
                                if (spso && spso->fs_uses_input_att) {
                                    rp_has_inatt = 1;
                                    break;
                                }
                            }
                            sp += shdr.size;
                        }
                        if (rp_has_inatt) {
                            // On KosmicKrisp/Metal, OpImageRead(SubpassData) inside an MSAA pass cannot
                            // issue a subpass barrier without VK_ERROR_DEVICE_LOST and reads stale/raw
                            // memory without one. Render directly to the 1x resolve target instead.
                            VkGpuTexture *rtgt = res_rts[0];
                            VkImageView rv = rtgt->view;
                            uint32_t rlv = res_lvs[0];
                            uint32_t rsl = res_slices[0];
                            if (rlv == 0u && rsl == 0u && rtgt->array_layers <= 1u && rtgt->mip_levels <= 1u &&
                                rtgt->texture_type != 7u) {
                                rts[0] = rtgt;
                                rp_lvs[0] = 0u;
                                views[0] = rv;
                                rt = rtgt;
                                rt_lv = 0u;
                                rt_fb = rtgt->mip_fbs[0] ? rtgt->mip_fbs[0] : rtgt->fb;
                                rp_samples = 1u;
                                resolve_mask = 0u;
                                res_rts[0] = NULL;
                                rp_force_1x = 1u;
                            }
                        }
                    }
                    uint32_t ds_handle = rp.depth_texture ? rp.depth_texture : rp.stencil_texture;
                    VkGpuTexture *dt = ds_handle
                                           ? (VkGpuTexture *)kernel_gpu_lookup(gctx, ds_handle, VMIA_GPU_OBJ_TEXTURE)
                                           : NULL;
                    if (!rt && dt && dt->view && dt->is_depth) {
                        rp_samples = (dt->sample_count > 1u) ? dt->sample_count : 1u;
                        rt_w = dt->width >> rp.depth_level; if (!rt_w) rt_w = 1u;
                        rt_h = dt->height >> rp.depth_level; if (!rt_h) rt_h = 1u;
                    }
                    int dt_use_1x = 0;
                    if (rp_force_1x && dt && dt->view && dt->is_depth && dt->sample_count > 1u &&
                        (dt->width >> rp.depth_level ? (dt->width >> rp.depth_level) : 1u) == rt_w &&
                        (dt->height >> rp.depth_level ? (dt->height >> rp.depth_level) : 1u) == rt_h) {
                        if (!dt->ds_1x_view && c->create_img && c->get_img_mem_req && c->bind_img_mem && c->create_img_view) {
                            uint32_t dfmt = dt->vk_format ? dt->vk_format : 126u;
                            VkImageCreateInfo dici = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                .imageType = 1u,
                                .format = dfmt,
                                .extent = {dt->width, dt->height, 1u},
                                .mipLevels = 1u,
                                .arrayLayers = 1u,
                                .samples = 1u,
                                .tiling = 0u,
                                .usage = 0x20u /* DEPTH_STENCIL_ATTACHMENT */,
                            };
                            if (c->create_img(c->device, &dici, NULL, &dt->ds_1x_img) == VK_SUCCESS && dt->ds_1x_img) {
                                VkMemoryRequirements dreq;
                                memset(&dreq, 0, sizeof(dreq));
                                c->get_img_mem_req(c->device, dt->ds_1x_img, &dreq);
                                uint32_t dmt = 0;
                                int dbound = 0;
                                if (vk_find_mem_type(c, dreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &dmt) ||
                                    vk_find_mem_type(c, dreq.memoryTypeBits, 0, &dmt)) {
                                    VkMemSlab *dsl = NULL;
                                    uint64_t doff = 0;
                                    if (vk_slab_alloc(c, dmt, 1, dreq.size, dreq.alignment, &dsl, &doff)) {
                                        dt->ds_1x_slab = dsl;
                                        dt->ds_1x_mem = dsl->mem;
                                        (void)c->bind_img_mem(c->device, dt->ds_1x_img, dsl->mem, doff);
                                        dbound = 1;
                                    } else if (c->alloc_mem) {
                                        VkMemoryAllocateInfo dai = {
                                            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                            .allocationSize = dreq.size,
                                            .memoryTypeIndex = dmt,
                                        };
                                        if (c->alloc_mem(c->device, &dai, NULL, &dt->ds_1x_mem) == VK_SUCCESS && dt->ds_1x_mem) {
                                            (void)c->bind_img_mem(c->device, dt->ds_1x_img, dt->ds_1x_mem, 0);
                                            dbound = 1;
                                        }
                                    }
                                }
                                if (dbound) {
                                    VkImageViewCreateInfo dvci = {
                                        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                        .image = dt->ds_1x_img,
                                        .viewType = 1u,
                                        .format = dfmt,
                                        .subresourceRange = {dt->has_stencil ? (0x2u | 0x4u) : 0x2u, 0u, 1u, 0u, 1u},
                                    };
                                    (void)c->create_img_view(c->device, &dvci, NULL, &dt->ds_1x_view);
                                    dt->ds_1x_layout = VK_IMAGE_LAYOUT_UNDEFINED;
                                }
                            }
                        }
                        if (dt->ds_1x_view) dt_use_1x = 1;
                    }
                    uint32_t has_depth = (dt && dt->view && dt->is_depth && (dt->width >> rp.depth_level ? (dt->width >> rp.depth_level) : 1u) == rt_w &&
                                          (dt->height >> rp.depth_level ? (dt->height >> rp.depth_level) : 1u) == rt_h &&
                                          (dt_use_1x || (dt->sample_count ? dt->sample_count : 1u) == rp_samples)) ? 1u : 0u;
                    uint32_t depth_fmt = has_depth ? (dt->vk_format ? dt->vk_format : 126u) : 0u;
                    uint32_t depth_lop = 1u;
                    uint32_t stencil_lop = 2u;
                    uint32_t view_idx = natt;
                    if (has_depth) {
                        VkImageView dv = dt_use_1x ? dt->ds_1x_view : dt->view;
                        uint32_t d_lays = dt->array_layers ? dt->array_layers : 1u;
                        uint32_t dsl = rp.depth_slice + active_layer;
                        if (dsl >= d_lays) dsl = d_lays - 1u;
                        if (!dt_use_1x && (dt->array_layers > 1u || dsl > 0u || rp.depth_level > 0u) && c->create_img_view) {
                            VkImageViewCreateInfo dvci = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                .image = dt->img,
                                .viewType = 1u,
                                .format = depth_fmt,
                                .subresourceRange = {dt->has_stencil ? (0x2u | 0x4u) : 0x2u, rp.depth_level, 1u, dsl, 1u},
                            };
                            VkImageView dsv = 0;
                            if (c->create_img_view(c->device, &dvci, NULL, &dsv) == VK_SUCCESS && dsv) {
                                dv = dsv;
                                has_slice_view = 1;
                                if (tmp_view_count == tmp_view_cap) {
                                    uint32_t ncap = tmp_view_cap ? tmp_view_cap * 2u : 32u;
                                    VkImageView *nv = realloc(tmp_views, (size_t)ncap * sizeof(*nv));
                                    if (nv) { tmp_views = nv; tmp_view_cap = ncap; }
                                }
                                if (tmp_view_count < tmp_view_cap) tmp_views[tmp_view_count++] = dsv;
                            }
                        }
                        views[view_idx] = dv;
                        depth_lop = (rp.depth_load_action == 1u && dt->rt_initialized) ? 0u : 1u;
                        stencil_lop = dt->has_stencil ? ((rp.stencil_load_action == 1u && dt->rt_initialized) ? 0u : 1u) : 2u;
                        cvs[view_idx] = (VkClearValue){.float32 = {(float)rp.clear_depth, 0.0f, 0.0f, 0.0f}};
                        cvs[view_idx].uint32[1] = rp.clear_stencil;
                        view_idx++;
                    }
                    for (uint32_t ci = 0; ci < natt; ++ci) {
                        if ((resolve_mask & (1u << ci)) && res_rts[ci]) {
                            uint32_t rlv = res_lvs[ci];
                            uint32_t rsl = res_slices[ci];
                            VkImageView rv = (rlv == 0u && rsl == 0u && res_rts[ci]->mip_views[0])
                                                 ? res_rts[ci]->mip_views[0]
                                                 : res_rts[ci]->view;
                            int need_custom_rv = (rlv > 0u || rsl > 0u ||
                                                  (res_rts[ci]->array_layers > 1u) ||
                                                  (res_rts[ci]->mip_levels > 1u && rv == res_rts[ci]->view) ||
                                                  (rv == res_rts[ci]->view && res_rts[ci]->has_non_ident_swiz));
                            if (need_custom_rv && c->create_img_view) {
                                VkImageViewCreateInfo rvci = {
                                    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                    .image = res_rts[ci]->img,
                                    .viewType = 1u,
                                    .format = res_rts[ci]->vk_format ? res_rts[ci]->vk_format : VK_FORMAT_B8G8R8A8_UNORM,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,
                                                         rlv, 1u, rsl, 1u},
                                };
                                VkImageView nrv = 0;
                                if (c->create_img_view(c->device, &rvci, NULL, &nrv) == VK_SUCCESS && nrv) {
                                    rv = nrv;
                                    if (tmp_view_count == tmp_view_cap) {
                                        uint32_t ncap = tmp_view_cap ? tmp_view_cap * 2u : 32u;
                                        VkImageView *nv = realloc(tmp_views, (size_t)ncap * sizeof(*nv));
                                        if (nv) { tmp_views = nv; tmp_view_cap = ncap; }
                                    }
                                    if (tmp_view_count < tmp_view_cap) tmp_views[tmp_view_count++] = nrv;
                                }
                            }
                            views[view_idx] = rv;
                            cvs[view_idx] = (VkClearValue){.float32 = {0, 0, 0, 0}};
                            view_idx++;
                        }
                    }
                    if ((rt || has_depth) && (rt_fb || (c->create_fb && (rt ? rt->img : dt->img)))) {
                        if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                        if (cb && !iosurface_uploaded) {
                            iosurface_uploaded = 1;
                            ios_uploaded = 1;
                            int64_t ti0 = g_vk_perf ? vk_now_ns() : 0;
                            stat_ftex += vk_upload_iosurface_textures(c, gctx, cb, cmd, len, rt);
                            if (g_vk_perf) g_vk_perf_ios_ns += vk_now_ns() - ti0;
                        }
                        if (cb) {
                            if (c->is_adreno_5xx && c->cmd_clear_color_image) {
                                // Qualcomm Adreno 5xx Vulkan drivers (e.g. vulkan.sdm660.so+0xfb3a0) crash with a
                                // NULL dereference inside vkCmdBeginRenderPass on LOAD_OP_CLEAR for certain
                                // single-sample non-fast-clear formats (e.g. R8_UNORM). Clear 1x attachments via
                                // vkCmdClear*Image + LOAD_OP_LOAD; keep native LOAD_OP_CLEAR on MSAA (sample_count > 1)
                                // and on Adreno 6xx+ so MSAA/LRZ/UBWC clears stay intact (VectorKit Maps, folders).
                                for (uint32_t ci = 0; ci < natt; ++ci) {
                                    if (rp_lops[ci] == 1u && rts[ci]->sample_count == 1u) {
                                        VkGpuTexture *ow_c = (rts[ci]->is_view && rts[ci]->parent_tex)
                                                                 ? (VkGpuTexture *)rts[ci]->parent_tex : rts[ci];
                                        uint32_t ow_mips = ow_c->mip_levels ? ow_c->mip_levels : 1u;
                                        uint32_t ow_lays = ow_c->array_layers ? ow_c->array_layers : 1u;
                                        uint32_t clr_lv = (rts[ci]->is_view ? rts[ci]->base_level : 0u) +
                                                          (rp.colors[ci].level < rts[ci]->mip_levels ? rp.colors[ci].level : 0u);
                                        uint32_t clr_sl = (rts[ci]->is_view ? rts[ci]->base_slice : 0u) +
                                                          (rp.colors[ci].slice < (rts[ci]->array_layers ? rts[ci]->array_layers : 1u) ? rp.colors[ci].slice : 0u);
                                        if (clr_lv >= ow_mips) clr_lv = 0u;
                                        if (clr_sl >= ow_lays) clr_sl = 0u;
                                        VkImageSubresourceRange clr_range = {
                                            VK_IMAGE_ASPECT_COLOR_BIT, clr_lv, 1u, clr_sl, 1u,
                                        };
                                        uint32_t prev_c_lay = vk_tex_layout(rts[ci]);
                                        vk_transition_image(c, cb, rts[ci], VK_IMAGE_LAYOUT_GENERAL);
                                        if (prev_c_lay == VK_IMAGE_LAYOUT_GENERAL && c->cmd_barrier) {
                                            // Ensure prior color-attachment writes and shader/transfer reads complete
                                            // before vkCmdClearColorImage (TRANSFER_WRITE) overwrites this tile/mip.
                                            VkImageMemoryBarrier pre_cbar = {
                                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                                                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                                                 VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .srcQueueFamilyIndex = ~0u,
                                                .dstQueueFamilyIndex = ~0u,
                                                .image = rts[ci]->img,
                                                .subresourceRange = clr_range,
                                            };
                                            c->cmd_barrier(cb,
                                                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                           0, 0, NULL, 0, NULL, 1, &pre_cbar);
                                        }
                                        c->cmd_clear_color_image(cb, rts[ci]->img, VK_IMAGE_LAYOUT_GENERAL, &cvs[ci], 1u, &clr_range);
                                        if (c->cmd_barrier) {
                                            VkImageMemoryBarrier cbar = {
                                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                                                 VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
                                                                 VK_ACCESS_SHADER_READ_BIT,
                                                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .srcQueueFamilyIndex = ~0u,
                                                .dstQueueFamilyIndex = ~0u,
                                                .image = rts[ci]->img,
                                                .subresourceRange = clr_range,
                                            };
                                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                                           0, 0, NULL, 0, NULL, 1, &cbar);
                                        }
                                        rp_lops[ci] = 0u;
                                    }
                                }
                                if (has_depth && dt && dt->img && dt->sample_count == 1u && c->cmd_clear_ds_image &&
                                    (depth_lop == 1u || stencil_lop == 1u)) {
                                    VkGpuTexture *ow_d = (dt->is_view && dt->parent_tex)
                                                             ? (VkGpuTexture *)dt->parent_tex : dt;
                                    uint32_t ow_dmips = ow_d->mip_levels ? ow_d->mip_levels : 1u;
                                    uint32_t ow_dlays = ow_d->array_layers ? ow_d->array_layers : 1u;
                                    uint32_t d_lv = (dt->is_view ? dt->base_level : 0u) +
                                                    (rp.depth_level < dt->mip_levels ? rp.depth_level : 0u);
                                    uint32_t d_sl = (dt->is_view ? dt->base_slice : 0u) +
                                                    (rp.depth_slice < (dt->array_layers ? dt->array_layers : 1u) ? rp.depth_slice : 0u);
                                    if (d_lv >= ow_dmips) d_lv = 0u;
                                    if (d_sl >= ow_dlays) d_sl = 0u;
                                    uint32_t prev_d_lay = vk_tex_layout(dt);
                                    vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_GENERAL);
                                    uint32_t ds_aspect = 0u;
                                    if (depth_lop == 1u) ds_aspect |= 2u;   // VK_IMAGE_ASPECT_DEPTH_BIT
                                    if (dt->has_stencil && stencil_lop == 1u) ds_aspect |= 4u; // VK_IMAGE_ASPECT_STENCIL_BIT
                                    if (ds_aspect) {
                                        VkImageSubresourceRange ds_range = {
                                            ds_aspect, d_lv, 1u, d_sl, 1u,
                                        };
                                        if (prev_d_lay == VK_IMAGE_LAYOUT_GENERAL && c->cmd_barrier) {
                                            VkImageMemoryBarrier pre_dbar = {
                                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                                .srcAccessMask = 0x200u | 0x400u | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .srcQueueFamilyIndex = ~0u,
                                                .dstQueueFamilyIndex = ~0u,
                                                .image = dt->img,
                                                .subresourceRange = ds_range,
                                            };
                                            c->cmd_barrier(cb, 0x100u | 0x200u | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                           VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                           0, 0, NULL, 0, NULL, 1, &pre_dbar);
                                        }
                                        c->cmd_clear_ds_image(cb, dt->img, VK_IMAGE_LAYOUT_GENERAL, &cvs[natt], 1u, &ds_range);
                                        if (c->cmd_barrier) {
                                            VkImageMemoryBarrier post_dbar = {
                                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                                .dstAccessMask = 0x200u | 0x400u | VK_ACCESS_SHADER_READ_BIT,
                                                .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                .srcQueueFamilyIndex = ~0u,
                                                .dstQueueFamilyIndex = ~0u,
                                                .image = dt->img,
                                                .subresourceRange = ds_range,
                                            };
                                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                           0x100u | 0x200u | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                                           0, 0, NULL, 0, NULL, 1, &post_dbar);
                                        }
                                    }
                                    if (depth_lop == 1u) depth_lop = 0u;
                                    if (stencil_lop == 1u) stencil_lop = 0u;
                                }
                            }
                            for (uint32_t ci = 0; ci < natt; ++ci) {
                                VkGpuTexture *ow_up = (rts[ci]->is_view && rts[ci]->parent_tex)
                                                          ? (VkGpuTexture *)rts[ci]->parent_tex : rts[ci];
                                if (rp.colors[ci].load_action == 1u && !ow_up->rt_initialized &&
                                    ow_up->host_pixels &&
                                    !vk_is_planar_mtl_format(ow_up->pixel_format)) {
                                    if (vk_upload_single_iosurface_tex(c, cb, ow_up, VK_IMAGE_LAYOUT_GENERAL)) {
                                        ow_up->rt_initialized = 1;
                                        rts[ci]->rt_initialized = 1;
                                        rp_lops[ci] = 0u;
                                    }
                                }
                            }
                            for (uint32_t ci = 0; ci < natt; ++ci) {
                                VkGpuTexture *ow_rt = (rts[ci]->is_view && rts[ci]->parent_tex)
                                                          ? (VkGpuTexture *)rts[ci]->parent_tex : rts[ci];
                                uint32_t prev_lay = vk_tex_layout(rts[ci]);
                                if (rp_lops[ci] == 0u || ow_rt->array_layers > 1u || ow_rt->mip_levels > 1u) {
                                    vk_transition_image(c, cb, rts[ci], VK_IMAGE_LAYOUT_GENERAL);
                                }
                                if (ow_rt->mip_levels > 1u && prev_lay == VK_IMAGE_LAYOUT_GENERAL && c->cmd_barrier) {
                                    // Ensure previous mip level writes are visible when downsampling into the next mip level.
                                    VkImageMemoryBarrier mbar = {
                                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = ~0u,
                                        .dstQueueFamilyIndex = ~0u,
                                        .image = rts[ci]->img,
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, ow_rt->mip_levels, 0,
                                                             ow_rt->array_layers ? ow_rt->array_layers : 1u},
                                    };
                                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                                   0, 0, NULL, 0, NULL, 1, &mbar);
                                }
                                if ((resolve_mask & (1u << ci)) && res_rts[ci]) {
                                    VkGpuTexture *ow_res = (res_rts[ci]->is_view && res_rts[ci]->parent_tex)
                                                               ? (VkGpuTexture *)res_rts[ci]->parent_tex : res_rts[ci];
                                    if (ow_res->array_layers > 1u || ow_res->mip_levels > 1u) {
                                        vk_transition_image(c, cb, res_rts[ci], VK_IMAGE_LAYOUT_GENERAL);
                                    }
                                }
                            }
                            if (has_depth) {
                                if (dt_use_1x) {
                                    if (dt->ds_1x_layout == VK_IMAGE_LAYOUT_UNDEFINED) {
                                        depth_lop = 1u;
                                        if (dt->has_stencil) stencil_lop = 1u;
                                    }
                                    dt->ds_1x_layout = 3u;
                                } else {
                                    VkGpuTexture *ow_dt = (dt->is_view && dt->parent_tex)
                                                              ? (VkGpuTexture *)dt->parent_tex : dt;
                                    if (depth_lop == 0u || stencil_lop == 0u || ow_dt->array_layers > 1u || ow_dt->mip_levels > 1u) {
                                        vk_transition_image(c, cb, dt, 3u);
                                    }
                                }
                            }
                            cur_vis_buf = (rp.visibility_result_buffer && c->occ_query_pool && c->cmd_reset_query_pool)
                                              ? (VkGpuBuffer *)kernel_gpu_lookup(gctx, rp.visibility_result_buffer, VMIA_GPU_OBJ_BUFFER)
                                              : NULL;
                            occ_count = 0;
                            occ_active = 0;
                            if (cur_vis_buf && cur_vis_buf->buf) {
                                c->cmd_reset_query_pool(cb, c->occ_query_pool, 0u, 256u);
                            }
                            VkRenderPass pass = vk_get_render_pass_mrt(c, rp_fmts, rp_lops, natt, depth_fmt, depth_lop, stencil_lop, rp_samples, resolve_mask);
                            VkFramebuffer fb = rt_fb;
                            uint32_t total_att = view_idx;
                            if (!fb && total_att == 1u && !has_slice_view && rp_samples == 1u && rt && !rt->is_depth &&
                                rt->array_layers == 1u && rt->texture_type != 7u && rt_lv < 16u &&
                                (views[0] == rt->view || views[0] == rt->mip_views[rt_lv]) && pass && c->create_fb) {
                                VkRenderPass cache_rp = vk_get_render_pass(c, rp_fmts[0], 1u);
                                VkFramebufferCreateInfo fci = {
                                    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = cache_rp ? cache_rp : pass,
                                    .attachmentCount = 1,
                                    .pAttachments = &views[0],
                                    .width = rt_w,
                                    .height = rt_h,
                                    .layers = 1,
                                };
                                VkFramebuffer cfb = 0;
                                if (c->create_fb(c->device, &fci, NULL, &cfb) == VK_SUCCESS && cfb) {
                                    fb = cfb;
                                    rt->mip_fbs[rt_lv] = cfb;
                                    if (rt_lv == 0u) rt->fb = cfb;
                                }
                            }
                            if ((total_att >= 2u || !fb || has_slice_view || rp_samples > 1u) && pass && c->create_fb) {
                                VkFramebufferCreateInfo fci = {
                                    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                    .renderPass = pass,
                                    .attachmentCount = total_att,
                                    .pAttachments = views,
                                    .width = rt_w,
                                    .height = rt_h,
                                    .layers = 1,
                                };
                                VkFramebuffer mfb = 0;
                                if (c->create_fb(c->device, &fci, NULL, &mfb) == VK_SUCCESS && mfb) {
                                    fb = mfb;
                                    if (tmp_fb_count == tmp_fb_cap) {
                                        uint32_t ncap = tmp_fb_cap ? tmp_fb_cap * 2u : 64u;
                                        VkFramebuffer *nf = realloc(tmp_fbs, (size_t)ncap * sizeof(*nf));
                                        if (nf) {
                                            tmp_fbs = nf;
                                            tmp_fb_cap = ncap;
                                        }
                                    }
                                    if (tmp_fb_count < tmp_fb_cap) tmp_fbs[tmp_fb_count++] = mfb;
                                } else if (rt_fb) {
                                    has_depth = 0u;
                                    natt = 1u;
                                    total_att = 1u;
                                    resolve_mask = 0u;
                                    pass = vk_get_render_pass(c, rp_fmts[0], rp_lops[0]);
                                }
                            } else if (total_att >= 2u) {
                                has_depth = 0u;
                                natt = 1u;
                                total_att = 1u;
                                resolve_mask = 0u;
                                pass = vk_get_render_pass(c, rp_fmts[0], rp_lops[0]);
                            }
                            if (has_depth) {
                                if (!dt_use_1x) {
                                    dt->rt_initialized = 1;
                                    vk_tex_set_layout(dt, 3u);
                                }
                                cur_dt = dt;
                            } else {
                                cur_dt = NULL;
                            }
                            for (uint32_t ci = 0; ci < natt; ++ci) {
                                if ((resolve_mask & (1u << ci)) && res_rts[ci]) {
                                    res_rts[ci]->rt_initialized = 1;
                                    vk_tex_set_layout(res_rts[ci], VK_IMAGE_LAYOUT_GENERAL);
                                }
                            }
                            cur_rp = pass ? pass : c->default_rp;
                            cur_rp_has_resolve = resolve_mask ? 1u : 0u;
                            cur_rp_force_1x = rp_force_1x;
                            uint32_t eff_w = (rp.render_target_width > 0u && rp.render_target_width < rt_w) ? rp.render_target_width : rt_w;
                            uint32_t eff_h = (rp.render_target_height > 0u && rp.render_target_height < rt_h) ? rp.render_target_height : rt_h;
                            rp_resume_fb = fb;
                            rp_resume_w = eff_w;
                            rp_resume_h = eff_h;
                            rp_resume_tile_w = rp.tile_width ? rp.tile_width : 32u;
                            rp_resume_tile_h = rp.tile_height ? rp.tile_height : 32u;
                            rp_resume_natt = natt;
                            rp_resume_total_att = total_att;
                            memcpy(rp_resume_fmts, rp_fmts, sizeof(rp_resume_fmts));
                            rp_resume_depth_fmt = depth_fmt;
                            rp_resume_samples = rp_samples;
                            rp_resume_resolve_mask = resolve_mask;
                            VkRenderPassBeginInfo rpbi = {
                                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                .renderPass = cur_rp,
                                .framebuffer = fb,
                                .renderArea = {0, 0, eff_w, eff_h},
                                .clearValueCount = total_att,
                                .pClearValues = cvs,
                            };
                            c->cmd_begin_rp(cb, &rpbi, 0);
                            if (g_vk_trace) {
                                fprintf(stderr, "[vk-rp] BEGIN natt=%u rt0=%u(%ux%u lv=%u mtl=%u vk=%u load=%u clr=%.2f,%.2f,%.2f,%.2f)",
                                        natt, natt ? rp.colors[0].texture : ds_handle, rt_w, rt_h, rt_lv,
                                        rt ? rt->pixel_format : (dt ? dt->pixel_format : 0u), natt ? rp_fmts[0] : depth_fmt,
                                        natt ? rp.colors[0].load_action : rp.depth_load_action,
                                        rp.colors[0].clear_r, rp.colors[0].clear_g,
                                        rp.colors[0].clear_b, rp.colors[0].clear_a);
                                for (uint32_t ci = 1u; ci < natt; ++ci) {
                                    fprintf(stderr, " rt%u=%u(mtl=%u,load=%u)",
                                            ci, rp.colors[ci].texture, rts[ci]->pixel_format, rp.colors[ci].load_action);
                                }
                                fprintf(stderr, "\n");
                            }
                            for (uint32_t ci = 0; ci < natt; ++ci) {
                                rts[ci]->rt_initialized = 1;
                                vk_tex_set_layout(rts[ci], VK_IMAGE_LAYOUT_GENERAL);
                                cur_rts[ci] = rts[ci];
                                if (ci < 4u) {
                                    if (rts[ci]->has_input_att_usage && rts[ci]->texture_type != 7u) {
                                        stage_in_atts[ci] = (VkDescriptorImageInfo){0, views[ci], VK_IMAGE_LAYOUT_GENERAL};
                                    } else {
                                        stage_in_atts[ci] = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                                    }
                                }
                            }
                            for (uint32_t ci = natt; ci < 4u; ++ci) {
                                stage_in_atts[ci] = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                            }
                            desc_dirty[VMIA_VK_SET_FRAGMENT] = 1;
                            cur_natt = natt;
                            cur_rt_elided = 0;
                            rp_draw_count = 0;
                            rp_load_action = rp.colors[0].load_action;
                            rp_mega_scaled = 0;
                            cur_ds = NULL;
                            cur_cull = 0u;
                            cur_front = 0u;
                            cur_fill = 0u;
                            cur_depth_clamp = 0u;
                            cur_stencil_front = 0u;
                            cur_stencil_back = 0u;
                            if (c->cmd_set_vp) {
                                // Vulkan 1.1 negative viewport height matches Metal's +Y-up NDC.
                                VkViewport vp = {0.0f, (float)eff_h, (float)eff_w, -(float)eff_h, 0.0f, 1.0f};
                                c->cmd_set_vp(cb, 0, 1, &vp);
                            }
                            if (c->cmd_set_scissor) {
                                VkRect2D sc = {0, 0, eff_w, eff_h};
                                c->cmd_set_scissor(cb, 0, 1, &sc);
                            }
                            if (c->cmd_set_depth_bias) {
                                c->cmd_set_depth_bias(cb, 0.0f, 0.0f, 0.0f);
                            }
                            if (c->cmd_set_blend_constants) {
                                static const float kZeroBlend[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                                c->cmd_set_blend_constants(cb, kZeroBlend);
                            }
                            if (c->cmd_bind_vbs && c->dummy_buf) {
                                VkBuffer vbs[VMIA_VK_MAX_VB_SLOTS];
                                VkDeviceSize offs[VMIA_VK_MAX_VB_SLOTS];
                                for (uint32_t i = 0; i < 32u; ++i) {
                                    cur_vb_h[i] = c->dummy_buf;
                                    cur_vb_offs[i] = 0;
                                }
                                for (uint32_t i = 0; i < VMIA_VK_MAX_VB_SLOTS; ++i) {
                                    vbs[i] = c->dummy_buf;
                                    offs[i] = 0;
                                }
                                c->cmd_bind_vbs(cb, 0, VMIA_VK_MAX_VB_SLOTS, vbs, offs);
                                vb_remapped_dirty = 0;
                            }
                            for (uint32_t s = 0; s < 2u; ++s) {
                                for (uint32_t i = 0; i < VMIA_VK_MAX_BUFFERS; ++i) {
                                    stage_bufs[s][i] = (VkDescriptorBufferInfo){c->dummy_buf, 0, 65536};
                                }
                                for (uint32_t i = 0; i < VMIA_VK_MAX_TEXTURES; ++i) {
                                    stage_imgs[s][i] = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                                    cur_stage_texs[s][i] = NULL;
                                }
                                for (uint32_t i = 0; i < VMIA_VK_MAX_SAMPLERS; ++i) {
                                    stage_smps[s][i] = (VkDescriptorImageInfo){c->dummy_sampler, 0, 0};
                                    stage_cmp_smps[s][i] = 0;
                                }
                            }
                            memset(&pc, 0, sizeof(pc));
                            pc.rt_array_layer = active_layer;
                            cur_vp_count = 0;
                            cur_scissor_count = 0;
                            cur_amp_count = 1u;
                            desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                            desc_dirty[VMIA_VK_SET_FRAGMENT] = 1;
                            pc_dirty = 1;
                            cur_rt = rt;
                            for (uint32_t ci = 0; ci < 8u; ++ci) {
                                cur_resolve_rts[ci] = (ci < natt && (resolve_mask & (1u << ci))) ? res_rts[ci] : NULL;
                                cur_resolve_lvs[ci] = (ci < natt) ? res_lvs[ci] : 0u;
                                cur_resolve_slices[ci] = (ci < natt) ? res_slices[ci] : 0u;
                            }
                            cur_resolve_rt = cur_resolve_rts[0]
                                                 ? cur_resolve_rts[0]
                                                 : ((rp.colors[0].resolve_texture)
                                                        ? (VkGpuTexture *)kernel_gpu_lookup(gctx, rp.colors[0].resolve_texture,
                                                                                            VMIA_GPU_OBJ_TEXTURE)
                                                        : NULL);
                            if (g_vk_trace >= 2 && trace_rt_n < 8u) {
                                for (uint32_t ci = 0; ci < natt && trace_rt_n < 8u; ++ci) {
                                    int dup = 0;
                                    for (uint32_t ti = 0; ti < trace_rt_n; ++ti) if (trace_rts[ti] == rts[ci]) dup = 1;
                                    if (!dup) trace_rts[trace_rt_n++] = rts[ci];
                                }
                            }
                            in_rp = 1;
                        }
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_RENDER_PIPELINE && hdr.size >= sizeof(VmiaGpuCmdHandle) && gctx) {
                VmiaGpuCmdHandle h;
                memcpy(&h, p, sizeof(h));
                VkGpuPipeline *pso = (VkGpuPipeline *)kernel_gpu_lookup(gctx, h.handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
                if (pso && pso->is_tile) {
                    cur_tile_pso = pso;
                    desc_dirty[VMIA_VK_SET_COMPUTE] = 1;
                } else {
                    VkGpuPipeline *prev_pso = cur_pso;
                    cur_pso = pso;
                    cur_gfx = (pso && !(cur_rp_force_1x && pso->sample_count > 1u)) ? pso->pipeline : 0;
                    if (pso && pso != prev_pso) {
                        if (!prev_pso ||
                            (pso->vs_buf_mask & ~prev_pso->vs_buf_mask) ||
                            (pso->vs_tex_mask & ~prev_pso->vs_tex_mask) ||
                            (pso->vs_smp_mask & ~prev_pso->vs_smp_mask))
                            desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                        if (!prev_pso ||
                            (pso->fs_buf_mask & ~prev_pso->fs_buf_mask) ||
                            (pso->fs_tex_mask & ~prev_pso->fs_tex_mask) ||
                            (pso->fs_smp_mask & ~prev_pso->fs_smp_mask) ||
                            (pso->fs_uses_input_att && !prev_pso->fs_uses_input_att))
                            desc_dirty[VMIA_VK_SET_FRAGMENT] = 1;
                    }
                    if (pso && (pso->fs_simg_mask || pso->fs_cube_read_mask || pso->fs_dref_smp_mask)) desc_dirty[VMIA_VK_SET_FRAGMENT] = 1;
                    if (pso && pso->vs_dref_smp_mask) desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                    if (pso && pso->vs_inline_smp_mask) {
                        for (uint32_t k = 0; k < 4u; ++k) {
                            if ((pso->vs_inline_smp_mask & (1u << k)) && pso->vs_inline_smps[k]) {
                                stage_smps[VMIA_VK_SET_VERTEX][VMIA_VK_INLINE_SMP_BASE + k] = (VkDescriptorImageInfo){pso->vs_inline_smps[k], 0, 0};
                            }
                        }
                        desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                    }
                    if (pso && pso->fs_inline_smp_mask) {
                        for (uint32_t k = 0; k < 4u; ++k) {
                            if ((pso->fs_inline_smp_mask & (1u << k)) && pso->fs_inline_smps[k]) {
                                stage_smps[VMIA_VK_SET_FRAGMENT][VMIA_VK_INLINE_SMP_BASE + k] = (VkDescriptorImageInfo){pso->fs_inline_smps[k], 0, 0};
                            }
                        }
                        desc_dirty[VMIA_VK_SET_FRAGMENT] = 1;
                    }
                }
                if (cb && in_rp && cur_gfx) c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_gfx);
            } else if (hdr.op == VMIA_GPU_CMD_SET_DEPTH_STENCIL && hdr.size >= sizeof(VmiaGpuCmdHandle) && gctx) {
                VmiaGpuCmdHandle h;
                memcpy(&h, p, sizeof(h));
                cur_ds = h.handle ? (VkGpuDepthStencil *)kernel_gpu_lookup(gctx, h.handle, VMIA_GPU_OBJ_DEPTH_STENCIL) : NULL;
            } else if (hdr.op == VMIA_GPU_CMD_SET_STENCIL_REF && hdr.size >= sizeof(VmiaGpuCmdU32)) {
                VmiaGpuCmdU32 sr;
                memcpy(&sr, p, sizeof(sr));
                if (sr.reserved & 0x80000000u) {
                    cur_stencil_front = sr.value;
                    cur_stencil_back = sr.reserved & 0x7fffffffu;
                } else {
                    cur_stencil_front = sr.value;
                    cur_stencil_back = sr.value;
                }
                if (cb && in_rp && c->cmd_set_stencil_ref) {
                    c->cmd_set_stencil_ref(cb, 1u /* FRONT */, cur_stencil_front);
                    c->cmd_set_stencil_ref(cb, 2u /* BACK */, cur_stencil_back);
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_CULL_MODE && hdr.size >= sizeof(VmiaGpuCmdU32)) {
                VmiaGpuCmdU32 cm;
                memcpy(&cm, p, sizeof(cm));
                cur_cull = (cm.value < 3u) ? cm.value : 0u;
            } else if (hdr.op == VMIA_GPU_CMD_SET_FRONT_FACING && hdr.size >= sizeof(VmiaGpuCmdU32)) {
                VmiaGpuCmdU32 ff;
                memcpy(&ff, p, sizeof(ff));
                cur_front = ff.value ? 1u : 0u;
            } else if (hdr.op == VMIA_GPU_CMD_SET_TRIANGLE_FILL_MODE && hdr.size >= sizeof(VmiaGpuCmdU32)) {
                VmiaGpuCmdU32 fm;
                memcpy(&fm, p, sizeof(fm));
                cur_fill = fm.value ? 1u : 0u;
            } else if (hdr.op == VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE && hdr.size >= sizeof(VmiaGpuCmdBindVft) && gctx) {
                VmiaGpuCmdBindVft bv;
                memcpy(&bv, p, sizeof(bv));
                if (bv.index < VMIA_VK_MAX_BUFFERS && bv.stage <= 3u) {
                    uint32_t st = (bv.stage == 0u) ? VMIA_VK_SET_VERTEX
                                                   : ((bv.stage == 1u) ? VMIA_VK_SET_FRAGMENT : VMIA_VK_SET_COMPUTE);
                    VkGpuVft *vft = bv.table ? (VkGpuVft *)kernel_gpu_lookup(gctx, bv.table, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE) : NULL;
                    if (vft && vft->buf) {
                        stage_bufs[st][bv.index] = (VkDescriptorBufferInfo){vft->buf, 0, (uint64_t)vft->count * sizeof(uint32_t)};
                        vk_pc_set_sub_words(&pc, st, bv.index, 0u);
                        pc_dirty = 1;
                        desc_dirty[st] = 1;
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_AMP_COUNT && hdr.size >= sizeof(VmiaGpuCmdVertexAmp)) {
                VmiaGpuCmdVertexAmp va;
                memcpy(&va, p, sizeof(va));
                cur_amp_count = (va.count >= 1u && va.count <= 4u) ? va.count : 1u;
                for (uint32_t ai = 0; ai < 4u; ++ai) {
                    cur_amp_vp_idx[ai] = va.has_mappings ? va.viewport_indices[ai] : 0u;
                    cur_amp_rt_idx[ai] = va.has_mappings ? va.rt_array_indices[ai] : 0u;
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_COLOR_STORE_ACTION ||
                       hdr.op == VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION ||
                       hdr.op == VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION ||
                       hdr.op == VMIA_GPU_CMD_SET_COLOR_STORE_ACTION_OPTS ||
                       hdr.op == VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION_OPTS ||
                       hdr.op == VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION_OPTS) {
                // Resolved upfront via lookahead in VMIA_GPU_CMD_BEGIN_RENDER_PASS.
            } else if (hdr.op == VMIA_GPU_CMD_SET_DEPTH_CLIP_MODE && hdr.size >= sizeof(VmiaGpuCmdU32)) {
                VmiaGpuCmdU32 dc;
                memcpy(&dc, p, sizeof(dc));
                cur_depth_clamp = (dc.value == 1u) ? 1u : 0u;
            } else if (hdr.op == VMIA_GPU_CMD_SET_VIEWPORTS && hdr.size >= sizeof(VmiaGpuCmdViewports)) {
                VmiaGpuCmdViewports vps;
                memcpy(&vps, p, sizeof(vps));
                uint32_t nv = vps.count < 16u ? vps.count : 16u;
                if (nv > 0u && hdr.size >= sizeof(VmiaGpuCmdViewports) + nv * sizeof(VmiaGpuViewportItem)) {
                    for (uint32_t vi = 0; vi < nv; ++vi) {
                        VmiaGpuViewportItem item;
                        memcpy(&item, p + sizeof(VmiaGpuCmdViewports) + vi * sizeof(VmiaGpuViewportItem), sizeof(item));
                        cur_vps[vi] = (VkViewport){
                            (float)item.origin_x, (float)(item.origin_y + item.height),
                            (float)item.width, -(float)item.height,
                            (float)item.znear, (float)item.zfar,
                        };
                    }
                    cur_vp_count = nv;
                    if (cb && in_rp && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[0]);
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_SCISSOR_RECTS && hdr.size >= sizeof(VmiaGpuCmdScissorRects)) {
                VmiaGpuCmdScissorRects scs;
                memcpy(&scs, p, sizeof(scs));
                uint32_t ns = scs.count < 16u ? scs.count : 16u;
                if (ns > 0u && hdr.size >= sizeof(VmiaGpuCmdScissorRects) + ns * sizeof(VmiaGpuScissorItem)) {
                    for (uint32_t si = 0; si < ns; ++si) {
                        VmiaGpuScissorItem item;
                        memcpy(&item, p + sizeof(VmiaGpuCmdScissorRects) + si * sizeof(VmiaGpuScissorItem), sizeof(item));
                        cur_scissors[si] = (VkRect2D){(int32_t)item.x, (int32_t)item.y, item.width, item.height};
                    }
                    cur_scissor_count = ns;
                    if (cb && in_rp && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[0]);
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_VISIBILITY_RESULT_MODE && hdr.size >= sizeof(VmiaGpuCmdVisibilityMode)) {
                VmiaGpuCmdVisibilityMode vm;
                memcpy(&vm, p, sizeof(vm));
                if (cb && in_rp && c->occ_query_pool && cur_vis_buf && cur_vis_buf->buf) {
                    if (occ_active && c->cmd_end_query) {
                        c->cmd_end_query(cb, c->occ_query_pool, occ_cur_qidx);
                        occ_active = 0;
                    }
                    if ((vm.mode == 1u || vm.mode == 2u) && occ_count < 256u &&
                        vm.offset + 8ull <= cur_vis_buf->length && c->cmd_begin_query) {
                        uint32_t qidx = occ_count++;
                        occ_recs[qidx].qidx = qidx;
                        occ_recs[qidx].mode = vm.mode;
                        occ_recs[qidx].offset = vm.offset;
                        VkFlags qflags = (vm.mode == 2u && c->has_occ_precise) ? 1u /* PRECISE */ : 0u;
                        c->cmd_begin_query(cb, c->occ_query_pool, qidx, qflags);
                        occ_active = 1;
                        occ_cur_qidx = qidx;
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_BLEND_COLOR && hdr.size >= sizeof(VmiaGpuCmdBlendColor)) {
                VmiaGpuCmdBlendColor bc;
                memcpy(&bc, p, sizeof(bc));
                if (cb && in_rp && c->cmd_set_blend_constants) {
                    float rgba[4] = {bc.r, bc.g, bc.b, bc.a};
                    c->cmd_set_blend_constants(cb, rgba);
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_DEPTH_BIAS && hdr.size >= sizeof(VmiaGpuCmdDepthBias)) {
                VmiaGpuCmdDepthBias db;
                memcpy(&db, p, sizeof(db));
                if (cb && in_rp && c->cmd_set_depth_bias) {
                    c->cmd_set_depth_bias(cb, db.bias, c->has_depth_bias_clamp ? db.clamp : 0.0f, db.slope_scale);
                }
            } else if ((hdr.op == VMIA_GPU_CMD_MEMORY_BARRIER || hdr.op == VMIA_GPU_CMD_COMPUTE_BARRIER) &&
                       cb && c->cmd_barrier) {
                VkMemoryBarrier mb = {
                    .sType = 46u, // VK_STRUCTURE_TYPE_MEMORY_BARRIER
                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                     VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     0x1u /* INDIRECT_COMMAND_READ_BIT */,
                };
                if (in_rp) {
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                   VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
                } else {
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   0, 1, &mb, 0, NULL, 0, NULL);
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER && hdr.size >= sizeof(VmiaGpuCmdBindBuffer) && gctx) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *buf = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                if (buf && buf->buf && bb.index < 32u && bb.offset < buf->length) {
                    vk_sync_buffer_host_to_dev(c, buf);
                    cur_vbs[bb.index] = buf;
                    cur_vb_h[bb.index] = buf->buf;
                    cur_vb_offs[bb.index] = bb.offset;
                    if (bb.index < VMIA_VK_MAX_BUFFERS) {
                        cur_stage_boffs[VMIA_VK_SET_VERTEX][bb.index] = bb.offset;
                        // Align SSBO offset down to a 1024 B window and pack sub-window word offset (0..255)
                        // into the 8-bit PushConst sub_words field (supports 32 Metal buffer slots in 128 B PC).
                        uint64_t aligned_off = (bb.offset & 3ull) ? (bb.offset & ~255ull) : (bb.offset & ~1023ull);
                        uint32_t sub_words = (uint32_t)((bb.offset - aligned_off) >> 2);
                        VkDescriptorBufferInfo new_bi = {buf->buf, aligned_off, buf->length - aligned_off};
                        if (!vk_buf_info_eq(stage_bufs[VMIA_VK_SET_VERTEX][bb.index], new_bi)) {
                            stage_bufs[VMIA_VK_SET_VERTEX][bb.index] = new_bi;
                            desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                        }
                        vk_pc_set_sub_words(&pc, VMIA_VK_SET_VERTEX, bb.index, sub_words);
                        pc_dirty = 1;
                        // Pitfall 2: dual-bind as stage-in vertex buffer too (slots 0..15).
                        if (bb.index < VMIA_VK_MAX_VB_SLOTS && cb && in_rp && c->cmd_bind_vbs && !vb_remapped_dirty) {
                            VkDeviceSize off = bb.offset;
                            c->cmd_bind_vbs(cb, bb.index, 1, &buf->buf, &off);
                        }
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET && hdr.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *buf = (bb.index < 32u) ? cur_vbs[bb.index] : NULL;
                if (buf && buf->buf && bb.offset < buf->length) {
                    cur_vb_h[bb.index] = buf->buf;
                    cur_vb_offs[bb.index] = bb.offset;
                    if (bb.index < VMIA_VK_MAX_BUFFERS) {
                        cur_stage_boffs[VMIA_VK_SET_VERTEX][bb.index] = bb.offset;
                        uint64_t aligned_off = (bb.offset & 3ull) ? (bb.offset & ~255ull) : (bb.offset & ~1023ull);
                        uint32_t sub_words = (uint32_t)((bb.offset - aligned_off) >> 2);
                        VkDescriptorBufferInfo new_bi = {buf->buf, aligned_off, buf->length - aligned_off};
                        if (!vk_buf_info_eq(stage_bufs[VMIA_VK_SET_VERTEX][bb.index], new_bi)) {
                            stage_bufs[VMIA_VK_SET_VERTEX][bb.index] = new_bi;
                            desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                        }
                        vk_pc_set_sub_words(&pc, VMIA_VK_SET_VERTEX, bb.index, sub_words);
                        pc_dirty = 1;
                        if (bb.index < VMIA_VK_MAX_VB_SLOTS && cb && in_rp && c->cmd_bind_vbs && !vb_remapped_dirty) {
                            VkDeviceSize off = bb.offset;
                            c->cmd_bind_vbs(cb, bb.index, 1, &buf->buf, &off);
                        }
                    }
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_VERTEX_BYTES || hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BYTES ||
                        hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BYTES || hdr.op == VMIA_GPU_CMD_SET_TILE_BYTES) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindBytes)) {
                VmiaGpuCmdBindBytes bb;
                memcpy(&bb, p, sizeof(bb));
                if (bb.index < 32u && bb.byte_length > 0 && sizeof(bb) + bb.byte_length <= hdr.size) {
                    uint32_t aligned = (bb.byte_length + 15u) & ~15u;
                    uint32_t inline_off = 0u;
                    VkInlinePage *ipage = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, aligned, &inline_off);
                    if (ipage && ipage->mapped) {
                        memcpy((uint8_t *)ipage->mapped + inline_off, p + sizeof(bb), bb.byte_length);
                        if (aligned > bb.byte_length) {
                            memset((uint8_t *)ipage->mapped + inline_off + bb.byte_length, 0, aligned - bb.byte_length);
                        }
                        uint32_t set = (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BYTES)
                                           ? VMIA_VK_SET_VERTEX
                                           : ((hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BYTES || hdr.op == VMIA_GPU_CMD_SET_TILE_BYTES)
                                                  ? VMIA_VK_SET_COMPUTE
                                                  : VMIA_VK_SET_FRAGMENT);
                        uint32_t bslot = (set == VMIA_VK_SET_VERTEX) ? bb.index : (bb.index & 15u);
                        if (bslot < VMIA_VK_MAX_BUFFERS) {
                            // Align inline page window to 1024 B so sub_words fits in 8-bit PushConst field (0..255).
                            uint64_t win_base = (uint64_t)inline_off & ~1023ull;
                            uint32_t sub_words = (uint32_t)(((uint64_t)inline_off - win_base) >> 2);
                            VkDescriptorBufferInfo new_bi = {ipage->buf, win_base, (uint64_t)ipage->size - win_base};
                            if (!vk_buf_info_eq(stage_bufs[set][bslot], new_bi)) {
                                stage_bufs[set][bslot] = new_bi;
                                desc_dirty[set] = 1;
                            }
                            vk_pc_set_sub_words(&pc, set, bslot, sub_words);
                            pc_dirty = 1;
                        }
                        if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BYTES) {
                            stat_vbytes++;
                            cur_vb_h[bb.index] = ipage->buf;
                            cur_vb_offs[bb.index] = inline_off;
                            if (bb.index < VMIA_VK_MAX_VB_SLOTS && cb && in_rp && c->cmd_bind_vbs && !vb_remapped_dirty) {
                                VkDeviceSize off = inline_off;
                                c->cmd_bind_vbs(cb, bb.index, 1, &ipage->buf, &off);
                            }
                        } else {
                            stat_fbytes++;
                        }
                    }
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER || hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER ||
                        hdr.op == VMIA_GPU_CMD_SET_TILE_BUFFER) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindBuffer) && gctx) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *buf = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                uint32_t set = (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER || hdr.op == VMIA_GPU_CMD_SET_TILE_BUFFER)
                                   ? VMIA_VK_SET_COMPUTE : VMIA_VK_SET_FRAGMENT;
                if (buf && buf->buf && bb.index < 32u && bb.offset < buf->length) {
                    uint32_t bslot = bb.index & 15u;
                    vk_sync_buffer_host_to_dev(c, buf);
                    if (set == VMIA_VK_SET_COMPUTE) {
                        cur_cbs[bslot] = buf;
                        buf->has_synced = 0;
                        int rb_dup = 0;
                        for (uint32_t ri = 0; ri < readback_buf_n; ++ri)
                            if (readback_bufs[ri] == buf) { rb_dup = 1; break; }
                        if (!rb_dup && readback_buf_n < 64u) readback_bufs[readback_buf_n++] = buf;
                    } else {
                        cur_fbs[bslot] = buf;
                    }
                    cur_stage_boffs[set][bslot] = bb.offset;
                    uint64_t aligned_off = (bb.offset & 3ull) ? (bb.offset & ~255ull) : (bb.offset & ~1023ull);
                    uint32_t sub_words = (uint32_t)((bb.offset - aligned_off) >> 2);
                    VkDescriptorBufferInfo new_bi = {buf->buf, aligned_off, buf->length - aligned_off};
                    if (!vk_buf_info_eq(stage_bufs[set][bslot], new_bi)) {
                        stage_bufs[set][bslot] = new_bi;
                        desc_dirty[set] = 1;
                    }
                    vk_pc_set_sub_words(&pc, set, bslot, sub_words);
                    pc_dirty = 1;
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER_OFFSET || hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER_OFFSET ||
                        hdr.op == VMIA_GPU_CMD_SET_TILE_BUFFER_OFFSET) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                uint32_t set = (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER_OFFSET || hdr.op == VMIA_GPU_CMD_SET_TILE_BUFFER_OFFSET)
                                   ? VMIA_VK_SET_COMPUTE : VMIA_VK_SET_FRAGMENT;
                uint32_t bslot = bb.index & 15u;
                VkGpuBuffer *buf = (bb.index < 32u)
                                       ? (set == VMIA_VK_SET_COMPUTE ? cur_cbs[bslot] : cur_fbs[bslot])
                                       : NULL;
                if (buf && buf->buf && bb.offset < buf->length) {
                    cur_stage_boffs[set][bslot] = bb.offset;
                    uint64_t aligned_off = (bb.offset & 3ull) ? (bb.offset & ~255ull) : (bb.offset & ~1023ull);
                    uint32_t sub_words = (uint32_t)((bb.offset - aligned_off) >> 2);
                    VkDescriptorBufferInfo new_bi = {buf->buf, aligned_off, buf->length - aligned_off};
                    if (!vk_buf_info_eq(stage_bufs[set][bslot], new_bi)) {
                        stage_bufs[set][bslot] = new_bi;
                        desc_dirty[set] = 1;
                    }
                    vk_pc_set_sub_words(&pc, set, bslot, sub_words);
                    pc_dirty = 1;
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_VERTEX_TEXTURE || hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE ||
                        hdr.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE || hdr.op == VMIA_GPU_CMD_SET_TILE_TEXTURE) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindSlot) && gctx) {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, p, sizeof(bs));
                VkGpuTexture *tex = (VkGpuTexture *)kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                uint32_t set = (hdr.op == VMIA_GPU_CMD_SET_VERTEX_TEXTURE)
                                   ? VMIA_VK_SET_VERTEX
                                   : ((hdr.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE || hdr.op == VMIA_GPU_CMD_SET_TILE_TEXTURE)
                                          ? VMIA_VK_SET_COMPUTE
                                          : VMIA_VK_SET_FRAGMENT);
                if (bs.index < 128u) {
                    uint32_t tslot = air_vk_tex_slot(bs.index);
                    VkDescriptorImageInfo new_img;
                    if (tex && tex->view) {
                        uint32_t img_lay = (vk_tex_layout(tex) == VK_IMAGE_LAYOUT_GENERAL)
                                               ? VK_IMAGE_LAYOUT_GENERAL
                                               : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        VkImageView sample_v = tex->depth_sample_view ? tex->depth_sample_view : tex->view;
                        new_img = (VkDescriptorImageInfo){0, sample_v, img_lay};
                        cur_stage_texs[set][tslot] = tex;
                        if (bs.index < VMIA_VK_MAX_STORAGE_IMAGES && tex->has_storage_usage) {
                            VkDescriptorImageInfo new_simg = {0, tex->storage_view ? tex->storage_view : tex->view, VK_IMAGE_LAYOUT_GENERAL};
                            if (!vk_img_info_eq(stage_simgs[set][bs.index], new_simg)) {
                                stage_simgs[set][bs.index] = new_simg;
                                desc_dirty[set] = 1;
                            }
                            if (set == VMIA_VK_SET_COMPUTE) cur_comp_texs[bs.index] = tex;
                        } else if (set == VMIA_VK_SET_COMPUTE && bs.index < VMIA_VK_MAX_STORAGE_IMAGES) {
                            cur_comp_texs[bs.index] = NULL;
                        }
                    } else {
                        new_img = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                        cur_stage_texs[set][tslot] = NULL;
                        if (bs.index < VMIA_VK_MAX_STORAGE_IMAGES) {
                            VkDescriptorImageInfo empty_simg = {0, 0, 0};
                            if (!vk_img_info_eq(stage_simgs[set][bs.index], empty_simg)) {
                                stage_simgs[set][bs.index] = empty_simg;
                                desc_dirty[set] = 1;
                            }
                            if (set == VMIA_VK_SET_COMPUTE) cur_comp_texs[bs.index] = NULL;
                        }
                    }
                    if (!vk_img_info_eq(stage_imgs[set][tslot], new_img)) {
                        stage_imgs[set][tslot] = new_img;
                        desc_dirty[set] = 1;
                    }
                    if (g_vk_trace && set == VMIA_VK_SET_FRAGMENT) {
                        fprintf(stderr, "  [vk-ftex] slot=%u handle=%u(%ux%u fmt=%u)\n",
                                bs.index, bs.handle, tex ? tex->width : 0, tex ? tex->height : 0,
                                tex ? tex->pixel_format : 0);
                    }
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_VERTEX_SAMPLER || hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER ||
                        hdr.op == VMIA_GPU_CMD_SET_COMPUTE_SAMPLER || hdr.op == VMIA_GPU_CMD_SET_TILE_SAMPLER) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindSlot) && gctx) {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, p, sizeof(bs));
                VkGpuSampler *smp = (VkGpuSampler *)kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_SAMPLER);
                uint32_t set = (hdr.op == VMIA_GPU_CMD_SET_VERTEX_SAMPLER)
                                   ? VMIA_VK_SET_VERTEX
                                   : ((hdr.op == VMIA_GPU_CMD_SET_COMPUTE_SAMPLER || hdr.op == VMIA_GPU_CMD_SET_TILE_SAMPLER)
                                          ? VMIA_VK_SET_COMPUTE
                                          : VMIA_VK_SET_FRAGMENT);
                if (smp && smp->sampler && bs.index < VMIA_VK_MAX_SAMPLERS) {
                    VkSampler use_smp = smp->sampler;
                    VkSampler use_cmp = smp->cmp_sampler;
                    if (hdr.size >= sizeof(VmiaGpuCmdSamplerLod)) {
                        VmiaGpuCmdSamplerLod sl;
                        memcpy(&sl, p, sizeof(sl));
                        if (sl.has_lod) {
                            vk_sampler_resolve_lod(c, smp, sl.lod_min, sl.lod_max, &use_smp, &use_cmp);
                        }
                    }
                    VkDescriptorImageInfo new_smp = {use_smp, 0, 0};
                    if (!vk_img_info_eq(stage_smps[set][bs.index], new_smp) ||
                        stage_cmp_smps[set][bs.index] != use_cmp) {
                        stage_smps[set][bs.index] = new_smp;
                        stage_cmp_smps[set][bs.index] = use_cmp;
                        desc_dirty[set] = 1;
                    }
                    uint32_t prev_unnorm = pc.unnorm_sampler_mask;
                    vk_pc_set_sampler_unnorm(&pc, set, bs.index, !smp->normalized_coords,
                                             smp->base_sci.minFilter == 0u && smp->base_sci.magFilter == 0u);
                    if (pc.unnorm_sampler_mask != prev_unnorm) pc_dirty = 1;
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_VIEWPORT && hdr.size >= sizeof(VmiaGpuCmdViewport) && cb && in_rp &&
                       c->cmd_set_vp) {
                VmiaGpuCmdViewport v;
                memcpy(&v, p, sizeof(v));
                if (g_vk_trace >= 2) {
                    fprintf(stderr, "  [vk-vp] %.1f,%.1f %.1fx%.1f\n", v.origin_x, v.origin_y, v.width, v.height);
                }
                VkViewport vp = {(float)v.origin_x, (float)(v.origin_y + v.height), (float)v.width, -(float)v.height,
                                 (float)v.znear, (float)v.zfar};
                cur_vps[0] = vp;
                cur_vp_count = 1u;
                c->cmd_set_vp(cb, 0, 1, &vp);
            } else if (hdr.op == VMIA_GPU_CMD_SET_SCISSOR && hdr.size >= sizeof(VmiaGpuCmdScissor) && cb && in_rp &&
                       c->cmd_set_scissor) {
                VmiaGpuCmdScissor s;
                memcpy(&s, p, sizeof(s));
                if (g_vk_trace >= 2) {
                    fprintf(stderr, "  [vk-sc] %u,%u %ux%u\n", s.x, s.y, s.width, s.height);
                }
                VkRect2D sc = {(int32_t)s.x, (int32_t)s.y, s.width, s.height};
                cur_scissors[0] = sc;
                cur_scissor_count = 1u;
                c->cmd_set_scissor(cb, 0, 1, &sc);
            } else if (hdr.op == VMIA_GPU_CMD_DRAW_PRIMITIVES && hdr.size >= sizeof(VmiaGpuCmdDrawPrimitives) &&
                       cb && in_rp && (cur_gfx || (cur_pso && cur_pso->vmod && (cur_pso->fmod || cur_pso->has_depth || cur_pso->raster_discard) && cur_pso->rp)) && c->cmd_draw) {
                if (shadow_cache) {
                    shadow_cache->checked_draws++;
                    vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_VERTEX, &desc_dirty[VMIA_VK_SET_VERTEX],
                                         stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                         stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                    vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_FRAGMENT, &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                         stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                         stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                         stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                    vk_shadow_verify_pc(shadow_cache, &pc_dirty, &pc);
                }
                if (cur_pso) {
                    vk_apply_argbuf_stage(c, gctx, cur_pso->vfn_ref, VMIA_VK_SET_VERTEX, cur_vbs, cur_stage_boffs[VMIA_VK_SET_VERTEX],
                                          stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], stage_simgs[VMIA_VK_SET_VERTEX],
                                          stage_smps[VMIA_VK_SET_VERTEX], stage_cmp_smps[VMIA_VK_SET_VERTEX], cur_stage_texs[VMIA_VK_SET_VERTEX],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_VERTEX]);
                    vk_apply_argbuf_stage(c, gctx, cur_pso->ffn_ref, VMIA_VK_SET_FRAGMENT, cur_fbs, cur_stage_boffs[VMIA_VK_SET_FRAGMENT],
                                          stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], stage_simgs[VMIA_VK_SET_FRAGMENT],
                                          stage_smps[VMIA_VK_SET_FRAGMENT], stage_cmp_smps[VMIA_VK_SET_FRAGMENT], cur_stage_texs[VMIA_VK_SET_FRAGMENT],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_FRAGMENT]);
                }
                vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], &desc_dirty[VMIA_VK_SET_VERTEX],
                                          (cur_pso && g_vk_trace < 3) ? cur_pso->vs_tex_mask : 0xFFFFu);
                vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                          (cur_pso && g_vk_trace < 3) ? cur_pso->fs_tex_mask : 0xFFFFu);
                if (desc_dirty[VMIA_VK_SET_VERTEX] || desc_dirty[VMIA_VK_SET_FRAGMENT]) {
                    vk_flush_gfx_sets(c, cb, desc_dirty[VMIA_VK_SET_VERTEX], desc_dirty[VMIA_VK_SET_FRAGMENT],
                                      ds_cursor, stage_bufs, stage_imgs, stage_smps, stage_in_atts,
                                      stage_simgs[VMIA_VK_SET_FRAGMENT], stage_cmp_smps, cur_pso);
                    if (shadow_cache && desc_dirty[VMIA_VK_SET_VERTEX])
                        vk_shadow_record_set(shadow_cache, VMIA_VK_SET_VERTEX,
                                             stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                             stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                    if (shadow_cache && desc_dirty[VMIA_VK_SET_FRAGMENT])
                        vk_shadow_record_set(shadow_cache, VMIA_VK_SET_FRAGMENT,
                                             stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                             stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                             stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                    desc_dirty[VMIA_VK_SET_VERTEX] = 0;
                    desc_dirty[VMIA_VK_SET_FRAGMENT] = 0;
                }
                VmiaGpuCmdDrawPrimitives dr;
                memcpy(&dr, p, sizeof(dr));
                if (pc.v_base_instance != dr.base_instance || pc.v_base_vertex != dr.vertex_start) {
                    pc.v_base_instance = dr.base_instance;
                    pc.v_base_vertex = dr.vertex_start;
                    pc_dirty = 1;
                }
                if (pc_dirty && c->cmd_push_constants && c->empty_layout) {
                    c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                    if (shadow_cache) { shadow_cache->pc = pc; shadow_cache->pc_valid = 1; }
                    pc_dirty = 0;
                }
                // Subpass self-dependency barrier is only needed when the fragment shader reads
                // a SubpassData input attachment. Skip inside MSAA passes on Apple Silicon
                // (KosmicKrisp/Metal), where Metal TBDR orders tile-local programmable blending
                // natively and an MSAA subpass barrier triggers IOGPU GPURestart / DEVICE_LOST.
                if (rp_draw_count > 0 && cur_pso && cur_pso->fs_uses_input_att &&
                    !(c->is_apple_gpu && cur_rt && cur_rt->sample_count > 1u) && c->cmd_barrier) {
                    VkMemoryBarrier mb = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
                    };
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT,
                                   1, &mb, 0, NULL, 0, NULL);
                }
                int bary_strip_exp = (cur_pso && cur_pso->fs_has_barycentric && dr.primitive_type == 4u &&
                                      dr.vertex_count >= 3u && cur_pso->raw_vlayout_count > 0u && c->cmd_bind_vbs);
                uint32_t eff_prim = bary_strip_exp ? 3u : dr.primitive_type;
                if (cur_pso) {
                    VkPipeline tp = vk_pso_for_state(c, cur_pso, eff_prim, cur_ds, cur_cull, cur_front, cur_fill, cur_depth_clamp, cur_rp, cur_rp_has_resolve, cur_rp_force_1x);
                    if (tp && tp != cur_gfx) {
                        cur_gfx = tp;
                        c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_gfx);
                        if (cur_ds && (cur_ds->desc.front_stencil.enabled || cur_ds->desc.back_stencil.enabled) && c->cmd_set_stencil_ref) {
                            c->cmd_set_stencil_ref(cb, 1u, cur_stencil_front);
                            c->cmd_set_stencil_ref(cb, 2u, cur_stencil_back);
                        }
                    }
                }
                if (!cur_gfx) {
                    p += hdr.size;
                    continue;
                }
                if (g_vk_trace) {
                    fprintf(stderr, "[vk-draw] prim=%u vc=%u vs=%s fs=%s a0(bl=%u,%u/%u,wm=0x%x) a1(bl=%u,%u/%u,wm=0x%x)\n",
                            dr.primitive_type, dr.vertex_count,
                            cur_pso ? cur_pso->vname : "?", cur_pso ? cur_pso->fname : "?",
                            cur_pso ? cur_pso->cbas[0].blendEnable : 0,
                            cur_pso ? cur_pso->cbas[0].srcColorBlendFactor : 0,
                            cur_pso ? cur_pso->cbas[0].dstColorBlendFactor : 0,
                            cur_pso ? cur_pso->cbas[0].colorWriteMask : 0,
                            (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].blendEnable : 0,
                            (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].srcColorBlendFactor : 0,
                            (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].dstColorBlendFactor : 0,
                            (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].colorWriteMask : 0);
                }
                if (c->cmd_bind_vbs && cur_pso) {
                    if (cur_pso->vb_needs_remap) {
                        for (uint32_t k = 0u; k < cur_pso->vb_count; ++k) {
                            uint32_t ms = cur_pso->vb_metal_slot[k];
                            VkBuffer vh = (ms < 32u && cur_vb_h[ms]) ? cur_vb_h[ms] : c->dummy_buf;
                            VkDeviceSize vo = (ms < 32u && cur_vb_h[ms]) ? cur_vb_offs[ms] : 0u;
                            c->cmd_bind_vbs(cb, k, 1u, &vh, &vo);
                        }
                        vb_remapped_dirty = 1;
                    } else if (vb_remapped_dirty) {
                        c->cmd_bind_vbs(cb, 0u, VMIA_VK_MAX_VB_SLOTS, cur_vb_h, cur_vb_offs);
                        vb_remapped_dirty = 0;
                    }
                }
                uint32_t inst_cnt = dr.instance_count ? dr.instance_count : 1u;
                uint32_t amp_passes = (cur_amp_count > 1u) ? cur_amp_count : 1u;
                uint32_t vp_passes = (amp_passes > 1u)
                                         ? amp_passes
                                         : ((cur_pso && cur_pso->vs_has_vp_idx && (cur_vp_count > 1u || cur_scissor_count > 1u))
                                                ? (cur_vp_count > cur_scissor_count ? cur_vp_count : cur_scissor_count)
                                                : 1u);
                for (uint32_t vpi = 0; vpi < vp_passes; ++vpi) {
                    if (vp_passes > 1u) {
                        uint32_t sel_vp = (amp_passes > 1u) ? cur_amp_vp_idx[vpi] : vpi;
                        if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[sel_vp < cur_vp_count ? sel_vp : 0]);
                        if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[sel_vp < cur_scissor_count ? sel_vp : 0]);
                        pc.flags = (amp_passes > 1u) ? ((vpi << 16u) | (sel_vp & 0xFFFFu)) : vpi;
                        if (c->cmd_push_constants && c->empty_layout)
                            c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                    }
                    if (!c->has_vtx_divisor && cur_pso && cur_pso->ndiv > 0 && c->cmd_bind_vbs) {
                        for (uint32_t ii = 0; ii < inst_cnt; ++ii) {
                            for (uint32_t di_idx = 0; di_idx < cur_pso->ndiv; ++di_idx) {
                                uint32_t bi = cur_pso->vdivs[di_idx].binding;
                                uint32_t sr = cur_pso->vdivs[di_idx].divisor;
                                if (bi < VMIA_VK_MAX_BUFFERS && cur_vb_h[bi] && sr > 0u) {
                                    VkDeviceSize off = cur_vb_offs[bi] +
                                                       (VkDeviceSize)(dr.base_instance + (ii / sr)) *
                                                           (VkDeviceSize)cur_pso->vdiv_strides[di_idx];
                                    c->cmd_bind_vbs(cb, bi, 1, &cur_vb_h[bi], &off);
                                }
                            }
                            c->cmd_draw(cb, dr.vertex_count, 1u, dr.vertex_start, dr.base_instance + ii);
                        }
                        for (uint32_t di_idx = 0; di_idx < cur_pso->ndiv; ++di_idx) {
                            uint32_t bi = cur_pso->vdivs[di_idx].binding;
                            if (bi < VMIA_VK_MAX_BUFFERS && cur_vb_h[bi]) {
                                c->cmd_bind_vbs(cb, bi, 1, &cur_vb_h[bi], &cur_vb_offs[bi]);
                            }
                        }
                    } else if (bary_strip_exp) {
                        uint32_t ntris = dr.vertex_count - 2u;
                        uint32_t out_vc = ntris * 3u;
                        uint32_t exp_mask = 0u;
                        uint32_t saved_bv = pc.v_base_vertex;
                        for (uint32_t li = 0u; li < cur_pso->raw_vlayout_count; ++li) {
                            uint32_t bi = cur_pso->raw_vlayouts[li].index & 15u;
                            uint32_t sf = cur_pso->raw_vlayouts[li].step_function;
                            uint32_t stride = cur_pso->raw_vlayouts[li].stride;
                            if (sf != 1u || stride == 0u || !cur_vbs[bi] || !cur_vbs[bi]->mapped) continue;
                            vk_sync_buffer_host_to_dev(c, cur_vbs[bi]);
                            uint64_t nbytes = (uint64_t)out_vc * (uint64_t)stride;
                            if (nbytes == 0ull || nbytes > (2u * 1024u * 1024u)) continue;
                            uint32_t naligned = ((uint32_t)nbytes + 255u) & ~255u;
                            uint32_t eoff = 0u;
                            VkInlinePage *epg = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, naligned, &eoff);
                            if (!epg || !epg->mapped) continue;
                            uint8_t *dst = (uint8_t *)epg->mapped + eoff;
                            const uint8_t *src_vb = (const uint8_t *)cur_vbs[bi]->mapped + cur_stage_boffs[VMIA_VK_SET_VERTEX][bi];
                            uint64_t src_rem = (cur_vbs[bi]->length > cur_stage_boffs[VMIA_VK_SET_VERTEX][bi])
                                                   ? (cur_vbs[bi]->length - cur_stage_boffs[VMIA_VK_SET_VERTEX][bi]) : 0ull;
                            for (uint32_t t = 0u; t < ntris; ++t) {
                                uint32_t idx3[3] = {
                                    dr.vertex_start + t,
                                    dr.vertex_start + ((t & 1u) ? (t + 2u) : (t + 1u)),
                                    dr.vertex_start + ((t & 1u) ? (t + 1u) : (t + 2u)),
                                };
                                for (uint32_t k = 0u; k < 3u; ++k) {
                                    uint32_t oi = t * 3u + k;
                                    if ((uint64_t)(idx3[k] + 1u) * (uint64_t)stride <= src_rem) {
                                        memcpy(dst + (size_t)oi * stride, src_vb + (size_t)idx3[k] * stride, stride);
                                    } else {
                                        memset(dst + (size_t)oi * stride, 0, stride);
                                    }
                                }
                            }
                            VkDeviceSize bo = eoff;
                            c->cmd_bind_vbs(cb, bi, 1u, &epg->buf, &bo);
                            exp_mask |= (1u << bi);
                        }
                        if (exp_mask) {
                            pc.v_base_vertex = 0u;
                            if (c->cmd_push_constants && c->empty_layout)
                                c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                            c->cmd_draw(cb, out_vc, inst_cnt, 0u, dr.base_instance);
                            pc.v_base_vertex = saved_bv;
                            pc_dirty = 1;
                            for (uint32_t bi = 0u; bi < VMIA_VK_MAX_VB_SLOTS; ++bi) {
                                if ((exp_mask & (1u << bi)) && cur_vb_h[bi]) {
                                    c->cmd_bind_vbs(cb, bi, 1u, &cur_vb_h[bi], &cur_vb_offs[bi]);
                                }
                            }
                        } else {
                            c->cmd_draw(cb, dr.vertex_count, inst_cnt, dr.vertex_start, dr.base_instance);
                        }
                    } else {
                        c->cmd_draw(cb, dr.vertex_count, inst_cnt, dr.vertex_start, dr.base_instance);
                    }
                }
                if (vp_passes > 1u) {
                    if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[0]);
                    if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[0]);
                    pc.flags = 0u;
                    pc_dirty = 1;
                }
                if (cur_pso && cur_pso->vs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_vbs);
                if (cur_pso && cur_pso->fs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_fbs);
                stat_draws++;
                rp_draw_count++;
            } else if (hdr.op == VMIA_GPU_CMD_DRAW_INDEXED && hdr.size >= sizeof(VmiaGpuCmdDrawIndexed) &&
                       cb && in_rp && (cur_gfx || (cur_pso && cur_pso->vmod && (cur_pso->fmod || cur_pso->has_depth || cur_pso->raster_discard) && cur_pso->rp)) && gctx && c->cmd_bind_ib && c->cmd_draw_indexed) {
                VmiaGpuCmdDrawIndexed di;
                memcpy(&di, p, sizeof(di));
                VkGpuBuffer *ib = (VkGpuBuffer *)kernel_gpu_lookup(gctx, di.index_buffer, VMIA_GPU_OBJ_BUFFER);
                uint64_t idx_bytes = (uint64_t)di.index_count * (di.index_type ? 4ull : 2ull);
                if (ib && ib->buf && idx_bytes > 0 && di.index_buffer_offset + idx_bytes <= ib->length) {
                    vk_sync_buffer_host_to_dev(c, ib);
                    if (shadow_cache) {
                        shadow_cache->checked_draws++;
                        vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_VERTEX, &desc_dirty[VMIA_VK_SET_VERTEX],
                                             stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                             stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                        vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_FRAGMENT, &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                             stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                             stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                             stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                        vk_shadow_verify_pc(shadow_cache, &pc_dirty, &pc);
                    }
                    if (cur_pso) {
                    vk_apply_argbuf_stage(c, gctx, cur_pso->vfn_ref, VMIA_VK_SET_VERTEX, cur_vbs, cur_stage_boffs[VMIA_VK_SET_VERTEX],
                                          stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], stage_simgs[VMIA_VK_SET_VERTEX],
                                          stage_smps[VMIA_VK_SET_VERTEX], stage_cmp_smps[VMIA_VK_SET_VERTEX], cur_stage_texs[VMIA_VK_SET_VERTEX],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_VERTEX]);
                    vk_apply_argbuf_stage(c, gctx, cur_pso->ffn_ref, VMIA_VK_SET_FRAGMENT, cur_fbs, cur_stage_boffs[VMIA_VK_SET_FRAGMENT],
                                          stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], stage_simgs[VMIA_VK_SET_FRAGMENT],
                                          stage_smps[VMIA_VK_SET_FRAGMENT], stage_cmp_smps[VMIA_VK_SET_FRAGMENT], cur_stage_texs[VMIA_VK_SET_FRAGMENT],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_FRAGMENT]);
                }
                vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], &desc_dirty[VMIA_VK_SET_VERTEX],
                                          (cur_pso && g_vk_trace < 3) ? cur_pso->vs_tex_mask : 0xFFFFu);
                    vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                              (cur_pso && g_vk_trace < 3) ? cur_pso->fs_tex_mask : 0xFFFFu);
                    if (desc_dirty[VMIA_VK_SET_VERTEX] || desc_dirty[VMIA_VK_SET_FRAGMENT]) {
                        vk_flush_gfx_sets(c, cb, desc_dirty[VMIA_VK_SET_VERTEX], desc_dirty[VMIA_VK_SET_FRAGMENT],
                                          ds_cursor, stage_bufs, stage_imgs, stage_smps, stage_in_atts,
                                          stage_simgs[VMIA_VK_SET_FRAGMENT], stage_cmp_smps, cur_pso);
                        if (shadow_cache && desc_dirty[VMIA_VK_SET_VERTEX])
                            vk_shadow_record_set(shadow_cache, VMIA_VK_SET_VERTEX,
                                                 stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                                 stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                        if (shadow_cache && desc_dirty[VMIA_VK_SET_FRAGMENT])
                            vk_shadow_record_set(shadow_cache, VMIA_VK_SET_FRAGMENT,
                                                 stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                                 stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                                 stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                        desc_dirty[VMIA_VK_SET_VERTEX] = 0;
                        desc_dirty[VMIA_VK_SET_FRAGMENT] = 0;
                    }
                    if (pc.v_base_instance != di.base_instance || pc.v_base_vertex != (uint32_t)di.base_vertex) {
                        pc.v_base_instance = di.base_instance;
                        pc.v_base_vertex = (uint32_t)di.base_vertex;
                        pc_dirty = 1;
                    }
                    if (pc_dirty && c->cmd_push_constants && c->empty_layout) {
                        c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        if (shadow_cache) { shadow_cache->pc = pc; shadow_cache->pc_valid = 1; }
                        pc_dirty = 0;
                    }
                    if (rp_draw_count > 0 && cur_pso && cur_pso->fs_uses_input_att &&
                        !(c->is_apple_gpu && cur_rt && cur_rt->sample_count > 1u) && c->cmd_barrier) {
                        VkMemoryBarrier mb = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT,
                                       1, &mb, 0, NULL, 0, NULL);
                    }
                    int bary_idx_strip = (cur_pso && cur_pso->fs_has_barycentric && di.primitive_type == 4u &&
                                          di.index_count >= 3u && cur_pso->raw_vlayout_count > 0u && ib->mapped && c->cmd_bind_vbs && c->cmd_draw);
                    uint32_t eff_di_prim = bary_idx_strip ? 3u : di.primitive_type;
                    if (cur_pso) {
                        VkPipeline tp = vk_pso_for_state(c, cur_pso, eff_di_prim, cur_ds, cur_cull, cur_front, cur_fill, cur_depth_clamp, cur_rp, cur_rp_has_resolve, cur_rp_force_1x);
                        if (tp && tp != cur_gfx) {
                            cur_gfx = tp;
                            c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_gfx);
                            if (cur_ds && (cur_ds->desc.front_stencil.enabled || cur_ds->desc.back_stencil.enabled) && c->cmd_set_stencil_ref) {
                                c->cmd_set_stencil_ref(cb, 1u, cur_stencil_front);
                                c->cmd_set_stencil_ref(cb, 2u, cur_stencil_back);
                            }
                        }
                    }
                    if (!cur_gfx) {
                        p += hdr.size;
                        continue;
                    }
                    if (g_vk_trace) {
                        fprintf(stderr, "[vk-drawi] prim=%u ic=%u inst=%u bv=%d bi=%u it=%u vs=%s fs=%s a0(bl=%u,%u/%u,wm=0x%x) a1(bl=%u,%u/%u,wm=0x%x)\n",
                                di.primitive_type, di.index_count, di.instance_count, di.base_vertex, di.base_instance, di.index_type,
                                cur_pso ? cur_pso->vname : "?", cur_pso ? cur_pso->fname : "?",
                                cur_pso ? cur_pso->cbas[0].blendEnable : 0,
                                cur_pso ? cur_pso->cbas[0].srcColorBlendFactor : 0,
                                cur_pso ? cur_pso->cbas[0].dstColorBlendFactor : 0,
                                cur_pso ? cur_pso->cbas[0].colorWriteMask : 0,
                                (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].blendEnable : 0,
                                (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].srcColorBlendFactor : 0,
                                (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].dstColorBlendFactor : 0,
                                (cur_pso && cur_pso->natt > 1) ? cur_pso->cbas[1].colorWriteMask : 0);
                    }
                    if (g_vk_trace >= 3) {
                        uint32_t ms0 = (cur_pso && cur_pso->vb_needs_remap && cur_pso->vb_count) ? cur_pso->vb_metal_slot[0] : 0u;
                        fprintf(stderr, "  [vk-di-detail] pso=%p ib=%p off=%llu len=%llu it=%u bv=%d bi=%u cull=%u front=%u dcmp=%u dw=%u hd=%u remap=%u vbc=%u ms0=%u vb0_real=%d\n",
                                (void *)cur_gfx, (void *)ib->buf, (unsigned long long)di.index_buffer_offset,
                                (unsigned long long)ib->length, di.index_type, di.base_vertex, di.base_instance,
                                cur_cull, cur_front, cur_ds ? cur_ds->desc.depth_compare : 99u,
                                cur_ds ? cur_ds->desc.depth_write_enabled : 0u, cur_pso ? cur_pso->has_depth : 0u,
                                cur_pso ? cur_pso->vb_needs_remap : 0u, cur_pso ? cur_pso->vb_count : 0u,
                                ms0, (ms0 < 32u && cur_vb_h[ms0] && cur_vb_h[ms0] != c->dummy_buf) ? 1 : 0);
                        fflush(stderr);
                    }
                    uint64_t idx_stride = di.index_type ? 4ull : 2ull;
                    if (di.index_buffer_offset > ib->length ||
                        (uint64_t)di.index_count * idx_stride > ib->length - di.index_buffer_offset) {
                        if (g_vk_trace) {
                            fprintf(stderr, "[vk-drawi] skip OOB ib off=%llu cnt=%u stride=%llu len=%llu\n",
                                    (unsigned long long)di.index_buffer_offset, di.index_count,
                                    (unsigned long long)idx_stride, (unsigned long long)ib->length);
                        }
                        p += hdr.size;
                        continue;
                    }
                    c->cmd_bind_ib(cb, ib->buf, di.index_buffer_offset, di.index_type ? 1u : 0u);
                    int scaled_this_draw = 0;
                    if (c->is_software && cur_pso && cur_pso->fwords >= 65536u && cur_rt &&
                        rp_draw_count == 0u && rp_load_action != 1u &&
                        cur_rt->width >= 640u && cur_rt->height >= 360u &&
                        c->cmd_set_vp && c->cmd_set_scissor && c->cmd_copy_img && c->cmd_blit_img) {
                        uint32_t sw = cur_rt->width / 4u;
                        uint32_t sh = cur_rt->height / 4u;
                        VkViewport mvp = {0.0f, (float)sh, (float)sw, -(float)sh, 0.0f, 1.0f};
                        VkRect2D msc = {0, 0, sw, sh};
                        c->cmd_set_vp(cb, 0, 1, &mvp);
                        c->cmd_set_scissor(cb, 0, 1, &msc);
                        rp_mega_scaled = 1;
                        rp_mega_w = sw;
                        rp_mega_h = sh;
                        scaled_this_draw = 1;
                    }
                    if (c->cmd_bind_vbs && cur_pso) {
                        if (cur_pso->vb_needs_remap) {
                            for (uint32_t k = 0u; k < cur_pso->vb_count; ++k) {
                                uint32_t ms = cur_pso->vb_metal_slot[k];
                                VkBuffer vh = (ms < 32u && cur_vb_h[ms]) ? cur_vb_h[ms] : c->dummy_buf;
                                VkDeviceSize vo = (ms < 32u && cur_vb_h[ms]) ? cur_vb_offs[ms] : 0u;
                                c->cmd_bind_vbs(cb, k, 1u, &vh, &vo);
                            }
                            vb_remapped_dirty = 1;
                        } else if (vb_remapped_dirty) {
                            c->cmd_bind_vbs(cb, 0u, VMIA_VK_MAX_VB_SLOTS, cur_vb_h, cur_vb_offs);
                            vb_remapped_dirty = 0;
                        }
                    }
                    uint32_t inst_cnt = di.instance_count ? di.instance_count : 1u;
                    uint32_t amp_passes = (cur_amp_count > 1u) ? cur_amp_count : 1u;
                    uint32_t vp_passes = (amp_passes > 1u)
                                             ? amp_passes
                                             : ((cur_pso && cur_pso->vs_has_vp_idx && (cur_vp_count > 1u || cur_scissor_count > 1u))
                                                    ? (cur_vp_count > cur_scissor_count ? cur_vp_count : cur_scissor_count)
                                                    : 1u);
                    for (uint32_t vpi = 0; vpi < vp_passes; ++vpi) {
                        if (vp_passes > 1u) {
                            uint32_t sel_vp = (amp_passes > 1u) ? cur_amp_vp_idx[vpi] : vpi;
                            if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[sel_vp < cur_vp_count ? sel_vp : 0]);
                            if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[sel_vp < cur_scissor_count ? sel_vp : 0]);
                            pc.flags = (amp_passes > 1u) ? ((vpi << 16u) | (sel_vp & 0xFFFFu)) : vpi;
                            if (c->cmd_push_constants && c->empty_layout)
                                c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        }
                        if (!c->has_vtx_divisor && cur_pso && cur_pso->ndiv > 0 && c->cmd_bind_vbs) {
                            for (uint32_t ii = 0; ii < inst_cnt; ++ii) {
                                for (uint32_t di_idx = 0; di_idx < cur_pso->ndiv; ++di_idx) {
                                    uint32_t bi = cur_pso->vdivs[di_idx].binding;
                                    uint32_t sr = cur_pso->vdivs[di_idx].divisor;
                                    if (bi < VMIA_VK_MAX_BUFFERS && cur_vb_h[bi] && sr > 0u) {
                                        VkDeviceSize off = cur_vb_offs[bi] +
                                                           (VkDeviceSize)(di.base_instance + (ii / sr)) *
                                                               (VkDeviceSize)cur_pso->vdiv_strides[di_idx];
                                        c->cmd_bind_vbs(cb, bi, 1, &cur_vb_h[bi], &off);
                                    }
                                }
                                c->cmd_draw_indexed(cb, di.index_count, 1u, 0, di.base_vertex, di.base_instance + ii);
                            }
                            for (uint32_t di_idx = 0; di_idx < cur_pso->ndiv; ++di_idx) {
                                uint32_t bi = cur_pso->vdivs[di_idx].binding;
                                if (bi < VMIA_VK_MAX_BUFFERS && cur_vb_h[bi]) {
                                    c->cmd_bind_vbs(cb, bi, 1, &cur_vb_h[bi], &cur_vb_offs[bi]);
                                }
                            }
                        } else if (cur_pso && cur_pso->fs_has_barycentric && (di.primitive_type == 3u || bary_idx_strip) &&
                                   cur_pso->raw_vlayout_count > 0u && ib->mapped && c->cmd_bind_vbs && c->cmd_draw) {
                            // Zero-extension indexed [[barycentric_coord]]: expand PerVertex VBs into flat triangle list
                            // so gl_VertexIndex % 3 yields exact (1,0,0)/(0,1,0)/(0,0,1) corners for shared vertices.
                            // Also honors primitive restart (0xFFFF / 0xFFFFFFFF) for indexed triangle strips.
                            uint32_t exp_mask = 0u;
                            uint32_t saved_bv = pc.v_base_vertex;
                            const uint8_t *ib_ptr = (const uint8_t *)ib->mapped + di.index_buffer_offset;
                            uint32_t restart_val = (di.index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu;
                            uint32_t out_vc = di.index_count;
                            if (bary_idx_strip) {
                                uint32_t run_len = 0u, ntris_valid = 0u;
                                for (uint32_t ii = 0u; ii < di.index_count; ++ii) {
                                    uint32_t vidx = 0u;
                                    if (di.index_type == 0u) {
                                        uint16_t u16 = 0u; memcpy(&u16, ib_ptr + (size_t)ii * 2u, 2u); vidx = u16;
                                    } else {
                                        memcpy(&vidx, ib_ptr + (size_t)ii * 4u, 4u);
                                    }
                                    if (vidx == restart_val) { run_len = 0u; continue; }
                                    run_len++;
                                    if (run_len >= 3u) ntris_valid++;
                                }
                                out_vc = ntris_valid * 3u;
                            }
                            for (uint32_t li = 0u; li < cur_pso->raw_vlayout_count && out_vc > 0u; ++li) {
                                uint32_t bi = cur_pso->raw_vlayouts[li].index & 15u;
                                uint32_t sf = cur_pso->raw_vlayouts[li].step_function;
                                uint32_t stride = cur_pso->raw_vlayouts[li].stride;
                                if (sf != 1u || stride == 0u || !cur_vbs[bi] || !cur_vbs[bi]->mapped) continue;
                                vk_sync_buffer_host_to_dev(c, cur_vbs[bi]);
                                uint64_t nbytes = (uint64_t)out_vc * (uint64_t)stride;
                                if (nbytes == 0ull || nbytes > (2u * 1024u * 1024u)) continue;
                                uint32_t naligned = ((uint32_t)nbytes + 255u) & ~255u;
                                uint32_t eoff = 0u;
                                VkInlinePage *epg = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, naligned, &eoff);
                                if (!epg || !epg->mapped) continue;
                                uint8_t *dst = (uint8_t *)epg->mapped + eoff;
                                const uint8_t *src_vb = (const uint8_t *)cur_vbs[bi]->mapped + cur_stage_boffs[VMIA_VK_SET_VERTEX][bi];
                                uint64_t src_rem = (cur_vbs[bi]->length > cur_stage_boffs[VMIA_VK_SET_VERTEX][bi])
                                                       ? (cur_vbs[bi]->length - cur_stage_boffs[VMIA_VK_SET_VERTEX][bi]) : 0ull;
                                if (bary_idx_strip) {
                                    uint32_t oi = 0u, run_len = 0u, run_v[2] = {0u, 0u};
                                    for (uint32_t ii = 0u; ii < di.index_count && oi + 3u <= out_vc; ++ii) {
                                        uint32_t vidx = 0u;
                                        if (di.index_type == 0u) {
                                            uint16_t u16 = 0u; memcpy(&u16, ib_ptr + (size_t)ii * 2u, 2u); vidx = u16;
                                        } else {
                                            memcpy(&vidx, ib_ptr + (size_t)ii * 4u, 4u);
                                        }
                                        if (vidx == restart_val) { run_len = 0u; continue; }
                                        if (run_len == 0u) { run_v[0] = vidx; run_len = 1u; continue; }
                                        if (run_len == 1u) { run_v[1] = vidx; run_len = 2u; continue; }
                                        uint32_t t = run_len - 2u;
                                        uint32_t tri_v[3] = {
                                            run_v[0],
                                            (t & 1u) ? vidx : run_v[1],
                                            (t & 1u) ? run_v[1] : vidx,
                                        };
                                        for (uint32_t k = 0u; k < 3u; ++k) {
                                            int64_t eff_v = (int64_t)tri_v[k] + (int64_t)di.base_vertex;
                                            if (eff_v >= 0 && (uint64_t)(eff_v + 1) * (uint64_t)stride <= src_rem) {
                                                memcpy(dst + (size_t)(oi + k) * stride, src_vb + (size_t)eff_v * stride, stride);
                                            } else {
                                                memset(dst + (size_t)(oi + k) * stride, 0, stride);
                                            }
                                        }
                                        oi += 3u;
                                        run_v[0] = run_v[1];
                                        run_v[1] = vidx;
                                        run_len++;
                                    }
                                } else {
                                    for (uint32_t oi = 0u; oi < out_vc; ++oi) {
                                        uint32_t vidx = 0u;
                                        if (di.index_type == 0u) {
                                            uint16_t u16 = 0u;
                                            memcpy(&u16, ib_ptr + (size_t)oi * 2u, 2u);
                                            vidx = u16;
                                        } else {
                                            memcpy(&vidx, ib_ptr + (size_t)oi * 4u, 4u);
                                        }
                                        int64_t eff_v = (int64_t)vidx + (int64_t)di.base_vertex;
                                        if (eff_v >= 0 && (uint64_t)(eff_v + 1) * (uint64_t)stride <= src_rem) {
                                            memcpy(dst + (size_t)oi * stride, src_vb + (size_t)eff_v * stride, stride);
                                        } else {
                                            memset(dst + (size_t)oi * stride, 0, stride);
                                        }
                                    }
                                }
                                VkDeviceSize bo = eoff;
                                c->cmd_bind_vbs(cb, bi, 1u, &epg->buf, &bo);
                                exp_mask |= (1u << bi);
                            }
                            if (exp_mask) {
                                pc.v_base_vertex = 0u;
                                if (c->cmd_push_constants && c->empty_layout)
                                    c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                                c->cmd_draw(cb, out_vc, inst_cnt, 0u, di.base_instance);
                                pc.v_base_vertex = saved_bv;
                                pc_dirty = 1;
                                for (uint32_t bi = 0u; bi < VMIA_VK_MAX_VB_SLOTS; ++bi) {
                                    if ((exp_mask & (1u << bi)) && cur_vb_h[bi]) {
                                        c->cmd_bind_vbs(cb, bi, 1u, &cur_vb_h[bi], &cur_vb_offs[bi]);
                                    }
                                }
                            } else {
                                c->cmd_draw_indexed(cb, di.index_count, inst_cnt, 0, di.base_vertex, di.base_instance);
                            }
                        } else {
                            c->cmd_draw_indexed(cb, di.index_count, inst_cnt, 0, di.base_vertex, di.base_instance);
                        }
                    }
                    if (vp_passes > 1u) {
                        if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[0]);
                        if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[0]);
                        pc.flags = 0u;
                        pc_dirty = 1;
                    }
                    if (scaled_this_draw) {
                        VkViewport fvp = {0.0f, (float)cur_rt->height, (float)cur_rt->width, -(float)cur_rt->height, 0.0f, 1.0f};
                        VkRect2D fsc = {0, 0, cur_rt->width, cur_rt->height};
                        c->cmd_set_vp(cb, 0, 1, &fvp);
                        c->cmd_set_scissor(cb, 0, 1, &fsc);
                    }
                    stat_indexed++;
                    if (cur_pso && cur_pso->vs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_vbs);
                    if (cur_pso && cur_pso->fs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_fbs);
                    rp_draw_count++;
                } else if (g_vk_trace >= 2) {
                    fprintf(stderr, "  [vk-di-SKIP] ib=%p buf=%llu off=%llu idx_bytes=%llu len=%llu\n",
                            (void *)ib, (unsigned long long)(ib ? ib->buf : 0),
                            (unsigned long long)di.index_buffer_offset, (unsigned long long)idx_bytes,
                            (unsigned long long)(ib ? ib->length : 0));
                }
            } else if (hdr.op == VMIA_GPU_CMD_DRAW_INDIRECT && hdr.size >= sizeof(VmiaGpuCmdDrawIndirect) &&
                       cb && in_rp && (cur_gfx || (cur_pso && cur_pso->vmod && (cur_pso->fmod || cur_pso->has_depth || cur_pso->raster_discard) && cur_pso->rp)) && gctx && c->cmd_draw_indirect) {
                VmiaGpuCmdDrawIndirect di;
                memcpy(&di, p, sizeof(di));
                VkGpuBuffer *ind = (VkGpuBuffer *)kernel_gpu_lookup(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                if (ind && ind->buf && di.indirect_offset + 16ull <= ind->length) {
                    vk_sync_buffer_host_to_dev(c, ind);
                    if (ind->host_va) {
                        uint32_t iargs[4];
                        memcpy(iargs, (const uint8_t *)ind->host_va + di.indirect_offset, 16u);
                        if (pc.v_base_vertex != iargs[2] || pc.v_base_instance != iargs[3]) {
                            pc.v_base_vertex = iargs[2];
                            pc.v_base_instance = iargs[3];
                            pc_dirty = 1;
                        }
                    }
                    if (shadow_cache) {
                        shadow_cache->checked_draws++;
                        vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_VERTEX, &desc_dirty[VMIA_VK_SET_VERTEX],
                                             stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                             stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                        vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_FRAGMENT, &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                             stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                             stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                             stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                        vk_shadow_verify_pc(shadow_cache, &pc_dirty, &pc);
                    }
                    if (cur_pso) {
                    vk_apply_argbuf_stage(c, gctx, cur_pso->vfn_ref, VMIA_VK_SET_VERTEX, cur_vbs, cur_stage_boffs[VMIA_VK_SET_VERTEX],
                                          stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], stage_simgs[VMIA_VK_SET_VERTEX],
                                          stage_smps[VMIA_VK_SET_VERTEX], stage_cmp_smps[VMIA_VK_SET_VERTEX], cur_stage_texs[VMIA_VK_SET_VERTEX],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_VERTEX]);
                    vk_apply_argbuf_stage(c, gctx, cur_pso->ffn_ref, VMIA_VK_SET_FRAGMENT, cur_fbs, cur_stage_boffs[VMIA_VK_SET_FRAGMENT],
                                          stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], stage_simgs[VMIA_VK_SET_FRAGMENT],
                                          stage_smps[VMIA_VK_SET_FRAGMENT], stage_cmp_smps[VMIA_VK_SET_FRAGMENT], cur_stage_texs[VMIA_VK_SET_FRAGMENT],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_FRAGMENT]);
                }
                vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], &desc_dirty[VMIA_VK_SET_VERTEX],
                                          (cur_pso && g_vk_trace < 3) ? cur_pso->vs_tex_mask : 0xFFFFu);
                    vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                              (cur_pso && g_vk_trace < 3) ? cur_pso->fs_tex_mask : 0xFFFFu);
                    if (desc_dirty[VMIA_VK_SET_VERTEX] || desc_dirty[VMIA_VK_SET_FRAGMENT]) {
                        vk_flush_gfx_sets(c, cb, desc_dirty[VMIA_VK_SET_VERTEX], desc_dirty[VMIA_VK_SET_FRAGMENT],
                                          ds_cursor, stage_bufs, stage_imgs, stage_smps, stage_in_atts,
                                          stage_simgs[VMIA_VK_SET_FRAGMENT], stage_cmp_smps, cur_pso);
                        if (shadow_cache && desc_dirty[VMIA_VK_SET_VERTEX])
                            vk_shadow_record_set(shadow_cache, VMIA_VK_SET_VERTEX,
                                                 stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                                 stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                        if (shadow_cache && desc_dirty[VMIA_VK_SET_FRAGMENT])
                            vk_shadow_record_set(shadow_cache, VMIA_VK_SET_FRAGMENT,
                                                 stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                                 stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                                 stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                        desc_dirty[VMIA_VK_SET_VERTEX] = 0;
                        desc_dirty[VMIA_VK_SET_FRAGMENT] = 0;
                    }
                    if (pc_dirty && c->cmd_push_constants && c->empty_layout) {
                        c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        if (shadow_cache) { shadow_cache->pc = pc; shadow_cache->pc_valid = 1; }
                        pc_dirty = 0;
                    }
                    int bary_ind_strip = (cur_pso && cur_pso->fs_has_barycentric && di.primitive_type == 4u &&
                                          cur_pso->raw_vlayout_count > 0u && ind->mapped && c->cmd_bind_vbs && c->cmd_draw);
                    uint32_t eff_di_ind_prim = bary_ind_strip ? 3u : di.primitive_type;
                    if (cur_pso) {
                        VkPipeline tp = vk_pso_for_state(c, cur_pso, eff_di_ind_prim, cur_ds, cur_cull, cur_front, cur_fill, cur_depth_clamp, cur_rp, cur_rp_has_resolve, cur_rp_force_1x);
                        if (tp && tp != cur_gfx) {
                            cur_gfx = tp;
                            c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_gfx);
                            if (cur_ds && (cur_ds->desc.front_stencil.enabled || cur_ds->desc.back_stencil.enabled) && c->cmd_set_stencil_ref) {
                                c->cmd_set_stencil_ref(cb, 1u, cur_stencil_front);
                                c->cmd_set_stencil_ref(cb, 2u, cur_stencil_back);
                            }
                        }
                    }
                    if (!cur_gfx) {
                        p += hdr.size;
                        continue;
                    }
                    if (rp_draw_count > 0 && cur_pso && cur_pso->fs_uses_input_att &&
                        !(c->is_apple_gpu && cur_rt && cur_rt->sample_count > 1u) && c->cmd_barrier) {
                        VkMemoryBarrier mb = {
                            .sType = 46u,
                            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                       VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
                    }
                    if (c->cmd_bind_vbs && cur_pso) {
                        if (cur_pso->vb_needs_remap) {
                            for (uint32_t k = 0u; k < cur_pso->vb_count; ++k) {
                                uint32_t ms = cur_pso->vb_metal_slot[k];
                                VkBuffer vh = (ms < 32u && cur_vb_h[ms]) ? cur_vb_h[ms] : c->dummy_buf;
                                VkDeviceSize vo = (ms < 32u && cur_vb_h[ms]) ? cur_vb_offs[ms] : 0u;
                                c->cmd_bind_vbs(cb, k, 1u, &vh, &vo);
                            }
                            vb_remapped_dirty = 1;
                        } else if (vb_remapped_dirty) {
                            c->cmd_bind_vbs(cb, 0u, VMIA_VK_MAX_VB_SLOTS, cur_vb_h, cur_vb_offs);
                            vb_remapped_dirty = 0;
                        }
                    }
                    uint32_t vp_passes = (cur_pso && cur_pso->vs_has_vp_idx && (cur_vp_count > 1u || cur_scissor_count > 1u))
                                             ? (cur_vp_count > cur_scissor_count ? cur_vp_count : cur_scissor_count)
                                             : 1u;
                    for (uint32_t vpi = 0; vpi < vp_passes; ++vpi) {
                        if (vp_passes > 1u) {
                            if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[vpi < cur_vp_count ? vpi : 0]);
                            if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[vpi < cur_scissor_count ? vpi : 0]);
                            pc.flags = vpi;
                            if (c->cmd_push_constants && c->empty_layout)
                                c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        }
                        if (bary_ind_strip) {
                            uint32_t args[4] = {0u, 0u, 0u, 0u};
                            memcpy(args, (const uint8_t *)ind->mapped + di.indirect_offset, 16u);
                            uint32_t vcnt = args[0], inst_cnt = args[1], vstart = args[2], binst = args[3];
                            if (vcnt >= 3u && inst_cnt > 0u) {
                                uint32_t ntris = vcnt - 2u;
                                uint32_t out_vc = ntris * 3u;
                                uint32_t exp_mask = 0u;
                                uint32_t saved_bv = pc.v_base_vertex;
                                for (uint32_t li = 0u; li < cur_pso->raw_vlayout_count; ++li) {
                                    uint32_t bi = cur_pso->raw_vlayouts[li].index & 15u;
                                    uint32_t sf = cur_pso->raw_vlayouts[li].step_function;
                                    uint32_t stride = cur_pso->raw_vlayouts[li].stride;
                                    if (sf != 1u || stride == 0u || !cur_vbs[bi] || !cur_vbs[bi]->mapped) continue;
                                    vk_sync_buffer_host_to_dev(c, cur_vbs[bi]);
                                    uint64_t nbytes = (uint64_t)out_vc * (uint64_t)stride;
                                    if (nbytes == 0ull || nbytes > (2u * 1024u * 1024u)) continue;
                                    uint32_t naligned = ((uint32_t)nbytes + 255u) & ~255u;
                                    uint32_t eoff = 0u;
                                    VkInlinePage *epg = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, naligned, &eoff);
                                    if (!epg || !epg->mapped) continue;
                                    uint8_t *dst = (uint8_t *)epg->mapped + eoff;
                                    const uint8_t *src_vb = (const uint8_t *)cur_vbs[bi]->mapped + cur_stage_boffs[VMIA_VK_SET_VERTEX][bi];
                                    uint64_t src_rem = (cur_vbs[bi]->length > cur_stage_boffs[VMIA_VK_SET_VERTEX][bi])
                                                           ? (cur_vbs[bi]->length - cur_stage_boffs[VMIA_VK_SET_VERTEX][bi]) : 0ull;
                                    for (uint32_t t = 0u; t < ntris; ++t) {
                                        uint32_t idx3[3] = {
                                            vstart + t,
                                            vstart + ((t & 1u) ? (t + 2u) : (t + 1u)),
                                            vstart + ((t & 1u) ? (t + 1u) : (t + 2u)),
                                        };
                                        for (uint32_t k = 0u; k < 3u; ++k) {
                                            uint32_t oi = t * 3u + k;
                                            if ((uint64_t)(idx3[k] + 1u) * (uint64_t)stride <= src_rem)
                                                memcpy(dst + (size_t)oi * stride, src_vb + (size_t)idx3[k] * stride, stride);
                                            else memset(dst + (size_t)oi * stride, 0, stride);
                                        }
                                    }
                                    VkDeviceSize bo = eoff;
                                    c->cmd_bind_vbs(cb, bi, 1u, &epg->buf, &bo);
                                    exp_mask |= (1u << bi);
                                }
                                if (exp_mask) {
                                    pc.v_base_vertex = 0u;
                                    if (c->cmd_push_constants && c->empty_layout)
                                        c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                                    c->cmd_draw(cb, out_vc, inst_cnt, 0u, binst);
                                    pc.v_base_vertex = saved_bv;
                                    pc_dirty = 1;
                                    for (uint32_t bi = 0u; bi < VMIA_VK_MAX_VB_SLOTS; ++bi) {
                                        if ((exp_mask & (1u << bi)) && cur_vb_h[bi])
                                            c->cmd_bind_vbs(cb, bi, 1u, &cur_vb_h[bi], &cur_vb_offs[bi]);
                                    }
                                } else {
                                    c->cmd_draw_indirect(cb, ind->buf, di.indirect_offset, 1u, 16u);
                                }
                            }
                        } else {
                            c->cmd_draw_indirect(cb, ind->buf, di.indirect_offset, 1u, 16u);
                        }
                    }
                    if (vp_passes > 1u) {
                        if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[0]);
                        if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[0]);
                        pc.flags = 0u;
                        pc_dirty = 1;
                    }
                    stat_draws++;
                    if (cur_pso && cur_pso->vs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_vbs);
                    if (cur_pso && cur_pso->fs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_fbs);
                    rp_draw_count++;
                }
            } else if (hdr.op == VMIA_GPU_CMD_DRAW_INDEXED_INDIRECT && hdr.size >= sizeof(VmiaGpuCmdDrawIndexedIndirect) &&
                       cb && in_rp && (cur_gfx || (cur_pso && cur_pso->vmod && (cur_pso->fmod || cur_pso->has_depth || cur_pso->raster_discard) && cur_pso->rp)) && gctx && c->cmd_bind_ib && c->cmd_draw_indexed_indirect) {
                VmiaGpuCmdDrawIndexedIndirect dii;
                memcpy(&dii, p, sizeof(dii));
                VkGpuBuffer *ib = (VkGpuBuffer *)kernel_gpu_lookup(gctx, dii.index_buffer, VMIA_GPU_OBJ_BUFFER);
                VkGpuBuffer *ind = (VkGpuBuffer *)kernel_gpu_lookup(gctx, dii.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                if (ib && ib->buf && ind && ind->buf && dii.index_offset < ib->length &&
                    dii.indirect_offset + 20ull <= ind->length) {
                    vk_sync_buffer_host_to_dev(c, ib);
                    vk_sync_buffer_host_to_dev(c, ind);
                    if (ind->host_va) {
                        uint32_t iargs[5];
                        memcpy(iargs, (const uint8_t *)ind->host_va + dii.indirect_offset, 20u);
                        if (pc.v_base_vertex != iargs[3] || pc.v_base_instance != iargs[4]) {
                            pc.v_base_vertex = iargs[3];
                            pc.v_base_instance = iargs[4];
                            pc_dirty = 1;
                        }
                    }
                    if (shadow_cache) {
                        shadow_cache->checked_draws++;
                        vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_VERTEX, &desc_dirty[VMIA_VK_SET_VERTEX],
                                             stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                             stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                        vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_FRAGMENT, &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                             stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                             stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                             stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                        vk_shadow_verify_pc(shadow_cache, &pc_dirty, &pc);
                    }
                    if (cur_pso) {
                    vk_apply_argbuf_stage(c, gctx, cur_pso->vfn_ref, VMIA_VK_SET_VERTEX, cur_vbs, cur_stage_boffs[VMIA_VK_SET_VERTEX],
                                          stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], stage_simgs[VMIA_VK_SET_VERTEX],
                                          stage_smps[VMIA_VK_SET_VERTEX], stage_cmp_smps[VMIA_VK_SET_VERTEX], cur_stage_texs[VMIA_VK_SET_VERTEX],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_VERTEX]);
                    vk_apply_argbuf_stage(c, gctx, cur_pso->ffn_ref, VMIA_VK_SET_FRAGMENT, cur_fbs, cur_stage_boffs[VMIA_VK_SET_FRAGMENT],
                                          stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], stage_simgs[VMIA_VK_SET_FRAGMENT],
                                          stage_smps[VMIA_VK_SET_FRAGMENT], stage_cmp_smps[VMIA_VK_SET_FRAGMENT], cur_stage_texs[VMIA_VK_SET_FRAGMENT],
                                          NULL, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_FRAGMENT]);
                }
                vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], &desc_dirty[VMIA_VK_SET_VERTEX],
                                          (cur_pso && g_vk_trace < 3) ? cur_pso->vs_tex_mask : 0xFFFFu);
                    vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                              (cur_pso && g_vk_trace < 3) ? cur_pso->fs_tex_mask : 0xFFFFu);
                    if (desc_dirty[VMIA_VK_SET_VERTEX] || desc_dirty[VMIA_VK_SET_FRAGMENT]) {
                        vk_flush_gfx_sets(c, cb, desc_dirty[VMIA_VK_SET_VERTEX], desc_dirty[VMIA_VK_SET_FRAGMENT],
                                          ds_cursor, stage_bufs, stage_imgs, stage_smps, stage_in_atts,
                                          stage_simgs[VMIA_VK_SET_FRAGMENT], stage_cmp_smps, cur_pso);
                        if (shadow_cache && desc_dirty[VMIA_VK_SET_VERTEX])
                            vk_shadow_record_set(shadow_cache, VMIA_VK_SET_VERTEX,
                                                 stage_bufs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX],
                                                 stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0);
                        if (shadow_cache && desc_dirty[VMIA_VK_SET_FRAGMENT])
                            vk_shadow_record_set(shadow_cache, VMIA_VK_SET_FRAGMENT,
                                                 stage_bufs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT],
                                                 stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                                 stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso ? cur_pso->fs_simg_mask : 0);
                        desc_dirty[VMIA_VK_SET_VERTEX] = 0;
                        desc_dirty[VMIA_VK_SET_FRAGMENT] = 0;
                    }
                    if (pc_dirty && c->cmd_push_constants && c->empty_layout) {
                        c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        if (shadow_cache) { shadow_cache->pc = pc; shadow_cache->pc_valid = 1; }
                        pc_dirty = 0;
                    }
                    int bary_ind = (cur_pso && cur_pso->fs_has_barycentric &&
                                    (dii.primitive_type == 3u || dii.primitive_type == 4u) &&
                                    cur_pso->raw_vlayout_count > 0u && ind->mapped && ib->mapped &&
                                    c->cmd_bind_vbs && c->cmd_draw);
                    uint32_t eff_dii_prim = (bary_ind && dii.primitive_type == 4u) ? 3u : dii.primitive_type;
                    if (cur_pso) {
                        VkPipeline tp = vk_pso_for_state(c, cur_pso, eff_dii_prim, cur_ds, cur_cull, cur_front, cur_fill, cur_depth_clamp, cur_rp, cur_rp_has_resolve, cur_rp_force_1x);
                        if (tp && tp != cur_gfx) {
                            cur_gfx = tp;
                            c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_gfx);
                            if (cur_ds && (cur_ds->desc.front_stencil.enabled || cur_ds->desc.back_stencil.enabled) && c->cmd_set_stencil_ref) {
                                c->cmd_set_stencil_ref(cb, 1u, cur_stencil_front);
                                c->cmd_set_stencil_ref(cb, 2u, cur_stencil_back);
                            }
                        }
                    }
                    if (!cur_gfx) {
                        p += hdr.size;
                        continue;
                    }
                    if (rp_draw_count > 0 && cur_pso && cur_pso->fs_uses_input_att &&
                        !(c->is_apple_gpu && cur_rt && cur_rt->sample_count > 1u) && c->cmd_barrier) {
                        VkMemoryBarrier mb = {
                            .sType = 46u,
                            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT,
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                       VK_DEPENDENCY_BY_REGION_BIT, 1, &mb, 0, NULL, 0, NULL);
                    }
                    if (c->cmd_bind_vbs && cur_pso) {
                        if (cur_pso->vb_needs_remap) {
                            for (uint32_t k = 0u; k < cur_pso->vb_count; ++k) {
                                uint32_t ms = cur_pso->vb_metal_slot[k];
                                VkBuffer vh = (ms < 32u && cur_vb_h[ms]) ? cur_vb_h[ms] : c->dummy_buf;
                                VkDeviceSize vo = (ms < 32u && cur_vb_h[ms]) ? cur_vb_offs[ms] : 0u;
                                c->cmd_bind_vbs(cb, k, 1u, &vh, &vo);
                            }
                            vb_remapped_dirty = 1;
                        } else if (vb_remapped_dirty) {
                            c->cmd_bind_vbs(cb, 0u, VMIA_VK_MAX_VB_SLOTS, cur_vb_h, cur_vb_offs);
                            vb_remapped_dirty = 0;
                        }
                    }
                    c->cmd_bind_ib(cb, ib->buf, dii.index_offset, dii.index_type ? 1u : 0u);
                    uint32_t vp_passes = (cur_pso && cur_pso->vs_has_vp_idx && (cur_vp_count > 1u || cur_scissor_count > 1u))
                                             ? (cur_vp_count > cur_scissor_count ? cur_vp_count : cur_scissor_count)
                                             : 1u;
                    for (uint32_t vpi = 0; vpi < vp_passes; ++vpi) {
                        if (vp_passes > 1u) {
                            if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[vpi < cur_vp_count ? vpi : 0]);
                            if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[vpi < cur_scissor_count ? vpi : 0]);
                            pc.flags = vpi;
                            if (c->cmd_push_constants && c->empty_layout)
                                c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        }
                        if (bary_ind) {
                            uint32_t args[5] = {0u, 0u, 0u, 0u, 0u};
                            memcpy(args, (const uint8_t *)ind->mapped + dii.indirect_offset, 20u);
                            uint32_t icnt = args[0], inst_cnt = args[1], istart = args[2], binst = args[4];
                            int32_t bvert = (int32_t)args[3];
                            uint64_t idx_sz = dii.index_type ? 4ull : 2ull;
                            uint64_t ib_off = dii.index_offset + (uint64_t)istart * idx_sz;
                            if (icnt >= 3u && inst_cnt > 0u && ib_off + (uint64_t)icnt * idx_sz <= ib->length) {
                                const uint8_t *ib_ptr = (const uint8_t *)ib->mapped + ib_off;
                                int is_strip = (dii.primitive_type == 4u);
                                uint32_t restart_val = (dii.index_type == 0u) ? 0xFFFFu : 0xFFFFFFFFu;
                                uint32_t out_vc = icnt;
                                if (is_strip) {
                                    uint32_t run_len = 0u, ntris_valid = 0u;
                                    for (uint32_t ii = 0u; ii < icnt; ++ii) {
                                        uint32_t vidx = 0u;
                                        if (dii.index_type == 0u) { uint16_t u16 = 0u; memcpy(&u16, ib_ptr + (size_t)ii * 2u, 2u); vidx = u16; }
                                        else memcpy(&vidx, ib_ptr + (size_t)ii * 4u, 4u);
                                        if (vidx == restart_val) { run_len = 0u; continue; }
                                        run_len++;
                                        if (run_len >= 3u) ntris_valid++;
                                    }
                                    out_vc = ntris_valid * 3u;
                                }
                                uint32_t exp_mask = 0u;
                                uint32_t saved_bv = pc.v_base_vertex;
                                for (uint32_t li = 0u; li < cur_pso->raw_vlayout_count && out_vc > 0u; ++li) {
                                    uint32_t bi = cur_pso->raw_vlayouts[li].index & 15u;
                                    uint32_t sf = cur_pso->raw_vlayouts[li].step_function;
                                    uint32_t stride = cur_pso->raw_vlayouts[li].stride;
                                    if (sf != 1u || stride == 0u || !cur_vbs[bi] || !cur_vbs[bi]->mapped) continue;
                                    vk_sync_buffer_host_to_dev(c, cur_vbs[bi]);
                                    uint64_t nbytes = (uint64_t)out_vc * (uint64_t)stride;
                                    if (nbytes == 0ull || nbytes > (2u * 1024u * 1024u)) continue;
                                    uint32_t naligned = ((uint32_t)nbytes + 255u) & ~255u;
                                    uint32_t eoff = 0u;
                                    VkInlinePage *epg = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, naligned, &eoff);
                                    if (!epg || !epg->mapped) continue;
                                    uint8_t *dst = (uint8_t *)epg->mapped + eoff;
                                    const uint8_t *src_vb = (const uint8_t *)cur_vbs[bi]->mapped + cur_stage_boffs[VMIA_VK_SET_VERTEX][bi];
                                    uint64_t src_rem = (cur_vbs[bi]->length > cur_stage_boffs[VMIA_VK_SET_VERTEX][bi])
                                                           ? (cur_vbs[bi]->length - cur_stage_boffs[VMIA_VK_SET_VERTEX][bi]) : 0ull;
                                    if (is_strip) {
                                        uint32_t oi = 0u, run_len = 0u, run_v[2] = {0u, 0u};
                                        for (uint32_t ii = 0u; ii < icnt && oi + 3u <= out_vc; ++ii) {
                                            uint32_t vidx = 0u;
                                            if (dii.index_type == 0u) { uint16_t u16 = 0u; memcpy(&u16, ib_ptr + (size_t)ii * 2u, 2u); vidx = u16; }
                                            else memcpy(&vidx, ib_ptr + (size_t)ii * 4u, 4u);
                                            if (vidx == restart_val) { run_len = 0u; continue; }
                                            if (run_len == 0u) { run_v[0] = vidx; run_len = 1u; continue; }
                                            if (run_len == 1u) { run_v[1] = vidx; run_len = 2u; continue; }
                                            uint32_t t = run_len - 2u;
                                            uint32_t tri_v[3] = { run_v[0], (t & 1u) ? vidx : run_v[1], (t & 1u) ? run_v[1] : vidx };
                                            for (uint32_t k = 0u; k < 3u; ++k) {
                                                int64_t eff_v = (int64_t)tri_v[k] + (int64_t)bvert;
                                                if (eff_v >= 0 && (uint64_t)(eff_v + 1) * (uint64_t)stride <= src_rem)
                                                    memcpy(dst + (size_t)(oi + k) * stride, src_vb + (size_t)eff_v * stride, stride);
                                                else memset(dst + (size_t)(oi + k) * stride, 0, stride);
                                            }
                                            oi += 3u; run_v[0] = run_v[1]; run_v[1] = vidx; run_len++;
                                        }
                                    } else {
                                        for (uint32_t oi = 0u; oi < out_vc; ++oi) {
                                            uint32_t vidx = 0u;
                                            if (dii.index_type == 0u) { uint16_t u16 = 0u; memcpy(&u16, ib_ptr + (size_t)oi * 2u, 2u); vidx = u16; }
                                            else memcpy(&vidx, ib_ptr + (size_t)oi * 4u, 4u);
                                            int64_t eff_v = (int64_t)vidx + (int64_t)bvert;
                                            if (eff_v >= 0 && (uint64_t)(eff_v + 1) * (uint64_t)stride <= src_rem)
                                                memcpy(dst + (size_t)oi * stride, src_vb + (size_t)eff_v * stride, stride);
                                            else memset(dst + (size_t)oi * stride, 0, stride);
                                        }
                                    }
                                    VkDeviceSize bo = eoff;
                                    c->cmd_bind_vbs(cb, bi, 1u, &epg->buf, &bo);
                                    exp_mask |= (1u << bi);
                                }
                                if (exp_mask) {
                                    pc.v_base_vertex = 0u;
                                    if (c->cmd_push_constants && c->empty_layout)
                                        c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                                    c->cmd_draw(cb, out_vc, inst_cnt, 0u, binst);
                                    pc.v_base_vertex = saved_bv;
                                    pc_dirty = 1;
                                    for (uint32_t bi = 0u; bi < VMIA_VK_MAX_VB_SLOTS; ++bi) {
                                        if ((exp_mask & (1u << bi)) && cur_vb_h[bi])
                                            c->cmd_bind_vbs(cb, bi, 1u, &cur_vb_h[bi], &cur_vb_offs[bi]);
                                    }
                                } else {
                                    c->cmd_draw_indexed_indirect(cb, ind->buf, dii.indirect_offset, 1u, 20u);
                                }
                            }
                        } else {
                            c->cmd_draw_indexed_indirect(cb, ind->buf, dii.indirect_offset, 1u, 20u);
                        }
                    }
                    if (vp_passes > 1u) {
                        if (cur_vp_count > 0u && c->cmd_set_vp) c->cmd_set_vp(cb, 0, 1, &cur_vps[0]);
                        if (cur_scissor_count > 0u && c->cmd_set_scissor) c->cmd_set_scissor(cb, 0, 1, &cur_scissors[0]);
                        pc.flags = 0u;
                        pc_dirty = 1;
                    }
                    stat_indexed++;
                    if (cur_pso && cur_pso->vs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_vbs);
                    if (cur_pso && cur_pso->fs_writes_ssbo) vk_record_ssbo_readbacks(readback_bufs, &readback_buf_n, cur_fbs);
                    rp_draw_count++;
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_BUF && hdr.size >= sizeof(VmiaGpuCmdTessFactorBuf) && gctx) {
                VmiaGpuCmdTessFactorBuf tf;
                memcpy(&tf, p, sizeof(tf));
                cur_tess_buf = tf.buffer ? (VkGpuBuffer *)kernel_gpu_lookup(gctx, tf.buffer, VMIA_GPU_OBJ_BUFFER) : NULL;
                cur_tess_off = tf.offset;
                cur_tess_inst_stride = tf.instance_stride;
            } else if (hdr.op == VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_SCALE && hdr.size >= sizeof(VmiaGpuCmdFloat)) {
                VmiaGpuCmdFloat fs;
                memcpy(&fs, p, sizeof(fs));
                cur_tess_scale = fs.scale;
            } else if ((hdr.op == VMIA_GPU_CMD_DRAW_PATCHES || hdr.op == VMIA_GPU_CMD_DRAW_INDEXED_PATCHES) &&
                       hdr.size >= sizeof(VmiaGpuCmdDrawPatches) && cb && in_rp && cur_pso &&
                       cur_pso->vmod && (cur_pso->fmod || cur_pso->has_depth || cur_pso->raster_discard) && cur_pso->rp && c->cmd_draw) {
                VmiaGpuCmdDrawPatches dp;
                memcpy(&dp, p, sizeof(dp));
                int is_indexed_cp = (hdr.op == VMIA_GPU_CMD_DRAW_INDEXED_PATCHES);
                uint32_t ptype = cur_pso->patch_type ? cur_pso->patch_type : 2u;
                uint32_t fstride = (ptype == 1u) ? 8u : 12u;
                uint32_t num_cps = dp.number_of_patch_control_points ? dp.number_of_patch_control_points
                                                                     : (cur_pso->patch_cp_count ? cur_pso->patch_cp_count : (ptype == 1u ? 3u : 4u));
                uint32_t inst_cnt = dp.instance_count ? dp.instance_count : 1u;
                uint32_t patch_cnt = dp.patch_count;
                VkGpuBuffer *pidx_buf = (dp.patch_index_buffer && gctx)
                                            ? (VkGpuBuffer *)kernel_gpu_lookup(gctx, dp.patch_index_buffer, VMIA_GPU_OBJ_BUFFER)
                                            : NULL;
                VkGpuBuffer *cpidx_buf = (is_indexed_cp && dp.control_point_index_buffer && gctx)
                                             ? (VkGpuBuffer *)kernel_gpu_lookup(gctx, dp.control_point_index_buffer, VMIA_GPU_OBJ_BUFFER)
                                             : NULL;
                if (cur_tess_buf) vk_sync_buffer_host_to_dev(c, cur_tess_buf);
                if (pidx_buf) vk_sync_buffer_host_to_dev(c, pidx_buf);
                if (cpidx_buf) vk_sync_buffer_host_to_dev(c, cpidx_buf);
                float max_tf = (float)(cur_pso->max_tess_factor ? cur_pso->max_tess_factor : 16u);
                if (max_tf > 64.0f) max_tf = 64.0f;
                float tscale = cur_pso->tess_scale_enabled ? cur_tess_scale : 1.0f;
                int want_ccw = (cur_pso->tess_winding == 1u) ? 1 : 0;

                VkTessStream tstream = {0};
                uint32_t cp_nf = cur_pso->patch_cp_attr_count;
                uint32_t *cp_words = NULL;
                uint32_t cp_word_count = 0u, cp_word_cap = 0u;
                const uint8_t *tf_base = (cur_tess_buf && cur_tess_buf->mapped) ? (const uint8_t *)cur_tess_buf->mapped : NULL;
                uint64_t tf_len = cur_tess_buf ? cur_tess_buf->length : 0ull;

                for (uint32_t ii = 0u; ii < inst_cnt; ++ii) {
                    uint32_t eff_iid = dp.base_instance + ii;
                    for (uint32_t pi = 0u; pi < patch_cnt; ++pi) {
                        uint32_t eff_pid = dp.patch_start + pi;
                        if (pidx_buf && pidx_buf->mapped) {
                            uint64_t po = dp.patch_index_offset + (uint64_t)(dp.patch_start + pi) * 4ull;
                            if (po + 4ull <= pidx_buf->length) {
                                memcpy(&eff_pid, (const uint8_t *)pidx_buf->mapped + po, 4);
                            }
                        }
                        uint64_t foff = cur_tess_off;
                        if (cur_pso->tess_step_fn == 1u) foff += (uint64_t)eff_pid * fstride;
                        else if (cur_pso->tess_step_fn == 2u) foff += (uint64_t)eff_iid * cur_tess_inst_stride;
                        else if (cur_pso->tess_step_fn == 3u) foff += (uint64_t)eff_iid * cur_tess_inst_stride + (uint64_t)eff_pid * fstride;

                        float edge[4] = {1.0f, 1.0f, 1.0f, 1.0f};
                        float inside[2] = {1.0f, 1.0f};
                        int culled = 0;
                        if (tf_base && foff + fstride <= tf_len) {
                            uint16_t raw[6] = {0};
                            memcpy(raw, tf_base + foff, fstride);
                            uint32_t ne_f = (ptype == 1u) ? 3u : 4u;
                            uint32_t ni_f = (ptype == 1u) ? 1u : 2u;
                            for (uint32_t k = 0; k < ne_f; ++k) {
                                float fv = vk_f16_to_f32(raw[k]) * tscale;
                                if (!(fv > 0.0f)) { culled = 1; break; }
                                if (fv > max_tf) fv = max_tf;
                                edge[k] = fv;
                            }
                            for (uint32_t k = 0; k < ni_f && !culled; ++k) {
                                float fv = vk_f16_to_f32(raw[ne_f + k]) * tscale;
                                if (!(fv > 0.0f)) fv = 1.0f;
                                if (fv > max_tf) fv = max_tf;
                                inside[k] = fv;
                            }
                        }
                        if (culled) continue;

                        uint32_t cp_base_w = cp_word_count;
                        if (cp_nf > 0u) {
                            uint32_t need_w = cp_word_count + num_cps * cp_nf * 4u;
                            if (need_w > cp_word_cap) {
                                uint32_t ncap = cp_word_cap ? cp_word_cap * 2u : 1024u;
                                while (ncap < need_w) ncap *= 2u;
                                uint32_t *nc = realloc(cp_words, (size_t)ncap * sizeof(uint32_t));
                                if (nc) { cp_words = nc; cp_word_cap = ncap; }
                            }
                            if (cp_words && need_w <= cp_word_cap) {
                                for (uint32_t ci = 0u; ci < num_cps; ++ci) {
                                    uint32_t cp_idx = eff_pid * num_cps + ci;
                                    if (is_indexed_cp && cpidx_buf && cpidx_buf->mapped) {
                                        uint32_t isz = (cur_pso->tess_cp_index_type == 1u) ? 2u : 4u;
                                        uint64_t co = dp.control_point_index_offset + (uint64_t)(eff_pid * num_cps + ci) * isz;
                                        if (co + isz <= cpidx_buf->length) {
                                            if (isz == 2u) {
                                                uint16_t u16 = 0;
                                                memcpy(&u16, (const uint8_t *)cpidx_buf->mapped + co, 2);
                                                cp_idx = u16;
                                            } else {
                                                memcpy(&cp_idx, (const uint8_t *)cpidx_buf->mapped + co, 4);
                                            }
                                        }
                                    }
                                    for (uint32_t fi = 0u; fi < cp_nf; ++fi) {
                                        uint32_t loc = cur_pso->patch_cp_attr_locs[fi];
                                        uint32_t *dst4 = &cp_words[cp_word_count];
                                        dst4[0] = dst4[1] = dst4[2] = dst4[3] = 0u;
                                        for (uint32_t ai = 0u; ai < cur_pso->raw_vattr_count; ++ai) {
                                            if (cur_pso->raw_vattrs[ai].index == loc) {
                                                uint32_t bslot = cur_pso->raw_vattrs[ai].buffer_index & 15u;
                                                uint32_t stride = 0u, sf = 4u;
                                                for (uint32_t li = 0u; li < cur_pso->raw_vlayout_count; ++li) {
                                                    if ((cur_pso->raw_vlayouts[li].index & 15u) == bslot) {
                                                        stride = cur_pso->raw_vlayouts[li].stride;
                                                        sf = cur_pso->raw_vlayouts[li].step_function;
                                                        break;
                                                    }
                                                }
                                                uint32_t elem_i = (sf == 3u) ? eff_pid : ((sf == 2u) ? eff_iid : cp_idx);
                                                VkGpuBuffer *vb = cur_vbs[bslot];
                                                if (vb) vk_sync_buffer_host_to_dev(c, vb);
                                                if (vb && vb->mapped) {
                                                    uint64_t boff = cur_stage_boffs[VMIA_VK_SET_VERTEX][bslot] +
                                                                    (uint64_t)elem_i * stride + cur_pso->raw_vattrs[ai].offset;
                                                    if (boff + 4ull <= vb->length) {
                                                        vk_tess_decode_attr((const uint8_t *)vb->mapped + boff,
                                                                            cur_pso->raw_vattrs[ai].format, dst4);
                                                    }
                                                }
                                                break;
                                            }
                                        }
                                        cp_word_count += 4u;
                                    }
                                }
                            }
                        }
                        if (ptype == 1u) {
                            vk_tess_emit_tri(&tstream, edge, inside[0], cur_pso->tess_partition_mode,
                                             eff_pid, eff_iid, cp_base_w, want_ccw);
                        } else {
                            vk_tess_emit_quad(&tstream, edge, inside, cur_pso->tess_partition_mode,
                                              eff_pid, eff_iid, cp_base_w, want_ccw);
                        }
                    }
                }

                if (tstream.count > 0u && tstream.verts) {
                    uint32_t vbytes = tstream.count * (uint32_t)sizeof(VkTessVert);
                    uint32_t valigned = (vbytes + 255u) & ~255u;
                    uint32_t voff = 0u;
                    VkInlinePage *vpg = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, valigned, &voff);
                    VkInlinePage *cppg = NULL;
                    uint32_t cpoff = 0u, cpaligned = 0u;
                    if (cp_word_count > 0u && cp_words) {
                        uint32_t cpbytes = cp_word_count * 4u;
                        cpaligned = (cpbytes + 255u) & ~255u;
                        cppg = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, cpaligned, &cpoff);
                        if (cppg && cppg->mapped) memcpy((uint8_t *)cppg->mapped + cpoff, cp_words, cpbytes);
                    }
                    if (vpg && vpg->mapped) {
                        memcpy((uint8_t *)vpg->mapped + voff, tstream.verts, vbytes);
                        VkDescriptorBufferInfo saved_b15 = stage_bufs[VMIA_VK_SET_VERTEX][15];
                        VkDescriptorBufferInfo saved_b14 = stage_bufs[VMIA_VK_SET_VERTEX][14];
                        stage_bufs[VMIA_VK_SET_VERTEX][15] = (VkDescriptorBufferInfo){vpg->buf, voff, valigned};
                        vk_pc_set_sub_words(&pc, VMIA_VK_SET_VERTEX, 15u, 0u);
                        if (cppg && cppg->buf) {
                            stage_bufs[VMIA_VK_SET_VERTEX][14] = (VkDescriptorBufferInfo){cppg->buf, cpoff, cpaligned};
                            vk_pc_set_sub_words(&pc, VMIA_VK_SET_VERTEX, 14u, 0u);
                        }
                        desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                        pc.v_base_instance = dp.base_instance;
                        pc.v_base_vertex = 0u;
                        pc_dirty = 1;

                        vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_VERTEX], stage_imgs[VMIA_VK_SET_VERTEX], &desc_dirty[VMIA_VK_SET_VERTEX],
                                                  (cur_pso && g_vk_trace < 3) ? cur_pso->vs_tex_mask : 0xFFFFu);
                        vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_FRAGMENT], stage_imgs[VMIA_VK_SET_FRAGMENT], &desc_dirty[VMIA_VK_SET_FRAGMENT],
                                                  (cur_pso && g_vk_trace < 3) ? cur_pso->fs_tex_mask : 0xFFFFu);
                        vk_flush_stage_set(c, cb, VK_PIPELINE_BIND_POINT_GRAPHICS, VMIA_VK_SET_VERTEX,
                                           &ds_cursor[VMIA_VK_SET_VERTEX], stage_bufs[VMIA_VK_SET_VERTEX],
                                           stage_imgs[VMIA_VK_SET_VERTEX], stage_smps[VMIA_VK_SET_VERTEX], NULL, NULL, 0, 0,
                                           stage_cmp_smps[VMIA_VK_SET_VERTEX], cur_pso->vs_dref_smp_mask,
                                           (g_vk_trace >= 3) ? 0xFFFFFFFFu : (cur_pso->vs_buf_mask | (1u << 14)),
                                           (g_vk_trace >= 3) ? 0xFFFFu : cur_pso->vs_tex_mask,
                                           (g_vk_trace >= 3) ? 0xFFFFu : cur_pso->vs_smp_mask);
                        desc_dirty[VMIA_VK_SET_VERTEX] = 0;
                        if (desc_dirty[VMIA_VK_SET_FRAGMENT]) {
                            vk_flush_stage_set(c, cb, VK_PIPELINE_BIND_POINT_GRAPHICS, VMIA_VK_SET_FRAGMENT,
                                               &ds_cursor[VMIA_VK_SET_FRAGMENT], stage_bufs[VMIA_VK_SET_FRAGMENT],
                                               stage_imgs[VMIA_VK_SET_FRAGMENT], stage_smps[VMIA_VK_SET_FRAGMENT], stage_in_atts,
                                               stage_simgs[VMIA_VK_SET_FRAGMENT], cur_pso->fs_simg_mask,
                                               cur_pso->fs_cube_read_mask,
                                               stage_cmp_smps[VMIA_VK_SET_FRAGMENT], cur_pso->fs_dref_smp_mask,
                                               (g_vk_trace >= 3) ? 0xFFFFFFFFu : cur_pso->fs_buf_mask,
                                               (g_vk_trace >= 3) ? 0xFFFFu : cur_pso->fs_tex_mask,
                                               (g_vk_trace >= 3) ? 0xFFFFu : cur_pso->fs_smp_mask);
                            desc_dirty[VMIA_VK_SET_FRAGMENT] = 0;
                        }
                        if (pc_dirty && c->cmd_push_constants && c->empty_layout) {
                            c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                            pc_dirty = 0;
                        }
                        VkPipeline tp = vk_pso_for_state(c, cur_pso, 3u /* TriangleList */, cur_ds, cur_cull, cur_front, cur_fill, cur_depth_clamp, cur_rp, cur_rp_has_resolve, cur_rp_force_1x);
                        if (tp) {
                            cur_gfx = tp;
                            if (c->cmd_bind_pipeline) c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_gfx);
                            c->cmd_draw(cb, tstream.count, 1u, 0u, 0u);
                            stat_draws++;
                            rp_draw_count++;
                        }
                        stage_bufs[VMIA_VK_SET_VERTEX][15] = saved_b15;
                        stage_bufs[VMIA_VK_SET_VERTEX][14] = saved_b14;
                        desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                    }
                }
                free(tstream.verts);
                free(cp_words);
            } else if (hdr.op == VMIA_GPU_CMD_DISPATCH_THREADS_PER_TILE && hdr.size >= sizeof(VmiaGpuCmdDispatch) &&
                       cb && in_rp && cur_tile_pso && cur_tile_pso->vmod && c->cmd_end_rp && c->cmd_begin_rp &&
                       c->cmd_dispatch && rp_resume_w > 0u && rp_resume_h > 0u) {
                VmiaGpuCmdDispatch td;
                memcpy(&td, p, sizeof(td));
                uint32_t wg_x = td.tx ? td.tx : 16u;
                uint32_t wg_y = td.ty ? td.ty : 16u;
                uint32_t tile_w = rp_resume_tile_w ? rp_resume_tile_w : wg_x;
                uint32_t tile_h = rp_resume_tile_h ? rp_resume_tile_h : wg_y;
                uint32_t gx = (rp_resume_w + tile_w - 1u) / tile_w;
                uint32_t gy = (rp_resume_h + tile_h - 1u) / tile_h;
                VkPipeline tp = vk_compute_pso_for_wg(c, cur_tile_pso, wg_x, wg_y, 1u);
                if (tp) {
                    if (occ_active && c->occ_query_pool && c->cmd_end_query) {
                        c->cmd_end_query(cb, c->occ_query_pool, occ_cur_qidx);
                        occ_active = 0;
                    }
                    c->cmd_end_rp(cb);
                    if (c->cmd_barrier) {
                        VkMemoryBarrier mb = {
                            .sType = 46u,
                            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
                    }
                    VkDescriptorImageInfo saved_cimgs[4];
                    VkDescriptorImageInfo saved_csimgs[4];
                    for (uint32_t ci = 0u; ci < 4u; ++ci) {
                        saved_cimgs[ci] = stage_imgs[VMIA_VK_SET_COMPUTE][12u + ci];
                        saved_csimgs[ci] = stage_simgs[VMIA_VK_SET_COMPUTE][4u + ci];
                        if (ci < cur_natt && cur_rts[ci] && cur_rts[ci]->view && cur_rts[ci]->sample_count <= 1u) {
                            stage_imgs[VMIA_VK_SET_COMPUTE][12u + ci] =
                                (VkDescriptorImageInfo){0, cur_rts[ci]->view, VK_IMAGE_LAYOUT_GENERAL};
                            if (cur_rts[ci]->has_storage_usage) {
                                stage_simgs[VMIA_VK_SET_COMPUTE][4u + ci] =
                                    (VkDescriptorImageInfo){0, cur_rts[ci]->storage_view ? cur_rts[ci]->storage_view : cur_rts[ci]->view,
                                                            VK_IMAGE_LAYOUT_GENERAL};
                            }
                        }
                    }
                    if (cur_tile_pso->fs_inline_smp_mask) {
                        for (uint32_t k = 0; k < 4u; ++k) {
                            if ((cur_tile_pso->fs_inline_smp_mask & (1u << k)) && cur_tile_pso->fs_inline_smps[k]) {
                                stage_smps[VMIA_VK_SET_COMPUTE][VMIA_VK_INLINE_SMP_BASE + k] = (VkDescriptorImageInfo){cur_tile_pso->fs_inline_smps[k], 0, 0};
                            }
                        }
                    }
                    vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_COMPUTE], stage_imgs[VMIA_VK_SET_COMPUTE], &desc_dirty[VMIA_VK_SET_COMPUTE],
                                              (cur_tile_pso && g_vk_trace < 3) ? cur_tile_pso->vs_tex_mask : 0xFFFFu);
                    vk_flush_stage_set(c, cb, VK_PIPELINE_BIND_POINT_COMPUTE, VMIA_VK_SET_COMPUTE,
                                       &ds_cursor[VMIA_VK_SET_COMPUTE], stage_bufs[VMIA_VK_SET_COMPUTE],
                                       stage_imgs[VMIA_VK_SET_COMPUTE], stage_smps[VMIA_VK_SET_COMPUTE], NULL,
                                       stage_simgs[VMIA_VK_SET_COMPUTE], 0xFFu, cur_tile_pso->fs_cube_read_mask,
                                       stage_cmp_smps[VMIA_VK_SET_COMPUTE], cur_tile_pso->fs_dref_smp_mask,
                                       (g_vk_trace >= 3) ? 0xFFFFFFFFu : cur_tile_pso->vs_buf_mask,
                                       (g_vk_trace >= 3) ? 0xFFFFu : cur_tile_pso->vs_tex_mask,
                                       (g_vk_trace >= 3) ? 0xFFFFu : cur_tile_pso->vs_smp_mask);
                    desc_dirty[VMIA_VK_SET_COMPUTE] = 0;
                    uint32_t saved_bi = pc.v_base_instance, saved_bv = pc.v_base_vertex;
                    pc.c_grid_size[0] = gx * wg_x;
                    pc.c_grid_size[1] = gy * wg_y;
                    pc.c_grid_size[2] = 1u;
                    pc.v_base_instance = tile_w;
                    pc.v_base_vertex = tile_h;
                    if (c->cmd_push_constants && c->empty_layout) {
                        c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        pc_dirty = 0;
                    }
                    c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, tp);
                    c->cmd_dispatch(cb, gx, gy, 1u);
                    pc.v_base_instance = saved_bi;
                    pc.v_base_vertex = saved_bv;
                    pc_dirty = 1;
                    cur_comp_ran = 1;
                    for (uint32_t ci = 0u; ci < 4u; ++ci) {
                        stage_imgs[VMIA_VK_SET_COMPUTE][12u + ci] = saved_cimgs[ci];
                        stage_simgs[VMIA_VK_SET_COMPUTE][4u + ci] = saved_csimgs[ci];
                    }
                    desc_dirty[VMIA_VK_SET_COMPUTE] = 1;
                    if (c->cmd_barrier) {
                        VkMemoryBarrier mb = {
                            .sType = 46u,
                            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
                    }
                    uint32_t zero_lops[8] = {0};
                    VkRenderPass load_rp = vk_get_render_pass_mrt(c, rp_resume_fmts, zero_lops, rp_resume_natt,
                                                                  rp_resume_depth_fmt, 0u, 0u, rp_resume_samples, rp_resume_resolve_mask);
                    cur_rp = load_rp ? load_rp : cur_rp;
                    VkClearValue zcvs[17];
                    memset(zcvs, 0, sizeof(zcvs));
                    VkRenderPassBeginInfo rpbi = {
                        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                        .renderPass = cur_rp,
                        .framebuffer = rp_resume_fb,
                        .renderArea = {0, 0, rp_resume_w, rp_resume_h},
                        .clearValueCount = rp_resume_total_att,
                        .pClearValues = zcvs,
                    };
                    c->cmd_begin_rp(cb, &rpbi, 0);
                    in_rp = 1;
                    if (c->cmd_set_vp) {
                        VkViewport vp = (cur_vp_count > 0u)
                                            ? cur_vps[0]
                                            : (VkViewport){0.0f, (float)rp_resume_h, (float)rp_resume_w, -(float)rp_resume_h, 0.0f, 1.0f};
                        c->cmd_set_vp(cb, 0, 1, &vp);
                    }
                    if (c->cmd_set_scissor) {
                        VkRect2D sc = (cur_scissor_count > 0u)
                                          ? cur_scissors[0]
                                          : (VkRect2D){0, 0, rp_resume_w, rp_resume_h};
                        c->cmd_set_scissor(cb, 0, 1, &sc);
                    }
                    desc_dirty[VMIA_VK_SET_VERTEX] = 1;
                    desc_dirty[VMIA_VK_SET_FRAGMENT] = 1;
                    pc_dirty = 1;
                }
            } else if ((hdr.op == VMIA_GPU_CMD_UPDATE_FENCE || hdr.op == VMIA_GPU_CMD_WAIT_FENCE) && cb && c->cmd_barrier) {
                if (!in_rp) {
                    VkMemoryBarrier mb = {
                        .sType = 46u,
                        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                         0x1u /* INDIRECT_COMMAND_READ_BIT */,
                    };
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   0, 1, &mb, 0, NULL, 0, NULL);
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_RENDER_THREADGROUP_MEM || hdr.op == VMIA_GPU_CMD_SET_THREADGROUP_MEM) {
                // Dynamic threadgroup memory size is backed by SPIR-V Workgroup arrays in air_spirv.c.
            } else if (hdr.op == VMIA_GPU_CMD_END_RENDER_PASS && cb && in_rp && c->cmd_end_rp) {
                if (occ_active && c->occ_query_pool && c->cmd_end_query) {
                    c->cmd_end_query(cb, c->occ_query_pool, occ_cur_qidx);
                    occ_active = 0;
                }
                c->cmd_end_rp(cb);
                in_rp = 0;
                if (cur_dt && cur_dt->img) {
                    vk_transition_image(c, cb, cur_dt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    cur_dt = NULL;
                }
                if (rp_mega_scaled && cur_rt && cur_rt->img && c->cmd_barrier && c->cmd_copy_img && c->cmd_blit_img &&
                    c->create_img && c->get_img_mem_req && c->alloc_mem && c->bind_img_mem) {
                    if (!c->mega_img || c->mega_w != rp_mega_w || c->mega_h != rp_mega_h || c->mega_fmt != cur_rt->vk_format) {
                        if (c->mega_img || c->mega_mem) {
                            if (tmp_img_count == tmp_img_cap) {
                                uint32_t ncap = tmp_img_cap ? tmp_img_cap * 2u : 4u;
                                VkImage *ni = (VkImage *)realloc(tmp_imgs, (size_t)ncap * sizeof(*ni));
                                VkDeviceMemory *nm = (VkDeviceMemory *)realloc(tmp_mems, (size_t)ncap * sizeof(*nm));
                                if (ni && nm) {
                                    tmp_imgs = ni; tmp_mems = nm; tmp_img_cap = ncap;
                                } else {
                                    if (ni) tmp_imgs = ni;
                                    if (nm) tmp_mems = nm;
                                }
                            }
                            if (tmp_img_count < tmp_img_cap) {
                                tmp_imgs[tmp_img_count] = c->mega_img;
                                tmp_mems[tmp_img_count] = c->mega_mem;
                                tmp_img_count++;
                            }
                        }
                        c->mega_img = 0; c->mega_mem = 0; c->mega_layout = 0;
                        VkImageCreateInfo ici = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                            .imageType = 1,
                            .format = cur_rt->vk_format,
                            .extent = {rp_mega_w, rp_mega_h, 1},
                            .mipLevels = 1, .arrayLayers = 1, .samples = 1,
                            .tiling = 0,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        };
                        if (c->create_img(c->device, &ici, NULL, &c->mega_img) == VK_SUCCESS && c->mega_img) {
                            VkMemoryRequirements mreq;
                            memset(&mreq, 0, sizeof(mreq));
                            c->get_img_mem_req(c->device, c->mega_img, &mreq);
                            uint32_t mt = 0;
                            if (vk_find_mem_type(c, mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &mt) ||
                                vk_find_mem_type(c, mreq.memoryTypeBits, 0, &mt)) {
                                VkMemoryAllocateInfo mai = {
                                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                    .allocationSize = mreq.size,
                                    .memoryTypeIndex = mt,
                                };
                                if (c->alloc_mem(c->device, &mai, NULL, &c->mega_mem) == VK_SUCCESS && c->mega_mem) {
                                    (void)c->bind_img_mem(c->device, c->mega_img, c->mega_mem, 0);
                                    c->mega_w = rp_mega_w;
                                    c->mega_h = rp_mega_h;
                                    c->mega_fmt = cur_rt->vk_format;
                                }
                            }
                        }
                    }
                    if (c->mega_img && c->mega_mem) {
                        vk_transition_image(c, cb, cur_rt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                        VkImageMemoryBarrier b1 = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                            .srcAccessMask = 0, .dstAccessMask = 0x1000u,
                            .oldLayout = c->mega_layout, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                            .image = c->mega_img,
                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                        };
                        c->cmd_barrier(cb, 0x1000u, 0x1000u, 0, 0, NULL, 0, NULL, 1, &b1);
                        VkImageCopy ic = {
                            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .extent = {rp_mega_w, rp_mega_h, 1},
                        };
                        c->cmd_copy_img(cb, cur_rt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        c->mega_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
                        VkImageMemoryBarrier b2 = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                            .srcAccessMask = 0x1000u, .dstAccessMask = 0x800u,
                            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                            .image = c->mega_img,
                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                        };
                        c->cmd_barrier(cb, 0x1000u, 0x1000u, 0, 0, NULL, 0, NULL, 1, &b2);
                        c->mega_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                        vk_transition_image(c, cb, cur_rt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                        VkImageBlit blit = {
                            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .srcOffsets = {{0, 0, 0}, {(int32_t)rp_mega_w, (int32_t)rp_mega_h, 1}},
                            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .dstOffsets = {{0, 0, 0}, {(int32_t)cur_rt->width, (int32_t)cur_rt->height, 1}},
                        };
                        c->cmd_blit_img(cb, c->mega_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        cur_rt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, 1u);
                    }
                    rp_mega_scaled = 0;
                }
                if (occ_count > 0 && cur_vis_buf && cur_vis_buf->buf && c->occ_query_pool && c->cmd_copy_query_results) {
                    for (uint32_t qi = 0; qi < occ_count; ++qi) {
                        c->cmd_copy_query_results(cb, c->occ_query_pool, occ_recs[qi].qidx, 1u,
                                                  cur_vis_buf->buf, occ_recs[qi].offset, 8u,
                                                  1u /* 64_BIT */ | 2u /* WAIT_BIT */);
                        if (occ_recs[qi].mode == 1u && occ_bool_fixup_n < 256u) {
                            occ_bool_fixups[occ_bool_fixup_n].buf = cur_vis_buf;
                            occ_bool_fixups[occ_bool_fixup_n].offset = occ_recs[qi].offset;
                            occ_bool_fixup_n++;
                        }
                    }
                    int dup = 0;
                    for (uint32_t bi = 0; bi < blit_out_n; ++bi) if (blit_out_bufs[bi] == cur_vis_buf) dup = 1;
                    if (!dup && blit_out_n < 16u) blit_out_bufs[blit_out_n++] = cur_vis_buf;
                }
                cur_vis_buf = NULL;
                occ_count = 0;
                size_t cur_cmd_off = (size_t)(p - (const uint8_t *)cmd);
                int rt_elide_rb = 0;
                int resolve_elide_rb = 0;
                for (uint32_t si = 0; si < sampled_tex_n; ++si) {
                    if (sampled_last_off[si] > cur_cmd_off) {
                        if (sampled_texs[si] == cur_rt) rt_elide_rb = 1;
                        if (sampled_texs[si] == cur_resolve_rt) resolve_elide_rb = 1;
                    }
                }
                for (uint32_t wi = 0; wi < rt_write_n; ++wi) {
                    if (rt_write_last_off[wi] > cur_cmd_off) {
                        if (rt_write_texs[wi] == cur_rt) rt_elide_rb = 1;
                        if (rt_write_texs[wi] == cur_resolve_rt) resolve_elide_rb = 1;
                    }
                }
                cur_rt_elided = rt_elide_rb;
                if (cur_rt && cur_rt->img && cur_rt->sample_count > 1u) {
                    for (uint32_t ci = 0; ci < cur_natt && ci < 8u; ++ci) {
                        if (cur_rts[ci] && cur_rts[ci]->img) {
                            vk_transition_image(c, cb, cur_rts[ci], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        }
                        VkGpuTexture *rrt = cur_resolve_rts[ci];
                        if (rrt && rrt->img && rrt != cur_rts[ci]) {
                            int rrt_elide = (ci == 0u) ? resolve_elide_rb : 0;
                            if (cur_resolve_lvs[ci] == 0u && cur_resolve_slices[ci] == 0u &&
                                rrt->host_pixels && !rrt->skip_readback && !rrt_elide &&
                                vk_ensure_readback_buf(c, rrt) && c->cmd_copy_img_to_buf) {
                                vk_transition_image(c, cb, rrt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                                VkBufferImageCopy rbic = {
                                    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageExtent = {rrt->width, rrt->height, 1},
                                };
                                c->cmd_copy_img_to_buf(cb, rrt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                       rrt->readback_buf, 1, &rbic);
                                if (rrt->host_pixels && rrt->readback_mem) {
                                    int dup = 0;
                                    for (uint32_t ri = 0; ri < readback_rt_n; ++ri)
                                        if (readback_rts[ri] == rrt) dup = 1;
                                    if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = rrt;
                                }
                            }
                            vk_transition_image(c, cb, rrt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            rrt->rt_initialized = 1;
                        }
                        cur_resolve_rts[ci] = NULL;
                    }
                } else if (cur_rt && cur_rt->img &&
                           ((cur_rt->host_pixels && !cur_rt->skip_readback && !rt_elide_rb) || g_vk_trace >= 2) &&
                           vk_ensure_readback_buf(c, cur_rt) && c->cmd_barrier && c->cmd_copy_img_to_buf) {
                    if (g_vk_trace >= 2 && cur_natt > 1u && cur_rts[1] && cur_rts[1]->img && cur_rts[1]->readback_buf) {
                        vk_transition_image(c, cb, cur_rts[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                        VkBufferImageCopy bic1 = {
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {cur_rts[1]->width, cur_rts[1]->height, 1},
                        };
                        c->cmd_copy_img_to_buf(cb, cur_rts[1]->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                               cur_rts[1]->readback_buf, 1, &bic1);
                        vk_transition_image(c, cb, cur_rts[1], VK_IMAGE_LAYOUT_GENERAL);
                    }
                    int need_rt_rb = (cur_rt->host_pixels && cur_rt->readback_mem && !rt_elide_rb) || g_vk_trace >= 2;
                    int need_resolve = (cur_resolve_rt && cur_resolve_rt->img && cur_resolve_rt != cur_rt && c->cmd_copy_img);
                    if (need_rt_rb || need_resolve) {
                        vk_transition_image(c, cb, cur_rt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                    }
                    if (need_rt_rb) {
                        VkBufferImageCopy bic = {
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {cur_rt->width, cur_rt->height, 1},
                        };
                        c->cmd_copy_img_to_buf(cb, cur_rt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                               cur_rt->readback_buf, 1, &bic);
                        if (cur_rt->host_pixels && cur_rt->readback_mem) {
                            int dup = 0;
                            for (uint32_t ri = 0; ri < readback_rt_n; ++ri)
                                if (readback_rts[ri] == cur_rt) dup = 1;
                            if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = cur_rt;
                        }
                    }
                    if (need_resolve) {
                        uint32_t cw = cur_rt->width < cur_resolve_rt->width ? cur_rt->width : cur_resolve_rt->width;
                        uint32_t ch = cur_rt->height < cur_resolve_rt->height ? cur_rt->height : cur_resolve_rt->height;
                        if (cw > 0 && ch > 0) {
                            vk_transition_image(c, cb, cur_resolve_rt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                            VkImageCopy ic = {
                                .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .extent = {cw, ch, 1},
                            };
                            c->cmd_copy_img(cb, cur_rt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            cur_resolve_rt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
                            if (cur_resolve_rt->host_pixels && !cur_resolve_rt->skip_readback && !resolve_elide_rb &&
                                vk_ensure_readback_buf(c, cur_resolve_rt)) {
                                vk_transition_image(c, cb, cur_resolve_rt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                                VkBufferImageCopy rbic = {
                                    .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageExtent = {cur_resolve_rt->width, cur_resolve_rt->height, 1},
                                };
                                c->cmd_copy_img_to_buf(cb, cur_resolve_rt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                       cur_resolve_rt->readback_buf, 1, &rbic);
                                int dup = 0;
                                for (uint32_t ri = 0; ri < readback_rt_n; ++ri)
                                    if (readback_rts[ri] == cur_resolve_rt) dup = 1;
                                if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = cur_resolve_rt;
                            }
                            vk_transition_image(c, cb, cur_resolve_rt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            cur_resolve_rt->rt_initialized = 1;
                        }
                    }
                    vk_transition_image(c, cb, cur_rt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                } else if (cur_rt && cur_rt->img) {
                    vk_transition_image(c, cb, cur_rt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
                cur_resolve_rt = NULL;
                for (uint32_t ci = 1u; ci < cur_natt; ++ci) {
                    if (cur_rts[ci] && cur_rts[ci]->img && cur_rts[ci]->sample_count <= 1u) {
                        int ci_elide = 0;
                        for (uint32_t si = 0; si < sampled_tex_n; ++si) {
                            if (sampled_texs[si] == cur_rts[ci] && sampled_last_off[si] > cur_cmd_off) {
                                ci_elide = 1;
                                break;
                            }
                        }
                        if (cur_rts[ci]->host_pixels && !cur_rts[ci]->skip_readback && !ci_elide &&
                            vk_ensure_readback_buf(c, cur_rts[ci]) &&
                            c->cmd_copy_img_to_buf && !vk_is_planar_mtl_format(cur_rts[ci]->pixel_format)) {
                            vk_transition_image(c, cb, cur_rts[ci], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                            VkBufferImageCopy bic = {
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {cur_rts[ci]->width, cur_rts[ci]->height, 1},
                            };
                            c->cmd_copy_img_to_buf(cb, cur_rts[ci]->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                   cur_rts[ci]->readback_buf, 1, &bic);
                            int dup = 0;
                            for (uint32_t ri = 0; ri < readback_rt_n; ++ri)
                                if (readback_rts[ri] == cur_rts[ci]) dup = 1;
                            if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = cur_rts[ci];
                        } else if (g_vk_trace >= 2 && cur_rts[ci]->readback_buf && c->cmd_copy_img_to_buf &&
                            cur_rts[ci]->width == 440 && cur_rts[ci]->height == 548) {
                            vk_transition_image(c, cb, cur_rts[ci], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                            VkBufferImageCopy bic = {
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {cur_rts[ci]->width, cur_rts[ci]->height, 1},
                            };
                            c->cmd_copy_img_to_buf(cb, cur_rts[ci]->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                   cur_rts[ci]->readback_buf, 1, &bic);
                            if (trace_rt_n < 8u) trace_rts[trace_rt_n++] = cur_rts[ci];
                        }
                        vk_transition_image(c, cb, cur_rts[ci], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    }
                }
                cur_natt = 0;
                if (rp_layer_total > 0u && rp_layer_cur + 1u < rp_layer_total && rp_layer_loop_p) {
                    rp_layer_cur++;
                    p = rp_layer_loop_p;
                    continue;
                } else if (rp_layer_total > 0u) {
                    rp_layer_total = 0u;
                    rp_layer_cur = 0u;
                    rp_layer_loop_p = NULL;
                    if (pc.rt_array_layer != 0u) {
                        pc.rt_array_layer = 0u;
                        pc_dirty = 1;
                    }
                }
                if (g_vk_trace >= 3 && cb) {
                    fprintf(stderr, "[vk-rp-flush] submitting RP (draws=%u idx=%u)\n", stat_draws, stat_indexed);
                    fflush(stderr);
                    (void)c->end_cmd(cb);
                    vk_desc_batch_flush(c);
                    vk_async_drain(c);
                    VkSubmitInfo fsi = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                    if (c->queue_submit(c->queue, 1, &fsi, 0) == VK_SUCCESS) (void)c->queue_wait_idle(c->queue);
                    fprintf(stderr, "[vk-rp-flush] OK\n");
                    fflush(stderr);
                    if (!cb_reused && c->free_cmd_bufs) c->free_cmd_bufs(c->device, sub_pool, 1, &cb);
                    cb = NULL;
                    cb_reused = 0;
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX && hdr.size >= sizeof(VmiaGpuCmdBlitBufTex) && gctx &&
                       !in_rp && c->map_mem && c->unmap_mem && c->cmd_barrier && c->cmd_copy_buf_to_img) {
                VmiaGpuCmdBlitBufTex bt;
                memcpy(&bt, p, sizeof(bt));
                VkGpuBuffer *sb = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bt.buffer, VMIA_GPU_OBJ_BUFFER);
                VkGpuTexture *dt = (VkGpuTexture *)kernel_gpu_lookup(gctx, bt.texture, VMIA_GPU_OBJ_TEXTURE);
                uint32_t dmips = (dt && dt->mip_levels) ? dt->mip_levels : 1u;
                uint32_t mw = (dt && bt.level < dmips && (dt->width >> bt.level) > 0u) ? (dt->width >> bt.level) : 1u;
                uint32_t mh = (dt && bt.level < dmips && (dt->height >> bt.level) > 0u) ? (dt->height >> bt.level) : 1u;
                uint32_t uw = bt.width ? bt.width : (dt ? mw : 0u);
                uint32_t uh = bt.height ? bt.height : (dt ? mh : 0u);
                if (sb && sb->buf && dt && dt->img &&
                    bt.level < dmips &&
                    bt.slice < (dt->array_layers ? dt->array_layers : 1u) &&
                    uw > 0 && uh > 0 && bt.x + uw <= mw && bt.y + uh <= mh &&
                    bt.buffer_offset < sb->length) {
                    if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                    if (cb) {
                        int sb_gpu_dirty = 0;
                        for (uint32_t bi = 0; bi < blit_out_n; ++bi) if (blit_out_bufs[bi] == sb) sb_gpu_dirty = 1;
                        for (uint32_t bi = 0; bi < VMIA_VK_MAX_BUFFERS; ++bi) if (cur_cbs[bi] == sb) sb_gpu_dirty = 1;
                        if (!sb_gpu_dirty) {
                            vk_sync_buffer_host_to_dev(c, sb);
                        } else if (c->cmd_barrier) {
                            VkMemoryBarrier mb = {
                                .sType = 46u,
                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | 0x800u /* COMPUTE_SHADER_BIT */,
                                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
                        }
                        uint32_t bw = dt->block_w ? dt->block_w : 1u;
                        uint32_t bh = dt->block_h ? dt->block_h : 1u;
                        uint32_t bbytes = dt->block_bytes ? dt->block_bytes : (dt->bpp ? dt->bpp : 4u);
                        uint32_t tight_bpr = ((uw + bw - 1u) / bw) * bbytes;
                        uint32_t row_len = (bt.bytes_per_row > tight_bpr && bbytes) ? ((bt.bytes_per_row / bbytes) * bw) : 0u;
                        uint32_t img_h = (bt.bytes_per_image && bt.bytes_per_row) ? ((bt.bytes_per_image / bt.bytes_per_row) * bh) : 0u;
                        if (img_h && img_h < uh) img_h = 0u;
                        uint32_t ud = bt.depth ? bt.depth : 1u;
                        uint32_t ddepth = (dt->texture_type == 7u && dt->depth) ? dt->depth : 1u;
                        int full_cover = (dt->mip_levels <= 1u && dt->array_layers <= 1u &&
                                          bt.x == 0u && bt.y == 0u && bt.z == 0u &&
                                          uw == dt->width && uh == dt->height && ud == ddepth);
                        vk_clear_uninit_before_partial_copy(c, cb, dt, full_cover);
                        vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                        uint32_t dst_lv = (dt->is_view ? dt->base_level : 0u) + bt.level;
                        uint32_t dst_sl = (dt->is_view ? dt->base_slice : 0u) + bt.slice;
                        VkBufferImageCopy bic = {
                            .bufferOffset = bt.buffer_offset,
                            .bufferRowLength = row_len,
                            .bufferImageHeight = img_h,
                            .imageSubresource = {dt->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT, dst_lv, dst_sl, 1},
                            .imageOffset = {(int32_t)bt.x, (int32_t)bt.y, (int32_t)bt.z},
                            .imageExtent = {uw, uh, ud},
                        };
                        c->cmd_copy_buf_to_img(cb, sb->buf, dt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
                        dt->rt_initialized = 1;
                        if (dt->is_view && dt->parent_tex) ((VkGpuTexture *)dt->parent_tex)->rt_initialized = 1;
                        vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        dt->rt_initialized = 1;
                        if (dt->host_pixels && dt->sample_count == 1u && vk_ensure_readback_buf(c, dt) && c->cmd_copy_img_to_buf) {
                            vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                            VkBufferImageCopy rbic = {
                                .imageSubresource = {dt->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {dt->width, dt->height, 1},
                            };
                            c->cmd_copy_img_to_buf(cb, dt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dt->readback_buf, 1, &rbic);
                            vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            int dup = 0;
                            for (uint32_t ri = 0; ri < readback_rt_n; ++ri) if (readback_rts[ri] == dt) dup = 1;
                            if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = dt;
                        }
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX && hdr.size >= sizeof(VmiaGpuCmdBlitCopyTex) && gctx &&
                       !in_rp && c->cmd_barrier && c->cmd_copy_img) {
                VmiaGpuCmdBlitCopyTex ct;
                memcpy(&ct, p, sizeof(ct));
                VkGpuTexture *st = (VkGpuTexture *)kernel_gpu_lookup(gctx, ct.src_texture, VMIA_GPU_OBJ_TEXTURE);
                VkGpuTexture *dt = (VkGpuTexture *)kernel_gpu_lookup(gctx, ct.dst_texture, VMIA_GPU_OBJ_TEXTURE);
                if (st && st->img && dt && dt->img) {
                    uint32_t s_mips = st->mip_levels ? st->mip_levels : 1u;
                    uint32_t d_mips = dt->mip_levels ? dt->mip_levels : 1u;
                    uint32_t s_lays = st->array_layers ? st->array_layers : 1u;
                    uint32_t d_lays = dt->array_layers ? dt->array_layers : 1u;
                    uint32_t sl = ct.src_level, dl = ct.dst_level;
                    uint32_t ss = ct.src_slice, ds = ct.dst_slice;
                    uint32_t n_slices = ct.slice_count ? ct.slice_count : 1u;
                    uint32_t n_levels = ct.level_count ? ct.level_count : 1u;
                    if (sl < s_mips && dl < d_mips && ss < s_lays && ds < d_lays) {
                        if (sl + n_levels > s_mips) n_levels = s_mips - sl;
                        if (dl + n_levels > d_mips) n_levels = d_mips - dl;
                        if (ss + n_slices > s_lays) n_slices = s_lays - ss;
                        if (ds + n_slices > d_lays) n_slices = d_lays - ds;
                        if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                        if (cb) {
                            int same_img = (st->img == dt->img);
                            uint32_t src_lay = same_img ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                            uint32_t dst_lay = same_img ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                            if (same_img) {
                                uint32_t prev_same = vk_tex_layout(st);
                                vk_transition_image(c, cb, st, VK_IMAGE_LAYOUT_GENERAL);
                                if (prev_same == VK_IMAGE_LAYOUT_GENERAL && c->cmd_barrier) {
                                    VkGpuTexture *ow_s = (st->is_view && st->parent_tex) ? st->parent_tex : st;
                                    VkImageMemoryBarrier sbar = {
                                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                                         VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = ~0u,
                                        .dstQueueFamilyIndex = ~0u,
                                        .image = st->img,
                                        .subresourceRange = {ow_s->has_stencil ? (0x2u | 0x4u) : (ow_s->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT),
                                                             0u, ow_s->mip_levels ? ow_s->mip_levels : 1u,
                                                             0u, ow_s->array_layers ? ow_s->array_layers : 1u},
                                    };
                                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | 0x800u |
                                                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                   VK_PIPELINE_STAGE_TRANSFER_BIT,
                                                   0, 0, NULL, 0, NULL, 1, &sbar);
                                }
                            } else {
                                int full_dst = (d_mips <= 1u && d_lays <= 1u &&
                                                ct.dst_x == 0u && ct.dst_y == 0u && ct.dst_z == 0u &&
                                                (ct.width == 0u || ct.width == dt->width) &&
                                                (ct.height == 0u || ct.height == dt->height) &&
                                                (ct.depth == 0u || ct.depth == (dt->depth ? dt->depth : 1u)));
                                vk_clear_uninit_before_partial_copy(c, cb, dt, full_dst);
                                vk_transition_image(c, cb, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                                vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                            }
                            for (uint32_t li = 0; li < n_levels; ++li) {
                                uint32_t smw = (st->width >> (sl + li)) ? (st->width >> (sl + li)) : 1u;
                                uint32_t smh = (st->height >> (sl + li)) ? (st->height >> (sl + li)) : 1u;
                                uint32_t smd = ((st->depth ? st->depth : 1u) >> (sl + li)) ? ((st->depth ? st->depth : 1u) >> (sl + li)) : 1u;
                                uint32_t dmw = (dt->width >> (dl + li)) ? (dt->width >> (dl + li)) : 1u;
                                uint32_t dmh = (dt->height >> (dl + li)) ? (dt->height >> (dl + li)) : 1u;
                                uint32_t dmd = ((dt->depth ? dt->depth : 1u) >> (dl + li)) ? ((dt->depth ? dt->depth : 1u) >> (dl + li)) : 1u;
                                uint32_t cw = (ct.width && li == 0) ? ct.width : smw;
                                uint32_t ch = (ct.height && li == 0) ? ct.height : smh;
                                uint32_t cd = (ct.depth && li == 0) ? ct.depth : smd;
                                if (ct.src_x + cw > smw) cw = smw > ct.src_x ? smw - ct.src_x : 0u;
                                if (ct.src_y + ch > smh) ch = smh > ct.src_y ? smh - ct.src_y : 0u;
                                if (ct.src_z + cd > smd) cd = smd > ct.src_z ? smd - ct.src_z : 0u;
                                if (ct.dst_x + cw > dmw) cw = dmw > ct.dst_x ? dmw - ct.dst_x : 0u;
                                if (ct.dst_y + ch > dmh) ch = dmh > ct.dst_y ? dmh - ct.dst_y : 0u;
                                if (ct.dst_z + cd > dmd) cd = dmd > ct.dst_z ? dmd - ct.dst_z : 0u;
                                if (cw == 0 || ch == 0 || cd == 0) continue;
                                uint32_t s_asp = st->has_stencil ? (0x2u | 0x4u) : (st->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT);
                                uint32_t d_asp = dt->has_stencil ? (0x2u | 0x4u) : (dt->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT);
                                uint32_t s_lv = (st->is_view ? st->base_level : 0u) + sl + li;
                                uint32_t d_lv = (dt->is_view ? dt->base_level : 0u) + dl + li;
                                uint32_t s_sl = (st->is_view ? st->base_slice : 0u) + ss;
                                uint32_t d_sl = (dt->is_view ? dt->base_slice : 0u) + ds;
                                VkImageCopy ic = {
                                    .srcSubresource = {s_asp, s_lv, s_sl, n_slices},
                                    .srcOffset = {(int32_t)ct.src_x, (int32_t)ct.src_y, (int32_t)ct.src_z},
                                    .dstSubresource = {d_asp, d_lv, d_sl, n_slices},
                                    .dstOffset = {(int32_t)ct.dst_x, (int32_t)ct.dst_y, (int32_t)ct.dst_z},
                                    .extent = {cw, ch, cd},
                                };
                                c->cmd_copy_img(cb, st->img, src_lay, dt->img, dst_lay, 1, &ic);
                            }
                            vk_transition_image(c, cb, st, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            if (dt->host_pixels && !dt->skip_readback && vk_ensure_readback_buf(c, dt) && c->cmd_copy_img_to_buf) {
                                uint32_t dt_lv = dt->is_view ? dt->base_level : 0u;
                                uint32_t dt_sl = dt->is_view ? dt->base_slice : 0u;
                                uint64_t rb_need = (uint64_t)dt->width * (uint64_t)dt->height * (uint64_t)(dt->bpp ? dt->bpp : 4u);
                                if (!dt->readback_alloc_size || rb_need <= dt->readback_alloc_size) {
                                    vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                                    VkBufferImageCopy bic = {
                                        .imageSubresource = {dt->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT, dt_lv, dt_sl, 1},
                                        .imageExtent = {dt->width, dt->height, 1},
                                    };
                                    c->cmd_copy_img_to_buf(cb, dt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                           dt->readback_buf, 1, &bic);
                                    int dup = 0;
                                    for (uint32_t ri = 0; ri < readback_rt_n; ++ri)
                                        if (readback_rts[ri] == dt) dup = 1;
                                    if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = dt;
                                }
                            }
                            vk_transition_image(c, cb, dt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            dt->rt_initialized = 1;
                            if (dt->is_view && dt->parent_tex) ((VkGpuTexture *)dt->parent_tex)->rt_initialized = 1;
                        }
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_GENERATE_MIPMAPS && hdr.size >= sizeof(VmiaGpuCmdHandle) && gctx &&
                       !in_rp && c->cmd_barrier && c->cmd_blit_img) {
                VmiaGpuCmdHandle mh;
                memcpy(&mh, p, sizeof(mh));
                VkGpuTexture *mt = (VkGpuTexture *)kernel_gpu_lookup(gctx, mh.handle, VMIA_GPU_OBJ_TEXTURE);
                if (mt && mt->img && !mt->is_depth && mt->sample_count <= 1u && mt->block_w <= 1u && mt->mip_levels > 1u) {
                    if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                    if (cb) {
                        uint32_t lays = mt->array_layers ? mt->array_layers : 1u;
                        uint32_t base_lv = mt->is_view ? mt->base_level : 0u;
                        uint32_t base_sl = mt->is_view ? mt->base_slice : 0u;
                        if (mt->is_view) {
                            vk_transition_image(c, cb, mt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            VkImageMemoryBarrier to_dst = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
                                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                                .image = mt->img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base_lv, mt->mip_levels, base_sl, lays},
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &to_dst);
                        } else {
                            vk_transition_image(c, cb, mt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                        }
                        for (uint32_t li = 1u; li < mt->mip_levels; ++li) {
                            VkImageMemoryBarrier to_src = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                                .image = mt->img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base_lv + li - 1u, 1u, base_sl, lays},
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           0, 0, NULL, 0, NULL, 1, &to_src);
                            int32_t sw = (int32_t)((mt->width >> (li - 1u)) ? (mt->width >> (li - 1u)) : 1u);
                            int32_t sh = (int32_t)((mt->height >> (li - 1u)) ? (mt->height >> (li - 1u)) : 1u);
                            int32_t sd = (int32_t)((mt->depth >> (li - 1u)) ? (mt->depth >> (li - 1u)) : 1u);
                            int32_t dw = (int32_t)((mt->width >> li) ? (mt->width >> li) : 1u);
                            int32_t dh = (int32_t)((mt->height >> li) ? (mt->height >> li) : 1u);
                            int32_t dd = (int32_t)((mt->depth >> li) ? (mt->depth >> li) : 1u);
                            VkImageBlit bl = {
                                .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, base_lv + li - 1u, base_sl, lays},
                                .srcOffsets = {{0, 0, 0}, {sw, sh, sd}},
                                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, base_lv + li, base_sl, lays},
                                .dstOffsets = {{0, 0, 0}, {dw, dh, dd}},
                            };
                            c->cmd_blit_img(cb, mt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            mt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bl, 1u /* LINEAR */);
                            VkImageMemoryBarrier back_ro = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                                .image = mt->img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base_lv + li - 1u, 1u, base_sl, lays},
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0, 0, NULL, 0, NULL, 1, &back_ro);
                        }
                        VkImageMemoryBarrier last_ro = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                            .image = mt->img,
                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base_lv + mt->mip_levels - 1u, 1u, base_sl, lays},
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                       0, 0, NULL, 0, NULL, 1, &last_ro);
                        vk_tex_set_layout(mt, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_FILL_BUF && hdr.size >= sizeof(VmiaGpuCmdBlitFillBuf) && gctx && !in_rp) {
                VmiaGpuCmdBlitFillBuf fb;
                memcpy(&fb, p, sizeof(fb));
                VkGpuBuffer *db = (VkGpuBuffer *)kernel_gpu_lookup(gctx, fb.buffer, VMIA_GPU_OBJ_BUFFER);
                if (db && db->buf && fb.length > 0 && fb.offset + fb.length <= db->length) {
                    uint8_t byte_v = (uint8_t)(fb.value & 0xFFu);
                    if ((fb.offset & 3u) == 0 && (fb.length & 3u) == 0 && c->cmd_fill_buf) {
                        int dst_gpu_dirty = 0;
                        for (uint32_t bi = 0; bi < blit_out_n; ++bi) if (blit_out_bufs[bi] == db) dst_gpu_dirty = 1;
                        for (uint32_t bi = 0; bi < VMIA_VK_MAX_BUFFERS; ++bi) if (cur_cbs[bi] == db) dst_gpu_dirty = 1;
                        if (!dst_gpu_dirty && (fb.offset > 0 || fb.length < db->length)) {
                            vk_sync_buffer_host_to_dev(c, db);
                        }
                        if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                        if (cb) {
                            uint32_t v32 = (uint32_t)byte_v | ((uint32_t)byte_v << 8) | ((uint32_t)byte_v << 16) | ((uint32_t)byte_v << 24);
                            c->cmd_fill_buf(cb, db->buf, fb.offset, fb.length, v32);
                            db->has_synced = 0;
                            if (c->cmd_barrier) {
                                VkMemoryBarrier mb = {
                                    .sType = 46u,
                                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                                };
                                c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                               0, 1, &mb, 0, NULL, 0, NULL);
                            }
                            int dup = 0;
                            for (uint32_t bi = 0; bi < blit_out_n; ++bi) if (blit_out_bufs[bi] == db) dup = 1;
                            if (!dup && blit_out_n < 16u) blit_out_bufs[blit_out_n++] = db;
                        }
                    } else if (db->host_va) {
                        if (cb) {
                            (void)c->end_cmd(cb);
                            vk_desc_batch_flush(c);
                            vk_async_drain(c);
                            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                            if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) {
                                (void)c->queue_wait_idle(c->queue);
                            }
                            if (!cb_reused && c->free_cmd_bufs) c->free_cmd_bufs(c->device, sub_pool, 1, &cb);
                            cb = 0;
                            cb_reused = 0;
                            vk_sync_buffer_dev_to_host(c, db);
                            for (uint32_t bi = 0; bi < VMIA_VK_MAX_BUFFERS; ++bi) {
                                if (cur_cbs[bi] && cur_cbs[bi] != db) vk_sync_buffer_dev_to_host(c, cur_cbs[bi]);
                            }
                            for (uint32_t bi = 0; bi < blit_out_n; ++bi) {
                                if (blit_out_bufs[bi] && blit_out_bufs[bi] != db) vk_sync_buffer_dev_to_host(c, blit_out_bufs[bi]);
                            }
                        }
                        memset((uint8_t *)db->host_va + fb.offset, byte_v, (size_t)fb.length);
                        db->last_sync_seq = 0;
                        vk_sync_buffer_host_to_dev(c, db);
                        vk_rendered = 1;
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF && hdr.size >= sizeof(VmiaGpuCmdBlitBufTex) && gctx && !in_rp && c->cmd_copy_img_to_buf) {
                VmiaGpuCmdBlitBufTex bt;
                memcpy(&bt, p, sizeof(bt));
                VkGpuTexture *st = (VkGpuTexture *)kernel_gpu_lookup(gctx, bt.texture, VMIA_GPU_OBJ_TEXTURE);
                VkGpuBuffer *db = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bt.buffer, VMIA_GPU_OBJ_BUFFER);
                uint32_t smips = (st && st->mip_levels) ? st->mip_levels : 1u;
                uint32_t smw = (st && bt.level < smips && (st->width >> bt.level) > 0u) ? (st->width >> bt.level) : 1u;
                uint32_t smh = (st && bt.level < smips && (st->height >> bt.level) > 0u) ? (st->height >> bt.level) : 1u;
                if (st && st->img && db && db->buf &&
                    bt.level < smips &&
                    bt.slice < (st->array_layers ? st->array_layers : 1u) &&
                    bt.width > 0 && bt.height > 0 &&
                    bt.x + bt.width <= smw && bt.y + bt.height <= smh &&
                    bt.buffer_offset < db->length) {
                    int dst_gpu_dirty = 0;
                    for (uint32_t bi = 0; bi < blit_out_n; ++bi) if (blit_out_bufs[bi] == db) dst_gpu_dirty = 1;
                    for (uint32_t bi = 0; bi < VMIA_VK_MAX_BUFFERS; ++bi) if (cur_cbs[bi] == db) dst_gpu_dirty = 1;
                    if (!dst_gpu_dirty) vk_sync_buffer_host_to_dev(c, db);
                    if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                    if (cb) {
                        uint32_t bw = st->block_w ? st->block_w : 1u;
                        uint32_t bh = st->block_h ? st->block_h : 1u;
                        uint32_t bbytes = st->block_bytes ? st->block_bytes : (st->bpp ? st->bpp : 4u);
                        uint32_t tight_bpr = ((bt.width + bw - 1u) / bw) * bbytes;
                        uint32_t row_len = (bt.bytes_per_row > tight_bpr && bbytes) ? ((bt.bytes_per_row / bbytes) * bw) : 0u;
                        uint32_t img_h = (bt.bytes_per_image && bt.bytes_per_row) ? ((bt.bytes_per_image / bt.bytes_per_row) * bh) : 0u;
                        if (img_h && img_h < bt.height) img_h = 0u;
                        uint32_t prev_layout = vk_tex_layout(st);
                        vk_transition_image(c, cb, st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                        uint32_t src_lv = (st->is_view ? st->base_level : 0u) + bt.level;
                        uint32_t src_sl = (st->is_view ? st->base_slice : 0u) + bt.slice;
                        VkBufferImageCopy bic = {
                            .bufferOffset = bt.buffer_offset,
                            .bufferRowLength = row_len,
                            .bufferImageHeight = img_h,
                            .imageSubresource = {st->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT, src_lv, src_sl, 1u},
                            .imageOffset = {(int32_t)bt.x, (int32_t)bt.y, (int32_t)bt.z},
                            .imageExtent = {bt.width, bt.height, bt.depth ? bt.depth : 1u},
                        };
                        c->cmd_copy_img_to_buf(cb, st->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, db->buf, 1, &bic);
                        db->has_synced = 0;
                        if (c->cmd_barrier) {
                            VkMemoryBarrier mb = {
                                .sType = 46u,
                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                           0, 1, &mb, 0, NULL, 0, NULL);
                        }
                        vk_transition_image(c, cb, st, prev_layout ? prev_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        int dup = 0;
                        for (uint32_t bi = 0; bi < blit_out_n; ++bi) if (blit_out_bufs[bi] == db) dup = 1;
                        if (!dup && blit_out_n < 16u) blit_out_bufs[blit_out_n++] = db;
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_BUF && hdr.size >= sizeof(VmiaGpuCmdBlitCopyBuf) && gctx) {
                VmiaGpuCmdBlitCopyBuf bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *sb = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.src_buffer, VMIA_GPU_OBJ_BUFFER);
                VkGpuBuffer *db = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.dst_buffer, VMIA_GPU_OBJ_BUFFER);
                if (sb && db && bb.size > 0 &&
                    bb.src_offset + bb.size <= sb->length && bb.dst_offset + bb.size <= db->length) {
                    int overlap = (sb == db && bb.src_offset < bb.dst_offset + bb.size && bb.dst_offset < bb.src_offset + bb.size);
                    if (!in_rp && !overlap && sb->buf && db->buf && c->cmd_copy_buf) {
                        int src_gpu_dirty = 0, dst_gpu_dirty = 0;
                        for (uint32_t bi = 0; bi < blit_out_n; ++bi) {
                            if (blit_out_bufs[bi] == sb) src_gpu_dirty = 1;
                            if (blit_out_bufs[bi] == db) dst_gpu_dirty = 1;
                        }
                        for (uint32_t bi = 0; bi < VMIA_VK_MAX_BUFFERS; ++bi) {
                            if (cur_cbs[bi] == sb) src_gpu_dirty = 1;
                            if (cur_cbs[bi] == db) dst_gpu_dirty = 1;
                        }
                        if (!src_gpu_dirty) vk_sync_buffer_host_to_dev(c, sb);
                        if (!dst_gpu_dirty && db != sb && (bb.dst_offset > 0 || bb.size < db->length)) {
                            vk_sync_buffer_host_to_dev(c, db);
                        }
                        if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                        if (cb) {
                            VkBufferCopy bc = {
                                .srcOffset = bb.src_offset,
                                .dstOffset = bb.dst_offset,
                                .size = bb.size,
                            };
                            c->cmd_copy_buf(cb, sb->buf, db->buf, 1, &bc);
                            db->has_synced = 0;
                            if (c->cmd_barrier) {
                                VkMemoryBarrier mb = {
                                    .sType = 46u,
                                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                    .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                                };
                                c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                               0, 1, &mb, 0, NULL, 0, NULL);
                            }
                            int dup = 0;
                            for (uint32_t bi = 0; bi < blit_out_n; ++bi) if (blit_out_bufs[bi] == db) dup = 1;
                            if (!dup && blit_out_n < 16u) blit_out_bufs[blit_out_n++] = db;
                        }
                    } else if (sb->host_va && db->host_va) {
                        if (cb) {
                            (void)c->end_cmd(cb);
                            vk_desc_batch_flush(c);
                            vk_async_drain(c);
                            VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
                            if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) {
                                (void)c->queue_wait_idle(c->queue);
                            }
                            if (!cb_reused && c->free_cmd_bufs) c->free_cmd_bufs(c->device, sub_pool, 1, &cb);
                            cb = 0;
                            cb_reused = 0;
                            vk_sync_buffer_dev_to_host(c, sb);
                            if (db != sb) vk_sync_buffer_dev_to_host(c, db);
                        }
                        memmove((uint8_t *)db->host_va + bb.dst_offset, (const uint8_t *)sb->host_va + bb.src_offset, (size_t)bb.size);
                        db->last_sync_seq = 0;
                        vk_sync_buffer_host_to_dev(c, db);
                        vk_rendered = 1;
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_SIGNAL_EVENT && hdr.size >= sizeof(VmiaGpuCmdEventOp) && gctx) {
                VmiaGpuCmdEventOp ev;
                memcpy(&ev, p, sizeof(ev));
                void *eobj = kernel_gpu_lookup(gctx, ev.event, VMIA_GPU_OBJ_EVENT);
                if (eobj && sig_ev_n < 32u) {
                    sig_evs[sig_ev_n].obj = eobj;
                    sig_evs[sig_ev_n].value = ev.value;
                    sig_ev_n++;
                }
            } else if (hdr.op == VMIA_GPU_CMD_WAIT_EVENT && hdr.size >= sizeof(VmiaGpuCmdEventOp) && gctx) {
                VmiaGpuCmdEventOp ev;
                memcpy(&ev, p, sizeof(ev));
                void *eobj = kernel_gpu_lookup(gctx, ev.event, VMIA_GPU_OBJ_EVENT);
                if (eobj) {
                    (void)vk_event_op(c, eobj, 2u, ev.value, 5000u, NULL);
                }
                if (cb && !in_rp && c->cmd_barrier) {
                    VkMemoryBarrier mb = {
                        .sType = 46u,
                        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                         VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                    };
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                   0, 1, &mb, 0, NULL, 0, NULL);
                }
            } else if (hdr.op == VMIA_GPU_CMD_BEGIN_COMPUTE || hdr.op == VMIA_GPU_CMD_END_COMPUTE) {
                cur_sin_set = 0;
                cur_sin_orig[0] = cur_sin_orig[1] = cur_sin_orig[2] = 0u;
                cur_sin_size[0] = cur_sin_size[1] = cur_sin_size[2] = 0u;
            } else if (hdr.op == VMIA_GPU_CMD_SET_STAGE_IN_REGION && hdr.size >= sizeof(VmiaGpuCmdRegion)) {
                VmiaGpuCmdRegion rg;
                memcpy(&rg, p, sizeof(rg));
                cur_sin_orig[0] = rg.x; cur_sin_orig[1] = rg.y; cur_sin_orig[2] = rg.z;
                cur_sin_size[0] = rg.w; cur_sin_size[1] = rg.h; cur_sin_size[2] = rg.d;
                cur_sin_set = 1;
            } else if (hdr.op == VMIA_GPU_CMD_SET_STAGE_IN_REGION_INDIRECT && hdr.size >= sizeof(VmiaGpuCmdStageInIndirect) && gctx) {
                VmiaGpuCmdStageInIndirect si;
                memcpy(&si, p, sizeof(si));
                VkGpuBuffer *sb = (VkGpuBuffer *)kernel_gpu_lookup(gctx, si.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                if (sb) vk_sync_buffer_host_to_dev(c, sb);
                if (sb && sb->mapped && si.indirect_offset + 24ull <= sb->length) {
                    uint32_t vals[6];
                    memcpy(vals, (const uint8_t *)sb->mapped + si.indirect_offset, 24);
                    cur_sin_orig[0] = vals[0]; cur_sin_orig[1] = vals[1]; cur_sin_orig[2] = vals[2];
                    cur_sin_size[0] = vals[3]; cur_sin_size[1] = vals[4]; cur_sin_size[2] = vals[5];
                    cur_sin_set = 1;
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_PIPELINE && hdr.size >= sizeof(VmiaGpuCmdHandle) && gctx) {
                VmiaGpuCmdHandle h;
                memcpy(&h, p, sizeof(h));
                VkGpuPipeline *pso = (VkGpuPipeline *)kernel_gpu_lookup(gctx, h.handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE);
                VkGpuPipeline *prev_cpso = cur_comp_pso;
                cur_comp_pso = pso;
                cur_comp = pso ? pso->pipeline : 0;
                if (pso && pso != prev_cpso) {
                    if (!prev_cpso ||
                        (pso->vs_buf_mask & ~prev_cpso->vs_buf_mask) ||
                        (pso->vs_tex_mask & ~prev_cpso->vs_tex_mask) ||
                        (pso->vs_smp_mask & ~prev_cpso->vs_smp_mask))
                        desc_dirty[VMIA_VK_SET_COMPUTE] = 1;
                }
                if (pso && (pso->fs_cube_read_mask || pso->fs_dref_smp_mask)) desc_dirty[VMIA_VK_SET_COMPUTE] = 1;
                if (pso && pso->fs_inline_smp_mask) {
                    for (uint32_t k = 0; k < 4u; ++k) {
                        if ((pso->fs_inline_smp_mask & (1u << k)) && pso->fs_inline_smps[k]) {
                            stage_smps[VMIA_VK_SET_COMPUTE][VMIA_VK_INLINE_SMP_BASE + k] = (VkDescriptorImageInfo){pso->fs_inline_smps[k], 0, 0};
                        }
                    }
                    desc_dirty[VMIA_VK_SET_COMPUTE] = 1;
                }
            } else if ((hdr.op == VMIA_GPU_CMD_DISPATCH_THREADGROUPS || hdr.op == VMIA_GPU_CMD_DISPATCH_THREADS ||
                        hdr.op == VMIA_GPU_CMD_DISPATCH_THREADGROUPS_INDIRECT) &&
                       (cur_comp || (cur_comp_pso && cur_comp_pso->vmod)) && c->cmd_dispatch) {
                int is_ind = (hdr.op == VMIA_GPU_CMD_DISPATCH_THREADGROUPS_INDIRECT);
                uint32_t dgx = 1u, dgy = 1u, dgz = 1u;
                uint32_t dtx = 8u, dty = 8u, dtz = 1u;
                VkGpuBuffer *ind_buf = NULL;
                uint64_t ind_off = 0u;
                if (is_ind) {
                    if (hdr.size < sizeof(VmiaGpuCmdDispatchIndirect) || !gctx || !c->cmd_dispatch_indirect) {
                        p += hdr.size;
                        continue;
                    }
                    VmiaGpuCmdDispatchIndirect di;
                    memcpy(&di, p, sizeof(di));
                    dtx = di.tx ? di.tx : 8u;
                    dty = di.ty ? di.ty : 8u;
                    dtz = di.tz ? di.tz : 1u;
                    ind_buf = (VkGpuBuffer *)kernel_gpu_lookup(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                    ind_off = di.indirect_offset;
                    if (!ind_buf || !ind_buf->buf || ind_off + 12ull > ind_buf->length) {
                        p += hdr.size;
                        continue;
                    }
                    vk_sync_buffer_host_to_dev(c, ind_buf);
                    pc.c_grid_size[0] = 0u;
                    pc.c_grid_size[1] = 0u;
                    pc.c_grid_size[2] = 0u;
                    pc_dirty = 1;
                } else {
                    if (hdr.size < sizeof(VmiaGpuCmdDispatch)) {
                        p += hdr.size;
                        continue;
                    }
                    VmiaGpuCmdDispatch d;
                    memcpy(&d, p, sizeof(d));
                    dtx = d.tx ? d.tx : 8u;
                    dty = d.ty ? d.ty : 8u;
                    dtz = d.tz ? d.tz : 1u;
                    dgx = d.gx ? d.gx : 1u;
                    dgy = d.gy ? d.gy : 1u;
                    dgz = d.gz ? d.gz : 1u;
                    if (hdr.op == VMIA_GPU_CMD_DISPATCH_THREADS) {
                        pc.c_grid_size[0] = dgx;
                        pc.c_grid_size[1] = dgy;
                        pc.c_grid_size[2] = dgz;
                        dgx = (dgx + dtx - 1u) / dtx;
                        dgy = (dgy + dty - 1u) / dty;
                        dgz = (dgz + dtz - 1u) / dtz;
                    } else {
                        pc.c_grid_size[0] = dgx * dtx;
                        pc.c_grid_size[1] = dgy * dty;
                        pc.c_grid_size[2] = dgz * dtz;
                    }
                    pc_dirty = 1;
                }
                if (cur_comp_pso) {
                    VkPipeline cp = vk_compute_pso_for_wg(c, cur_comp_pso, dtx, dty, dtz);
                    if (cp) cur_comp = cp;
                }
                if (!cur_comp) {
                    p += hdr.size;
                    continue;
                }
                if (!cb) cb = vk_begin_submit_cb(c, sub_pool, &cb_reused);
                if (cb && !iosurface_uploaded) {
                    iosurface_uploaded = 1;
                    ios_uploaded = 1;
                    stat_ftex += vk_upload_iosurface_textures(c, gctx, cb, cmd, len, NULL);
                }
                if (cb) {
                    if (!ios_uploaded) {
                        stat_ftex += vk_upload_iosurface_textures(c, gctx, cb, cmd, len, NULL);
                        ios_uploaded = 1;
                    }
                    if (cur_comp_pso) {
                        vk_apply_argbuf_stage(c, gctx, cur_comp_pso->vfn_ref, VMIA_VK_SET_COMPUTE, cur_cbs, cur_stage_boffs[VMIA_VK_SET_COMPUTE],
                                              stage_bufs[VMIA_VK_SET_COMPUTE], stage_imgs[VMIA_VK_SET_COMPUTE], stage_simgs[VMIA_VK_SET_COMPUTE],
                                              stage_smps[VMIA_VK_SET_COMPUTE], stage_cmp_smps[VMIA_VK_SET_COMPUTE], cur_stage_texs[VMIA_VK_SET_COMPUTE],
                                              cur_comp_texs, readback_bufs, &readback_buf_n, &pc, &pc_dirty, &desc_dirty[VMIA_VK_SET_COMPUTE]);
                    }
                    if (c->cmd_barrier) {
                        for (uint32_t si = 0; si < VMIA_VK_MAX_STORAGE_IMAGES; ++si) {
                            VkGpuTexture *ct = cur_comp_texs[si];
                            if (ct && ct->img && ct->has_storage_usage) {
                                if (!ct->rt_initialized && ct->host_pixels) {
                                    if (vk_upload_single_iosurface_tex(c, cb, ct, VK_IMAGE_LAYOUT_GENERAL))
                                        ct->rt_initialized = 1;
                                } else if (vk_tex_layout(ct) != VK_IMAGE_LAYOUT_GENERAL) {
                                    vk_transition_image(c, cb, ct, VK_IMAGE_LAYOUT_GENERAL);
                                }
                            }
                        }
                        for (uint32_t ti = 0; ti < VMIA_VK_MAX_TEXTURES; ++ti) {
                            VkGpuTexture *st = cur_stage_texs[VMIA_VK_SET_COMPUTE][ti];
                            if (st && st->img && vk_tex_layout(st) == VK_IMAGE_LAYOUT_UNDEFINED) {
                                vk_transition_image(c, cb, st, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                            }
                        }
                    }
                    vk_sync_stage_img_layouts(cur_stage_texs[VMIA_VK_SET_COMPUTE], stage_imgs[VMIA_VK_SET_COMPUTE], &desc_dirty[VMIA_VK_SET_COMPUTE],
                                              (cur_comp_pso && g_vk_trace < 3) ? cur_comp_pso->vs_tex_mask : 0xFFFFu);
                    int csi_bound = 0;
                    VkDescriptorBufferInfo saved_cb15 = stage_bufs[VMIA_VK_SET_COMPUTE][15];
                    if (cur_comp_pso && cur_comp_pso->comp_stage_in_count > 0u && (!is_ind || (ind_buf && ind_buf->mapped))) {
                        uint32_t cnf = cur_comp_pso->comp_stage_in_count;
                        uint32_t eff_gx = dgx, eff_gy = dgy, eff_gz = dgz;
                        if (is_ind) {
                            uint32_t tg3[3] = {1u, 1u, 1u};
                            memcpy(tg3, (const uint8_t *)ind_buf->mapped + ind_off, 12u);
                            eff_gx = tg3[0]; eff_gy = tg3[1]; eff_gz = tg3[2];
                        }
                        uint32_t gx_tot = pc.c_grid_size[0] ? pc.c_grid_size[0] : (eff_gx * dtx);
                        uint32_t gy_tot = pc.c_grid_size[1] ? pc.c_grid_size[1] : (eff_gy * dty);
                        uint32_t gz_tot = pc.c_grid_size[2] ? pc.c_grid_size[2] : (eff_gz * dtz);
                        uint64_t total_t = (uint64_t)gx_tot * (uint64_t)gy_tot * (uint64_t)gz_tot;
                        if (total_t > 0ull && total_t <= 262144ull) {
                            uint32_t nwords = (uint32_t)(total_t * cnf * 4ull);
                            uint32_t nbytes = nwords * 4u;
                            uint32_t naligned = (nbytes + 255u) & ~255u;
                            uint32_t coff = 0u;
                            VkInlinePage *cpg = vk_inline_alloc(c, &inline_page_idx, &inline_cursor, naligned, &coff);
                            if (cpg && cpg->mapped) {
                                uint32_t *dst = (uint32_t *)((uint8_t *)cpg->mapped + coff);
                                memset(dst, 0, nbytes);
                                VkGpuBuffer *ibuf = (cur_comp_pso->stage_index_buffer_index < VMIA_VK_MAX_BUFFERS)
                                                        ? cur_cbs[cur_comp_pso->stage_index_buffer_index] : NULL;
                                if (ibuf) vk_sync_buffer_host_to_dev(c, ibuf);
                                for (uint32_t ai = 0u; ai < cur_comp_pso->raw_vattr_count; ++ai) {
                                    uint32_t bs = cur_comp_pso->raw_vattrs[ai].buffer_index & 15u;
                                    if (cur_cbs[bs]) vk_sync_buffer_host_to_dev(c, cur_cbs[bs]);
                                }
                                uint32_t ox = cur_sin_set ? cur_sin_orig[0] : 0u;
                                uint32_t oy = cur_sin_set ? cur_sin_orig[1] : 0u;
                                uint32_t oz = cur_sin_set ? cur_sin_orig[2] : 0u;
                                for (uint32_t zz = 0u; zz < gz_tot; ++zz) {
                                    for (uint32_t yy = 0u; yy < gy_tot; ++yy) {
                                        for (uint32_t xx = 0u; xx < gx_tot; ++xx) {
                                            uint32_t lin = ((zz * gy_tot) + yy) * gx_tot + xx;
                                            uint32_t sx = ox + xx, sy = oy + yy, sz = oz + zz;
                                            for (uint32_t fi = 0u; fi < cnf; ++fi) {
                                                uint32_t loc = cur_comp_pso->comp_stage_in_locs[fi];
                                                uint32_t *out4 = &dst[(lin * cnf + fi) * 4u];
                                                for (uint32_t ai = 0u; ai < cur_comp_pso->raw_vattr_count; ++ai) {
                                                    if (cur_comp_pso->raw_vattrs[ai].index != loc) continue;
                                                    uint32_t bslot = cur_comp_pso->raw_vattrs[ai].buffer_index & 15u;
                                                    uint32_t stride = 0u, sf = 5u, sr = 1u;
                                                    for (uint32_t li = 0u; li < cur_comp_pso->raw_vlayout_count; ++li) {
                                                        if ((cur_comp_pso->raw_vlayouts[li].index & 15u) == bslot) {
                                                            stride = cur_comp_pso->raw_vlayouts[li].stride;
                                                            sf = cur_comp_pso->raw_vlayouts[li].step_function;
                                                            sr = cur_comp_pso->raw_vlayouts[li].step_rate ? cur_comp_pso->raw_vlayouts[li].step_rate : 1u;
                                                            break;
                                                        }
                                                    }
                                                    uint32_t eidx = sx;
                                                    if (sf == 0u) eidx = 0u;
                                                    else if (sf == 6u || sf == 8u) eidx = sy;
                                                    else if (sf == 5u || sf == 7u) eidx = sx;
                                                    else eidx = ((sz * gy_tot) + sy) * gx_tot + sx;
                                                    eidx /= sr;
                                                    if ((sf == 7u || sf == 8u) && ibuf && ibuf->mapped) {
                                                        uint32_t isz = (cur_comp_pso->stage_index_type == 0u) ? 2u : 4u;
                                                        uint64_t ioff = cur_stage_boffs[VMIA_VK_SET_COMPUTE][cur_comp_pso->stage_index_buffer_index] +
                                                                        (uint64_t)eidx * isz;
                                                        if (ioff + isz <= ibuf->length) {
                                                            if (isz == 2u) {
                                                                uint16_t u16 = 0;
                                                                memcpy(&u16, (const uint8_t *)ibuf->mapped + ioff, 2);
                                                                eidx = u16;
                                                            } else {
                                                                memcpy(&eidx, (const uint8_t *)ibuf->mapped + ioff, 4);
                                                            }
                                                        }
                                                    }
                                                    VkGpuBuffer *sb = cur_cbs[bslot];
                                                    if (sb && sb->mapped) {
                                                        uint64_t boff = cur_stage_boffs[VMIA_VK_SET_COMPUTE][bslot] +
                                                                        (uint64_t)eidx * stride + cur_comp_pso->raw_vattrs[ai].offset;
                                                        if (boff + 4ull <= sb->length) {
                                                            vk_tess_decode_attr((const uint8_t *)sb->mapped + boff,
                                                                                cur_comp_pso->raw_vattrs[ai].format, out4);
                                                        }
                                                    }
                                                    break;
                                                }
                                            }
                                        }
                                    }
                                }
                                stage_bufs[VMIA_VK_SET_COMPUTE][15] = (VkDescriptorBufferInfo){cpg->buf, coff, naligned};
                                vk_pc_set_sub_words(&pc, VMIA_VK_SET_COMPUTE, 15u, 0u);
                                desc_dirty[VMIA_VK_SET_COMPUTE] = 1;
                                pc_dirty = 1;
                                csi_bound = 1;
                            }
                        }
                    }
                    c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cur_comp);
                    if (shadow_cache) {
                        shadow_cache->checked_dispatches++;
                        vk_shadow_verify_set(shadow_cache, VMIA_VK_SET_COMPUTE, &desc_dirty[VMIA_VK_SET_COMPUTE],
                                             stage_bufs[VMIA_VK_SET_COMPUTE], stage_imgs[VMIA_VK_SET_COMPUTE],
                                             stage_smps[VMIA_VK_SET_COMPUTE], NULL,
                                             stage_simgs[VMIA_VK_SET_COMPUTE], 0xFFu);
                        vk_shadow_verify_pc(shadow_cache, &pc_dirty, &pc);
                    }
                    if (desc_dirty[VMIA_VK_SET_COMPUTE]) {
                        int cfull = (!cur_comp_pso || g_vk_trace >= 3);
                        vk_flush_stage_set(c, cb, VK_PIPELINE_BIND_POINT_COMPUTE, VMIA_VK_SET_COMPUTE,
                                           &ds_cursor[VMIA_VK_SET_COMPUTE], stage_bufs[VMIA_VK_SET_COMPUTE],
                                           stage_imgs[VMIA_VK_SET_COMPUTE], stage_smps[VMIA_VK_SET_COMPUTE], NULL,
                                           stage_simgs[VMIA_VK_SET_COMPUTE], 0xFFu,
                                           cur_comp_pso ? cur_comp_pso->fs_cube_read_mask : 0,
                                           stage_cmp_smps[VMIA_VK_SET_COMPUTE], cur_comp_pso ? cur_comp_pso->fs_dref_smp_mask : 0,
                                           cfull ? 0xFFFFFFFFu : cur_comp_pso->vs_buf_mask,
                                           cfull ? 0xFFFFu : cur_comp_pso->vs_tex_mask,
                                           cfull ? 0xFFFFu : cur_comp_pso->vs_smp_mask);
                        if (shadow_cache) vk_shadow_record_set(shadow_cache, VMIA_VK_SET_COMPUTE,
                                                               stage_bufs[VMIA_VK_SET_COMPUTE], stage_imgs[VMIA_VK_SET_COMPUTE],
                                                               stage_smps[VMIA_VK_SET_COMPUTE], NULL,
                                                               stage_simgs[VMIA_VK_SET_COMPUTE], 0xFFu);
                        desc_dirty[VMIA_VK_SET_COMPUTE] = 0;
                    }
                    if (pc_dirty && c->cmd_push_constants && c->empty_layout) {
                        c->cmd_push_constants(cb, c->empty_layout, VK_SHADER_STAGE_ALL, 0, (uint32_t)sizeof(pc), &pc);
                        if (shadow_cache) { shadow_cache->pc = pc; shadow_cache->pc_valid = 1; }
                        pc_dirty = 0;
                    }
                    if (g_vk_trace >= 2) {
                        fprintf(stderr, "[vk-dispatch] cs=%s grid=%ux%ux%u wg=%ux%ux%u ind=%d\n",
                                cur_comp_pso ? cur_comp_pso->vname : "?", dgx, dgy, dgz, dtx, dty, dtz, is_ind);
                    }
                    if (is_ind && ind_buf) {
                        c->cmd_dispatch_indirect(cb, ind_buf->buf, ind_off);
                    } else {
                        c->cmd_dispatch(cb, dgx, dgy, dgz);
                    }
                    cur_comp_ran = 1;
                    if (csi_bound) {
                        stage_bufs[VMIA_VK_SET_COMPUTE][15] = saved_cb15;
                        desc_dirty[VMIA_VK_SET_COMPUTE] = 1;
                    }
                    if (c->cmd_barrier) {
                        VkMemoryBarrier mb = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = 0x00000040u, // VK_ACCESS_SHADER_WRITE_BIT
                            .dstAccessMask = 0x00000020u | 0x00000004u | 0x00000002u | 0x00000001u, // SHADER_READ | VERTEX_ATTR | INDEX | INDIRECT_CMD
                        };
                        c->cmd_barrier(cb, 0x00000800u, // VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                       0x00000002u | 0x00000004u | 0x00000008u | 0x00000080u | 0x00000800u, // DRAW_INDIRECT|VERTEX_INPUT|VS|FS|COMPUTE
                                       0, 1, &mb, 0, NULL, 0, NULL);
                        if (c->cmd_copy_img_to_buf) {
                            for (uint32_t si = 0; si < VMIA_VK_MAX_STORAGE_IMAGES; ++si) {
                                VkGpuTexture *ct = cur_comp_texs[si];
                                if (ct && ct->img && ct->has_storage_usage && ct->host_pixels &&
                                    vk_ensure_readback_buf(c, ct)) {
                                    vk_transition_image(c, cb, ct, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                                    VkBufferImageCopy bic = {
                                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                        .imageExtent = {ct->width, ct->height, 1},
                                    };
                                    c->cmd_copy_img_to_buf(cb, ct->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                           ct->readback_buf, 1, &bic);
                                    vk_transition_image(c, cb, ct, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                                    ct->rt_initialized = 1;
                                    int dup = 0;
                                    for (uint32_t ri = 0; ri < readback_rt_n; ++ri)
                                        if (readback_rts[ri] == ct) dup = 1;
                                    if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = ct;
                                }
                            }
                        }
                    }
                }
            } else if (g_vk_trace && hdr.op != VMIA_GPU_CMD_SET_RENDER_PIPELINE &&
                       hdr.op != VMIA_GPU_CMD_SET_VERTEX_BUFFER && hdr.op != VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET &&
                       hdr.op != VMIA_GPU_CMD_SET_VERTEX_BYTES && hdr.op != VMIA_GPU_CMD_SET_FRAGMENT_BYTES &&
                       hdr.op != VMIA_GPU_CMD_SET_COMPUTE_BYTES) {
                fprintf(stderr, "[vk-unhandled-cmd] op=%u size=%u\n", hdr.op, hdr.size);
            }
            p += hdr.size;
        }
        if (cb) {
            if (in_rp && c->cmd_end_rp) c->cmd_end_rp(cb);
            (void)c->end_cmd(cb);
            vk_desc_batch_flush(c);
            VkSubmitInfo si = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1,
                .pCommandBuffers = &cb,
            };
            if (g_vk_trace >= 2) {
                fprintf(stderr, "[vk-submit] calling queue_submit draws=%u idx=%u fbs=%u\n", stat_draws, stat_indexed, tmp_fb_count);
                fflush(stderr);
            }
            if (cur_rt && cur_rt->readback_mem && cur_rt->host_pixels && !cur_rt->skip_readback && !cur_rt_elided) {
                int dup = 0;
                for (uint32_t ri = 0; ri < readback_rt_n; ++ri)
                    if (readback_rts[ri] == cur_rt) dup = 1;
                if (!dup && readback_rt_n < 64u) readback_rts[readback_rt_n++] = cur_rt;
            }
            // Frame N encoding (CB recording, descriptor updates, inline staging) is complete;
            // drain Frame N-1 now before submitting Frame N on the queue.
            vk_async_drain(c);
#ifndef _WIN32
            // Keep offscreen IOSurface readbacks synchronous so cross-process consumers
            // (e.g. iconservicesagent -> SpringBoard/backboardd) never sample half-copied pixels
            // and host_pixels is never accessed after guest unmap.
            int has_sync_post = (readback_rt_n > 0u || blit_out_n > 0u || occ_bool_fixup_n > 0u ||
                                 tmp_view_count > 0u || tmp_img_count > 0u || readback_buf_n > 0u);
            for (uint32_t bi = 0; !has_sync_post && bi < VMIA_VK_MAX_BUFFERS; ++bi)
                if (cur_cbs[bi]) has_sync_post = 1;
            if (c->async_ready && vk_is_ahb_compositor(c) && g_vk_trace < 2 && !has_sync_post) {
                if (c->async_ready == 1) {
                    if (pthread_create(&c->async_thread, NULL, vk_async_worker, c) == 0) {
                        c->async_ready = 2;
                    }
                }
                if (c->async_ready == 2) {
                    uint64_t fval = (fence && *fence) ? *fence : (c->async_done_fence + 1u);
                    (void)pthread_mutex_lock(&c->async_mu);
                    c->async_cb = cb;
                    c->async_cb_pool = sub_pool;
                    c->async_cb_reused = cb_reused;
                    c->async_inflight_seq = c->submit_seq;
                    c->async_tmp_fbs = tmp_fbs;
                    c->async_tmp_fb_count = tmp_fb_count;
                    c->async_tmp_views = tmp_views;
                    c->async_tmp_view_count = tmp_view_count;
                    c->async_rb_n = readback_rt_n;
                    for (uint32_t ri = 0; ri < readback_rt_n && ri < 64u; ++ri)
                        c->async_rb_rts[ri] = readback_rts[ri];
                    c->async_pending_fence = fval;
                    c->async_busy = 1;
                    (void)pthread_cond_signal(&c->async_cv);
                    (void)pthread_mutex_unlock(&c->async_mu);
                    c->frame_slot = (c->frame_slot + 1u) % VMIA_VK_FRAME_SLOTS;
                    vk_rendered = 1;
                    if (fence) *fence = fval;
                    cb = NULL;
                    tmp_fbs = NULL;
                    tmp_fb_count = 0;
                    tmp_views = NULL;
                    tmp_view_count = 0;
                }
            }
#endif
            int64_t t_sub = g_vk_perf ? vk_now_ns() : 0;
            VkFence sf = (cb && c->sync_submit_fence && c->reset_fences && c->wait_fences) ? c->sync_submit_fence : 0;
            if (sf) (void)c->reset_fences(c->device, 1, &sf);
            if (cb && c->queue_submit(c->queue, 1, &si, sf) == VK_SUCCESS) {
                if (sf) (void)c->wait_fences(c->device, 1, &sf, 1u, UINT64_MAX);
                else (void)c->queue_wait_idle(c->queue);
                int64_t t_wait = g_vk_perf ? vk_now_ns() : 0;
                if (g_vk_trace >= 2) {
                    fprintf(stderr, "[vk-submit] queue_wait_idle done\n");
                    fflush(stderr);
                }
                vk_rendered = 1;
                // Copy rendered Vulkan framebuffer pixels back into shared IOSurface host memory.
                if (g_vk_trace >= 2) {
                    for (uint32_t ti = 0; ti < trace_rt_n; ++ti) {
                        VkGpuTexture *tr = trace_rts[ti];
                        if (!tr || !tr->readback_mem) continue;
                        uint32_t tbpp = tr->bpp ? tr->bpp : 4u;
                        void *tm = vk_tex_readback_ptr(c, tr);
                        if (tm) {
                            uint32_t total = tr->width * tr->height, nz = 0, nza = 0, srgb = 0;
                            if (tbpp == 4u) {
                                const uint32_t *u = (const uint32_t *)tm;
                                for (uint32_t pi = 0; pi < total; ++pi) {
                                    if (u[pi] != 0u) nz++;
                                    if ((u[pi] & 0xFFFFFFu) != 0u) { nza++; if (!srgb) srgb = u[pi]; }
                                }
                                fprintf(stderr, "[vk-rt-dump] %ux%u(b4) nz=%u/%u rgb_nz=%u mid=0x%08x srgb=0x%08x\n",
                                        tr->width, tr->height, nz, total, nza,
                                        u[(tr->height / 2u) * tr->width + (tr->width / 2u)], srgb);
                            } else if (tbpp == 8u) {
                                const uint64_t *u = (const uint64_t *)tm;
                                uint64_t s64 = 0;
                                for (uint32_t pi = 0; pi < total; ++pi) {
                                    if (u[pi] != 0ull) { nz++; if (!s64) s64 = u[pi]; }
                                }
                                fprintf(stderr, "[vk-rt-dump] %ux%u(b8) nz=%u/%u mid=0x%016llx s64=0x%016llx\n",
                                        tr->width, tr->height, nz, total,
                                        (unsigned long long)u[(tr->height / 2u) * tr->width + (tr->width / 2u)],
                                        (unsigned long long)s64);
                            }
                        }
                    }
                }
                for (uint32_t ri = 0; ri < readback_rt_n; ++ri) {
                    VkGpuTexture *rbt = readback_rts[ri];
                    if (!rbt || !rbt->readback_mem || !rbt->host_pixels || rbt->skip_readback) continue;
                    void *mapped = vk_tex_readback_ptr(c, rbt);
                    if (mapped) {
                        const uint8_t *src = (const uint8_t *)mapped;
                        uint32_t bpp = rbt->bpp ? rbt->bpp : 4u;
                        vk_copy_rt_pixels_out(rbt, src);
                        if (g_vk_trace >= 2 && bpp == 4u) {
                            uint32_t nz = 0, sample_px = 0, mid_px = 0;
                            uint32_t total = rbt->width * rbt->height;
                            const uint32_t *u = (const uint32_t *)src;
                            for (uint32_t pi = 0; pi < total; ++pi) {
                                if (u[pi] != 0u) { nz++; if (!sample_px && (u[pi] & 0xFFFFFFu) != 0u) sample_px = u[pi]; }
                            }
                            mid_px = u[(rbt->height / 2u) * rbt->width + (rbt->width / 2u)];
                            fprintf(stderr, "[vk-rt-out] %ux%u nz=%u/%u mid=0x%08x sample_rgb=0x%08x\n",
                                    rbt->width, rbt->height, nz, total, mid_px, sample_px);
                        }
                    }
                }
                for (uint32_t bi = 0; bi < readback_buf_n; ++bi) {
                    if (readback_bufs[bi]) vk_sync_buffer_dev_to_host(c, readback_bufs[bi]);
                }
                for (uint32_t bi = 0; bi < blit_out_n; ++bi) {
                    if (blit_out_bufs[bi]) vk_sync_buffer_dev_to_host(c, blit_out_bufs[bi]);
                }
                for (uint32_t fi = 0; fi < occ_bool_fixup_n; ++fi) {
                    VkGpuBuffer *b = occ_bool_fixups[fi].buf;
                    uint64_t off = occ_bool_fixups[fi].offset;
                    if (b && b->host_va && off + 8ull <= b->length) {
                        uint64_t v = 0;
                        memcpy(&v, (const uint8_t *)b->host_va + off, 8);
                        if (v > 1ull) {
                            v = 1ull;
                            memcpy((uint8_t *)b->host_va + off, &v, 8);
                        }
                    }
                }
                if (g_vk_perf) {
                    int64_t t_end = vk_now_ns();
                    if (t_end - t_start >= (g_vk_trace == 0 ? 5000000LL : 15000000LL)) {
                        fprintf(stderr, "[vk-perf] total=%.1fms enc=%.1fms(h2d=%.1fms/%lluKB ios=%.1fms desc=%.1fms/%u) wait=%.1fms rb=%.1fms draws=%u idx=%u rb_rt=%u rb_buf=%u\n",
                                (double)(t_end - t_start) / 1e6, (double)(t_sub - t_start) / 1e6,
                                (double)g_vk_perf_h2d_ns / 1e6, (unsigned long long)(g_vk_perf_h2d_bytes >> 10),
                                (double)g_vk_perf_ios_ns / 1e6,
                                (double)g_vk_perf_desc_ns / 1e6, g_vk_perf_desc_nw,
                                (double)(t_wait - t_sub) / 1e6, (double)(t_end - t_wait) / 1e6,
                                stat_draws, stat_indexed, readback_rt_n, readback_buf_n);
                        fflush(stderr);
                    }
                }
            }
            if (cb && !cb_reused && c->free_cmd_bufs) c->free_cmd_bufs(c->device, sub_pool, 1, &cb);
            for (uint32_t ei = 0; ei < sig_ev_n; ++ei) {
                if (sig_evs[ei].obj) (void)vk_event_op(c, sig_evs[ei].obj, 1u, sig_evs[ei].value, 0, NULL);
            }
            if (tmp_fbs) {
                if (c->destroy_fb) {
                    for (uint32_t fi = 0; fi < tmp_fb_count; ++fi) c->destroy_fb(c->device, tmp_fbs[fi], NULL);
                }
                free(tmp_fbs);
            }
            if (tmp_views) {
                if (c->destroy_img_view) {
                    for (uint32_t vi = 0; vi < tmp_view_count; ++vi) c->destroy_img_view(c->device, tmp_views[vi], NULL);
                }
                free(tmp_views);
            }
            if (tmp_imgs || tmp_mems) {
                for (uint32_t ii = 0; ii < tmp_img_count; ++ii) {
                    if (tmp_imgs && tmp_imgs[ii] && c->destroy_img) c->destroy_img(c->device, tmp_imgs[ii], NULL);
                    if (tmp_mems && tmp_mems[ii] && c->free_mem) c->free_mem(c->device, tmp_mems[ii], NULL);
                }
                free(tmp_imgs);
                free(tmp_mems);
            }
            (void)stat_draws; (void)stat_indexed; (void)stat_vbytes; (void)stat_fbytes; (void)stat_ftex;
        }
        if (shadow_cache) {
            if (shadow_cache->checked_draws || shadow_cache->checked_dispatches || shadow_cache->mismatches) {
                fprintf(stderr, "[vk-cache-check] draws=%u dispatches=%u mismatches=%u\n",
                        shadow_cache->checked_draws, shadow_cache->checked_dispatches, shadow_cache->mismatches);
            }
            free(shadow_cache);
        }
    }
    vk_ctx_unlock(c);
    if (vk_rendered || (c && c->device)) {
        if (fence && !*fence) *fence = 1;
        return 0;
    }
    return kernel_gpu_soft_backend.submit(c ? c->soft_ctx : NULL, gctx, cmd, len, fence);
}

static int vk_wait_fence(void *ctx, uint64_t fence) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
#ifndef _WIN32
    if (c && c->async_ready == 2) {
        (void)pthread_mutex_lock(&c->async_mu);
        while (c->async_busy && c->async_done_fence < fence) {
            (void)pthread_cond_wait(&c->async_cv, &c->async_mu);
        }
        int need_drain = c->async_gpu_unsynced;
        (void)pthread_mutex_unlock(&c->async_mu);
        if (need_drain) {
            vk_ctx_lock(c);
            vk_async_drain(c);
            vk_ctx_unlock(c);
        }
        return 0;
    }
#endif
    return kernel_gpu_soft_backend.wait_fence(c ? c->soft_ctx : NULL, fence);
}

static int vk_texture_upload(void *ctx, void *tex, const VmiaGpuTexUploadDesc *d, const void *px) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuTexture *t = (VkGpuTexture *)tex;
    VkGpuTexture *ow = (t && t->is_view && t->parent_tex) ? (VkGpuTexture *)t->parent_tex : t;
    vk_ctx_lock(c);
    if (ow && ow->upload_pending) {
        vk_flush_pending_uploads(c);
    }
    if (ow && (ow->rt_initialized || ow->cur_layout != VK_IMAGE_LAYOUT_UNDEFINED)) {
        vk_async_drain(c);
    }
    // Upload pixels into the real VkImage via staging buffer + vkCmdCopyBufferToImage.
    if (c && t && ow && d && px && ow->img && vk_ensure_readback_buf(c, ow) &&
        c->device && c->queue && c->cmd_pool && c->map_mem && c->unmap_mem &&
        c->alloc_cmd_bufs && c->begin_cmd && c->end_cmd && c->cmd_barrier &&
        c->cmd_copy_buf_to_img && c->queue_submit && c->queue_wait_idle) {
        uint32_t mips = t->mip_levels ? t->mip_levels : 1u;
        uint32_t lays = t->array_layers ? t->array_layers : 1u;
        uint32_t tdepth = (t->texture_type == 7u && t->depth) ? t->depth : 1u;
        uint32_t mw = (d->level < mips && (t->width >> d->level) > 0u) ? (t->width >> d->level) : 1u;
        uint32_t mh = (d->level < mips && (t->height >> d->level) > 0u) ? (t->height >> d->level) : 1u;
        uint32_t md = (t->texture_type == 7u && d->level < mips && (tdepth >> d->level) > 0u) ? (tdepth >> d->level) : 1u;
        uint32_t uw = d->width ? d->width : mw;
        uint32_t uh = d->height ? d->height : mh;
        uint32_t ud = (t->texture_type == 7u && d->depth) ? d->depth : 1u;
        uint32_t bw = t->block_w ? t->block_w : 1u;
        uint32_t bh = t->block_h ? t->block_h : 1u;
        uint32_t bbytes = t->block_bytes ? t->block_bytes : (t->bpp ? t->bpp : 4u);
        uint32_t bpp = bbytes;
        uint32_t bx = (uw + bw - 1u) / bw;
        uint32_t by = (uh + bh - 1u) / bh;
        uint64_t up_bytes = (uint64_t)bx * (uint64_t)by * (uint64_t)ud * (uint64_t)bbytes;
        if (d->level < mips && d->slice < lays && d->z + ud <= md &&
            d->x + uw <= mw && d->y + uh <= mh && uw > 0 && uh > 0 && ud > 0 &&
            up_bytes > 0 && (!ow->readback_alloc_size || up_bytes <= ow->readback_alloc_size)) {
            if (ow->upload_pending) vk_flush_pending_uploads(c);
            if (c->async_inflight_seq && ow->last_upload_seq == c->async_inflight_seq) vk_async_drain(c);
            void *mapped = vk_tex_readback_ptr(c, ow);
            if (mapped) {
                uint32_t dst_stride = bx * bbytes;
                uint32_t src_stride = d->bytes_per_row ? d->bytes_per_row : dst_stride;
                uint32_t copy_w = dst_stride < src_stride ? dst_stride : src_stride;
                uint64_t dst_slice = (uint64_t)dst_stride * by;
                uint64_t src_slice = d->bytes_per_image ? d->bytes_per_image : ((uint64_t)src_stride * by);
                if (src_stride == dst_stride && (ud == 1u || src_slice == dst_slice)) {
                    memcpy(mapped, px, (size_t)up_bytes);
                } else {
                    for (uint32_t z = 0; z < ud; ++z) {
                        for (uint32_t y = 0; y < by; ++y) {
                            memcpy((uint8_t *)mapped + (uint64_t)z * dst_slice + (uint64_t)y * dst_stride,
                                   (const uint8_t *)px + (uint64_t)z * src_slice + (uint64_t)y * src_stride, copy_w);
                        }
                    }
                }

                uint32_t dst_lv = (t->is_view ? t->base_level : 0u) + d->level;
                uint32_t dst_sl = (t->is_view ? t->base_slice : 0u) + d->slice;
                VkBufferImageCopy bic = {
                    .imageSubresource = {ow->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT, dst_lv, dst_sl, 1},
                    .imageOffset = {(int32_t)d->x, (int32_t)d->y, (int32_t)d->z},
                    .imageExtent = {uw, uh, ud},
                };
                int queued = 0;
                if (g_vk_trace < 2) {
                    if (c->pending_upload_count == c->pending_upload_cap) {
                        uint32_t ncap = c->pending_upload_cap ? c->pending_upload_cap * 2u : 32u;
                        void *np = realloc(c->pending_uploads, (size_t)ncap * sizeof(*c->pending_uploads));
                        if (np) {
                            c->pending_uploads = np;
                            c->pending_upload_cap = ncap;
                        }
                    }
                    if (c->pending_upload_count < c->pending_upload_cap) {
                        c->pending_uploads[c->pending_upload_count].tex = ow;
                        c->pending_uploads[c->pending_upload_count].bic = bic;
                        c->pending_upload_count++;
                        ow->upload_pending = 1;
                        queued = 1;
                    }
                }
                if (!queued) {
                    vk_async_drain(c);
                    VkCommandBuffer cb = NULL;
                    VkCommandBufferAllocateInfo cbai = {
                        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                        .commandPool = c->cmd_pool,
                        .commandBufferCount = 1,
                    };
                    if (c->alloc_cmd_bufs(c->device, &cbai, &cb) == VK_SUCCESS && cb) {
                        VkCommandBufferBeginInfo bi = {
                            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                            .flags = 0x1,
                        };
                        (void)c->begin_cmd(cb, &bi);
                        int full_cover = (ow->mip_levels <= 1u && ow->array_layers <= 1u &&
                                          dst_lv == 0u && dst_sl == 0u &&
                                          d->x == 0u && d->y == 0u && d->z == 0u &&
                                          uw == ow->width && uh == ow->height &&
                                          ud == ((ow->texture_type == 7u && ow->depth) ? ow->depth : 1u));
                        vk_clear_uninit_before_partial_copy(c, cb, ow, full_cover);
                        vk_transition_image(c, cb, ow, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                        c->cmd_copy_buf_to_img(cb, ow->readback_buf, ow->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
                        vk_transition_image(c, cb, ow, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                        ow->rt_initialized = 1;
                        t->rt_initialized = 1;
                        (void)c->end_cmd(cb);
                        VkSubmitInfo si = {
                            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                            .commandBufferCount = 1,
                            .pCommandBuffers = &cb,
                        };
                        if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) {
                            (void)c->queue_wait_idle(c->queue);
                        }
                        if (g_vk_trace >= 2) {
                            const uint8_t *b = (const uint8_t *)px;
                            fprintf(stderr, "[vk-upload] %ux%u fmt=%u bpp=%u first16=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
                                    uw, uh, t->pixel_format, bpp,
                                    up_bytes > 0 ? b[0] : 0, up_bytes > 1 ? b[1] : 0, up_bytes > 2 ? b[2] : 0, up_bytes > 3 ? b[3] : 0,
                                    up_bytes > 4 ? b[4] : 0, up_bytes > 5 ? b[5] : 0, up_bytes > 6 ? b[6] : 0, up_bytes > 7 ? b[7] : 0,
                                    up_bytes > 8 ? b[8] : 0, up_bytes > 9 ? b[9] : 0, up_bytes > 10 ? b[10] : 0, up_bytes > 11 ? b[11] : 0,
                                    up_bytes > 12 ? b[12] : 0, up_bytes > 13 ? b[13] : 0, up_bytes > 14 ? b[14] : 0, up_bytes > 15 ? b[15] : 0);
                        }
                        if (c->free_cmd_bufs) c->free_cmd_bufs(c->device, c->cmd_pool, 1, &cb);
                    }
                }
            }
        }
    }
    vk_ctx_unlock(c);
    return kernel_gpu_soft_backend.texture_upload(c ? c->soft_ctx : NULL, t ? t->soft_tex : NULL, d, px);
}

static int vk_texture_read(void *ctx, void *tex, const VmiaGpuTexUploadDesc *d, void *out) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuTexture *t = (VkGpuTexture *)tex;
    VkGpuTexture *ow = (t && t->is_view && t->parent_tex) ? (VkGpuTexture *)t->parent_tex : t;
    vk_ctx_lock(c);
    if (ow && ow->upload_pending) {
        vk_flush_pending_uploads(c);
    }
    vk_async_drain(c);
    // Read back rendered/uploaded pixels from the real VkImage via staging buffer + vkCmdCopyImageToBuffer.
    if (c && t && ow && d && out && ow->img && vk_ensure_readback_buf(c, ow) &&
        (ow->rt_initialized || t->rt_initialized || vk_tex_layout(ow) != VK_IMAGE_LAYOUT_UNDEFINED) &&
        c->device && c->queue && c->cmd_pool && c->map_mem && c->unmap_mem &&
        c->alloc_cmd_bufs && c->begin_cmd && c->end_cmd && c->cmd_barrier &&
        c->cmd_copy_img_to_buf && c->queue_submit && c->queue_wait_idle) {
        uint32_t mips = t->mip_levels ? t->mip_levels : 1u;
        uint32_t lays = t->array_layers ? t->array_layers : 1u;
        uint32_t tdepth = (t->texture_type == 7u && t->depth) ? t->depth : 1u;
        uint32_t mw = (d->level < mips && (t->width >> d->level) > 0u) ? (t->width >> d->level) : 1u;
        uint32_t mh = (d->level < mips && (t->height >> d->level) > 0u) ? (t->height >> d->level) : 1u;
        uint32_t md = (t->texture_type == 7u && d->level < mips && (tdepth >> d->level) > 0u) ? (tdepth >> d->level) : 1u;
        uint32_t uw = d->width ? d->width : mw;
        uint32_t uh = d->height ? d->height : mh;
        uint32_t ud = (t->texture_type == 7u && d->depth) ? d->depth : 1u;
        uint32_t bw = t->block_w ? t->block_w : 1u;
        uint32_t bh = t->block_h ? t->block_h : 1u;
        uint32_t bbytes = t->block_bytes ? t->block_bytes : (t->bpp ? t->bpp : 4u);
        uint32_t bx = (uw + bw - 1u) / bw;
        uint32_t by = (uh + bh - 1u) / bh;
        uint32_t cap_bx = (ow->width + bw - 1u) / bw;
        uint32_t cap_by = (ow->height + bh - 1u) / bh;
        uint32_t ow_depth = (ow->texture_type == 7u && ow->depth) ? ow->depth : 1u;
        uint64_t rb_bytes = (uint64_t)bx * (uint64_t)by * (uint64_t)ud * (uint64_t)bbytes;
        uint64_t cap_bytes = (uint64_t)cap_bx * (uint64_t)cap_by * (uint64_t)ow_depth * (uint64_t)bbytes;
        if (d->level < mips && d->slice < lays && d->z + ud <= md &&
            d->x + uw <= mw && d->y + uh <= mh && uw > 0 && uh > 0 && ud > 0 &&
            rb_bytes > 0 && rb_bytes <= cap_bytes &&
            (!ow->readback_alloc_size || rb_bytes <= ow->readback_alloc_size)) {
            VkCommandBuffer cb = NULL;
            VkCommandBufferAllocateInfo cbai = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = c->cmd_pool,
                .commandBufferCount = 1,
            };
            if (c->alloc_cmd_bufs(c->device, &cbai, &cb) == VK_SUCCESS && cb) {
                VkCommandBufferBeginInfo bi = {
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = 0x1,
                };
                (void)c->begin_cmd(cb, &bi);
                vk_transition_image(c, cb, ow, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                uint32_t src_lv = (t->is_view ? t->base_level : 0u) + d->level;
                uint32_t src_sl = (t->is_view ? t->base_slice : 0u) + d->slice;
                VkBufferImageCopy bic = {
                    .imageSubresource = {ow->is_depth ? 0x2u : VK_IMAGE_ASPECT_COLOR_BIT, src_lv, src_sl, 1},
                    .imageOffset = {(int32_t)d->x, (int32_t)d->y, (int32_t)d->z},
                    .imageExtent = {uw, uh, ud},
                };
                c->cmd_copy_img_to_buf(cb, ow->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ow->readback_buf, 1, &bic);
                vk_transition_image(c, cb, ow, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                (void)c->end_cmd(cb);
                VkSubmitInfo si = {
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                    .commandBufferCount = 1,
                    .pCommandBuffers = &cb,
                };
                int ok = 0;
                if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) {
                    (void)c->queue_wait_idle(c->queue);
                    void *mapped = vk_tex_readback_ptr(c, ow);
                    if (mapped) {
                        uint32_t src_stride = bx * bbytes;
                        uint32_t dst_stride = d->bytes_per_row ? d->bytes_per_row : src_stride;
                        uint32_t copy_w = src_stride < dst_stride ? src_stride : dst_stride;
                        uint64_t src_slice = (uint64_t)src_stride * by;
                        uint64_t dst_slice = d->bytes_per_image ? d->bytes_per_image : ((uint64_t)dst_stride * by);
                        if (src_stride == dst_stride && (ud == 1u || src_slice == dst_slice)) {
                            memcpy(out, mapped, (size_t)rb_bytes);
                        } else {
                            for (uint32_t z = 0; z < ud; ++z) {
                                for (uint32_t y = 0; y < by; ++y) {
                                    memcpy((uint8_t *)out + (uint64_t)z * dst_slice + (uint64_t)y * dst_stride,
                                           (const uint8_t *)mapped + (uint64_t)z * src_slice + (uint64_t)y * src_stride, copy_w);
                                }
                            }
                        }
                        ok = 1;
                    }
                }
                if (c->free_cmd_bufs) c->free_cmd_bufs(c->device, c->cmd_pool, 1, &cb);
                if (ok) {
                    vk_ctx_unlock(c);
                    return 0;
                }
            }
        }
    }
    vk_ctx_unlock(c);
    return kernel_gpu_soft_backend.texture_read(c ? c->soft_ctx : NULL, t ? t->soft_tex : NULL, d, out);
}

static void *vk_stitched_library_create(void *ctx, const KernelGpuContext *gctx, const void *data, size_t size) {
    (void)ctx;
    if (!gctx || !data || size < sizeof(VmiaGpuStitchedHeader)) return NULL;
    const uint8_t *buf = (const uint8_t *)data;
    size_t pos = 0;
    VmiaGpuStitchedHeader hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    pos += sizeof(hdr);
    if (hdr.magic != VMIA_GPU_STITCH_MAGIC || hdr.function_count == 0 || hdr.function_count > 4096u ||
        hdr.graph_count == 0 || hdr.graph_count > 256u)
        return NULL;

    AirLlvmLinkedFn *linked = calloc(hdr.function_count, sizeof(*linked));
    if (!linked) return NULL;
    uint32_t linked_cnt = 0;
    uint64_t libs_hash = UINT64_C(14695981039346656037);
    for (uint32_t i = 0; i < hdr.function_count; ++i) {
        if (pos + 4u > size) { free(linked); return NULL; }
        uint32_t fh = 0;
        memcpy(&fh, buf + pos, 4u);
        pos += 4u;
        VkGpuFunction *f = (VkGpuFunction *)kernel_gpu_lookup(gctx, fh, VMIA_GPU_OBJ_FUNCTION);
        if (!f || !f->lib_ref || !f->lib_ref->has_mtlb || !f->fn_name[0]) { free(linked); return NULL; }
        const AirMtlbFunction *mf = air_mtlb_find(&f->lib_ref->mtlb, f->fn_name);
        if (!mf || mf->bitcode_offset > f->lib_ref->mtlb.slice_size ||
            mf->bitcode_size > f->lib_ref->mtlb.slice_size - mf->bitcode_offset) {
            free(linked);
            return NULL;
        }
        linked[linked_cnt++] = (AirLlvmLinkedFn){
            .bc_data = f->lib_ref->mtlb.slice + mf->bitcode_offset,
            .bc_size = (size_t)mf->bitcode_size,
            .name = f->fn_name,
        };
        libs_hash = vk_fnv1a(libs_hash, &f->lib_ref->mtlb_hash, sizeof(f->lib_ref->mtlb_hash));
        libs_hash = vk_fnv1a(libs_hash, f->fn_name, strlen(f->fn_name) + 1u);
    }

    VkGpuLibrary *lib = calloc(1, sizeof(*lib));
    if (!lib) { free(linked); return NULL; }
    atomic_init(&lib->refs, 1u);
    lib->stitched_fns = calloc(hdr.graph_count, sizeof(VkStitchedFn));
    if (!lib->stitched_fns) { free(lib); free(linked); return NULL; }

    for (uint32_t gi = 0; gi < hdr.graph_count; ++gi) {
        if (pos + sizeof(VmiaGpuStitchedGraphHeader) > size) { vk_library_release(lib); free(linked); return NULL; }
        size_t g_start = pos;
        VmiaGpuStitchedGraphHeader gh;
        memcpy(&gh, buf + pos, sizeof(gh));
        pos += sizeof(gh);
        if (gh.name_len > 4096u || gh.total_node_count == 0 || gh.total_node_count > 4096u ||
            gh.graph_node_count > 4096u || pos + gh.name_len > size) {
            vk_library_release(lib);
            free(linked);
            return NULL;
        }
        char gname[128] = {0};
        uint32_t gn = gh.name_len < sizeof(gname) - 1u ? gh.name_len : (uint32_t)(sizeof(gname) - 1u);
        if (gn) memcpy(gname, buf + pos, gn);
        pos += gh.name_len;

        AirLlvmStitchNode *nodes = calloc(gh.total_node_count, sizeof(*nodes));
        uint32_t *arg_pool = calloc((size_t)gh.total_node_count * 16u + 64u, sizeof(uint32_t));
        char **name_pool = calloc(gh.total_node_count, sizeof(char *));
        if (!nodes || !arg_pool || !name_pool) {
            free(nodes); free(arg_pool); free(name_pool);
            vk_library_release(lib); free(linked); return NULL;
        }
        size_t arg_used = 0;
        size_t arg_cap = (size_t)gh.total_node_count * 16u + 64u;
        int parse_ok = 1;
        for (uint32_t ni = 0; ni < gh.total_node_count; ++ni) {
            if (pos + sizeof(VmiaGpuStitchedNodeHeader) > size) { parse_ok = 0; break; }
            VmiaGpuStitchedNodeHeader nh;
            memcpy(&nh, buf + pos, sizeof(nh));
            pos += sizeof(nh);
            if (nh.name_len > 4096u || nh.arg_count > 64u || nh.ctrl_dep_count > 64u ||
                pos + nh.name_len > size) { parse_ok = 0; break; }
            if (nh.name_len > 0) {
                name_pool[ni] = malloc(nh.name_len + 1u);
                if (!name_pool[ni]) { parse_ok = 0; break; }
                memcpy(name_pool[ni], buf + pos, nh.name_len);
                name_pool[ni][nh.name_len] = '\0';
            }
            pos += nh.name_len;
            if (pos + (size_t)(nh.arg_count + nh.ctrl_dep_count) * 4u > size) { parse_ok = 0; break; }
            if (arg_used + nh.arg_count > arg_cap) { parse_ok = 0; break; }
            uint32_t *nargs = arg_pool + arg_used;
            for (uint32_t ai = 0; ai < nh.arg_count; ++ai) {
                memcpy(&nargs[ai], buf + pos, 4u);
                pos += 4u;
            }
            arg_used += nh.arg_count;
            pos += (size_t)nh.ctrl_dep_count * 4u;
            nodes[ni] = (AirLlvmStitchNode){
                .kind = nh.kind,
                .flags = nh.flags,
                .value0 = nh.value0,
                .value1 = nh.value1,
                .name = name_pool[ni],
                .args = nargs,
                .arg_count = nh.arg_count,
            };
        }
        if (parse_ok && pos + (size_t)gh.graph_node_count * 4u <= size) {
            pos += (size_t)gh.graph_node_count * 4u;
        } else {
            parse_ok = 0;
        }

        if (parse_ok) {
            uint64_t spv_key = vk_fnv1a(UINT64_C(14695981039346656037), "vmia-stitch-v6", 14);
            spv_key = vk_fnv1a(spv_key, &libs_hash, sizeof(libs_hash));
            spv_key = vk_fnv1a(spv_key, buf + g_start, pos - g_start);
            AirSpirvModule spv;
            memset(&spv, 0, sizeof(spv));
            int rc = vk_spv_cache_load(spv_key, &spv);
            int from_cache = (rc == 0);
            if (!from_cache) {
                rc = air_llvm_stitch_graph_to_spirv(linked, linked_cnt, gname, nodes, gh.total_node_count, &spv);
            }
            if (rc == 0 && air_spirv_validate_basic(spv.words, spv.word_count) == 0) {
                if (!from_cache) vk_spv_cache_save(spv_key, &spv);
                snprintf(lib->stitched_fns[lib->stitched_count].name,
                         sizeof(lib->stitched_fns[lib->stitched_count].name), "%s", gname);
                lib->stitched_fns[lib->stitched_count].spv = spv;
                lib->stitched_count++;
            } else {
                air_spirv_destroy(&spv);
                parse_ok = 0;
            }
        }
        for (uint32_t ni = 0; ni < gh.total_node_count; ++ni) free(name_pool[ni]);
        free(name_pool);
        free(arg_pool);
        free(nodes);
        if (!parse_ok) { vk_library_release(lib); free(linked); return NULL; }
    }
    free(linked);
    return lib;
}

static int vk_function_get_argbuf_layout(void *ctx, void *fn_obj, uint32_t buf_index, VmiaGpuArgBufLayout *out) {
    (void)ctx;
    VkGpuFunction *fn = (VkGpuFunction *)fn_obj;
    if (!fn || !out || buf_index >= 16u || !fn->has_spv) return -1;
    memset(out, 0, sizeof(*out));
    uint32_t max_end = fn->spv.argbuf_encoded_len[buf_index];
    for (uint32_t i = 0; i < fn->spv.argbuf_entry_count && out->field_count < 32u; ++i) {
        const AirSpirvArgBufEntry *ae = &fn->spv.argbuf_entries[i];
        if (ae->argbuf_buf_slot != buf_index) continue;
        VmiaGpuArgBufField *f = &out->fields[out->field_count++];
        f->field_id = ae->field_id;
        f->byte_offset = ae->byte_offset;
        f->byte_size = ae->byte_size;
        f->kind = ae->kind;
        if (ae->byte_offset + ae->byte_size > max_end) max_end = ae->byte_offset + ae->byte_size;
    }
    if (out->field_count == 0u && max_end == 0u) return -1;
    out->encoded_length = (max_end + 15u) & ~15u;
    if (out->encoded_length == 0u) out->encoded_length = 16u;
    out->alignment = 16u;
    return 0;
}

static int vk_function_get_reflection(void *ctx, void *fn_obj, void *out_buf, size_t out_cap, size_t *out_len) {
    (void)ctx;
    VkGpuFunction *fn = (VkGpuFunction *)fn_obj;
    if (!fn || !fn->lib_ref || !fn->lib_ref->has_mtlb || !fn->fn_name[0] || !out_buf || out_cap < 4u) return -1;
    return air_llvm_extract_func_reflection(&fn->lib_ref->mtlb, fn->fn_name, out_buf, out_cap, out_len);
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
    .stitched_library_create = vk_stitched_library_create,
    .library_get_functions = vk_library_get_functions,
    .get_function_type = vk_get_function_type,
    .function_get_argbuf_layout = vk_function_get_argbuf_layout,
    .function_get_reflection = vk_function_get_reflection,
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

#ifdef __ANDROID__
typedef struct {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, rfu0;
    uint64_t rfu1;
} VmiaAhbDesc;

typedef struct {
    uint32_t sType;
    const void *pNext;
    uint32_t handleTypes;
} VkExternalMemoryImageCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkImage image;
    VkBuffer buffer;
} VkMemoryDedicatedAllocateInfo;

typedef struct {
    uint32_t sType;
    void *pNext;
    uint64_t allocationSize;
    uint32_t memoryTypeBits;
} VkAndroidHardwareBufferPropertiesANDROID;

typedef struct {
    uint32_t sType;
    const void *pNext;
    void *buffer;
} VkImportAndroidHardwareBufferInfoANDROID;

typedef VkResult (*PFN_vkGetAhbProps)(VkDevice, const void *, VkAndroidHardwareBufferPropertiesANDROID *);

static void vk_ahb_transition(const VkGpuCtx *c, VkCommandBuffer cb, VkImage img, uint32_t *cur_layout, uint32_t new_layout) {
    if (*cur_layout == new_layout) return;
    const uint32_t VK_QF_FOREIGN = 0xFFFFFFFDu; // VK_QUEUE_FAMILY_FOREIGN_EXT
    uint32_t src_qf = ~0u, dst_qf = ~0u;
    if (c->has_ahb_foreign) {
        if (new_layout == VK_IMAGE_LAYOUT_GENERAL) {
            src_qf = c->queue_family;
            dst_qf = VK_QF_FOREIGN;
        } else if (*cur_layout == VK_IMAGE_LAYOUT_GENERAL) {
            src_qf = VK_QF_FOREIGN;
            dst_qf = c->queue_family;
        }
    }
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = (*cur_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) ? VK_ACCESS_TRANSFER_WRITE_BIT : 0x00008000u,
        .dstAccessMask = (new_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) ? VK_ACCESS_TRANSFER_WRITE_BIT : 0x00008000u,
        .oldLayout = *cur_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = src_qf,
        .dstQueueFamilyIndex = dst_qf,
        .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    c->cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    *cur_layout = new_layout;
}

static int vk_ahb_init(VkGpuCtx *c, uint32_t width, uint32_t height, const char *state_dir) {
    if (c->ahb_sock >= 0 && c->ahb_w == width && c->ahb_h == height) return 1;
    if (c->ahb_failed) return 0;
    if (!c->has_ahb_ext || !c->get_ahb_props || !c->cmd_blit_img || !state_dir || !*state_dir) {
        c->ahb_failed = 1;
        return 0;
    }
    int (*ahb_alloc)(const VmiaAhbDesc *, void **) =
        (int (*)(const VmiaAhbDesc *, void **))dlsym(RTLD_DEFAULT, "AHardwareBuffer_allocate");
    int (*ahb_send)(const void *, int) =
        (int (*)(const void *, int))dlsym(RTLD_DEFAULT, "AHardwareBuffer_sendHandleToUnixSocket");
    void (*ahb_rel)(void *) =
        (void (*)(void *))dlsym(RTLD_DEFAULT, "AHardwareBuffer_release");
    if (!ahb_alloc || !ahb_send || !ahb_rel) {
        if (!c->ahb_dl) c->ahb_dl = dlopen("libnativewindow.so", RTLD_LAZY);
        if (!c->ahb_dl) c->ahb_dl = dlopen("libandroid.so", RTLD_LAZY);
        if (c->ahb_dl) {
            ahb_alloc = (int (*)(const VmiaAhbDesc *, void **))dlsym(c->ahb_dl, "AHardwareBuffer_allocate");
            ahb_send = (int (*)(const void *, int))dlsym(c->ahb_dl, "AHardwareBuffer_sendHandleToUnixSocket");
            ahb_rel = (void (*)(void *))dlsym(c->ahb_dl, "AHardwareBuffer_release");
        }
    }
    if (!ahb_alloc || !ahb_send || !ahb_rel) { c->ahb_failed = 1; return 0; }

    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    if (snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/run/ahb.sock", state_dir) >= (int)sizeof(sun.sun_path))
        return 0;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 0;
    if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
        close(fd);
        return 0; // APK listener not ready yet; fall back cleanly and retry next frame.
    }

    VmiaAhbDesc desc = {
        .width = width,
        .height = height,
        .layers = 1,
        .format = 1u, // AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM
        .usage = (1ULL << 8) | (1ULL << 9), // GPU_SAMPLED_IMAGE | GPU_COLOR_OUTPUT
    };
    PFN_vkGetAhbProps get_props = (PFN_vkGetAhbProps)c->get_ahb_props;
    for (int i = 0; i < 2; ++i) {
        if (ahb_alloc(&desc, &c->ahb_buf[i]) != 0 || !c->ahb_buf[i]) goto fail;
        VkExternalMemoryImageCreateInfo ext_ci = {
            .sType = 1000072001u, // VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO
            .handleTypes = 0x00000400u, // VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID
        };
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = &ext_ci,
            .imageType = 1u, // VK_IMAGE_TYPE_2D
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {width, height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = 1,
            .tiling = 0u, // VK_IMAGE_TILING_OPTIMAL
            .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
            .sharingMode = 0,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        if (c->create_img(c->device, &ici, NULL, &c->ahb_img[i]) != VK_SUCCESS || !c->ahb_img[i]) goto fail;
        VkAndroidHardwareBufferPropertiesANDROID ahb_props = {
            .sType = 1000129001u, // VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID
        };
        if (get_props(c->device, c->ahb_buf[i], &ahb_props) != VK_SUCCESS) goto fail;
        uint32_t mt = 0;
        if (!vk_find_mem_type(c, ahb_props.memoryTypeBits, 0, &mt)) goto fail;
        VkMemoryDedicatedAllocateInfo ded = {
            .sType = 1000127000u, // VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO
            .image = c->ahb_img[i],
        };
        VkImportAndroidHardwareBufferInfoANDROID imp = {
            .sType = 1000129003u, // VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID
            .pNext = &ded,
            .buffer = c->ahb_buf[i],
        };
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &imp,
            .allocationSize = ahb_props.allocationSize,
            .memoryTypeIndex = mt,
        };
        if (c->alloc_mem(c->device, &mai, NULL, &c->ahb_mem[i]) != VK_SUCCESS || !c->ahb_mem[i]) goto fail;
        if (c->bind_img_mem(c->device, c->ahb_img[i], c->ahb_mem[i], 0) != VK_SUCCESS) goto fail;
        c->ahb_layout[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        if (ahb_send(c->ahb_buf[i], fd) != 0) goto fail;
    }
    c->ahb_sock = fd;
    c->ahb_w = width;
    c->ahb_h = height;
    c->ahb_slot = 0;
    if (g_vk_trace) fprintf(stderr, "[vk-ahb] zero-copy AHardwareBuffer ready (%ux%u)\n", width, height);
    return 1;
fail:
    close(fd);
    for (int i = 0; i < 2; ++i) {
        if (c->ahb_img[i]) { c->destroy_img(c->device, c->ahb_img[i], NULL); c->ahb_img[i] = 0; }
        if (c->ahb_mem[i]) { c->free_mem(c->device, c->ahb_mem[i], NULL); c->ahb_mem[i] = 0; }
        if (c->ahb_buf[i]) { ahb_rel(c->ahb_buf[i]); c->ahb_buf[i] = NULL; }
    }
    c->ahb_failed = 1;
    return 0;
}

int kernel_gpu_vulkan_present_ahb(const void *pixels_va, uint32_t width, uint32_t height, const char *state_dir) {
    VkGpuCtx *c = g_last_vk_ctx;
    if (!c || !pixels_va || !width || !height || !c->device || !c->queue || !c->cmd_pool) return 0;
    VkGpuTexture *tex = NULL;
    pthread_mutex_lock(&c->tex_mu);
    for (VkGpuTexture *t = (VkGpuTexture *)c->tex_head; t; t = (VkGpuTexture *)t->next_tex) {
        if (t->host_pixels == (const uint8_t *)pixels_va && t->img && t->width == width && t->height == height) {
            tex = t;
            break;
        }
    }
    pthread_mutex_unlock(&c->tex_mu);
    if (!tex) return 0;

    vk_ctx_lock(c);
    if (c->ahb_sock < 0) {
        vk_async_drain(c);
        if (!vk_ahb_init(c, width, height, state_dir)) {
            vk_ctx_unlock(c);
            return 0;
        }
    }
    tex->skip_readback = 1;
    {
        int seen = 0;
        for (uint32_t ai = 0; ai < c->ahb_va_count; ++ai) {
            if (c->ahb_vas[ai] == pixels_va) { seen = 1; break; }
        }
        if (!seen && c->ahb_va_count < 8u) c->ahb_vas[c->ahb_va_count++] = pixels_va;
    }
    c->frame_gen++;
    uint32_t slot = c->ahb_slot;
    c->ahb_slot ^= 1u;

    VkCommandBuffer cb = c->ahb_cb[slot];
    if (!cb && c->alloc_cmd_bufs) {
        VkCommandBufferAllocateInfo cbai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = c->cmd_pool,
            .level = 0,
            .commandBufferCount = 1,
        };
        if (c->alloc_cmd_bufs(c->device, &cbai, &cb) == VK_SUCCESS && cb) {
            c->ahb_cb[slot] = cb;
        } else {
            cb = NULL;
        }
    }
    int ok = 0;
    int queued_async = 0;
    if (cb) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = 1u, // ONE_TIME_SUBMIT
        };
        if (c->begin_cmd(cb, &bi) == VK_SUCCESS) {
            // Ensure any deferred async render submission into tex->img finishes its
            // color-attachment/transfer writes before vkCmdBlitImage reads from it.
            if (c->cmd_barrier) {
                VkImageMemoryBarrier rbar = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                     VK_ACCESS_SHADER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .oldLayout = tex->cur_layout,
                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    .srcQueueFamilyIndex = ~0u,
                    .dstQueueFamilyIndex = ~0u,
                    .image = tex->img,
                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0,
                                         tex->mip_levels ? tex->mip_levels : 1u, 0,
                                         tex->array_layers ? tex->array_layers : 1u},
                };
                c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                   VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | 0x800u,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &rbar);
                tex->cur_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            } else {
                vk_transition_image(c, cb, tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            }
            vk_ahb_transition(c, cb, c->ahb_img[slot], &c->ahb_layout[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkImageBlit region = {
                .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .srcOffsets = {{0, 0, 0}, {(int32_t)width, (int32_t)height, 1}},
                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .dstOffsets = {{0, 0, 0}, {(int32_t)width, (int32_t)height, 1}},
            };
            c->cmd_blit_img(cb, tex->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            c->ahb_img[slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            1, &region, 0u /* VK_FILTER_NEAREST */);
            vk_ahb_transition(c, cb, c->ahb_img[slot], &c->ahb_layout[slot], VK_IMAGE_LAYOUT_GENERAL);
            vk_transition_image(c, cb, tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            if (c->end_cmd(cb) == VK_SUCCESS) {
                if (c->async_ready) {
                    if (c->async_ready == 1) {
                        if (pthread_create(&c->async_thread, NULL, vk_async_worker, c) == 0)
                            c->async_ready = 2;
                    }
                    if (c->async_ready == 2) {
                        (void)pthread_mutex_lock(&c->async_mu);
                        while (c->async_ahb_pending)
                            (void)pthread_cond_wait(&c->async_cv, &c->async_mu);
                        c->async_ahb_done_cb = NULL;
                        c->async_ahb_cb = cb;
                        c->async_ahb_slot = slot;
                        c->async_ahb_pending = 1;
                        (void)pthread_cond_signal(&c->async_cv);
                        (void)pthread_mutex_unlock(&c->async_mu);
                        cb = NULL;
                        queued_async = 1;
                        ok = 1;
                    }
                }
                if (!queued_async) {
                    vk_async_drain(c);
                    VkSubmitInfo si = {
                        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                        .commandBufferCount = 1,
                        .pCommandBuffers = &cb,
                    };
                    VkFence sf = (c->sync_submit_fence && c->reset_fences && c->wait_fences) ? c->sync_submit_fence : 0;
                    if (sf) (void)c->reset_fences(c->device, 1, &sf);
                    if (c->queue_submit(c->queue, 1, &si, sf) == VK_SUCCESS) {
                        if (sf) (void)c->wait_fences(c->device, 1, &sf, 1u, UINT64_MAX);
                        else (void)c->queue_wait_idle(c->queue);
                        ok = 1;
                    }
                }
            }
        }
        (void)cb;
    }
    vk_ctx_unlock(c);
    if (!ok) return 0;
    if (!queued_async && send(c->ahb_sock, &slot, sizeof(slot), MSG_NOSIGNAL) != (ssize_t)sizeof(slot)) {
        close(c->ahb_sock);
        c->ahb_sock = -1;
        return 0;
    }
    return 1;
}
#else
int kernel_gpu_vulkan_present_ahb(const void *pixels_va, uint32_t width, uint32_t height, const char *state_dir) {
    (void)pixels_va; (void)width; (void)height; (void)state_dir;
    return 0;
}
#endif
