#include "host/vulkan/gpu_vk.h"

#include "core/gpu/air_spirv.h"

#include <stdatomic.h>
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
    VK_QUEUE_GRAPHICS_BIT = 0x1,
    VK_QUEUE_COMPUTE_BIT = 0x2,
    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x2,
    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x4,
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 0x1,
    VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x2,
    VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT = 0x10,
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x20,
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT = 0x40,
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 0x80,
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT = 0x1,
    VK_IMAGE_USAGE_TRANSFER_DST_BIT = 0x2,
    VK_IMAGE_USAGE_SAMPLED_BIT = 0x4,
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT = 0x10,
    VK_IMAGE_ASPECT_COLOR_BIT = 0x1,
    VK_IMAGE_LAYOUT_UNDEFINED = 0,
    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL = 2,
    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL = 5,
    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL = 6,
    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL = 7,
    VK_ACCESS_SHADER_READ_BIT = 0x20,
    VK_ACCESS_TRANSFER_WRITE_BIT = 0x1000,
    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT = 0x1,
    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT = 0x80,
    VK_FORMAT_R16G16_SFLOAT = 83,
    VK_FORMAT_R16G16B16A16_SFLOAT = 97,
    VK_FORMAT_R32_SFLOAT = 100,
    VK_FORMAT_R32G32_SFLOAT = 103,
    VK_FORMAT_R32G32B32_SFLOAT = 106,
    VK_FORMAT_R32G32B32A32_SFLOAT = 109,
    VK_DESCRIPTOR_TYPE_SAMPLER = 0,
    VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE = 2,
    VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 7,
    VK_SHADER_STAGE_VERTEX_BIT = 0x1,
    VK_SHADER_STAGE_FRAGMENT_BIT = 0x10,
    VK_SHADER_STAGE_COMPUTE_BIT = 0x20,
    VK_SHADER_STAGE_ALL = 0x7FFFFFFF,
    VK_PIPELINE_BIND_POINT_GRAPHICS = 0,
    VK_PIPELINE_BIND_POINT_COMPUTE = 1,
    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT = 0x400,
    VK_PIPELINE_STAGE_TRANSFER_BIT = 0x1000,
    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT = 0x80,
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
typedef void (*PFN_vkCmdSetViewport)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport *);
typedef void (*PFN_vkCmdSetScissor)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D *);
typedef void (*PFN_vkCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void (*PFN_vkCmdBindIndexBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t);
typedef void (*PFN_vkCmdDrawIndexed)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
typedef void (*PFN_vkCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy *);
typedef void (*PFN_vkCmdCopyBufferToImage)(VkCommandBuffer, VkBuffer, VkImage, uint32_t, uint32_t, const VkBufferImageCopy *);
typedef void (*PFN_vkCmdPipelineBarrier)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *);
typedef VkResult (*PFN_vkCreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const void *, VkDescriptorSetLayout *);
typedef void (*PFN_vkDestroyDescriptorSetLayout)(VkDevice, VkDescriptorSetLayout, const void *);
typedef VkResult (*PFN_vkCreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo *, const void *, VkDescriptorPool *);
typedef void (*PFN_vkDestroyDescriptorPool)(VkDevice, VkDescriptorPool, const void *);
typedef VkResult (*PFN_vkAllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *);
typedef void (*PFN_vkUpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *);
typedef void (*PFN_vkCmdBindDescriptorSets)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *);
typedef void (*PFN_vkCmdBindVertexBuffers)(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer *, const VkDeviceSize *);
typedef VkResult (*PFN_vkQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
typedef VkResult (*PFN_vkQueueWaitIdle)(VkQueue);

typedef struct {
    VmiaDlHandle lib;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    VkCommandPool cmd_pool;
    VkDescriptorSetLayout desc_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet desc_sets[256];
    uint32_t desc_set_count;
    VkPipelineLayout empty_layout;
    VkRenderPass default_rp;
    VkRenderPass load_rp;
    VkBuffer dummy_buf;
    VkDeviceMemory dummy_buf_mem;
    VkImage dummy_img;
    VkDeviceMemory dummy_img_mem;
    VkImageView dummy_img_view;
    VkSampler dummy_sampler;
    _Atomic int submit_lock;
    VkPhysicalDeviceMemoryProperties mem_props;
    uint32_t queue_family;
    char device_name[128];

    PFN_vkDestroyInstance destroy_instance;
    PFN_vkDestroyDevice destroy_device;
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
    PFN_vkDestroyDescriptorPool destroy_desc_pool;
    PFN_vkUpdateDescriptorSets update_desc_sets;
    PFN_vkCmdBindDescriptorSets cmd_bind_desc_sets;
    PFN_vkCmdBindVertexBuffers cmd_bind_vbs;
    PFN_vkCmdBindIndexBuffer cmd_bind_ib;
    PFN_vkCmdDrawIndexed cmd_draw_indexed;
    PFN_vkDestroyPipelineLayout destroy_pipeline_layout;
    PFN_vkDestroyRenderPass destroy_render_pass;
    PFN_vkCreateGraphicsPipelines create_gfx_pipelines;
    PFN_vkCreateComputePipelines create_comp_pipelines;
    PFN_vkDestroyPipeline destroy_pipeline;
    PFN_vkCmdBindPipeline cmd_bind_pipeline;
    PFN_vkCmdBeginRenderPass cmd_begin_rp;
    PFN_vkCmdEndRenderPass cmd_end_rp;
    PFN_vkCmdSetViewport cmd_set_vp;
    PFN_vkCmdSetScissor cmd_set_scissor;
    PFN_vkCmdDraw cmd_draw;
    PFN_vkCmdDispatch cmd_dispatch;
    PFN_vkCmdCopyImageToBuffer cmd_copy_img_to_buf;
    PFN_vkCmdCopyBufferToImage cmd_copy_buf_to_img;
    PFN_vkCmdPipelineBarrier cmd_barrier;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkQueueWaitIdle queue_wait_idle;

    // Fallback soft GPU context for host-visible buffers/textures/submits.
    void *soft_ctx;
} VkGpuCtx;

typedef struct {
    VkPipeline pipeline;
    char vname[64];
    char fname[64];
    uint32_t na, nb;
} VkGpuPipeline;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *host_va;
    uint64_t length;
    void *soft_buf;
} VkGpuBuffer;

typedef struct {
    VkImage img;
    VkDeviceMemory img_mem;
    VkImageView view;
    VkFramebuffer fb;
    VkBuffer readback_buf;
    VkDeviceMemory readback_mem;
    uint32_t width, height, bytes_per_row, pixel_format;
    int rt_initialized;
    uint8_t *host_pixels; // borrowed shared IOSurface VA if present
    void *soft_tex;
} VkGpuTexture;

typedef struct {
    VkSampler sampler;
} VkGpuSampler;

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

static int vk_find_mem_type(const VkGpuCtx *c, uint32_t type_bits, uint32_t req_flags, uint32_t *out_idx);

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
    c->destroy_desc_pool = (PFN_vkDestroyDescriptorPool)gipa(inst, "vkDestroyDescriptorPool");
    c->update_desc_sets = (PFN_vkUpdateDescriptorSets)gipa(inst, "vkUpdateDescriptorSets");
    c->cmd_bind_desc_sets = (PFN_vkCmdBindDescriptorSets)gipa(inst, "vkCmdBindDescriptorSets");
    c->cmd_bind_vbs = (PFN_vkCmdBindVertexBuffers)gipa(inst, "vkCmdBindVertexBuffers");
    c->cmd_bind_ib = (PFN_vkCmdBindIndexBuffer)gipa(inst, "vkCmdBindIndexBuffer");
    c->cmd_draw_indexed = (PFN_vkCmdDrawIndexed)gipa(inst, "vkCmdDrawIndexed");
    c->destroy_render_pass = (PFN_vkDestroyRenderPass)gipa(inst, "vkDestroyRenderPass");
    c->create_gfx_pipelines = (PFN_vkCreateGraphicsPipelines)gipa(inst, "vkCreateGraphicsPipelines");
    c->create_comp_pipelines = (PFN_vkCreateComputePipelines)gipa(inst, "vkCreateComputePipelines");
    c->destroy_pipeline = (PFN_vkDestroyPipeline)gipa(inst, "vkDestroyPipeline");
    c->cmd_bind_pipeline = (PFN_vkCmdBindPipeline)gipa(inst, "vkCmdBindPipeline");
    c->cmd_begin_rp = (PFN_vkCmdBeginRenderPass)gipa(inst, "vkCmdBeginRenderPass");
    c->cmd_end_rp = (PFN_vkCmdEndRenderPass)gipa(inst, "vkCmdEndRenderPass");
    c->cmd_set_vp = (PFN_vkCmdSetViewport)gipa(inst, "vkCmdSetViewport");
    c->cmd_set_scissor = (PFN_vkCmdSetScissor)gipa(inst, "vkCmdSetScissor");
    c->cmd_draw = (PFN_vkCmdDraw)gipa(inst, "vkCmdDraw");
    c->cmd_dispatch = (PFN_vkCmdDispatch)gipa(inst, "vkCmdDispatch");
    c->cmd_copy_img_to_buf = (PFN_vkCmdCopyImageToBuffer)gipa(inst, "vkCmdCopyImageToBuffer");
    c->cmd_copy_buf_to_img = (PFN_vkCmdCopyBufferToImage)gipa(inst, "vkCmdCopyBufferToImage");
    c->cmd_barrier = (PFN_vkCmdPipelineBarrier)gipa(inst, "vkCmdPipelineBarrier");
    c->queue_submit = (PFN_vkQueueSubmit)gipa(inst, "vkQueueSubmit");
    c->queue_wait_idle = (PFN_vkQueueWaitIdle)gipa(inst, "vkQueueWaitIdle");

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
    }

    PFN_vkCreateDescriptorSetLayout create_dsl =
        (PFN_vkCreateDescriptorSetLayout)gipa(inst, "vkCreateDescriptorSetLayout");
    PFN_vkCreateDescriptorPool create_dp = (PFN_vkCreateDescriptorPool)gipa(inst, "vkCreateDescriptorPool");
    PFN_vkAllocateDescriptorSets alloc_ds = (PFN_vkAllocateDescriptorSets)gipa(inst, "vkAllocateDescriptorSets");
    if (create_dsl) {
        // Multi-slot DescriptorSet 0 layout:
        //   0..3   : SAMPLED_IMAGE  (Metal fragment [[texture(0..3)]])
        //   4..7   : SAMPLER        (Metal fragment [[sampler(0..3)]])
        //   8..11  : STORAGE_BUFFER (Metal fragment/compute [[buffer(0..3)]])
        //   12..15 : STORAGE_BUFFER (Metal vertex [[buffer(0..3)]], e.g. CARenderer 4x4 matrix at slot 2 -> binding 14)
        VkDescriptorSetLayoutBinding bindings[16];
        for (uint32_t i = 0; i < 4; ++i) {
            bindings[i] = (VkDescriptorSetLayoutBinding){
                .binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL,
            };
            bindings[4 + i] = (VkDescriptorSetLayoutBinding){
                .binding = 4 + i, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL,
            };
            bindings[8 + i] = (VkDescriptorSetLayoutBinding){
                .binding = 8 + i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL,
            };
            bindings[12 + i] = (VkDescriptorSetLayoutBinding){
                .binding = 12 + i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_ALL,
            };
        }
        VkDescriptorSetLayoutCreateInfo dslci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = 16,
            .pBindings = bindings,
        };
        if (create_dsl(dev, &dslci, NULL, &c->desc_layout) == VK_SUCCESS && c->desc_layout && create_dp && alloc_ds) {
            VkDescriptorPoolSize sizes[3] = {
                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024},
                {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2048},
            };
            VkDescriptorPoolCreateInfo dpci = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                .maxSets = 256,
                .poolSizeCount = 3,
                .pPoolSizes = sizes,
            };
            if (create_dp(dev, &dpci, NULL, &c->desc_pool) == VK_SUCCESS && c->desc_pool) {
                VkDescriptorSetLayout layouts[256];
                for (uint32_t i = 0; i < 256; ++i) layouts[i] = c->desc_layout;
                VkDescriptorSetAllocateInfo dsai = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                    .descriptorPool = c->desc_pool,
                    .descriptorSetCount = 256,
                    .pSetLayouts = layouts,
                };
                if (alloc_ds(dev, &dsai, c->desc_sets) == VK_SUCCESS) {
                    c->desc_set_count = 256;
                }
            }
        }
    }

    PFN_vkCreatePipelineLayout create_pl = (PFN_vkCreatePipelineLayout)gipa(inst, "vkCreatePipelineLayout");
    if (create_pl) {
        VkPipelineLayoutCreateInfo plci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = c->desc_layout ? 1u : 0u,
            .pSetLayouts = c->desc_layout ? &c->desc_layout : NULL,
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
        color_att.loadOp = 0; // VK_ATTACHMENT_LOAD_OP_LOAD
        color_att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        (void)create_rp(dev, &rpci, NULL, &c->load_rp);
    }

    // Create 256 KiB host-visible buffer (first 4 KiB zeroed dummy + 252 KiB inline bytes staging),
    // 1x1 image+view, and sampler to pre-populate DescriptorSet 0 and vertex buffer slots 0..3.
    if (c->create_buf && c->get_buf_mem_req && c->alloc_mem && c->bind_buf_mem) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = 262144,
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
                    .allocationSize = req.size ? req.size : 262144,
                    .memoryTypeIndex = mt,
                };
                if (c->alloc_mem(dev, &mai, NULL, &c->dummy_buf_mem) == VK_SUCCESS && c->dummy_buf_mem) {
                    (void)c->bind_buf_mem(dev, c->dummy_buf, c->dummy_buf_mem, 0);
                    void *p = NULL;
                    if (c->map_mem && c->unmap_mem &&
                        c->map_mem(dev, c->dummy_buf_mem, 0, 262144, 0, &p) == VK_SUCCESS && p) {
                        memset(p, 0, 262144);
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
            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        };
        if (c->create_img(dev, &ici, NULL, &c->dummy_img) == VK_SUCCESS && c->dummy_img) {
            VkMemoryRequirements req = {0};
            c->get_img_mem_req(dev, c->dummy_img, &req);
            uint32_t mt = 0;
            if (vk_find_mem_type(c, req.memoryTypeBits, 0, &mt)) {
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
            .magFilter = 1, .minFilter = 1, .maxLod = 1.0f,
        };
        (void)c->create_sampler(dev, &sci, NULL, &c->dummy_sampler);
    }
    if (c->desc_set_count > 0 && c->update_desc_sets) {
        VkWriteDescriptorSet ws[16];
        VkDescriptorImageInfo iis[8];
        VkDescriptorBufferInfo bis[4];
        uint32_t nw = 0;
        memset(ws, 0, sizeof(ws));
        for (uint32_t i = 0; i < 4; ++i) {
            if (c->dummy_img_view) {
                iis[i] = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                ws[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = c->desc_sets[0], .dstBinding = i, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &iis[i],
                };
            }
            if (c->dummy_sampler) {
                iis[4 + i] = (VkDescriptorImageInfo){c->dummy_sampler, 0, 0};
                ws[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = c->desc_sets[0], .dstBinding = 4u + i, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &iis[4 + i],
                };
            }
            if (c->dummy_buf) {
                bis[i] = (VkDescriptorBufferInfo){c->dummy_buf, 0, 4096};
                ws[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = c->desc_sets[0], .dstBinding = 8u + i, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bis[i],
                };
                ws[nw++] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = c->desc_sets[0], .dstBinding = 12u + i, .descriptorCount = 1,
                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bis[i],
                };
            }
        }
        for (uint32_t s = 0; s < c->desc_set_count && nw > 0; ++s) {
            for (uint32_t k = 0; k < nw; ++k) ws[k].dstSet = c->desc_sets[s];
            c->update_desc_sets(dev, nw, ws, 0, NULL);
        }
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
    if (c->dummy_sampler && c->device && c->destroy_sampler) c->destroy_sampler(c->device, c->dummy_sampler, NULL);
    if (c->dummy_img_view && c->device && c->destroy_img_view) c->destroy_img_view(c->device, c->dummy_img_view, NULL);
    if (c->dummy_img && c->device && c->destroy_img) c->destroy_img(c->device, c->dummy_img, NULL);
    if (c->dummy_img_mem && c->device && c->free_mem) c->free_mem(c->device, c->dummy_img_mem, NULL);
    if (c->dummy_buf && c->device && c->destroy_buf) c->destroy_buf(c->device, c->dummy_buf, NULL);
    if (c->dummy_buf_mem && c->device && c->free_mem) c->free_mem(c->device, c->dummy_buf_mem, NULL);
    if (c->load_rp && c->device && c->destroy_render_pass) c->destroy_render_pass(c->device, c->load_rp, NULL);
    if (c->default_rp && c->device && c->destroy_render_pass) c->destroy_render_pass(c->device, c->default_rp, NULL);
    if (c->empty_layout && c->device && c->destroy_pipeline_layout)
        c->destroy_pipeline_layout(c->device, c->empty_layout, NULL);
    if (c->desc_pool && c->device && c->destroy_desc_pool) c->destroy_desc_pool(c->device, c->desc_pool, NULL);
    if (c->desc_layout && c->device && c->destroy_desc_layout) c->destroy_desc_layout(c->device, c->desc_layout, NULL);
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

static int vk_find_mem_type(const VkGpuCtx *c, uint32_t type_bits, uint32_t req_flags, uint32_t *out_idx) {
    for (uint32_t i = 0; i < c->mem_props.memoryTypeCount && i < 32; ++i) {
        if ((type_bits & (1u << i)) != 0 && (c->mem_props.memoryTypes[i].propertyFlags & req_flags) == req_flags) {
            *out_idx = i;
            return 1;
        }
    }
    return 0;
}

static void vk_object_destroy(void *ctx, uint32_t kind, void *backend_obj) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    if (!backend_obj) return;
    if (kind == VMIA_GPU_OBJ_BUFFER) {
        VkGpuBuffer *b = (VkGpuBuffer *)backend_obj;
        if (b->buf && c && c->device && c->destroy_buf) c->destroy_buf(c->device, b->buf, NULL);
        if (b->mem && c && c->device && c->free_mem) c->free_mem(c->device, b->mem, NULL);
        if (b->soft_buf) kernel_gpu_soft_backend.object_destroy(c ? c->soft_ctx : NULL, kind, b->soft_buf);
        free(b);
        return;
    }
    if (kind == VMIA_GPU_OBJ_TEXTURE) {
        VkGpuTexture *t = (VkGpuTexture *)backend_obj;
        if (t->fb && c && c->device && c->destroy_fb) c->destroy_fb(c->device, t->fb, NULL);
        if (t->view && c && c->device && c->destroy_img_view) c->destroy_img_view(c->device, t->view, NULL);
        if (t->img && c && c->device && c->destroy_img) c->destroy_img(c->device, t->img, NULL);
        if (t->img_mem && c && c->device && c->free_mem) c->free_mem(c->device, t->img_mem, NULL);
        if (t->readback_buf && c && c->device && c->destroy_buf) c->destroy_buf(c->device, t->readback_buf, NULL);
        if (t->readback_mem && c && c->device && c->free_mem) c->free_mem(c->device, t->readback_mem, NULL);
        if (t->soft_tex) kernel_gpu_soft_backend.object_destroy(c ? c->soft_ctx : NULL, kind, t->soft_tex);
        free(t);
        return;
    }
    if (kind == VMIA_GPU_OBJ_SAMPLER) {
        VkGpuSampler *s = (VkGpuSampler *)backend_obj;
        if (s->sampler && c && c->device && c->destroy_sampler) c->destroy_sampler(c->device, s->sampler, NULL);
        free(s);
        return;
    }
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
                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        };
        if (c->create_buf(c->device, &bci, NULL, &b->buf) == VK_SUCCESS && b->buf) {
            VkMemoryRequirements req;
            memset(&req, 0, sizeof(req));
            c->get_buf_mem_req(c->device, b->buf, &req);
            uint32_t mt = 0;
            if (vk_find_mem_type(c, req.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt)) {
                VkMemoryAllocateInfo mai = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .allocationSize = req.size,
                    .memoryTypeIndex = mt,
                };
                if (c->alloc_mem(c->device, &mai, NULL, &b->mem) == VK_SUCCESS && b->mem) {
                    (void)c->bind_buf_mem(c->device, b->buf, b->mem, 0);
                }
            }
        }
    }
    return b;
}

static void *vk_texture_create(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *d, void *va) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuTexture *t = calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->soft_tex = kernel_gpu_soft_backend.texture_create(c ? c->soft_ctx : NULL, gctx, d, va);
    t->host_pixels = (uint8_t *)va;
    if (d) {
        t->width = d->width ? d->width : 1;
        t->height = d->height ? d->height : 1;
        t->bytes_per_row = d->bytes_per_row ? d->bytes_per_row : t->width * 4u;
        t->pixel_format = d->pixel_format;
    }
    if (c && c->device && c->create_img && c->get_img_mem_req && c->alloc_mem && c->bind_img_mem &&
        c->create_img_view && d && t->width <= 8192 && t->height <= 8192) {
        uint32_t vk_fmt = (d->pixel_format == 70u || d->pixel_format == 71u)
                              ? VK_FORMAT_R8G8B8A8_UNORM
                              : VK_FORMAT_B8G8R8A8_UNORM;
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .imageType = 1, // 2D
            .format = vk_fmt,
            .extent = {t->width, t->height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = 1,
            .tiling = 0, // OPTIMAL
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        };
        if (c->create_img(c->device, &ici, NULL, &t->img) == VK_SUCCESS && t->img) {
            VkMemoryRequirements req;
            memset(&req, 0, sizeof(req));
            c->get_img_mem_req(c->device, t->img, &req);
            uint32_t mt = 0;
            if (vk_find_mem_type(c, req.memoryTypeBits, 0, &mt)) {
                VkMemoryAllocateInfo mai = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                    .allocationSize = req.size,
                    .memoryTypeIndex = mt,
                };
                if (c->alloc_mem(c->device, &mai, NULL, &t->img_mem) == VK_SUCCESS && t->img_mem) {
                    (void)c->bind_img_mem(c->device, t->img, t->img_mem, 0);
                    VkImageViewCreateInfo vci = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                        .image = t->img,
                        .viewType = 1, // 2D
                        .format = vk_fmt,
                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    };
                    if (c->create_img_view(c->device, &vci, NULL, &t->view) == VK_SUCCESS && t->view &&
                        c->create_fb && c->default_rp) {
                        VkFramebufferCreateInfo fci = {
                            .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                            .renderPass = c->default_rp,
                            .attachmentCount = 1,
                            .pAttachments = &t->view,
                            .width = t->width,
                            .height = t->height,
                            .layers = 1,
                        };
                        (void)c->create_fb(c->device, &fci, NULL, &t->fb);
                    }
                }
            }
        }
        // Host-visible staging buffer (supports both texture upload and framebuffer readback).
        uint64_t rb_size = (uint64_t)t->width * (uint64_t)t->height * 4ull;
        if (t->img && c->create_buf && c->get_buf_mem_req && c->bind_buf_mem && rb_size > 0 && rb_size <= 64ull * 1024ull * 1024ull) {
            VkBufferCreateInfo bci = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                .size = rb_size,
                .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            };
            if (c->create_buf(c->device, &bci, NULL, &t->readback_buf) == VK_SUCCESS && t->readback_buf) {
                VkMemoryRequirements req;
                memset(&req, 0, sizeof(req));
                c->get_buf_mem_req(c->device, t->readback_buf, &req);
                uint32_t mt = 0;
                if (vk_find_mem_type(c, req.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &mt)) {
                    VkMemoryAllocateInfo mai = {
                        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                        .allocationSize = req.size,
                        .memoryTypeIndex = mt,
                    };
                    if (c->alloc_mem(c->device, &mai, NULL, &t->readback_mem) == VK_SUCCESS && t->readback_mem) {
                        (void)c->bind_buf_mem(c->device, t->readback_buf, t->readback_mem, 0);
                    }
                }
            }
        }
    }
    return t;
}

static uint32_t vk_mtl_vertex_format(uint32_t mtl_fmt) {
    switch (mtl_fmt) {
    case 28: return VK_FORMAT_R32_SFLOAT;            // MTLVertexFormatFloat
    case 29: return VK_FORMAT_R32G32_SFLOAT;         // MTLVertexFormatFloat2
    case 30: return VK_FORMAT_R32G32B32_SFLOAT;      // MTLVertexFormatFloat3
    case 31: return VK_FORMAT_R32G32B32A32_SFLOAT;   // MTLVertexFormatFloat4
    case 1:  return VK_FORMAT_R8G8B8A8_UNORM;        // MTLVertexFormatUChar4Normalized
    case 25: return VK_FORMAT_R16G16_SFLOAT;         // MTLVertexFormatHalf2
    case 27: return VK_FORMAT_R16G16B16A16_SFLOAT;   // MTLVertexFormatHalf4
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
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
        if (vfn && vfn->shader_module && ffn && ffn->shader_module) {
            snprintf(pso->vname, sizeof(pso->vname), "%s", vfn->spv.entry_name);
            snprintf(pso->fname, sizeof(pso->fname), "%s", ffn->spv.entry_name);
            pso->na = d->vertex_attr_count;
            pso->nb = d->vertex_layout_count;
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
            VkVertexInputBindingDescription vbinds[16];
            VkVertexInputAttributeDescription vattrs[16];
            uint32_t nb = d->vertex_layout_count < 16 ? d->vertex_layout_count : 16;
            uint32_t na = d->vertex_attr_count < 16 ? d->vertex_attr_count : 16;
            uint32_t used_mask = 0;
            uint32_t out_nb = 0;
            for (uint32_t i = 0; i < nb; ++i) {
                uint32_t bi = d->vertex_layouts[i].index & 3u;
                if (used_mask & (1u << bi)) continue;
                used_mask |= (1u << bi);
                vbinds[out_nb++] = (VkVertexInputBindingDescription){
                    .binding = bi,
                    .stride = d->vertex_layouts[i].stride,
                    .inputRate = (d->vertex_layouts[i].step_function == 2u) ? 1u : 0u,
                };
            }
            nb = out_nb;
            for (uint32_t i = 0; i < na; ++i) {
                uint32_t bi = d->vertex_attrs[i].buffer_index & 3u;
                if (!(used_mask & (1u << bi))) {
                    used_mask |= (1u << bi);
                    vbinds[nb++] = (VkVertexInputBindingDescription){.binding = bi, .stride = 0, .inputRate = 0};
                }
                vattrs[i] = (VkVertexInputAttributeDescription){
                    .location = d->vertex_attrs[i].index & 7u,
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
                    if (!(used_mask & 1u) && nb < 16) {
                        used_mask |= 1u;
                        vbinds[nb++] = (VkVertexInputBindingDescription){.binding = 0, .stride = 0, .inputRate = 0};
                    }
                    vattrs[na++] = (VkVertexInputAttributeDescription){.location = 3, .binding = 0, .format = VK_FORMAT_R16G16B16A16_SFLOAT, .offset = 64};
                }
            }
            VkPipelineVertexInputStateCreateInfo vi = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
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
            VkPipelineRasterizationStateCreateInfo rs = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                .lineWidth = 1.0f,
            };
            VkPipelineMultisampleStateCreateInfo ms = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                .rasterizationSamples = 1,
            };
            // Metal CARenderer composites layers with premultiplied alpha (ONE, ONE_MINUS_SRC_ALPHA).
            VkPipelineColorBlendAttachmentState cba = {
                .blendEnable = 1,
                .srcColorBlendFactor = 1, // VK_BLEND_FACTOR_ONE
                .dstColorBlendFactor = 7, // VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
                .colorBlendOp = 0,        // VK_BLEND_OP_ADD
                .srcAlphaBlendFactor = 1, // VK_BLEND_FACTOR_ONE
                .dstAlphaBlendFactor = 7, // VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA
                .alphaBlendOp = 0,        // VK_BLEND_OP_ADD
                .colorWriteMask = 0xFu,
            };
            VkPipelineColorBlendStateCreateInfo cb = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .attachmentCount = 1,
                .pAttachments = &cba,
            };
            static const uint32_t kDynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo ds = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                .dynamicStateCount = 2,
                .pDynamicStates = kDynStates,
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
                .pDynamicState = &ds,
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
    VkGpuSampler *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    if (c && c->device && c->create_sampler && d) {
        VkSamplerCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = d->mag_filter ? 1u : 0u,
            .minFilter = d->min_filter ? 1u : 0u,
            .maxLod = 16.0f,
        };
        (void)c->create_sampler(c->device, &sci, NULL, &s->sampler);
    }
    return s;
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

static void vk_ctx_lock(VkGpuCtx *c) {
    if (!c) return;
    while (atomic_exchange_explicit(&c->submit_lock, 1, memory_order_acquire) != 0) {}
}

static void vk_ctx_unlock(VkGpuCtx *c) {
    if (!c) return;
    atomic_store_explicit(&c->submit_lock, 0, memory_order_release);
}

static void vk_sync_buffer_host_to_dev(const VkGpuCtx *c, const VkGpuBuffer *b) {
    if (!c || !b || !b->mem || !b->host_va || b->length == 0 || !c->map_mem || !c->unmap_mem) return;
    void *mapped = NULL;
    if (c->map_mem(c->device, b->mem, 0, b->length, 0, &mapped) == VK_SUCCESS && mapped) {
        memcpy(mapped, b->host_va, (size_t)b->length);
        c->unmap_mem(c->device, b->mem);
    }
}

static uint8_t vk_half_to_u8(uint16_t h) {
    uint32_t sign = (h >> 15) & 1u;
    uint32_t exp = (h >> 10) & 31u;
    uint32_t mant = h & 1023u;
    if (sign || exp == 0) return 0;
    if (exp >= 15) return 255;
    float f = (float)(1024u + mant) / (float)(1u << (25u - exp));
    int v = (int)(f * 255.0f + 0.5f);
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void vk_copy_row_4b(uint32_t mtl_fmt, uint8_t *dst, const uint8_t *src, uint32_t w, uint32_t src_stride) {
    if (mtl_fmt == 1u || mtl_fmt == 10u || mtl_fmt == 11u) { // A8Unorm / R8Unorm / R8Unorm_sRGB
        uint32_t n = w < src_stride ? w : src_stride;
        for (uint32_t x = 0; x < n; ++x) {
            uint8_t v = src[x];
            dst[x * 4 + 0] = v;
            dst[x * 4 + 1] = v;
            dst[x * 4 + 2] = v;
            dst[x * 4 + 3] = v;
        }
    } else if (mtl_fmt == 30u) { // RG8Unorm
        uint32_t n = (w * 2u <= src_stride) ? w : (src_stride / 2u);
        for (uint32_t x = 0; x < n; ++x) {
            dst[x * 4 + 0] = src[x * 2 + 0];
            dst[x * 4 + 1] = src[x * 2 + 1];
            dst[x * 4 + 2] = src[x * 2 + 0];
            dst[x * 4 + 3] = 255u;
        }
    } else if (mtl_fmt == 115u) { // RGBA16Float -> BGRA8Unorm
        uint32_t n = (w * 8u <= src_stride) ? w : (src_stride / 8u);
        const uint16_t *hs = (const uint16_t *)src;
        for (uint32_t x = 0; x < n; ++x) {
            dst[x * 4 + 0] = vk_half_to_u8(hs[x * 4 + 2]);
            dst[x * 4 + 1] = vk_half_to_u8(hs[x * 4 + 1]);
            dst[x * 4 + 2] = vk_half_to_u8(hs[x * 4 + 0]);
            dst[x * 4 + 3] = vk_half_to_u8(hs[x * 4 + 3]);
        }
    } else {
        uint32_t dst_stride = w * 4u;
        uint32_t copy_bytes = src_stride < dst_stride ? src_stride : dst_stride;
        memcpy(dst, src, copy_bytes);
    }
}

static uint32_t vk_upload_iosurface_textures(const VkGpuCtx *c, const KernelGpuContext *gctx, VkCommandBuffer cb,
                                             const void *cmd, size_t len, const VkGpuTexture *skip_rt) {
    if (!c || !gctx || !cb || !cmd || !c->map_mem || !c->unmap_mem || !c->cmd_barrier || !c->cmd_copy_buf_to_img)
        return 0;
    uint32_t synced_handles[128];
    uint32_t synced_n = 0;
    const uint8_t *p = (const uint8_t *)cmd;
    const uint8_t *end = p + len;
    while (p + sizeof(VmiaGpuCmdHeader) <= end && synced_n < 128) {
        VmiaGpuCmdHeader hdr;
        memcpy(&hdr, p, sizeof(hdr));
        if (hdr.size < sizeof(VmiaGpuCmdHeader) || hdr.size > (size_t)(end - p)) break;
        if ((hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE || hdr.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE) &&
            hdr.size >= sizeof(VmiaGpuCmdBindSlot)) {
            VmiaGpuCmdBindSlot bs;
            memcpy(&bs, p, sizeof(bs));
            int seen = 0;
            for (uint32_t i = 0; i < synced_n; ++i)
                if (synced_handles[i] == bs.handle) { seen = 1; break; }
            if (!seen) {
                VkGpuTexture *tex = (VkGpuTexture *)kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                if (tex && tex != skip_rt && tex->host_pixels && tex->img && tex->readback_buf && tex->readback_mem &&
                    tex->width > 0 && tex->height > 0) {
                    uint64_t up_bytes = (uint64_t)tex->width * (uint64_t)tex->height * 4ull;
                    void *mapped = NULL;
                    if (c->map_mem(c->device, tex->readback_mem, 0, up_bytes, 0, &mapped) == VK_SUCCESS && mapped) {
                        uint32_t dst_stride = tex->width * 4u;
                        uint32_t src_stride = tex->bytes_per_row ? tex->bytes_per_row : dst_stride;
                        for (uint32_t y = 0; y < tex->height; ++y) {
                            vk_copy_row_4b(tex->pixel_format, (uint8_t *)mapped + (uint64_t)y * dst_stride,
                                           tex->host_pixels + (uint64_t)y * src_stride, tex->width, src_stride);
                        }
                        c->unmap_mem(c->device, tex->readback_mem);
                        VkImageMemoryBarrier to_dst = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                            .image = tex->img,
                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       0, 0, NULL, 0, NULL, 1, &to_dst);
                        VkBufferImageCopy bic = {
                            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {tex->width, tex->height, 1},
                        };
                        c->cmd_copy_buf_to_img(cb, tex->readback_buf, tex->img,
                                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
                        VkImageMemoryBarrier to_ro = {
                            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                            .image = tex->img,
                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                        };
                        c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                       0, 0, NULL, 0, NULL, 1, &to_ro);
                        synced_handles[synced_n++] = bs.handle;
                    }
                }
            }
        }
        p += hdr.size;
    }
    return synced_n;
}

static int vk_submit(void *ctx, const KernelGpuContext *gctx, const void *cmd, size_t len, uint64_t *fence) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    int vk_rendered = 0;
    vk_ctx_lock(c);
    // Execute bound real Vulkan Graphics RenderPasses & Compute dispatches on the host VkQueue.
    if (c && c->device && c->queue && c->cmd_pool && c->alloc_cmd_bufs && c->begin_cmd && c->end_cmd &&
        c->cmd_bind_pipeline && c->queue_submit && c->queue_wait_idle && cmd && len >= sizeof(VmiaGpuCmdHeader)) {
        const uint8_t *p = (const uint8_t *)cmd;
        const uint8_t *end = p + len;
        VkPipeline cur_comp = 0;
        VkPipeline cur_gfx = 0;
        VkGpuBuffer *cur_vbs[4] = {0};
        VkGpuBuffer *cur_fbs[4] = {0};
        VkGpuTexture *cur_rt = NULL;
        int in_rp = 0;
        int desc_dirty = 0;
        uint32_t ds_cursor = 0;
        uint32_t inline_cursor = 4096; // first 4 KiB reserved as zeroed dummy region
        uint32_t stat_draws = 0, stat_indexed = 0, stat_vbytes = 0, stat_fbytes = 0, stat_ftex = 0;
        VkDescriptorImageInfo cur_imgs[4];
        VkDescriptorImageInfo cur_smps[4];
        VkDescriptorBufferInfo cur_bufs[4];
        VkDescriptorBufferInfo cur_vbufs[4];
        for (uint32_t i = 0; i < 4; ++i) {
            cur_imgs[i] = (VkDescriptorImageInfo){0, c->dummy_img_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            cur_smps[i] = (VkDescriptorImageInfo){c->dummy_sampler, 0, 0};
            cur_bufs[i] = (VkDescriptorBufferInfo){c->dummy_buf, 0, 4096};
            cur_vbufs[i] = (VkDescriptorBufferInfo){c->dummy_buf, 0, 4096};
        }
        VkCommandBuffer cb = NULL;

        while (p + sizeof(VmiaGpuCmdHeader) <= end) {
            VmiaGpuCmdHeader hdr;
            memcpy(&hdr, p, sizeof(hdr));
            if (hdr.size < sizeof(VmiaGpuCmdHeader) || hdr.size > (size_t)(end - p)) break;

            if (hdr.op == VMIA_GPU_CMD_BEGIN_RENDER_PASS && hdr.size >= sizeof(VmiaGpuCmdBeginRenderPass) && gctx &&
                c->cmd_begin_rp && c->default_rp) {
                VmiaGpuCmdBeginRenderPass rp;
                memcpy(&rp, p, sizeof(rp));
                if (rp.color_count > 0 && rp.colors[0].texture) {
                    VkGpuTexture *rt =
                        (VkGpuTexture *)kernel_gpu_lookup(gctx, rp.colors[0].texture, VMIA_GPU_OBJ_TEXTURE);
                    if (rt && rt->fb) {
                        if (!cb) {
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
                                stat_ftex += vk_upload_iosurface_textures(c, gctx, cb, cmd, len, rt);
                            }
                        }
                        if (cb) {
                            VkClearValue cv = {.float32 = {
                                (float)rp.colors[0].clear_r, (float)rp.colors[0].clear_g,
                                (float)rp.colors[0].clear_b, (float)rp.colors[0].clear_a,
                            }};
                            int use_load = (rp.colors[0].load_action == 1u && rt->rt_initialized && c->load_rp);
                            VkRenderPassBeginInfo rpbi = {
                                .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                                .renderPass = use_load ? c->load_rp : c->default_rp,
                                .framebuffer = rt->fb,
                                .renderArea = {0, 0, rt->width, rt->height},
                                .clearValueCount = use_load ? 0u : 1u,
                                .pClearValues = use_load ? NULL : &cv,
                            };
                            c->cmd_begin_rp(cb, &rpbi, 0);
                            rt->rt_initialized = 1;
                            if (c->cmd_set_vp) {
                                // Vulkan 1.1 negative viewport height matches Metal's +Y-up NDC.
                                VkViewport vp = {0.0f, (float)rt->height, (float)rt->width, -(float)rt->height, 0.0f, 1.0f};
                                c->cmd_set_vp(cb, 0, 1, &vp);
                            }
                            if (c->cmd_set_scissor) {
                                VkRect2D sc = {0, 0, rt->width, rt->height};
                                c->cmd_set_scissor(cb, 0, 1, &sc);
                            }
                            if (c->cmd_bind_vbs && c->dummy_buf) {
                                VkBuffer vbs[4] = {c->dummy_buf, c->dummy_buf, c->dummy_buf, c->dummy_buf};
                                VkDeviceSize offs[4] = {0, 0, 0, 0};
                                c->cmd_bind_vbs(cb, 0, 4, vbs, offs);
                            }
                            desc_dirty = 1;
                            cur_rt = rt;
                            in_rp = 1;
                        }
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_RENDER_PIPELINE && hdr.size >= sizeof(VmiaGpuCmdHandle) && gctx) {
                VmiaGpuCmdHandle h;
                memcpy(&h, p, sizeof(h));
                VkGpuPipeline *pso = (VkGpuPipeline *)kernel_gpu_lookup(gctx, h.handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
                cur_gfx = pso ? pso->pipeline : 0;
                if (cb && in_rp && cur_gfx) c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, cur_gfx);
            } else if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER && hdr.size >= sizeof(VmiaGpuCmdBindBuffer) && gctx) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *buf = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                if (buf && buf->buf) {
                    vk_sync_buffer_host_to_dev(c, buf);
                    cur_vbs[bb.index & 3u] = buf;
                    if (bb.offset < buf->length) {
                        if (bb.index < 4) {
                            if ((bb.offset & 255u) != 0 && buf->host_va && c->dummy_buf && c->dummy_buf_mem &&
                                c->map_mem && c->unmap_mem && inline_cursor + 256u <= 262144u) {
                                uint64_t avail = buf->length - bb.offset;
                                if (avail > 256u) avail = 256u;
                                void *mp = NULL;
                                if (c->map_mem(c->device, c->dummy_buf_mem, inline_cursor, 256u, 0, &mp) == VK_SUCCESS && mp) {
                                    memset(mp, 0, 256u);
                                    memcpy(mp, (const uint8_t *)buf->host_va + bb.offset, (size_t)avail);
                                    c->unmap_mem(c->device, c->dummy_buf_mem);
                                    cur_vbufs[bb.index] = (VkDescriptorBufferInfo){c->dummy_buf, inline_cursor, 256u};
                                    inline_cursor += 256u;
                                }
                            } else {
                                cur_vbufs[bb.index] = (VkDescriptorBufferInfo){buf->buf, bb.offset, buf->length - bb.offset};
                            }
                            desc_dirty = 1;
                        }
                        if (cb && in_rp && c->cmd_bind_vbs) {
                            VkDeviceSize off = bb.offset;
                            c->cmd_bind_vbs(cb, bb.index & 3u, 1, &buf->buf, &off);
                        }
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET && hdr.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *buf = cur_vbs[bb.index & 3u];
                if (buf && buf->buf && bb.offset < buf->length) {
                    if (bb.index < 4) {
                        if ((bb.offset & 255u) != 0 && buf->host_va && c->dummy_buf && c->dummy_buf_mem &&
                            c->map_mem && c->unmap_mem && inline_cursor + 256u <= 262144u) {
                            uint64_t avail = buf->length - bb.offset;
                            if (avail > 256u) avail = 256u;
                            void *mp = NULL;
                            if (c->map_mem(c->device, c->dummy_buf_mem, inline_cursor, 256u, 0, &mp) == VK_SUCCESS && mp) {
                                memset(mp, 0, 256u);
                                memcpy(mp, (const uint8_t *)buf->host_va + bb.offset, (size_t)avail);
                                c->unmap_mem(c->device, c->dummy_buf_mem);
                                cur_vbufs[bb.index] = (VkDescriptorBufferInfo){c->dummy_buf, inline_cursor, 256u};
                                inline_cursor += 256u;
                            }
                        } else {
                            cur_vbufs[bb.index] = (VkDescriptorBufferInfo){buf->buf, bb.offset, buf->length - bb.offset};
                        }
                        desc_dirty = 1;
                    }
                    if (cb && in_rp && c->cmd_bind_vbs) {
                        VkDeviceSize off = bb.offset;
                        c->cmd_bind_vbs(cb, bb.index & 3u, 1, &buf->buf, &off);
                    }
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_VERTEX_BYTES || hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BYTES) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindBytes) && c->dummy_buf && c->dummy_buf_mem &&
                       c->map_mem && c->unmap_mem) {
                VmiaGpuCmdBindBytes bb;
                memcpy(&bb, p, sizeof(bb));
                if (bb.byte_length > 0 && sizeof(bb) + bb.byte_length <= hdr.size) {
                    uint32_t aligned = (bb.byte_length + 255u) & ~255u;
                    if (inline_cursor + aligned <= 262144u) {
                        void *mapped = NULL;
                        if (c->map_mem(c->device, c->dummy_buf_mem, inline_cursor, aligned, 0, &mapped) == VK_SUCCESS && mapped) {
                            memcpy(mapped, p + sizeof(bb), bb.byte_length);
                            c->unmap_mem(c->device, c->dummy_buf_mem);
                            if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BYTES) {
                                stat_vbytes++;
                                if (cb && in_rp && c->cmd_bind_vbs) {
                                    VkDeviceSize off = inline_cursor;
                                    c->cmd_bind_vbs(cb, bb.index & 3u, 1, &c->dummy_buf, &off);
                                }
                            } else {
                                stat_fbytes++;
                                cur_bufs[bb.index & 3u] = (VkDescriptorBufferInfo){c->dummy_buf, inline_cursor, aligned};
                                desc_dirty = 1;
                            }
                            inline_cursor += aligned;
                        }
                    }
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER || hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindBuffer) && gctx) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *buf = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                if (buf && buf->buf && bb.index < 4 && buf->length > bb.offset) {
                    vk_sync_buffer_host_to_dev(c, buf);
                    cur_fbs[bb.index] = buf;
                    cur_bufs[bb.index] = (VkDescriptorBufferInfo){buf->buf, bb.offset, buf->length - bb.offset};
                    desc_dirty = 1;
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER_OFFSET && hdr.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *buf = (bb.index < 4) ? cur_fbs[bb.index] : NULL;
                if (buf && buf->buf && buf->length > bb.offset) {
                    cur_bufs[bb.index] = (VkDescriptorBufferInfo){buf->buf, bb.offset, buf->length - bb.offset};
                    desc_dirty = 1;
                }
            } else if ((hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE || hdr.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE) &&
                       hdr.size >= sizeof(VmiaGpuCmdBindSlot) && gctx) {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, p, sizeof(bs));
                VkGpuTexture *tex = (VkGpuTexture *)kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                if (tex && tex->view && bs.index < 4) {
                    cur_imgs[bs.index] = (VkDescriptorImageInfo){0, tex->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    desc_dirty = 1;
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER && hdr.size >= sizeof(VmiaGpuCmdBindSlot) && gctx) {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, p, sizeof(bs));
                VkGpuSampler *smp = (VkGpuSampler *)kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_SAMPLER);
                if (smp && smp->sampler && bs.index < 4) {
                    cur_smps[bs.index] = (VkDescriptorImageInfo){smp->sampler, 0, 0};
                    desc_dirty = 1;
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_VIEWPORT && hdr.size >= sizeof(VmiaGpuCmdViewport) && cb && in_rp &&
                       c->cmd_set_vp) {
                VmiaGpuCmdViewport v;
                memcpy(&v, p, sizeof(v));
                VkViewport vp = {(float)v.origin_x, (float)(v.origin_y + v.height), (float)v.width, -(float)v.height,
                                 (float)v.znear, (float)v.zfar};
                c->cmd_set_vp(cb, 0, 1, &vp);
            } else if (hdr.op == VMIA_GPU_CMD_SET_SCISSOR && hdr.size >= sizeof(VmiaGpuCmdScissor) && cb && in_rp &&
                       c->cmd_set_scissor) {
                VmiaGpuCmdScissor s;
                memcpy(&s, p, sizeof(s));
                VkRect2D sc = {(int32_t)s.x, (int32_t)s.y, s.width, s.height};
                c->cmd_set_scissor(cb, 0, 1, &sc);
            } else if (hdr.op == VMIA_GPU_CMD_DRAW_PRIMITIVES && hdr.size >= sizeof(VmiaGpuCmdDrawPrimitives) &&
                       cb && in_rp && cur_gfx && c->cmd_draw) {
                if (desc_dirty && ds_cursor < c->desc_set_count && c->empty_layout && c->cmd_bind_desc_sets &&
                    c->update_desc_sets) {
                    VkDescriptorSet ds = c->desc_sets[ds_cursor++];
                    VkWriteDescriptorSet ws[16];
                    uint32_t nw = 0;
                    for (uint32_t i = 0; i < 4; ++i) {
                        if (cur_imgs[i].imageView)
                            ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                .dstSet = ds, .dstBinding = i, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &cur_imgs[i]};
                        if (cur_smps[i].sampler)
                            ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                .dstSet = ds, .dstBinding = 4u + i, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &cur_smps[i]};
                        if (cur_bufs[i].buffer)
                            ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                .dstSet = ds, .dstBinding = 8u + i, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cur_bufs[i]};
                        if (cur_vbufs[i].buffer)
                            ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                .dstSet = ds, .dstBinding = 12u + i, .descriptorCount = 1,
                                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cur_vbufs[i]};
                    }
                    if (nw) c->update_desc_sets(c->device, nw, ws, 0, NULL);
                    c->cmd_bind_desc_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->empty_layout, 0, 1, &ds, 0, NULL);
                    desc_dirty = 0;
                }
                VmiaGpuCmdDrawPrimitives dr;
                memcpy(&dr, p, sizeof(dr));
                c->cmd_draw(cb, dr.vertex_count, dr.instance_count ? dr.instance_count : 1,
                            dr.vertex_start, dr.base_instance);
                stat_draws++;
            } else if (hdr.op == VMIA_GPU_CMD_DRAW_INDEXED && hdr.size >= sizeof(VmiaGpuCmdDrawIndexed) &&
                       cb && in_rp && cur_gfx && gctx && c->cmd_bind_ib && c->cmd_draw_indexed) {
                VmiaGpuCmdDrawIndexed di;
                memcpy(&di, p, sizeof(di));
                VkGpuBuffer *ib = (VkGpuBuffer *)kernel_gpu_lookup(gctx, di.index_buffer, VMIA_GPU_OBJ_BUFFER);
                uint64_t idx_bytes = (uint64_t)di.index_count * (di.index_type ? 4ull : 2ull);
                if (ib && ib->buf && idx_bytes > 0 && di.index_buffer_offset + idx_bytes <= ib->length) {
                    vk_sync_buffer_host_to_dev(c, ib);
                    if (desc_dirty && ds_cursor < c->desc_set_count && c->empty_layout && c->cmd_bind_desc_sets &&
                        c->update_desc_sets) {
                        VkDescriptorSet ds = c->desc_sets[ds_cursor++];
                        VkWriteDescriptorSet ws[16];
                        uint32_t nw = 0;
                        for (uint32_t i = 0; i < 4; ++i) {
                            if (cur_imgs[i].imageView)
                                ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                    .dstSet = ds, .dstBinding = i, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &cur_imgs[i]};
                            if (cur_smps[i].sampler)
                                ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                    .dstSet = ds, .dstBinding = 4u + i, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &cur_smps[i]};
                            if (cur_bufs[i].buffer)
                                ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                    .dstSet = ds, .dstBinding = 8u + i, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cur_bufs[i]};
                            if (cur_vbufs[i].buffer)
                                ws[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                    .dstSet = ds, .dstBinding = 12u + i, .descriptorCount = 1,
                                    .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &cur_vbufs[i]};
                        }
                        if (nw) c->update_desc_sets(c->device, nw, ws, 0, NULL);
                        c->cmd_bind_desc_sets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->empty_layout, 0, 1, &ds, 0, NULL);
                        desc_dirty = 0;
                    }
                    c->cmd_bind_ib(cb, ib->buf, di.index_buffer_offset, di.index_type ? 1u : 0u);
                    c->cmd_draw_indexed(cb, di.index_count, di.instance_count ? di.instance_count : 1,
                                        0, di.base_vertex, di.base_instance);
                    stat_indexed++;
                }
            } else if (hdr.op == VMIA_GPU_CMD_END_RENDER_PASS && cb && in_rp && c->cmd_end_rp) {
                c->cmd_end_rp(cb);
                in_rp = 0;
                if (cur_rt && cur_rt->img && cur_rt->readback_buf && c->cmd_barrier && c->cmd_copy_img_to_buf) {
                    VkImageMemoryBarrier bar = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        .srcQueueFamilyIndex = ~0u,
                        .dstQueueFamilyIndex = ~0u,
                        .image = cur_rt->img,
                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    };
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   0, 0, NULL, 0, NULL, 1, &bar);
                    VkBufferImageCopy bic = {
                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                        .imageExtent = {cur_rt->width, cur_rt->height, 1},
                    };
                    c->cmd_copy_img_to_buf(cb, cur_rt->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           cur_rt->readback_buf, 1, &bic);
                    VkImageMemoryBarrier back = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        .srcQueueFamilyIndex = ~0u,
                        .dstQueueFamilyIndex = ~0u,
                        .image = cur_rt->img,
                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    };
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                   0, 0, NULL, 0, NULL, 1, &back);
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX && hdr.size >= sizeof(VmiaGpuCmdBlitBufTex) && gctx &&
                       !in_rp && c->map_mem && c->unmap_mem && c->cmd_barrier && c->cmd_copy_buf_to_img) {
                VmiaGpuCmdBlitBufTex bt;
                memcpy(&bt, p, sizeof(bt));
                VkGpuBuffer *sb = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bt.buffer, VMIA_GPU_OBJ_BUFFER);
                VkGpuTexture *dt = (VkGpuTexture *)kernel_gpu_lookup(gctx, bt.texture, VMIA_GPU_OBJ_TEXTURE);
                uint32_t uw = bt.width ? bt.width : (dt ? dt->width : 0);
                uint32_t uh = bt.height ? bt.height : (dt ? dt->height : 0);
                if (sb && sb->host_va && dt && dt->img && dt->readback_buf && dt->readback_mem &&
                    uw > 0 && uh > 0 && bt.x + uw <= dt->width && bt.y + uh <= dt->height &&
                    bt.buffer_offset < sb->length) {
                    if (!cb) {
                        VkCommandBufferAllocateInfo cbai = {
                            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                            .commandPool = c->cmd_pool, .commandBufferCount = 1,
                        };
                        if (c->alloc_cmd_bufs(c->device, &cbai, &cb) == VK_SUCCESS && cb) {
                            VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = 0x1};
                            (void)c->begin_cmd(cb, &bi);
                        }
                    }
                    if (cb) {
                        uint64_t up_bytes = (uint64_t)uw * (uint64_t)uh * 4ull;
                        void *mapped = NULL;
                        if (c->map_mem(c->device, dt->readback_mem, 0, up_bytes, 0, &mapped) == VK_SUCCESS && mapped) {
                            uint32_t dst_stride = uw * 4u;
                            uint32_t src_stride = bt.bytes_per_row ? bt.bytes_per_row : dst_stride;
                            const uint8_t *src_base = (const uint8_t *)sb->host_va + bt.buffer_offset;
                            uint64_t avail = sb->length - bt.buffer_offset;
                            for (uint32_t y = 0; y < uh; ++y) {
                                uint64_t row_off = (uint64_t)y * src_stride;
                                if (row_off >= avail) break;
                                uint32_t row_avail = (uint32_t)((avail - row_off) < src_stride ? (avail - row_off) : src_stride);
                                vk_copy_row_4b(dt->pixel_format, (uint8_t *)mapped + (uint64_t)y * dst_stride,
                                               src_base + row_off, uw, row_avail);
                            }
                            c->unmap_mem(c->device, dt->readback_mem);
                            VkImageMemoryBarrier to_dst = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                                .image = dt->img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           0, 0, NULL, 0, NULL, 1, &to_dst);
                            VkBufferImageCopy bic = {
                                .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, bt.level, bt.slice, 1},
                                .imageOffset = {(int32_t)bt.x, (int32_t)bt.y, 0},
                                .imageExtent = {uw, uh, 1},
                            };
                            c->cmd_copy_buf_to_img(cb, dt->readback_buf, dt->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
                            VkImageMemoryBarrier to_ro = {
                                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                                .image = dt->img,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                            };
                            c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                           0, 0, NULL, 0, NULL, 1, &to_ro);
                        }
                    }
                }
            } else if (hdr.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_BUF && hdr.size >= sizeof(VmiaGpuCmdBlitCopyBuf) && gctx) {
                VmiaGpuCmdBlitCopyBuf bb;
                memcpy(&bb, p, sizeof(bb));
                VkGpuBuffer *sb = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.src_buffer, VMIA_GPU_OBJ_BUFFER);
                VkGpuBuffer *db = (VkGpuBuffer *)kernel_gpu_lookup(gctx, bb.dst_buffer, VMIA_GPU_OBJ_BUFFER);
                if (sb && sb->host_va && db && db->host_va && bb.size > 0 &&
                    bb.src_offset + bb.size <= sb->length && bb.dst_offset + bb.size <= db->length) {
                    memcpy((uint8_t *)db->host_va + bb.dst_offset, (const uint8_t *)sb->host_va + bb.src_offset, (size_t)bb.size);
                }
            } else if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_PIPELINE && hdr.size >= sizeof(VmiaGpuCmdHandle) && gctx) {
                VmiaGpuCmdHandle h;
                memcpy(&h, p, sizeof(h));
                VkGpuPipeline *pso = (VkGpuPipeline *)kernel_gpu_lookup(gctx, h.handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE);
                cur_comp = pso ? pso->pipeline : 0;
            } else if (hdr.op == VMIA_GPU_CMD_DISPATCH_THREADGROUPS && cur_comp && c->cmd_dispatch &&
                       hdr.size >= sizeof(VmiaGpuCmdDispatch)) {
                VmiaGpuCmdDispatch d;
                memcpy(&d, p, sizeof(d));
                if (!cb) {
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
                    }
                }
                if (cb) {
                    c->cmd_bind_pipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cur_comp);
                    if (desc_dirty && ds_cursor < c->desc_set_count && c->empty_layout && c->cmd_bind_desc_sets &&
                        c->update_desc_sets) {
                        VkDescriptorSet ds = c->desc_sets[ds_cursor++];
                        c->cmd_bind_desc_sets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->empty_layout, 0, 1, &ds, 0, NULL);
                        desc_dirty = 0;
                    }
                    c->cmd_dispatch(cb, d.gx ? d.gx : 1, d.gy ? d.gy : 1, d.gz ? d.gz : 1);
                }
            }
            p += hdr.size;
        }
        if (cb) {
            if (in_rp && c->cmd_end_rp) c->cmd_end_rp(cb);
            (void)c->end_cmd(cb);
            VkSubmitInfo si = {
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                .commandBufferCount = 1,
                .pCommandBuffers = &cb,
            };
            if (c->queue_submit(c->queue, 1, &si, 0) == VK_SUCCESS) {
                (void)c->queue_wait_idle(c->queue);
                vk_rendered = 1;
                // Copy rendered Vulkan framebuffer pixels back into shared IOSurface host memory.
                if (cur_rt && cur_rt->readback_mem && cur_rt->host_pixels && c->map_mem && c->unmap_mem) {
                    void *mapped = NULL;
                    uint64_t rb_size = (uint64_t)cur_rt->width * (uint64_t)cur_rt->height * 4ull;
                    if (c->map_mem(c->device, cur_rt->readback_mem, 0, rb_size, 0, &mapped) == VK_SUCCESS && mapped) {
                        const uint8_t *src = (const uint8_t *)mapped;
                        uint32_t row_bytes = cur_rt->width * 4u;
                        for (uint32_t y = 0; y < cur_rt->height; ++y) {
                            memcpy(cur_rt->host_pixels + (uint64_t)y * cur_rt->bytes_per_row,
                                   src + (uint64_t)y * row_bytes, row_bytes);
                        }
                        c->unmap_mem(c->device, cur_rt->readback_mem);
                    }
                }
            }
            if (c->free_cmd_bufs) c->free_cmd_bufs(c->device, c->cmd_pool, 1, &cb);
            (void)stat_draws; (void)stat_indexed; (void)stat_vbytes; (void)stat_fbytes; (void)stat_ftex;
        }
    }
    vk_ctx_unlock(c);
    if (vk_rendered) {
        if (fence) *fence = 1;
        return 0;
    }
    return kernel_gpu_soft_backend.submit(c ? c->soft_ctx : NULL, gctx, cmd, len, fence);
}

static int vk_wait_fence(void *ctx, uint64_t fence) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    return kernel_gpu_soft_backend.wait_fence(c ? c->soft_ctx : NULL, fence);
}

static int vk_texture_upload(void *ctx, void *tex, const VmiaGpuTexUploadDesc *d, const void *px) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuTexture *t = (VkGpuTexture *)tex;
    vk_ctx_lock(c);
    // Upload pixels into the real VkImage via staging buffer + vkCmdCopyBufferToImage.
    if (c && t && d && px && t->img && t->readback_buf && t->readback_mem &&
        c->device && c->queue && c->cmd_pool && c->map_mem && c->unmap_mem &&
        c->alloc_cmd_bufs && c->begin_cmd && c->end_cmd && c->cmd_barrier &&
        c->cmd_copy_buf_to_img && c->queue_submit && c->queue_wait_idle) {
        uint32_t uw = d->width ? d->width : t->width;
        uint32_t uh = d->height ? d->height : t->height;
        if (d->x + uw <= t->width && d->y + uh <= t->height && uw > 0 && uh > 0) {
            uint64_t up_bytes = (uint64_t)uw * (uint64_t)uh * 4ull;
            void *mapped = NULL;
            if (c->map_mem(c->device, t->readback_mem, 0, up_bytes, 0, &mapped) == VK_SUCCESS && mapped) {
                uint32_t dst_stride = uw * 4u;
                uint32_t src_stride = d->bytes_per_row ? d->bytes_per_row : dst_stride;
                for (uint32_t y = 0; y < uh; ++y) {
                    vk_copy_row_4b(t->pixel_format, (uint8_t *)mapped + (uint64_t)y * dst_stride,
                                   (const uint8_t *)px + (uint64_t)y * src_stride, uw, src_stride);
                }
                c->unmap_mem(c->device, t->readback_mem);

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
                    VkImageMemoryBarrier to_dst = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .srcAccessMask = 0,
                        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        .srcQueueFamilyIndex = ~0u,
                        .dstQueueFamilyIndex = ~0u,
                        .image = t->img,
                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    };
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                   0, 0, NULL, 0, NULL, 1, &to_dst);
                    VkBufferImageCopy bic = {
                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, d->level, d->slice, 1},
                        .imageOffset = {(int32_t)d->x, (int32_t)d->y, 0},
                        .imageExtent = {uw, uh, 1},
                    };
                    c->cmd_copy_buf_to_img(cb, t->readback_buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
                    VkImageMemoryBarrier to_ro = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        .newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        .srcQueueFamilyIndex = ~0u,
                        .dstQueueFamilyIndex = ~0u,
                        .image = t->img,
                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                    };
                    c->cmd_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                   0, 0, NULL, 0, NULL, 1, &to_ro);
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
        }
    }
    vk_ctx_unlock(c);
    return kernel_gpu_soft_backend.texture_upload(c ? c->soft_ctx : NULL, t ? t->soft_tex : NULL, d, px);
}

static int vk_texture_read(void *ctx, void *tex, const VmiaGpuTexUploadDesc *d, void *out) {
    VkGpuCtx *c = (VkGpuCtx *)ctx;
    VkGpuTexture *t = (VkGpuTexture *)tex;
    return kernel_gpu_soft_backend.texture_read(c ? c->soft_ctx : NULL, t ? t->soft_tex : NULL, d, out);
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
