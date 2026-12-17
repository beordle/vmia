// Dynamic native Vulkan 1.1 / MoltenVK compute + graphics backend for HostVk (HOST_GPU_CAPSET_VULKAN = 26).
// Loads libvulkan.so.1 / libMoltenVK.dylib / vulkan-1.dll dynamically with zero SDK header deps.

#include "host/vulkan/host_vk_native.h"
#include "host/vulkan/host_vk.h"
#include "core/linux_errno.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define VKAPI_CALL __stdcall
#else
#include <dlfcn.h>
#define VKAPI_CALL
#endif

// ---- Minimal Vulkan 1.1 C ABI declarations (Khronos spec) ------------------------------------------

typedef int32_t VkResult;
typedef uint32_t VkFlags;
typedef uint32_t VkBool32;
typedef uint64_t VkDeviceSize;

typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void *VkDevice;
typedef void *VkQueue;
typedef void *VkCommandBuffer;

typedef uint64_t VkBuffer;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkShaderModule;
typedef uint64_t VkDescriptorSetLayout;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkPipeline;
typedef uint64_t VkPipelineCache;
typedef uint64_t VkDescriptorPool;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkCommandPool;
typedef uint64_t VkFence;
typedef uint64_t VkImage;
typedef uint64_t VkImageView;
typedef uint64_t VkSampler;
typedef uint64_t VkRenderPass;
typedef uint64_t VkFramebuffer;

#define VK_SUCCESS 0
#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO 2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO 3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO 4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO 5
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO 12
#define VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO 14
#define VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO 15
#define VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO 16
#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO 18
#define VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO 19
#define VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO 20
#define VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO 22
#define VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO 23
#define VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO 24
#define VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO 25
#define VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO 26
#define VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO 27
#define VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO 28
#define VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO 29
#define VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO 30
#define VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO 31
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO 32
#define VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO 33
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO 34
#define VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET 35
#define VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO 37
#define VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO 38
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO 39
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO 40
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO 42
#define VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO 43
#define VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER 45

#define VK_QUEUE_GRAPHICS_BIT 0x00000001u
#define VK_QUEUE_COMPUTE_BIT 0x00000002u
#define VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT 0x00000001u
#define VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT 0x00000002u
#define VK_MEMORY_PROPERTY_HOST_COHERENT_BIT 0x00000004u
#define VK_BUFFER_USAGE_TRANSFER_SRC_BIT 0x00000001u
#define VK_BUFFER_USAGE_TRANSFER_DST_BIT 0x00000002u
#define VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT 0x00000010u
#define VK_BUFFER_USAGE_STORAGE_BUFFER_BIT 0x00000020u
#define VK_BUFFER_USAGE_INDEX_BUFFER_BIT 0x00000040u
#define VK_BUFFER_USAGE_VERTEX_BUFFER_BIT 0x00000080u
#define VK_IMAGE_USAGE_TRANSFER_SRC_BIT 0x00000001u
#define VK_IMAGE_USAGE_TRANSFER_DST_BIT 0x00000002u
#define VK_IMAGE_USAGE_SAMPLED_BIT 0x00000004u
#define VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT 0x00000010u
#define VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT 0x00000020u
#define VK_IMAGE_TYPE_2D 1u
#define VK_IMAGE_VIEW_TYPE_2D 1u
#define VK_IMAGE_TILING_OPTIMAL 0u
#define VK_IMAGE_ASPECT_COLOR_BIT 0x00000001u
#define VK_IMAGE_ASPECT_DEPTH_BIT 0x00000002u
#define VK_IMAGE_ASPECT_STENCIL_BIT 0x00000004u
#define VK_IMAGE_LAYOUT_UNDEFINED 0u
#define VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL 2u
#define VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL 3u
#define VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL 5u
#define VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL 6u
#define VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL 7u
#define VK_SAMPLE_COUNT_1_BIT 1u
#define VK_SHARING_MODE_EXCLUSIVE 0u
#define VK_SHADER_STAGE_VERTEX_BIT 0x00000001u
#define VK_SHADER_STAGE_FRAGMENT_BIT 0x00000010u
#define VK_SHADER_STAGE_ALL_GRAPHICS 0x0000001Fu
#define VK_SHADER_STAGE_COMPUTE_BIT 0x00000020u
#define VK_DESCRIPTOR_TYPE_SAMPLER 0u
#define VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER 1u
#define VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE 2u
#define VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER 6u
#define VK_DESCRIPTOR_TYPE_STORAGE_BUFFER 7u
#define VK_PIPELINE_BIND_POINT_GRAPHICS 0u
#define VK_PIPELINE_BIND_POINT_COMPUTE 1u
#define VK_SUBPASS_CONTENTS_INLINE 0u
#define VK_DYNAMIC_STATE_VIEWPORT 0u
#define VK_DYNAMIC_STATE_SCISSOR 1u
#define VK_DYNAMIC_STATE_STENCIL_REFERENCE 8u
#define VK_STENCIL_FRONT_AND_BACK 3u
#define VK_ATTACHMENT_LOAD_OP_LOAD 0u
#define VK_ATTACHMENT_LOAD_OP_CLEAR 1u
#define VK_ATTACHMENT_STORE_OP_STORE 0u
#define VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT 0x00000001u
#define VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT 0x00000080u
#define VK_PIPELINE_STAGE_TRANSFER_BIT 0x00001000u
#define VK_PIPELINE_STAGE_ALL_COMMANDS_BIT 0x00010000u
#define VK_ACCESS_SHADER_READ_BIT 0x00000020u
#define VK_ACCESS_TRANSFER_WRITE_BIT 0x00001000u
#define VK_QUEUE_FAMILY_IGNORED (~0u)
#define VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT 0x00000002u
#define VK_COMMAND_BUFFER_LEVEL_PRIMARY 0u
#define VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT 0x00000001u
#define VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT 0x00000001u
#define VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR 0x00000001u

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
    VkFlags queueFlags;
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
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t limits_and_sparse[600]; // padded safely above sizeof(VkPhysicalDeviceProperties)
} VkPhysicalDevicePropertiesCompat;

typedef struct {
    VkFlags propertyFlags;
    uint32_t heapIndex;
} VkMemoryType;

typedef struct {
    VkDeviceSize size;
    VkFlags flags;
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
    VkFlags flags;
    VkDeviceSize size;
    VkFlags usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct {
    VkDeviceSize size;
    VkDeviceSize alignment;
    uint32_t memoryTypeBits;
} VkMemoryRequirements;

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
    size_t codeSize;
    const uint32_t *pCode;
} VkShaderModuleCreateInfo;

typedef struct {
    uint32_t binding;
    uint32_t descriptorType;
    uint32_t descriptorCount;
    VkFlags stageFlags;
    const void *pImmutableSamplers;
} VkDescriptorSetLayoutBinding;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t bindingCount;
    const VkDescriptorSetLayoutBinding *pBindings;
} VkDescriptorSetLayoutCreateInfo;

typedef struct {
    VkFlags stageFlags;
    uint32_t offset;
    uint32_t size;
} VkPushConstantRange;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t setLayoutCount;
    const VkDescriptorSetLayout *pSetLayouts;
    uint32_t pushConstantRangeCount;
    const VkPushConstantRange *pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkFlags stage;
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
    VkBuffer buffer;
    VkDeviceSize offset;
    VkDeviceSize range;
} VkDescriptorBufferInfo;

typedef struct {
    VkSampler sampler;
    VkImageView imageView;
    uint32_t imageLayout;
} VkDescriptorImageInfo;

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
    const void *pTexelBufferView;
} VkWriteDescriptorSet;

// ---- Vulkan 1.1 Graphics C ABI structs -------------------------------------------------------------

typedef struct {
    uint32_t width, height, depth;
} VkExtent3D;

typedef struct {
    int32_t x, y, z;
} VkOffset3D;

typedef struct {
    int32_t x, y;
} VkOffset2D;

typedef struct {
    uint32_t width, height;
} VkExtent2D;

typedef struct {
    VkOffset2D offset;
    VkExtent2D extent;
} VkRect2D;

typedef struct {
    float x, y, width, height, minDepth, maxDepth;
} VkViewport;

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
    VkFlags usage;
    uint32_t sharingMode;
    uint32_t queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t initialLayout;
} VkImageCreateInfo;

typedef struct {
    uint32_t r, g, b, a;
} VkComponentMapping;

typedef struct {
    VkFlags aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceRange;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkImage image;
    uint32_t viewType;
    uint32_t format;
    VkComponentMapping components;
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
    VkBool32 anisotropyEnable;
    float maxAnisotropy;
    VkBool32 compareEnable;
    uint32_t compareOp;
    float minLod;
    float maxLod;
    uint32_t borderColor;
    VkBool32 unnormalizedCoordinates;
} VkSamplerCreateInfo;

typedef struct {
    VkFlags aspectMask;
    uint32_t mipLevel;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} VkImageSubresourceLayers;

typedef struct {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffsets[2];
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffsets[2];
} VkImageBlit;

typedef struct {
    VkImageSubresourceLayers srcSubresource;
    VkOffset3D srcOffset;
    VkImageSubresourceLayers dstSubresource;
    VkOffset3D dstOffset;
    VkExtent3D extent;
} VkImageResolve;

typedef struct {
    VkDeviceSize bufferOffset;
    uint32_t bufferRowLength;
    uint32_t bufferImageHeight;
    VkImageSubresourceLayers imageSubresource;
    VkOffset3D imageOffset;
    VkExtent3D imageExtent;
} VkBufferImageCopy;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags srcAccessMask;
    VkFlags dstAccessMask;
    uint32_t oldLayout;
    uint32_t newLayout;
    uint32_t srcQueueFamilyIndex;
    uint32_t dstQueueFamilyIndex;
    VkImage image;
    VkImageSubresourceRange subresourceRange;
} VkImageMemoryBarrier;

typedef struct {
    VkFlags flags;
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
    VkFlags flags;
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
    struct { float depth; uint32_t stencil; } depthStencil;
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
    VkBool32 primitiveRestartEnable;
} VkPipelineInputAssemblyStateCreateInfo;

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
    VkBool32 depthClampEnable;
    VkBool32 rasterizerDiscardEnable;
    uint32_t polygonMode;
    VkFlags cullMode;
    uint32_t frontFace;
    VkBool32 depthBiasEnable;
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
    VkBool32 sampleShadingEnable;
    float minSampleShading;
    const uint32_t *pSampleMask;
    VkBool32 alphaToCoverageEnable;
    VkBool32 alphaToOneEnable;
} VkPipelineMultisampleStateCreateInfo;

typedef struct {
    uint32_t failOp;
    uint32_t passOp;
    uint32_t depthFailOp;
    uint32_t compareOp;
    uint32_t compareMask;
    uint32_t writeMask;
    uint32_t reference;
} VkStencilOpState;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkBool32 depthTestEnable;
    VkBool32 depthWriteEnable;
    uint32_t depthCompareOp;
    VkBool32 depthBoundsTestEnable;
    VkBool32 stencilTestEnable;
    VkStencilOpState front;
    VkStencilOpState back;
    float minDepthBounds;
    float maxDepthBounds;
} VkPipelineDepthStencilStateCreateInfo;

typedef struct {
    VkBool32 blendEnable;
    uint32_t srcColorBlendFactor;
    uint32_t dstColorBlendFactor;
    uint32_t colorBlendOp;
    uint32_t srcAlphaBlendFactor;
    uint32_t dstAlphaBlendFactor;
    uint32_t alphaBlendOp;
    VkFlags colorWriteMask;
} VkPipelineColorBlendAttachmentState;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    VkBool32 logicOpEnable;
    uint32_t logicOp;
    uint32_t attachmentCount;
    const VkPipelineColorBlendAttachmentState *pAttachments;
    float blendConstants[4];
} VkPipelineColorBlendStateCreateInfo;

typedef struct {
    uint32_t sType;
    const void *pNext;
    VkFlags flags;
    uint32_t dynamicStateCount;
    const uint32_t *pDynamicStates;
} VkPipelineDynamicStateCreateInfo;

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
    const VkPipelineDepthStencilStateCreateInfo *pDepthStencilState;
    const VkPipelineColorBlendStateCreateInfo *pColorBlendState;
    const VkPipelineDynamicStateCreateInfo *pDynamicState;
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
    const void *pWaitSemaphores;
    const VkFlags *pWaitDstStageMask;
    uint32_t commandBufferCount;
    const VkCommandBuffer *pCommandBuffers;
    uint32_t signalSemaphoreCount;
    const void *pSignalSemaphores;
} VkSubmitInfo;

typedef void (VKAPI_CALL *PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (VKAPI_CALL *PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (VKAPI_CALL *PFN_vkGetDeviceProcAddr)(VkDevice, const char *);

// ---- Native state ----------------------------------------------------------------------------------

#define MAX_NATIVE_BUFS 256
#define MAX_NATIVE_SHADERS 128
#define MAX_NATIVE_PIPES 128
#define MAX_NATIVE_IMAGES 256
#define MAX_NATIVE_SAMPLERS 128
#define MAX_STORAGE_BINDINGS 16
#define MAX_GFX_SETS 4
#define MAX_SHADER_BINDINGS 32
#define MAX_DEFERRED_RP_FB 64

typedef struct {
    uint32_t id;
    VkBuffer buf;
    VkDeviceMemory mem;
    void *mapped;
    uint64_t size;
} NativeBuf;

typedef struct {
    uint32_t set;
    uint32_t binding;
    uint32_t desc_type; // VK_DESCRIPTOR_TYPE_*
} ReflectedBinding;

typedef struct {
    uint32_t id;
    VkShaderModule mod;
    ReflectedBinding bindings[MAX_SHADER_BINDINGS];
    uint32_t nbind;
} NativeShader;

typedef struct {
    uint32_t id;
    VkPipeline pipe;
    VkRenderPass rp; // non-zero for graphics pipelines
    VkPipelineLayout layout; // non-zero for graphics pipelines
    VkDescriptorSetLayout set_layouts[MAX_GFX_SETS];
    uint32_t num_sets;
    ReflectedBinding bindings[MAX_SHADER_BINDINGS];
    uint32_t nbind;
    int is_graphics;
} NativePipe;

typedef struct {
    uint32_t id;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    uint32_t width, height, format;
    uint32_t layout;
    int is_depth;
} NativeImage;

typedef struct {
    uint32_t id;
    VkSampler sampler;
} NativeSampler;

struct HostVkNative {
    void *lib;
    HostVk *decoder;

    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    int has_graphics;

    VkCommandPool cmd_pool;
    VkCommandBuffer cmd_buf;
    VkCommandBuffer gfx_cmd_buf;
    VkDescriptorPool desc_pool;
    VkDescriptorPool gfx_desc_pool;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipe_layout;
    VkDescriptorSet desc_set;

    // Batched graphics command recording state
    int gfx_cmd_recording;
    int in_render_pass;
    uint32_t active_rp_w, active_rp_h;
    VkViewport pending_vp;
    int has_pending_vp;
    VkRect2D pending_sc;
    int has_pending_sc;
    uint32_t pending_stencil_ref;
    int has_pending_stencil_ref;
    VkRenderPass deferred_rps[MAX_DEFERRED_RP_FB];
    uint32_t num_deferred_rps;
    VkFramebuffer deferred_fbs[MAX_DEFERRED_RP_FB];
    uint32_t num_deferred_fbs;
    uint32_t last_exported_img_id;
    uint32_t last_exported_res_id;

    VkPhysicalDevicePropertiesCompat props;
    VkPhysicalDeviceMemoryProperties mem_props;

    NativeBuf bufs[MAX_NATIVE_BUFS];
    NativeShader shaders[MAX_NATIVE_SHADERS];
    NativePipe pipes[MAX_NATIVE_PIPES];
    NativeImage images[MAX_NATIVE_IMAGES];
    NativeSampler samplers[MAX_NATIVE_SAMPLERS];

    // Function pointers
    PFN_vkGetInstanceProcAddr pGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr pGetDeviceProcAddr;
    VkResult (VKAPI_CALL *pCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
    void (VKAPI_CALL *pDestroyInstance)(VkInstance, const void *);
    VkResult (VKAPI_CALL *pEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
    void (VKAPI_CALL *pGetPhysicalDeviceProperties)(VkPhysicalDevice, void *);
    void (VKAPI_CALL *pGetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
    void (VKAPI_CALL *pGetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
    VkResult (VKAPI_CALL *pCreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);
    void (VKAPI_CALL *pDestroyDevice)(VkDevice, const void *);
    void (VKAPI_CALL *pGetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);

    VkResult (VKAPI_CALL *pCreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
    void (VKAPI_CALL *pDestroyBuffer)(VkDevice, VkBuffer, const void *);
    void (VKAPI_CALL *pGetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
    VkResult (VKAPI_CALL *pAllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
    void (VKAPI_CALL *pFreeMemory)(VkDevice, VkDeviceMemory, const void *);
    VkResult (VKAPI_CALL *pBindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
    VkResult (VKAPI_CALL *pMapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
    void (VKAPI_CALL *pUnmapMemory)(VkDevice, VkDeviceMemory);

    VkResult (VKAPI_CALL *pCreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
    void (VKAPI_CALL *pDestroyShaderModule)(VkDevice, VkShaderModule, const void *);
    VkResult (VKAPI_CALL *pCreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const void *, VkDescriptorSetLayout *);
    void (VKAPI_CALL *pDestroyDescriptorSetLayout)(VkDevice, VkDescriptorSetLayout, const void *);
    VkResult (VKAPI_CALL *pCreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *, VkPipelineLayout *);
    void (VKAPI_CALL *pDestroyPipelineLayout)(VkDevice, VkPipelineLayout, const void *);
    VkResult (VKAPI_CALL *pCreateComputePipelines)(VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo *, const void *, VkPipeline *);
    void (VKAPI_CALL *pDestroyPipeline)(VkDevice, VkPipeline, const void *);

    VkResult (VKAPI_CALL *pCreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo *, const void *, VkDescriptorPool *);
    void (VKAPI_CALL *pDestroyDescriptorPool)(VkDevice, VkDescriptorPool, const void *);
    VkResult (VKAPI_CALL *pAllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *);
    void (VKAPI_CALL *pUpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *);

    VkResult (VKAPI_CALL *pCreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
    void (VKAPI_CALL *pDestroyCommandPool)(VkDevice, VkCommandPool, const void *);
    VkResult (VKAPI_CALL *pAllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
    VkResult (VKAPI_CALL *pResetCommandBuffer)(VkCommandBuffer, VkFlags);
    VkResult (VKAPI_CALL *pBeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
    VkResult (VKAPI_CALL *pEndCommandBuffer)(VkCommandBuffer);
    void (VKAPI_CALL *pCmdBindPipeline)(VkCommandBuffer, uint32_t, VkPipeline);
    void (VKAPI_CALL *pCmdBindDescriptorSets)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t, const VkDescriptorSet *, uint32_t, const uint32_t *);
    void (VKAPI_CALL *pCmdPushConstants)(VkCommandBuffer, VkPipelineLayout, VkFlags, uint32_t, uint32_t, const void *);
    void (VKAPI_CALL *pCmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
    VkResult (VKAPI_CALL *pQueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
    VkResult (VKAPI_CALL *pQueueWaitIdle)(VkQueue);

    // Optional Vulkan 1.1 Graphics device function pointers
    VkResult (VKAPI_CALL *pCreateImage)(VkDevice, const VkImageCreateInfo *, const void *, VkImage *);
    void (VKAPI_CALL *pDestroyImage)(VkDevice, VkImage, const void *);
    void (VKAPI_CALL *pGetImageMemoryRequirements)(VkDevice, VkImage, VkMemoryRequirements *);
    VkResult (VKAPI_CALL *pBindImageMemory)(VkDevice, VkImage, VkDeviceMemory, VkDeviceSize);
    VkResult (VKAPI_CALL *pCreateImageView)(VkDevice, const VkImageViewCreateInfo *, const void *, VkImageView *);
    void (VKAPI_CALL *pDestroyImageView)(VkDevice, VkImageView, const void *);
    VkResult (VKAPI_CALL *pCreateSampler)(VkDevice, const VkSamplerCreateInfo *, const void *, VkSampler *);
    void (VKAPI_CALL *pDestroySampler)(VkDevice, VkSampler, const void *);
    VkResult (VKAPI_CALL *pCreateRenderPass)(VkDevice, const VkRenderPassCreateInfo *, const void *, VkRenderPass *);
    void (VKAPI_CALL *pDestroyRenderPass)(VkDevice, VkRenderPass, const void *);
    VkResult (VKAPI_CALL *pCreateFramebuffer)(VkDevice, const VkFramebufferCreateInfo *, const void *, VkFramebuffer *);
    void (VKAPI_CALL *pDestroyFramebuffer)(VkDevice, VkFramebuffer, const void *);
    VkResult (VKAPI_CALL *pCreateGraphicsPipelines)(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo *, const void *, VkPipeline *);
    VkResult (VKAPI_CALL *pResetDescriptorPool)(VkDevice, VkDescriptorPool, VkFlags);
    void (VKAPI_CALL *pCmdBeginRenderPass)(VkCommandBuffer, const VkRenderPassBeginInfo *, uint32_t);
    void (VKAPI_CALL *pCmdEndRenderPass)(VkCommandBuffer);
    void (VKAPI_CALL *pCmdBindVertexBuffers)(VkCommandBuffer, uint32_t, uint32_t, const VkBuffer *, const VkDeviceSize *);
    void (VKAPI_CALL *pCmdBindIndexBuffer)(VkCommandBuffer, VkBuffer, VkDeviceSize, uint32_t);
    void (VKAPI_CALL *pCmdSetViewport)(VkCommandBuffer, uint32_t, uint32_t, const VkViewport *);
    void (VKAPI_CALL *pCmdSetScissor)(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D *);
    void (VKAPI_CALL *pCmdSetStencilReference)(VkCommandBuffer, uint32_t, uint32_t);
    void (VKAPI_CALL *pCmdDraw)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, uint32_t);
    void (VKAPI_CALL *pCmdDrawIndexed)(VkCommandBuffer, uint32_t, uint32_t, uint32_t, int32_t, uint32_t);
    void (VKAPI_CALL *pCmdCopyBufferToImage)(VkCommandBuffer, VkBuffer, VkImage, uint32_t, uint32_t, const VkBufferImageCopy *);
    void (VKAPI_CALL *pCmdCopyImageToBuffer)(VkCommandBuffer, VkImage, uint32_t, VkBuffer, uint32_t, const VkBufferImageCopy *);
    void (VKAPI_CALL *pCmdBlitImage)(VkCommandBuffer, VkImage, uint32_t, VkImage, uint32_t, uint32_t, const VkImageBlit *, uint32_t);
    void (VKAPI_CALL *pCmdResolveImage)(VkCommandBuffer, VkImage, uint32_t, VkImage, uint32_t, uint32_t, const VkImageResolve *);
    void (VKAPI_CALL *pCmdPipelineBarrier)(VkCommandBuffer, VkFlags, VkFlags, VkFlags, uint32_t, const void *, uint32_t, const void *, uint32_t, const VkImageMemoryBarrier *);
};

static void *vk_dlopen_any(void) {
#if defined(_WIN32)
    return (void *)LoadLibraryA("vulkan-1.dll");
#else
    static const char *const candidates[] = {
#if defined(__APPLE__)
        "libMoltenVK.dylib",
        "/opt/homebrew/lib/libMoltenVK.dylib",
        "/usr/local/lib/libMoltenVK.dylib",
        "libvulkan.1.dylib",
        "/opt/homebrew/lib/libvulkan.1.dylib",
        "/usr/local/lib/libvulkan.1.dylib",
#else
        "libvulkan.so.1",
        "libvulkan.so",
#endif
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        void *h = dlopen(candidates[i], RTLD_LAZY | RTLD_LOCAL);
        if (h) return h;
    }
    return NULL;
#endif
}

static void *vk_dlsym(void *lib, const char *name) {
#if defined(_WIN32)
    return (void *)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

static void vk_dlclose(void *lib) {
    if (!lib) return;
#if defined(_WIN32)
    FreeLibrary((HMODULE)lib);
#else
    dlclose(lib);
#endif
}

static int find_memory_type(const HostVkNative *n, uint32_t type_bits, VkFlags required) {
    for (uint32_t i = 0; i < n->mem_props.memoryTypeCount && i < 32; ++i) {
        if ((type_bits & (1u << i)) && (n->mem_props.memoryTypes[i].propertyFlags & required) == required)
            return (int)i;
    }
    return -1;
}

static NativeBuf *find_buf(HostVkNative *n, uint32_t id) {
    for (size_t i = 0; i < MAX_NATIVE_BUFS; ++i)
        if (n->bufs[i].id == id && n->bufs[i].buf) return &n->bufs[i];
    return NULL;
}

static NativeShader *find_shader(HostVkNative *n, uint32_t id) {
    for (size_t i = 0; i < MAX_NATIVE_SHADERS; ++i)
        if (n->shaders[i].id == id && n->shaders[i].mod) return &n->shaders[i];
    return NULL;
}

static NativePipe *find_pipe(HostVkNative *n, uint32_t id) {
    for (size_t i = 0; i < MAX_NATIVE_PIPES; ++i)
        if (n->pipes[i].id == id && n->pipes[i].pipe) return &n->pipes[i];
    return NULL;
}

static NativeImage *find_image(HostVkNative *n, uint32_t id) {
    for (size_t i = 0; i < MAX_NATIVE_IMAGES; ++i)
        if (n->images[i].id == id && n->images[i].img) return &n->images[i];
    return NULL;
}

static NativeSampler *find_sampler(HostVkNative *n, uint32_t id) {
    for (size_t i = 0; i < MAX_NATIVE_SAMPLERS; ++i)
        if (n->samplers[i].id == id && n->samplers[i].sampler) return &n->samplers[i];
    return NULL;
}

static int is_depth_format(uint32_t fmt) {
    return fmt >= 124u && fmt <= 130u;
}

// Lightweight SPIR-V 1.0+ descriptor reflector: extracts (set, binding, VkDescriptorType)
// from OpDecorate + OpTypePointer + OpVariable so native Vulkan pipeline layouts match any shader.
static void spv_reflect_bindings(const uint32_t *words, uint32_t nwords, NativeShader *out) {
    out->nbind = 0;
    if (!words || nwords < 5 || words[0] != 0x07230203u) return;
    uint32_t bound = words[3];
    if (bound == 0 || bound > 4096) return;
    uint32_t *set_of = calloc(bound, sizeof(uint32_t));
    uint32_t *bind_of = calloc(bound, sizeof(uint32_t));
    uint8_t *has_bind = calloc(bound, sizeof(uint8_t));
    uint32_t *ptr_elem = calloc(bound, sizeof(uint32_t));
    uint8_t *type_kind = calloc(bound, sizeof(uint8_t)); // 1=image, 2=sampler, 3=sampled_image, 4=buffer_block
    if (!set_of || !bind_of || !has_bind || !ptr_elem || !type_kind) {
        free(set_of); free(bind_of); free(has_bind); free(ptr_elem); free(type_kind);
        return;
    }
    uint32_t i = 5;
    while (i < nwords) {
        uint32_t wc = words[i] >> 16;
        uint32_t op = words[i] & 0xFFFFu;
        if (wc == 0 || i + wc > nwords) break;
        if (op == 71 && wc >= 4) { // OpDecorate target dec [val]
            uint32_t tgt = words[i + 1], dec = words[i + 2];
            if (tgt < bound) {
                if (dec == 34) set_of[tgt] = words[i + 3]; // DescriptorSet
                else if (dec == 33) { bind_of[tgt] = words[i + 3]; has_bind[tgt] = 1; } // Binding
                else if (dec == 3) type_kind[tgt] = 4; // BufferBlock (SSBO in SPIR-V 1.0)
            }
        } else if (op == 25 && wc >= 2 && words[i + 1] < bound) { // OpTypeImage
            type_kind[words[i + 1]] = 1;
        } else if (op == 26 && wc >= 2 && words[i + 1] < bound) { // OpTypeSampler
            type_kind[words[i + 1]] = 2;
        } else if (op == 27 && wc >= 2 && words[i + 1] < bound) { // OpTypeSampledImage
            type_kind[words[i + 1]] = 3;
        } else if (op == 28 && wc >= 3 && words[i + 1] < bound && words[i + 2] < bound) { // OpTypeArray
            type_kind[words[i + 1]] = type_kind[words[i + 2]];
        } else if (op == 32 && wc >= 4 && words[i + 1] < bound) { // OpTypePointer id sc elem
            ptr_elem[words[i + 1]] = words[i + 3];
        }
        i += wc;
    }
    i = 5;
    while (i < nwords && out->nbind < MAX_SHADER_BINDINGS) {
        uint32_t wc = words[i] >> 16;
        uint32_t op = words[i] & 0xFFFFu;
        if (wc == 0 || i + wc > nwords) break;
        if (op == 59 && wc >= 4) { // OpVariable result_type id storage_class
            uint32_t rty = words[i + 1], id = words[i + 2], sc = words[i + 3];
            if (id < bound && has_bind[id] && set_of[id] < MAX_GFX_SETS) {
                uint32_t elem = (rty < bound && ptr_elem[rty] < bound) ? ptr_elem[rty] : 0;
                uint8_t tk = elem < bound ? type_kind[elem] : 0;
                uint32_t dtype = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                if (sc == 0) { // UniformConstant
                    if (tk == 3) dtype = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    else if (tk == 2) dtype = VK_DESCRIPTOR_TYPE_SAMPLER;
                    else dtype = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
                } else if (sc == 12 || tk == 4) { // StorageBuffer or BufferBlock
                    dtype = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                } else if (sc == 2) { // Uniform
                    dtype = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                } else {
                    i += wc;
                    continue;
                }
                out->bindings[out->nbind++] = (ReflectedBinding){
                    .set = set_of[id],
                    .binding = bind_of[id],
                    .desc_type = dtype,
                };
            }
        }
        i += wc;
    }
    free(set_of); free(bind_of); free(has_bind); free(ptr_elem); free(type_kind);
}

// ---- HostVkApi callbacks ---------------------------------------------------------------------------

static void native_get_device_info(void *ctx, VkWireDeviceInfo *out) {
    HostVkNative *n = ctx;
    memset(out, 0, sizeof(*out));
    out->api_version = n->props.apiVersion ? n->props.apiVersion : ((1u << 22) | (1u << 12));
    out->vendor_id = n->props.vendorID;
    out->device_id = n->props.deviceID;
    out->device_type = n->props.deviceType;
    out->max_workgroup_count[0] = 65535;
    out->max_workgroup_count[1] = 65535;
    out->max_workgroup_count[2] = 65535;
    out->max_workgroup_size[0] = 1024;
    out->max_workgroup_size[1] = 1024;
    out->max_workgroup_size[2] = 64;
    out->max_workgroup_invocations = 1024;
    out->max_push_constant_size = 256;
    uint64_t heap_size = 256ull * 1024ull * 1024ull;
    if (n->mem_props.memoryHeapCount > 0 && n->mem_props.memoryHeaps[0].size > 0)
        heap_size = n->mem_props.memoryHeaps[0].size;
    out->memory_heap_size = heap_size;
    memcpy(out->device_name, n->props.deviceName, sizeof(out->device_name) - 1);
    out->device_name[sizeof(out->device_name) - 1] = '\0';
}

static int native_create_buffer(void *ctx, uint32_t buf_id, uint64_t size, uint32_t usage) {
    HostVkNative *n = ctx;
    if (size == 0) size = 4;
    NativeBuf *slot = NULL;
    for (size_t i = 0; i < MAX_NATIVE_BUFS; ++i) {
        if (!n->bufs[i].buf) { slot = &n->bufs[i]; break; }
    }
    if (!slot) return -LINUX_ENOMEM;

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = 0;
    if (n->pCreateBuffer(n->device, &bci, NULL, &buf) != VK_SUCCESS) return -LINUX_EIO;

    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    n->pGetBufferMemoryRequirements(n->device, buf, &req);

    int mem_idx = find_memory_type(n, req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mem_idx < 0) mem_idx = find_memory_type(n, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (mem_idx < 0) {
        n->pDestroyBuffer(n->device, buf, NULL);
        return -LINUX_ENOMEM;
    }

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)mem_idx,
    };
    VkDeviceMemory mem = 0;
    if (n->pAllocateMemory(n->device, &mai, NULL, &mem) != VK_SUCCESS) {
        n->pDestroyBuffer(n->device, buf, NULL);
        return -LINUX_ENOMEM;
    }
    if (n->pBindBufferMemory(n->device, buf, mem, 0) != VK_SUCCESS) {
        n->pFreeMemory(n->device, mem, NULL);
        n->pDestroyBuffer(n->device, buf, NULL);
        return -LINUX_EIO;
    }
    void *mapped = NULL;
    if (n->pMapMemory(n->device, mem, 0, req.size, 0, &mapped) != VK_SUCCESS) {
        n->pFreeMemory(n->device, mem, NULL);
        n->pDestroyBuffer(n->device, buf, NULL);
        return -LINUX_EIO;
    }
    memset(mapped, 0, (size_t)size);
    slot->id = buf_id;
    slot->buf = buf;
    slot->mem = mem;
    slot->mapped = mapped;
    slot->size = size;
    return 0;
}

static void native_destroy_buffer(void *ctx, uint32_t buf_id) {
    HostVkNative *n = ctx;
    NativeBuf *b = find_buf(n, buf_id);
    if (!b) return;
    if (b->mapped) n->pUnmapMemory(n->device, b->mem);
    if (b->buf) n->pDestroyBuffer(n->device, b->buf, NULL);
    if (b->mem) n->pFreeMemory(n->device, b->mem, NULL);
    memset(b, 0, sizeof(*b));
}

static int native_write_buffer(void *ctx, uint32_t buf_id, uint64_t offset, const void *data, uint32_t len) {
    HostVkNative *n = ctx;
    NativeBuf *b = find_buf(n, buf_id);
    if (!b || !b->mapped || offset + len > b->size) return -LINUX_EINVAL;
    memcpy((uint8_t *)b->mapped + offset, data, len);
    return 0;
}

static int native_read_buffer(void *ctx, uint32_t buf_id, uint64_t offset, void *out, uint32_t len) {
    HostVkNative *n = ctx;
    NativeBuf *b = find_buf(n, buf_id);
    if (!b || !b->mapped || offset + len > b->size) return -LINUX_EINVAL;
    memcpy(out, (const uint8_t *)b->mapped + offset, len);
    return 0;
}

static int native_copy_buffer(void *ctx, uint32_t src_id, uint32_t dst_id, uint64_t src_off, uint64_t dst_off,
                              uint64_t size) {
    HostVkNative *n = ctx;
    NativeBuf *s = find_buf(n, src_id);
    NativeBuf *d = find_buf(n, dst_id);
    if (!s || !d || !s->mapped || !d->mapped || src_off + size > s->size || dst_off + size > d->size)
        return -LINUX_EINVAL;
    memmove((uint8_t *)d->mapped + dst_off, (const uint8_t *)s->mapped + src_off, (size_t)size);
    return 0;
}

static int native_create_shader(void *ctx, uint32_t shader_id, const uint32_t *spirv, uint32_t code_bytes) {
    HostVkNative *n = ctx;
    NativeShader *slot = NULL;
    for (size_t i = 0; i < MAX_NATIVE_SHADERS; ++i) {
        if (!n->shaders[i].mod) { slot = &n->shaders[i]; break; }
    }
    if (!slot) return -LINUX_ENOMEM;
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = code_bytes,
        .pCode = spirv,
    };
    VkShaderModule mod = 0;
    if (n->pCreateShaderModule(n->device, &ci, NULL, &mod) != VK_SUCCESS) return -LINUX_EINVAL;
    slot->id = shader_id;
    slot->mod = mod;
    spv_reflect_bindings(spirv, code_bytes / 4u, slot);
    return 0;
}

static void native_destroy_shader(void *ctx, uint32_t shader_id) {
    HostVkNative *n = ctx;
    NativeShader *s = find_shader(n, shader_id);
    if (!s) return;
    n->pDestroyShaderModule(n->device, s->mod, NULL);
    memset(s, 0, sizeof(*s));
}

static int native_create_compute_pipeline(void *ctx, uint32_t pipe_id, uint32_t shader_id, const char *entry) {
    HostVkNative *n = ctx;
    NativeShader *s = find_shader(n, shader_id);
    if (!s) return -LINUX_EINVAL;
    NativePipe *slot = NULL;
    for (size_t i = 0; i < MAX_NATIVE_PIPES; ++i) {
        if (!n->pipes[i].pipe) { slot = &n->pipes[i]; break; }
    }
    if (!slot) return -LINUX_ENOMEM;

    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = s->mod,
            .pName = (entry && entry[0]) ? entry : "main",
        },
        .layout = n->pipe_layout,
        .basePipelineIndex = -1,
    };
    VkPipeline pipe = 0;
    if (n->pCreateComputePipelines(n->device, 0, 1, &ci, NULL, &pipe) != VK_SUCCESS) return -LINUX_EIO;
    slot->id = pipe_id;
    slot->pipe = pipe;
    return 0;
}

static void native_destroy_pipeline(void *ctx, uint32_t pipe_id) {
    HostVkNative *n = ctx;
    NativePipe *p = find_pipe(n, pipe_id);
    if (!p) return;
    if (p->pipe) n->pDestroyPipeline(n->device, p->pipe, NULL);
    if (p->rp && n->pDestroyRenderPass) n->pDestroyRenderPass(n->device, p->rp, NULL);
    if (p->layout && n->pDestroyPipelineLayout) n->pDestroyPipelineLayout(n->device, p->layout, NULL);
    for (uint32_t s = 0; s < MAX_GFX_SETS; ++s) {
        if (p->set_layouts[s] && n->pDestroyDescriptorSetLayout)
            n->pDestroyDescriptorSetLayout(n->device, p->set_layouts[s], NULL);
    }
    memset(p, 0, sizeof(*p));
}

static int native_dispatch(void *ctx, uint32_t pipe_id, uint32_t gx, uint32_t gy, uint32_t gz,
                           const VkWireBinding *bindings, uint32_t nbind, const void *push, uint32_t push_len) {
    HostVkNative *n = ctx;
    NativePipe *p = find_pipe(n, pipe_id);
    if (!p) return -LINUX_EINVAL;
    if (nbind > MAX_STORAGE_BINDINGS) nbind = MAX_STORAGE_BINDINGS;

    VkDescriptorBufferInfo dbis[MAX_STORAGE_BINDINGS];
    VkWriteDescriptorSet writes[MAX_STORAGE_BINDINGS];
    uint32_t nw = 0;
    for (uint32_t i = 0; i < nbind; ++i) {
        NativeBuf *b = find_buf(n, bindings[i].buf_id);
        if (!b) continue;
        dbis[nw] = (VkDescriptorBufferInfo){
            .buffer = b->buf,
            .offset = bindings[i].offset,
            .range = bindings[i].range ? bindings[i].range : (b->size - bindings[i].offset),
        };
        writes[nw] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = n->desc_set,
            .dstBinding = bindings[i].binding,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &dbis[nw],
        };
        nw++;
    }
    if (nw > 0) n->pUpdateDescriptorSets(n->device, nw, writes, 0, NULL);

    n->pResetCommandBuffer(n->cmd_buf, 0);
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (n->pBeginCommandBuffer(n->cmd_buf, &bi) != VK_SUCCESS) return -LINUX_EIO;
    n->pCmdBindPipeline(n->cmd_buf, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
    if (nw > 0)
        n->pCmdBindDescriptorSets(n->cmd_buf, VK_PIPELINE_BIND_POINT_COMPUTE, n->pipe_layout, 0, 1, &n->desc_set, 0, NULL);
    if (push && push_len > 0) {
        uint32_t plen = push_len > 256 ? 256 : push_len;
        n->pCmdPushConstants(n->cmd_buf, n->pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, plen, push);
    }
    n->pCmdDispatch(n->cmd_buf, gx, gy, gz);
    if (n->pEndCommandBuffer(n->cmd_buf) != VK_SUCCESS) return -LINUX_EIO;

    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &n->cmd_buf,
    };
    if (n->pQueueSubmit(n->queue, 1, &si, 0) != VK_SUCCESS) return -LINUX_EIO;
    if (n->pQueueWaitIdle(n->queue) != VK_SUCCESS) return -LINUX_EIO;
    return 0;
}

// ---- Batched Vulkan 1.1 Graphics helpers & callbacks -----------------------------------------------

static int gfx_ensure_cmd(HostVkNative *n) {
    if (!n->has_graphics || !n->gfx_cmd_buf) return -LINUX_ENODEV;
    if (n->gfx_cmd_recording) return 0;
    n->pResetCommandBuffer(n->gfx_cmd_buf, 0);
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (n->pBeginCommandBuffer(n->gfx_cmd_buf, &bi) != VK_SUCCESS) return -LINUX_EIO;
    n->gfx_cmd_recording = 1;
    return 0;
}

static void gfx_end_rp_if_active(HostVkNative *n) {
    if (n->in_render_pass && n->gfx_cmd_recording && n->pCmdEndRenderPass) {
        n->pCmdEndRenderPass(n->gfx_cmd_buf);
    }
    n->in_render_pass = 0;
    n->has_pending_vp = 0;
    n->has_pending_sc = 0;
}

static int gfx_flush(HostVkNative *n) {
    if (!n->gfx_cmd_recording) return 0;
    gfx_end_rp_if_active(n);
    if (n->pEndCommandBuffer(n->gfx_cmd_buf) != VK_SUCCESS) {
        n->gfx_cmd_recording = 0;
        return -LINUX_EIO;
    }
    n->gfx_cmd_recording = 0;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &n->gfx_cmd_buf,
    };
    if (n->pQueueSubmit(n->queue, 1, &si, 0) != VK_SUCCESS) return -LINUX_EIO;
    if (n->pQueueWaitIdle(n->queue) != VK_SUCCESS) return -LINUX_EIO;
    for (uint32_t i = 0; i < n->num_deferred_fbs; ++i)
        if (n->deferred_fbs[i] && n->pDestroyFramebuffer) n->pDestroyFramebuffer(n->device, n->deferred_fbs[i], NULL);
    n->num_deferred_fbs = 0;
    for (uint32_t i = 0; i < n->num_deferred_rps; ++i)
        if (n->deferred_rps[i] && n->pDestroyRenderPass) n->pDestroyRenderPass(n->device, n->deferred_rps[i], NULL);
    n->num_deferred_rps = 0;
    if (n->gfx_desc_pool && n->pResetDescriptorPool) n->pResetDescriptorPool(n->device, n->gfx_desc_pool, 0);
    return 0;
}

static void gfx_transition_image(HostVkNative *n, NativeImage *img, uint32_t new_layout) {
    if (!img || img->layout == new_layout || !n->pCmdPipelineBarrier) return;
    VkImageMemoryBarrier bar = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = (new_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
            ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = img->layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img->img,
        .subresourceRange = {
            .aspectMask = img->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .levelCount = 1,
            .layerCount = 1,
        },
    };
    VkFlags src_stage = (img->layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkFlags dst_stage = (new_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
        ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    n->pCmdPipelineBarrier(n->gfx_cmd_buf, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &bar);
    img->layout = new_layout;
}

static int native_create_image(void *ctx, uint32_t img_id, uint32_t width, uint32_t height, uint32_t vk_format, uint32_t usage) {
    HostVkNative *n = ctx;
    if (!n->has_graphics) return -LINUX_ENODEV;
    NativeImage *slot = NULL;
    for (size_t i = 0; i < MAX_NATIVE_IMAGES; ++i) {
        if (!n->images[i].img) { slot = &n->images[i]; break; }
    }
    if (!slot) return -LINUX_ENOMEM;
    uint32_t fmt = vk_format ? vk_format : 37u;
    int depth = is_depth_format(fmt);
    uint32_t samples = ((usage >> 28) & 0xFu) > 1u ? 4u : 1u;
    int is_cube = ((usage >> 26) & 1u) && samples == 1u;
    uint32_t array_layers = is_cube ? 6u : (samples > 1u ? 1u : (((usage >> 12) & 0xFFu) + 1u));
    uint32_t mip_levels = samples > 1u ? 1u : (((usage >> 20) & 0xFu) + 1u);
    VkFlags full_usage = (usage & 0x0FFFu) | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = is_cube ? 0x10u : 0u, // VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = { width ? width : 1u, height ? height : 1u, 1u },
        .mipLevels = mip_levels,
        .arrayLayers = array_layers,
        .samples = samples,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = full_usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = 0;
    if (n->pCreateImage(n->device, &ici, NULL, &img) != VK_SUCCESS) return -LINUX_EIO;
    VkMemoryRequirements req;
    memset(&req, 0, sizeof(req));
    n->pGetImageMemoryRequirements(n->device, img, &req);
    int mem_idx = find_memory_type(n, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_idx < 0) mem_idx = find_memory_type(n, req.memoryTypeBits, 0);
    if (mem_idx < 0) { n->pDestroyImage(n->device, img, NULL); return -LINUX_ENOMEM; }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = (uint32_t)mem_idx,
    };
    VkDeviceMemory mem = 0;
    if (n->pAllocateMemory(n->device, &mai, NULL, &mem) != VK_SUCCESS) {
        n->pDestroyImage(n->device, img, NULL);
        return -LINUX_ENOMEM;
    }
    if (n->pBindImageMemory(n->device, img, mem, 0) != VK_SUCCESS) {
        n->pFreeMemory(n->device, mem, NULL);
        n->pDestroyImage(n->device, img, NULL);
        return -LINUX_EIO;
    }
    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img,
        .viewType = is_cube ? 3u : (array_layers > 1u ? 5u : VK_IMAGE_VIEW_TYPE_2D), // CUBE=3, 2D_ARRAY=5
        .format = fmt,
        .subresourceRange = {
            .aspectMask = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .levelCount = mip_levels,
            .layerCount = array_layers,
        },
    };
    VkImageView view = 0;
    if (n->pCreateImageView(n->device, &ivci, NULL, &view) != VK_SUCCESS) {
        n->pFreeMemory(n->device, mem, NULL);
        n->pDestroyImage(n->device, img, NULL);
        return -LINUX_EIO;
    }
    slot->id = img_id;
    slot->img = img;
    slot->mem = mem;
    slot->view = view;
    slot->width = width ? width : 1u;
    slot->height = height ? height : 1u;
    slot->format = fmt;
    slot->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    slot->is_depth = depth;
    return 0;
}

static void native_destroy_image(void *ctx, uint32_t img_id) {
    HostVkNative *n = ctx;
    NativeImage *im = find_image(n, img_id);
    if (!im) return;
    gfx_flush(n);
    if (im->view && n->pDestroyImageView) n->pDestroyImageView(n->device, im->view, NULL);
    if (im->img && n->pDestroyImage) n->pDestroyImage(n->device, im->img, NULL);
    if (im->mem && n->pFreeMemory) n->pFreeMemory(n->device, im->mem, NULL);
    memset(im, 0, sizeof(*im));
}

static int native_create_sampler(void *ctx, uint32_t samp_id, uint32_t mag, uint32_t min, uint32_t addr_u, uint32_t addr_v) {
    HostVkNative *n = ctx;
    if (!n->has_graphics) return -LINUX_ENODEV;
    NativeSampler *slot = NULL;
    for (size_t i = 0; i < MAX_NATIVE_SAMPLERS; ++i) {
        if (!n->samplers[i].sampler) { slot = &n->samplers[i]; break; }
    }
    if (!slot) return -LINUX_ENOMEM;
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = mag,
        .minFilter = min,
        .mipmapMode = min,
        .addressModeU = addr_u,
        .addressModeV = addr_v,
        .addressModeW = addr_u,
        .maxAnisotropy = 1.0f,
    };
    VkSampler samp = 0;
    if (n->pCreateSampler(n->device, &sci, NULL, &samp) != VK_SUCCESS) return -LINUX_EIO;
    slot->id = samp_id;
    slot->sampler = samp;
    return 0;
}

static void native_destroy_sampler(void *ctx, uint32_t samp_id) {
    HostVkNative *n = ctx;
    NativeSampler *s = find_sampler(n, samp_id);
    if (!s) return;
    gfx_flush(n);
    if (s->sampler && n->pDestroySampler) n->pDestroySampler(n->device, s->sampler, NULL);
    memset(s, 0, sizeof(*s));
}

static int native_copy_buffer_to_image(void *ctx, uint32_t buf_id, uint32_t img_id, uint32_t width, uint32_t height,
                                       uint32_t bytes_per_row, uint32_t dst_x, uint32_t dst_y, uint32_t dst_z,
                                       uint32_t mip_level) {
    HostVkNative *n = ctx;
    NativeBuf *b = find_buf(n, buf_id);
    NativeImage *im = find_image(n, img_id);
    if (!b || !im) return -LINUX_EINVAL;
    if (gfx_ensure_cmd(n) != 0) return -LINUX_EIO;
    gfx_end_rp_if_active(n);
    gfx_transition_image(n, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy reg = {
        .bufferOffset = 0,
        .bufferRowLength = bytes_per_row ? (bytes_per_row / 4u) : 0u,
        .bufferImageHeight = 0,
        .imageSubresource = {
            .aspectMask = im->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
            .mipLevel = mip_level,
            .baseArrayLayer = dst_z,
            .layerCount = 1,
        },
        .imageOffset = { (int32_t)dst_x, (int32_t)dst_y, 0 },
        .imageExtent = { width ? width : im->width, height ? height : im->height, 1u },
    };
    n->pCmdCopyBufferToImage(n->gfx_cmd_buf, b->buf, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
    gfx_transition_image(n, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 0;
}

static int native_copy_image_to_buffer(void *ctx, uint32_t img_id, uint32_t buf_id, uint32_t x, uint32_t y,
                                       uint32_t width, uint32_t height, uint32_t bytes_per_row, uint32_t dst_off) {
    HostVkNative *n = ctx;
    NativeImage *im = find_image(n, img_id);
    NativeBuf *b = find_buf(n, buf_id);
    if (!im || !b || !n->pCmdCopyImageToBuffer) return -LINUX_EINVAL;
    if (gfx_ensure_cmd(n) != 0) return -LINUX_EIO;
    gfx_end_rp_if_active(n);
    gfx_transition_image(n, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    uint32_t ox = x < im->width ? x : im->width;
    uint32_t oy = y < im->height ? y : im->height;
    uint32_t w = width && ox + width <= im->width ? width : (im->width - ox);
    uint32_t h = height && oy + height <= im->height ? height : (im->height - oy);
    if (w > 0 && h > 0) {
        VkBufferImageCopy reg = {
            .bufferOffset = dst_off,
            .bufferRowLength = bytes_per_row ? (bytes_per_row / 4u) : 0u,
            .bufferImageHeight = 0,
            .imageSubresource = {
                .aspectMask = im->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT,
                .mipLevel = 0,
                .layerCount = 1,
            },
            .imageOffset = { (int32_t)ox, (int32_t)oy, 0 },
            .imageExtent = { w, h, 1u },
        };
        n->pCmdCopyImageToBuffer(n->gfx_cmd_buf, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b->buf, 1, &reg);
    }
    gfx_transition_image(n, im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return gfx_flush(n) == 0 ? 0 : -LINUX_EIO;
}

static int native_create_graphics_pipeline(void *ctx, const VkWireGraphicsPipelineDesc *desc) {
    HostVkNative *n = ctx;
    if (!n->has_graphics || !desc) return -LINUX_ENODEV;
    NativeShader *vs = find_shader(n, desc->vs_shader_id);
    NativeShader *fs = find_shader(n, desc->fs_shader_id);
    if (!vs || !fs) return -LINUX_EINVAL;
    NativePipe *slot = NULL;
    for (size_t i = 0; i < MAX_NATIVE_PIPES; ++i) {
        if (!n->pipes[i].pipe) { slot = &n->pipes[i]; break; }
    }
    if (!slot) return -LINUX_ENOMEM;
    memset(slot, 0, sizeof(*slot));

    // Merge reflected descriptor bindings from VS + FS into exact VkDescriptorSetLayouts.
    uint32_t max_set = 0;
    int has_any_bind = 0;
    for (int s = 0; s < 2; ++s) {
        const NativeShader *sh = s == 0 ? vs : fs;
        for (uint32_t i = 0; i < sh->nbind; ++i) {
            ReflectedBinding rb = sh->bindings[i];
            int dup = 0;
            for (uint32_t j = 0; j < slot->nbind; ++j) {
                if (slot->bindings[j].set == rb.set && slot->bindings[j].binding == rb.binding) { dup = 1; break; }
            }
            if (!dup && slot->nbind < MAX_SHADER_BINDINGS) {
                slot->bindings[slot->nbind++] = rb;
                if (rb.set > max_set) max_set = rb.set;
                has_any_bind = 1;
            }
        }
    }
    slot->num_sets = has_any_bind ? (max_set + 1u) : 0u;
    for (uint32_t s = 0; s < slot->num_sets && s < MAX_GFX_SETS; ++s) {
        VkDescriptorSetLayoutBinding dbs[MAX_SHADER_BINDINGS];
        uint32_t cnt = 0;
        for (uint32_t i = 0; i < slot->nbind; ++i) {
            if (slot->bindings[i].set != s) continue;
            dbs[cnt++] = (VkDescriptorSetLayoutBinding){
                .binding = slot->bindings[i].binding,
                .descriptorType = slot->bindings[i].desc_type,
                .descriptorCount = 1,
                .stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS,
            };
        }
        VkDescriptorSetLayoutCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = cnt,
            .pBindings = cnt ? dbs : NULL,
        };
        if (n->pCreateDescriptorSetLayout(n->device, &dci, NULL, &slot->set_layouts[s]) != VK_SUCCESS) goto fail_pipe;
    }
    VkPushConstantRange pcr = { .stageFlags = VK_SHADER_STAGE_ALL_GRAPHICS, .offset = 0, .size = 256 };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = slot->num_sets,
        .pSetLayouts = slot->num_sets ? slot->set_layouts : NULL,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (n->pCreatePipelineLayout(n->device, &plci, NULL, &slot->layout) != VK_SUCCESS) goto fail_pipe;

    // Build compatible VkRenderPass for pipeline creation (1..4 MRT color attachments + optional depth/stencil).
    uint32_t c_cnt = desc->color_count ? desc->color_count : 1u;
    if (c_cnt > VK_MAX_COLOR_ATTACHMENTS) c_cnt = VK_MAX_COLOR_ATTACHMENTS;
    VkAttachmentDescription atts[VK_MAX_COLOR_ATTACHMENTS + 1];
    VkAttachmentReference crefs[VK_MAX_COLOR_ATTACHMENTS];
    memset(atts, 0, sizeof(atts));
    for (uint32_t c = 0; c < c_cnt; ++c) {
        uint32_t fmt = (desc->color_count && desc->color_formats[c]) ? desc->color_formats[c]
                                                                      : (desc->color_format ? desc->color_format : 37u);
        atts[c] = (VkAttachmentDescription){
            .format = fmt,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        crefs[c] = (VkAttachmentReference){ .attachment = c, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    }
    uint32_t total_atts = c_cnt;
    VkAttachmentReference dref = { .attachment = c_cnt, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    if (desc->depth_format) {
        atts[total_atts++] = (VkAttachmentDescription){
            .format = desc->depth_format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        };
    }
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = c_cnt,
        .pColorAttachments = crefs,
        .pDepthStencilAttachment = desc->depth_format ? &dref : NULL,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = total_atts,
        .pAttachments = atts,
        .subpassCount = 1,
        .pSubpasses = &subpass,
    };
    if (n->pCreateRenderPass(n->device, &rpci, NULL, &slot->rp) != VK_SUCCESS) goto fail_pipe;

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs->mod, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs->mod, .pName = "main" },
    };
    VkVertexInputBindingDescription vbs[8];
    VkVertexInputAttributeDescription vas[16];
    uint32_t nvb = desc->num_vbindings > 8 ? 8 : desc->num_vbindings;
    uint32_t nva = desc->num_vattribs > 16 ? 16 : desc->num_vattribs;
    for (uint32_t i = 0; i < nvb; ++i)
        vbs[i] = (VkVertexInputBindingDescription){ desc->vbindings[i].binding, desc->vbindings[i].stride, desc->vbindings[i].input_rate };
    for (uint32_t i = 0; i < nva; ++i)
        vas[i] = (VkVertexInputAttributeDescription){ desc->vattribs[i].location, desc->vattribs[i].binding, desc->vattribs[i].format, desc->vattribs[i].offset };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = nvb,
        .pVertexBindingDescriptions = nvb ? vbs : NULL,
        .vertexAttributeDescriptionCount = nva,
        .pVertexAttributeDescriptions = nva ? vas : NULL,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = desc->topology,
    };
    VkPipelineViewportStateCreateInfo vp = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1,
        .scissorCount = 1,
    };
    VkPipelineRasterizationStateCreateInfo rs = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .cullMode = desc->cull_mode,
        .frontFace = desc->front_face,
        .depthBiasEnable = (desc->depth_bias_const != 0.0f || desc->depth_bias_slope != 0.0f) ? 1u : 0u,
        .depthBiasConstantFactor = desc->depth_bias_const,
        .depthBiasSlopeFactor = desc->depth_bias_slope,
        .lineWidth = 1.0f,
    };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = (desc->flags & 8u) ? 4u : VK_SAMPLE_COUNT_1_BIT,
    };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = (desc->flags & 2u) ? 1u : 0u,
        .depthWriteEnable = (desc->flags & 4u) ? 1u : 0u,
        .depthCompareOp = (desc->flags & 2u) ? desc->depth_compare_op : 7u, // ALWAYS
        .stencilTestEnable = desc->stencil_enable ? 1u : 0u,
        .front = {
            .failOp = desc->stencil_front.fail_op,
            .passOp = desc->stencil_front.pass_op,
            .depthFailOp = desc->stencil_front.depth_fail_op,
            .compareOp = desc->stencil_front.compare_op,
            .compareMask = desc->stencil_read_mask,
            .writeMask = desc->stencil_write_mask,
        },
        .back = {
            .failOp = desc->stencil_back.fail_op,
            .passOp = desc->stencil_back.pass_op,
            .depthFailOp = desc->stencil_back.depth_fail_op,
            .compareOp = desc->stencil_back.compare_op,
            .compareMask = desc->stencil_read_mask,
            .writeMask = desc->stencil_write_mask,
        },
        .maxDepthBounds = 1.0f,
    };
    VkPipelineColorBlendAttachmentState cb_atts[VK_MAX_COLOR_ATTACHMENTS];
    for (uint32_t c = 0; c < c_cnt; ++c) {
        if (desc->color_count) {
            const VkWireBlendState *bs = &desc->blend_states[c];
            cb_atts[c] = (VkPipelineColorBlendAttachmentState){
                .blendEnable = bs->blend_enable ? 1u : 0u,
                .srcColorBlendFactor = bs->src_color_factor,
                .dstColorBlendFactor = bs->dst_color_factor,
                .colorBlendOp = bs->color_blend_op,
                .srcAlphaBlendFactor = bs->src_alpha_factor,
                .dstAlphaBlendFactor = bs->dst_alpha_factor,
                .alphaBlendOp = bs->alpha_blend_op,
                .colorWriteMask = bs->write_mask & 0xFu,
            };
        } else {
            cb_atts[c] = (VkPipelineColorBlendAttachmentState){
                .blendEnable = (c == 0 && (desc->flags & 1u)) ? 1u : 0u,
                .srcColorBlendFactor = 6, // SRC_ALPHA
                .dstColorBlendFactor = 7, // ONE_MINUS_SRC_ALPHA
                .colorBlendOp = 0,
                .srcAlphaBlendFactor = 1, // ONE
                .dstAlphaBlendFactor = 7,
                .alphaBlendOp = 0,
                .colorWriteMask = 0xFu,
            };
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = c_cnt,
        .pAttachments = cb_atts,
    };
    static const uint32_t dyn_states[3] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    };
    VkPipelineDynamicStateCreateInfo dyn = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = 3,
        .pDynamicStates = dyn_states,
    };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2,
        .pStages = stages,
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = slot->layout,
        .renderPass = slot->rp,
        .basePipelineIndex = -1,
    };
    if (n->pCreateGraphicsPipelines(n->device, 0, 1, &gpci, NULL, &slot->pipe) != VK_SUCCESS) goto fail_pipe;
    slot->id = desc->pipe_id;
    slot->is_graphics = 1;
    return 0;

fail_pipe:
    if (slot->rp && n->pDestroyRenderPass) n->pDestroyRenderPass(n->device, slot->rp, NULL);
    if (slot->layout && n->pDestroyPipelineLayout) n->pDestroyPipelineLayout(n->device, slot->layout, NULL);
    for (uint32_t s = 0; s < MAX_GFX_SETS; ++s)
        if (slot->set_layouts[s] && n->pDestroyDescriptorSetLayout)
            n->pDestroyDescriptorSetLayout(n->device, slot->set_layouts[s], NULL);
    memset(slot, 0, sizeof(*slot));
    return -LINUX_EIO;
}

static int native_begin_render_pass(void *ctx, const VkWireRenderPassBegin *rp) {
    HostVkNative *n = ctx;
    if (!n->has_graphics || !rp) return -LINUX_ENODEV;
    if (n->num_deferred_rps >= MAX_DEFERRED_RP_FB || n->num_deferred_fbs >= MAX_DEFERRED_RP_FB) {
        if (gfx_flush(n) != 0) return -LINUX_EIO;
    }
    if (gfx_ensure_cmd(n) != 0) return -LINUX_EIO;
    gfx_end_rp_if_active(n);

    uint32_t c_cnt = rp->color_count ? rp->color_count : 1u;
    if (c_cnt > VK_MAX_COLOR_ATTACHMENTS) c_cnt = VK_MAX_COLOR_ATTACHMENTS;
    NativeImage *cimgs[VK_MAX_COLOR_ATTACHMENTS];
    memset(cimgs, 0, sizeof(cimgs));
    cimgs[0] = find_image(n, rp->color_img_id);
    if (!cimgs[0]) return -LINUX_EINVAL;
    uint32_t actual_c = 1;
    for (uint32_t c = 1; c < c_cnt; ++c) {
        NativeImage *im = find_image(n, rp->extra_color_img_ids[c - 1]);
        if (im) cimgs[actual_c++] = im;
    }
    NativeImage *dimg = rp->depth_img_id ? find_image(n, rp->depth_img_id) : NULL;

    VkAttachmentDescription atts[VK_MAX_COLOR_ATTACHMENTS + 1];
    VkAttachmentReference crefs[VK_MAX_COLOR_ATTACHMENTS];
    VkImageView views[VK_MAX_COLOR_ATTACHMENTS + 1];
    VkClearValue cvals[VK_MAX_COLOR_ATTACHMENTS + 1];
    memset(atts, 0, sizeof(atts));
    memset(cvals, 0, sizeof(cvals));
    for (uint32_t c = 0; c < actual_c; ++c) {
        int do_clear = (c == 0) ? ((rp->flags & 1u) != 0) : ((rp->color_clear_mask & (1u << c)) != 0);
        atts[c] = (VkAttachmentDescription){
            .format = cimgs[c]->format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = do_clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = do_clear ? VK_IMAGE_LAYOUT_UNDEFINED : cimgs[c]->layout,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        crefs[c] = (VkAttachmentReference){ .attachment = c, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        views[c] = cimgs[c]->view;
        if (c == 0) {
            cvals[c].float32[0] = rp->clear_r; cvals[c].float32[1] = rp->clear_g;
            cvals[c].float32[2] = rp->clear_b; cvals[c].float32[3] = rp->clear_a;
        } else {
            memcpy(cvals[c].float32, rp->extra_clear_colors[c - 1], 16);
        }
        cimgs[c]->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    uint32_t total_atts = actual_c;
    VkAttachmentReference dref = { .attachment = actual_c, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    if (dimg) {
        int d_clr = (rp->flags & 2u) != 0;
        int s_clr = (rp->flags & 4u) != 0;
        atts[total_atts] = (VkAttachmentDescription){
            .format = dimg->format,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = d_clr ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = s_clr ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = (d_clr && s_clr) ? VK_IMAGE_LAYOUT_UNDEFINED : dimg->layout,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        };
        views[total_atts] = dimg->view;
        cvals[total_atts].depthStencil.depth = rp->clear_depth;
        cvals[total_atts].depthStencil.stencil = rp->clear_stencil;
        dimg->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        total_atts++;
    }
    VkSubpassDescription subpass = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = actual_c,
        .pColorAttachments = crefs,
        .pDepthStencilAttachment = dimg ? &dref : NULL,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = total_atts,
        .pAttachments = atts,
        .subpassCount = 1,
        .pSubpasses = &subpass,
    };
    VkRenderPass vk_rp = 0;
    if (n->pCreateRenderPass(n->device, &rpci, NULL, &vk_rp) != VK_SUCCESS) return -LINUX_EIO;
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = vk_rp,
        .attachmentCount = total_atts,
        .pAttachments = views,
        .width = cimgs[0]->width,
        .height = cimgs[0]->height,
        .layers = 1,
    };
    VkFramebuffer vk_fb = 0;
    if (n->pCreateFramebuffer(n->device, &fbci, NULL, &vk_fb) != VK_SUCCESS) {
        n->pDestroyRenderPass(n->device, vk_rp, NULL);
        return -LINUX_EIO;
    }
    n->deferred_rps[n->num_deferred_rps++] = vk_rp;
    n->deferred_fbs[n->num_deferred_fbs++] = vk_fb;
    n->active_rp_w = cimgs[0]->width;
    n->active_rp_h = cimgs[0]->height;

    VkRenderPassBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = vk_rp,
        .framebuffer = vk_fb,
        .renderArea = { {0, 0}, {n->active_rp_w, n->active_rp_h} },
        .clearValueCount = total_atts,
        .pClearValues = cvals,
    };
    n->pCmdBeginRenderPass(n->gfx_cmd_buf, &bi, VK_SUBPASS_CONTENTS_INLINE);
    n->in_render_pass = 1;

    VkViewport def_vp = n->has_pending_vp ? n->pending_vp
                                          : (VkViewport){ 0.0f, 0.0f, (float)n->active_rp_w, (float)n->active_rp_h, 0.0f, 1.0f };
    VkRect2D def_sc = n->has_pending_sc ? n->pending_sc
                                        : (VkRect2D){ {0, 0}, {n->active_rp_w, n->active_rp_h} };
    n->pCmdSetViewport(n->gfx_cmd_buf, 0, 1, &def_vp);
    n->pCmdSetScissor(n->gfx_cmd_buf, 0, 1, &def_sc);
    if (n->has_pending_stencil_ref && n->pCmdSetStencilReference) {
        n->pCmdSetStencilReference(n->gfx_cmd_buf, VK_STENCIL_FRONT_AND_BACK, n->pending_stencil_ref);
    }
    return 0;
}

static void native_end_render_pass(void *ctx) {
    HostVkNative *n = ctx;
    gfx_end_rp_if_active(n);
}

static void native_set_viewport(void *ctx, float x, float y, float w, float h, float min_d, float max_d) {
    HostVkNative *n = ctx;
    n->pending_vp = (VkViewport){ x, y, w, h, min_d, max_d };
    n->has_pending_vp = 1;
    if (n->in_render_pass && n->pCmdSetViewport) n->pCmdSetViewport(n->gfx_cmd_buf, 0, 1, &n->pending_vp);
}

static void native_set_scissor(void *ctx, int32_t x, int32_t y, uint32_t w, uint32_t h) {
    HostVkNative *n = ctx;
    n->pending_sc = (VkRect2D){ {x, y}, {w, h} };
    n->has_pending_sc = 1;
    if (n->in_render_pass && n->pCmdSetScissor) n->pCmdSetScissor(n->gfx_cmd_buf, 0, 1, &n->pending_sc);
}

static void native_set_stencil_ref(void *ctx, uint32_t ref) {
    HostVkNative *n = ctx;
    n->pending_stencil_ref = ref;
    n->has_pending_stencil_ref = 1;
    if (n->in_render_pass && n->pCmdSetStencilReference)
        n->pCmdSetStencilReference(n->gfx_cmd_buf, VK_STENCIL_FRONT_AND_BACK, ref);
}

static void gfx_bind_draw_state(HostVkNative *n, NativePipe *p, const uint32_t *vbufs, uint32_t nvbuf,
                                const VkWireBinding *bindings, uint32_t nbind) {
    n->pCmdBindPipeline(n->gfx_cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe);
    if (nvbuf > 0 && vbufs && n->pCmdBindVertexBuffers) {
        VkBuffer bufs[16];
        VkDeviceSize offs[16];
        uint32_t cnt = nvbuf > 16 ? 16 : nvbuf;
        for (uint32_t i = 0; i < cnt; ++i) {
            NativeBuf *b = find_buf(n, vbufs[i * 2 + 0]);
            bufs[i] = b ? b->buf : 0;
            offs[i] = (VkDeviceSize)vbufs[i * 2 + 1];
        }
        if (bufs[0]) n->pCmdBindVertexBuffers(n->gfx_cmd_buf, 0, cnt, bufs, offs);
    }
    if (nbind == 0 || !bindings || p->num_sets == 0 || !n->gfx_desc_pool) return;
    for (uint32_t s = 0; s < p->num_sets && s < MAX_GFX_SETS; ++s) {
        if (!p->set_layouts[s]) continue;
        VkDescriptorSet ds = 0;
        VkDescriptorSetAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = n->gfx_desc_pool,
            .descriptorSetCount = 1,
            .pSetLayouts = &p->set_layouts[s],
        };
        if (n->pAllocateDescriptorSets(n->device, &ai, &ds) != VK_SUCCESS) continue;
        VkDescriptorBufferInfo dbis[VK_MAX_BINDINGS];
        VkDescriptorImageInfo diis[VK_MAX_BINDINGS];
        VkWriteDescriptorSet writes[VK_MAX_BINDINGS];
        uint32_t nw = 0;
        for (uint32_t i = 0; i < nbind && nw < VK_MAX_BINDINGS; ++i) {
            uint32_t raw_b = bindings[i].binding;
            int is_img_samp = (raw_b & 0x80000000u) != 0;
            uint32_t grp = (raw_b >> 16) & 0x7FFFu;
            uint32_t slot = raw_b & 0xFFFFu;
            if (grp != s) continue;
            // Find reflected descriptor type for (s, slot); default to UBO/CombinedImageSampler
            uint32_t dtype = is_img_samp ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            int matched = 0;
            for (uint32_t r = 0; r < p->nbind; ++r) {
                if (p->bindings[r].set == s && p->bindings[r].binding == slot) {
                    dtype = p->bindings[r].desc_type;
                    matched = 1;
                    break;
                }
            }
            if (!matched) continue;
            if (is_img_samp) {
                NativeImage *im = find_image(n, (uint32_t)bindings[i].offset);
                NativeSampler *sm = find_sampler(n, (uint32_t)bindings[i].range);
                if (!im) continue;
                diis[nw] = (VkDescriptorImageInfo){
                    .sampler = sm ? sm->sampler : 0,
                    .imageView = im->view,
                    .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                };
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = ds,
                    .dstBinding = slot,
                    .descriptorCount = 1,
                    .descriptorType = dtype,
                    .pImageInfo = &diis[nw],
                };
                nw++;
            } else {
                NativeBuf *b = find_buf(n, bindings[i].buf_id);
                if (!b) continue;
                dbis[nw] = (VkDescriptorBufferInfo){
                    .buffer = b->buf,
                    .offset = bindings[i].offset,
                    .range = bindings[i].range ? bindings[i].range : (b->size - bindings[i].offset),
                };
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = ds,
                    .dstBinding = slot,
                    .descriptorCount = 1,
                    .descriptorType = dtype,
                    .pBufferInfo = &dbis[nw],
                };
                nw++;
            }
        }
        if (nw > 0) {
            n->pUpdateDescriptorSets(n->device, nw, writes, 0, NULL);
            n->pCmdBindDescriptorSets(n->gfx_cmd_buf, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, s, 1, &ds, 0, NULL);
        }
    }
}

static int native_draw(void *ctx, uint32_t pipe_id, uint32_t vcnt, uint32_t icnt, uint32_t first_v, uint32_t first_i,
                       const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind) {
    HostVkNative *n = ctx;
    NativePipe *p = find_pipe(n, pipe_id);
    if (!p || !p->is_graphics || !n->in_render_pass) return -LINUX_EINVAL;
    gfx_bind_draw_state(n, p, vbufs, nvbuf, bindings, nbind);
    n->pCmdDraw(n->gfx_cmd_buf, vcnt, icnt ? icnt : 1u, first_v, first_i);
    return 0;
}

static int native_draw_indexed(void *ctx, uint32_t pipe_id, uint32_t idx_cnt, uint32_t icnt, uint32_t first_idx, int32_t voff,
                               uint32_t first_i, uint32_t ibuf_id, uint32_t idx_type,
                               const uint32_t *vbufs, uint32_t nvbuf, const VkWireBinding *bindings, uint32_t nbind) {
    HostVkNative *n = ctx;
    NativePipe *p = find_pipe(n, pipe_id);
    NativeBuf *ib = find_buf(n, ibuf_id);
    if (!p || !p->is_graphics || !ib || !n->in_render_pass) return -LINUX_EINVAL;
    gfx_bind_draw_state(n, p, vbufs, nvbuf, bindings, nbind);
    n->pCmdBindIndexBuffer(n->gfx_cmd_buf, ib->buf, 0, idx_type);
    n->pCmdDrawIndexed(n->gfx_cmd_buf, idx_cnt, icnt ? icnt : 1u, first_idx, voff, first_i);
    return 0;
}

static int native_export_image(void *ctx, uint32_t img_id, uint32_t gpu_res_id) {
    HostVkNative *n = ctx;
    if (!find_image(n, img_id)) return -LINUX_EINVAL;
    gfx_flush(n);
    n->last_exported_img_id = img_id;
    n->last_exported_res_id = gpu_res_id;
    return 0;
}

static int native_blit_image(void *ctx, uint32_t src_id, uint32_t dst_id,
                             int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                             int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1, uint32_t filter) {
    HostVkNative *n = ctx;
    NativeImage *s = find_image(n, src_id), *d = find_image(n, dst_id);
    if (!s || !d || !n->pCmdBlitImage) return -LINUX_EINVAL;
    if (gfx_ensure_cmd(n) != 0) return -LINUX_EIO;
    gfx_end_rp_if_active(n);
    VkImageBlit reg = {
        .srcSubresource = { .aspectMask = s->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .layerCount = 1 },
        .srcOffsets = { {sx0, sy0, 0}, {sx1, sy1, 1} },
        .dstSubresource = { .aspectMask = d->is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .layerCount = 1 },
        .dstOffsets = { {dx0, dy0, 0}, {dx1, dy1, 1} },
    };
    n->pCmdBlitImage(n->gfx_cmd_buf, s->img, s->layout, d->img, d->layout, 1, &reg, filter);
    return 0;
}

static int native_resolve_image(void *ctx, uint32_t src_id, uint32_t dst_id, uint32_t width, uint32_t height) {
    HostVkNative *n = ctx;
    NativeImage *s = find_image(n, src_id), *d = find_image(n, dst_id);
    if (!s || !d || !n->pCmdResolveImage) return -LINUX_EINVAL;
    if (gfx_ensure_cmd(n) != 0) return -LINUX_EIO;
    gfx_end_rp_if_active(n);
    VkImageResolve reg = {
        .srcSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .layerCount = 1 },
        .dstSubresource = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .layerCount = 1 },
        .extent = { width ? width : d->width, height ? height : d->height, 1u },
    };
    n->pCmdResolveImage(n->gfx_cmd_buf, s->img, s->layout, d->img, d->layout, 1, &reg);
    return 0;
}

static int32_t native_wait_idle(void *ctx) {
    HostVkNative *n = ctx;
    if (gfx_flush(n) != 0) return -4;
    return n->pQueueWaitIdle(n->queue) == VK_SUCCESS ? 0 : -4; // VK_ERROR_DEVICE_LOST
}

static void native_destroy_device_objects(HostVkNative *n) {
    if (n->device && n->pQueueWaitIdle && n->queue) {
        gfx_flush(n);
        n->pQueueWaitIdle(n->queue);
    }
    for (size_t i = 0; i < MAX_NATIVE_PIPES; ++i) {
        if (n->pipes[i].pipe && n->pDestroyPipeline) n->pDestroyPipeline(n->device, n->pipes[i].pipe, NULL);
        if (n->pipes[i].rp && n->pDestroyRenderPass) n->pDestroyRenderPass(n->device, n->pipes[i].rp, NULL);
        if (n->pipes[i].layout && n->pDestroyPipelineLayout) n->pDestroyPipelineLayout(n->device, n->pipes[i].layout, NULL);
        for (uint32_t s = 0; s < MAX_GFX_SETS; ++s) {
            if (n->pipes[i].set_layouts[s] && n->pDestroyDescriptorSetLayout)
                n->pDestroyDescriptorSetLayout(n->device, n->pipes[i].set_layouts[s], NULL);
        }
    }
    for (size_t i = 0; i < MAX_NATIVE_IMAGES; ++i) {
        if (n->images[i].view && n->pDestroyImageView) n->pDestroyImageView(n->device, n->images[i].view, NULL);
        if (n->images[i].img && n->pDestroyImage) n->pDestroyImage(n->device, n->images[i].img, NULL);
        if (n->images[i].mem && n->pFreeMemory) n->pFreeMemory(n->device, n->images[i].mem, NULL);
    }
    for (size_t i = 0; i < MAX_NATIVE_SAMPLERS; ++i) {
        if (n->samplers[i].sampler && n->pDestroySampler) n->pDestroySampler(n->device, n->samplers[i].sampler, NULL);
    }
    for (size_t i = 0; i < MAX_NATIVE_SHADERS; ++i)
        if (n->shaders[i].mod && n->pDestroyShaderModule) n->pDestroyShaderModule(n->device, n->shaders[i].mod, NULL);
    for (size_t i = 0; i < MAX_NATIVE_BUFS; ++i) {
        if (n->bufs[i].mapped && n->pUnmapMemory) n->pUnmapMemory(n->device, n->bufs[i].mem);
        if (n->bufs[i].buf && n->pDestroyBuffer) n->pDestroyBuffer(n->device, n->bufs[i].buf, NULL);
        if (n->bufs[i].mem && n->pFreeMemory) n->pFreeMemory(n->device, n->bufs[i].mem, NULL);
    }
    if (n->cmd_pool && n->pDestroyCommandPool) n->pDestroyCommandPool(n->device, n->cmd_pool, NULL);
    if (n->gfx_desc_pool && n->pDestroyDescriptorPool) n->pDestroyDescriptorPool(n->device, n->gfx_desc_pool, NULL);
    if (n->desc_pool && n->pDestroyDescriptorPool) n->pDestroyDescriptorPool(n->device, n->desc_pool, NULL);
    if (n->pipe_layout && n->pDestroyPipelineLayout) n->pDestroyPipelineLayout(n->device, n->pipe_layout, NULL);
    if (n->set_layout && n->pDestroyDescriptorSetLayout) n->pDestroyDescriptorSetLayout(n->device, n->set_layout, NULL);
    if (n->device && n->pDestroyDevice) n->pDestroyDevice(n->device, NULL);
    if (n->instance && n->pDestroyInstance) n->pDestroyInstance(n->instance, NULL);
    if (n->lib) vk_dlclose(n->lib);
}

#define LOAD_INST(field, name) do { \
    n->field = (void *)n->pGetInstanceProcAddr(n->instance, name); \
    if (!n->field) goto fail; \
} while (0)

#define LOAD_DEV(field, name) do { \
    n->field = (void *)n->pGetDeviceProcAddr(n->device, name); \
    if (!n->field) goto fail; \
} while (0)

HostVkNative *host_vk_native_new(const HostGpu *fallback) {
    void *lib = vk_dlopen_any();
    if (!lib) return NULL;

    HostVkNative *n = calloc(1, sizeof(*n));
    if (!n) { vk_dlclose(lib); return NULL; }
    n->lib = lib;
    n->pGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)vk_dlsym(lib, "vkGetInstanceProcAddr");
    if (!n->pGetInstanceProcAddr) goto fail;

    n->pCreateInstance = (void *)n->pGetInstanceProcAddr(NULL, "vkCreateInstance");
    if (!n->pCreateInstance) goto fail;

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vmia",
        .pEngineName = "vmia",
        .apiVersion = (1u << 22) | (1u << 12), // 1.1
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
#if defined(__APPLE__)
    static const char *const port_exts[] = {"VK_KHR_portability_enumeration"};
    ici.flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = port_exts;
    if (n->pCreateInstance(&ici, NULL, &n->instance) != VK_SUCCESS) {
        ici.flags = 0;
        ici.enabledExtensionCount = 0;
        ici.ppEnabledExtensionNames = NULL;
        if (n->pCreateInstance(&ici, NULL, &n->instance) != VK_SUCCESS) goto fail;
    }
#else
    if (n->pCreateInstance(&ici, NULL, &n->instance) != VK_SUCCESS) goto fail;
#endif

    LOAD_INST(pDestroyInstance, "vkDestroyInstance");
    LOAD_INST(pEnumeratePhysicalDevices, "vkEnumeratePhysicalDevices");
    LOAD_INST(pGetPhysicalDeviceProperties, "vkGetPhysicalDeviceProperties");
    LOAD_INST(pGetPhysicalDeviceMemoryProperties, "vkGetPhysicalDeviceMemoryProperties");
    LOAD_INST(pGetPhysicalDeviceQueueFamilyProperties, "vkGetPhysicalDeviceQueueFamilyProperties");
    LOAD_INST(pCreateDevice, "vkCreateDevice");
    LOAD_INST(pGetDeviceProcAddr, "vkGetDeviceProcAddr");

    uint32_t ndev = 0;
    if (n->pEnumeratePhysicalDevices(n->instance, &ndev, NULL) != VK_SUCCESS || ndev == 0) goto fail;
    VkPhysicalDevice devs[8];
    if (ndev > 8) ndev = 8;
    if (n->pEnumeratePhysicalDevices(n->instance, &ndev, devs) != VK_SUCCESS || ndev == 0) goto fail;

    int found = 0;
    // Prefer a queue family supporting BOTH Graphics + Compute; fall back to Compute-only.
    for (int pass = 0; pass < 2 && !found; ++pass) {
        VkFlags want = pass == 0 ? (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT) : VK_QUEUE_COMPUTE_BIT;
        for (uint32_t d = 0; d < ndev && !found; ++d) {
            uint32_t nqf = 0;
            n->pGetPhysicalDeviceQueueFamilyProperties(devs[d], &nqf, NULL);
            if (nqf == 0) continue;
            if (nqf > 16) nqf = 16;
            VkQueueFamilyProperties qfs[16];
            n->pGetPhysicalDeviceQueueFamilyProperties(devs[d], &nqf, qfs);
            for (uint32_t q = 0; q < nqf; ++q) {
                if ((qfs[q].queueFlags & want) == want) {
                    n->phys = devs[d];
                    n->queue_family = q;
                    n->has_graphics = (qfs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;
                    found = 1;
                    break;
                }
            }
        }
    }
    if (!found) goto fail;

    n->pGetPhysicalDeviceProperties(n->phys, &n->props);
    n->pGetPhysicalDeviceMemoryProperties(n->phys, &n->mem_props);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = n->queue_family,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
    };
    if (n->pCreateDevice(n->phys, &dci, NULL, &n->device) != VK_SUCCESS) goto fail;

    LOAD_DEV(pDestroyDevice, "vkDestroyDevice");
    LOAD_DEV(pGetDeviceQueue, "vkGetDeviceQueue");
    LOAD_DEV(pCreateBuffer, "vkCreateBuffer");
    LOAD_DEV(pDestroyBuffer, "vkDestroyBuffer");
    LOAD_DEV(pGetBufferMemoryRequirements, "vkGetBufferMemoryRequirements");
    LOAD_DEV(pAllocateMemory, "vkAllocateMemory");
    LOAD_DEV(pFreeMemory, "vkFreeMemory");
    LOAD_DEV(pBindBufferMemory, "vkBindBufferMemory");
    LOAD_DEV(pMapMemory, "vkMapMemory");
    LOAD_DEV(pUnmapMemory, "vkUnmapMemory");
    LOAD_DEV(pCreateShaderModule, "vkCreateShaderModule");
    LOAD_DEV(pDestroyShaderModule, "vkDestroyShaderModule");
    LOAD_DEV(pCreateDescriptorSetLayout, "vkCreateDescriptorSetLayout");
    LOAD_DEV(pDestroyDescriptorSetLayout, "vkDestroyDescriptorSetLayout");
    LOAD_DEV(pCreatePipelineLayout, "vkCreatePipelineLayout");
    LOAD_DEV(pDestroyPipelineLayout, "vkDestroyPipelineLayout");
    LOAD_DEV(pCreateComputePipelines, "vkCreateComputePipelines");
    LOAD_DEV(pDestroyPipeline, "vkDestroyPipeline");
    LOAD_DEV(pCreateDescriptorPool, "vkCreateDescriptorPool");
    LOAD_DEV(pDestroyDescriptorPool, "vkDestroyDescriptorPool");
    LOAD_DEV(pAllocateDescriptorSets, "vkAllocateDescriptorSets");
    LOAD_DEV(pUpdateDescriptorSets, "vkUpdateDescriptorSets");
    LOAD_DEV(pCreateCommandPool, "vkCreateCommandPool");
    LOAD_DEV(pDestroyCommandPool, "vkDestroyCommandPool");
    LOAD_DEV(pAllocateCommandBuffers, "vkAllocateCommandBuffers");
    LOAD_DEV(pResetCommandBuffer, "vkResetCommandBuffer");
    LOAD_DEV(pBeginCommandBuffer, "vkBeginCommandBuffer");
    LOAD_DEV(pEndCommandBuffer, "vkEndCommandBuffer");
    LOAD_DEV(pCmdBindPipeline, "vkCmdBindPipeline");
    LOAD_DEV(pCmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    LOAD_DEV(pCmdPushConstants, "vkCmdPushConstants");
    LOAD_DEV(pCmdDispatch, "vkCmdDispatch");
    LOAD_DEV(pQueueSubmit, "vkQueueSubmit");
    LOAD_DEV(pQueueWaitIdle, "vkQueueWaitIdle");

    // Load optional Vulkan 1.1 Graphics entrypoints (disable graphics cleanly if any is missing)
    if (n->has_graphics) {
        n->pCreateImage = (void *)n->pGetDeviceProcAddr(n->device, "vkCreateImage");
        n->pDestroyImage = (void *)n->pGetDeviceProcAddr(n->device, "vkDestroyImage");
        n->pGetImageMemoryRequirements = (void *)n->pGetDeviceProcAddr(n->device, "vkGetImageMemoryRequirements");
        n->pBindImageMemory = (void *)n->pGetDeviceProcAddr(n->device, "vkBindImageMemory");
        n->pCreateImageView = (void *)n->pGetDeviceProcAddr(n->device, "vkCreateImageView");
        n->pDestroyImageView = (void *)n->pGetDeviceProcAddr(n->device, "vkDestroyImageView");
        n->pCreateSampler = (void *)n->pGetDeviceProcAddr(n->device, "vkCreateSampler");
        n->pDestroySampler = (void *)n->pGetDeviceProcAddr(n->device, "vkDestroySampler");
        n->pCreateRenderPass = (void *)n->pGetDeviceProcAddr(n->device, "vkCreateRenderPass");
        n->pDestroyRenderPass = (void *)n->pGetDeviceProcAddr(n->device, "vkDestroyRenderPass");
        n->pCreateFramebuffer = (void *)n->pGetDeviceProcAddr(n->device, "vkCreateFramebuffer");
        n->pDestroyFramebuffer = (void *)n->pGetDeviceProcAddr(n->device, "vkDestroyFramebuffer");
        n->pCreateGraphicsPipelines = (void *)n->pGetDeviceProcAddr(n->device, "vkCreateGraphicsPipelines");
        n->pResetDescriptorPool = (void *)n->pGetDeviceProcAddr(n->device, "vkResetDescriptorPool");
        n->pCmdBeginRenderPass = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdBeginRenderPass");
        n->pCmdEndRenderPass = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdEndRenderPass");
        n->pCmdBindVertexBuffers = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdBindVertexBuffers");
        n->pCmdBindIndexBuffer = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdBindIndexBuffer");
        n->pCmdSetViewport = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdSetViewport");
        n->pCmdSetScissor = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdSetScissor");
        n->pCmdSetStencilReference = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdSetStencilReference");
        n->pCmdDraw = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdDraw");
        n->pCmdDrawIndexed = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdDrawIndexed");
        n->pCmdCopyBufferToImage = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdCopyBufferToImage");
        n->pCmdCopyImageToBuffer = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdCopyImageToBuffer");
        n->pCmdBlitImage = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdBlitImage");
        n->pCmdResolveImage = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdResolveImage");
        n->pCmdPipelineBarrier = (void *)n->pGetDeviceProcAddr(n->device, "vkCmdPipelineBarrier");
        if (!n->pCreateImage || !n->pCreateImageView || !n->pCreateRenderPass || !n->pCreateFramebuffer ||
            !n->pCreateGraphicsPipelines || !n->pCmdBeginRenderPass || !n->pCmdEndRenderPass ||
            !n->pCmdDraw || !n->pCmdDrawIndexed) {
            n->has_graphics = 0;
        }
    }

    n->pGetDeviceQueue(n->device, n->queue_family, 0, &n->queue);

    VkDescriptorSetLayoutBinding dsl_bindings[MAX_STORAGE_BINDINGS];
    for (uint32_t i = 0; i < MAX_STORAGE_BINDINGS; ++i) {
        dsl_bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = i,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1,
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        };
    }
    VkDescriptorSetLayoutCreateInfo dsl_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = MAX_STORAGE_BINDINGS,
        .pBindings = dsl_bindings,
    };
    if (n->pCreateDescriptorSetLayout(n->device, &dsl_ci, NULL, &n->set_layout) != VK_SUCCESS) goto fail;

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = 256,
    };
    VkPipelineLayoutCreateInfo pl_ci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &n->set_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &pcr,
    };
    if (n->pCreatePipelineLayout(n->device, &pl_ci, NULL, &n->pipe_layout) != VK_SUCCESS) goto fail;

    VkDescriptorPoolSize dps = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = MAX_STORAGE_BINDINGS * 2,
    };
    VkDescriptorPoolCreateInfo dp_ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
        .maxSets = 2,
        .poolSizeCount = 1,
        .pPoolSizes = &dps,
    };
    if (n->pCreateDescriptorPool(n->device, &dp_ci, NULL, &n->desc_pool) != VK_SUCCESS) goto fail;

    VkDescriptorSetAllocateInfo ds_ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = n->desc_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &n->set_layout,
    };
    if (n->pAllocateDescriptorSets(n->device, &ds_ai, &n->desc_set) != VK_SUCCESS) goto fail;

    VkCommandPoolCreateInfo cp_ci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = n->queue_family,
    };
    if (n->pCreateCommandPool(n->device, &cp_ci, NULL, &n->cmd_pool) != VK_SUCCESS) goto fail;

    VkCommandBufferAllocateInfo cb_ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = n->cmd_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    if (n->pAllocateCommandBuffers(n->device, &cb_ai, &n->cmd_buf) != VK_SUCCESS) goto fail;

    if (n->has_graphics) {
        if (n->pAllocateCommandBuffers(n->device, &cb_ai, &n->gfx_cmd_buf) != VK_SUCCESS) n->has_graphics = 0;
    }
    if (n->has_graphics) {
        VkDescriptorPoolSize gdps[5] = {
            { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 512 },
            { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256 },
            { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512 },
            { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256 },
            { VK_DESCRIPTOR_TYPE_SAMPLER, 256 },
        };
        VkDescriptorPoolCreateInfo gdp_ci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 512,
            .poolSizeCount = 5,
            .pPoolSizes = gdps,
        };
        if (n->pCreateDescriptorPool(n->device, &gdp_ci, NULL, &n->gfx_desc_pool) != VK_SUCCESS) n->has_graphics = 0;
    }

    HostVkApi api = {
        .ctx = n,
        .get_device_info = native_get_device_info,
        .create_buffer = native_create_buffer,
        .destroy_buffer = native_destroy_buffer,
        .write_buffer = native_write_buffer,
        .read_buffer = native_read_buffer,
        .copy_buffer = native_copy_buffer,
        .create_shader = native_create_shader,
        .destroy_shader = native_destroy_shader,
        .create_compute_pipeline = native_create_compute_pipeline,
        .destroy_pipeline = native_destroy_pipeline,
        .dispatch = native_dispatch,
        .wait_idle = native_wait_idle,
        .create_image = n->has_graphics ? native_create_image : NULL,
        .destroy_image = n->has_graphics ? native_destroy_image : NULL,
        .create_sampler = n->has_graphics ? native_create_sampler : NULL,
        .destroy_sampler = n->has_graphics ? native_destroy_sampler : NULL,
        .copy_buffer_to_image = n->has_graphics ? native_copy_buffer_to_image : NULL,
        .create_graphics_pipeline = n->has_graphics ? native_create_graphics_pipeline : NULL,
        .begin_render_pass = n->has_graphics ? native_begin_render_pass : NULL,
        .end_render_pass = n->has_graphics ? native_end_render_pass : NULL,
        .draw = n->has_graphics ? native_draw : NULL,
        .draw_indexed = n->has_graphics ? native_draw_indexed : NULL,
        .export_image = n->has_graphics ? native_export_image : NULL,
        .set_viewport = n->has_graphics ? native_set_viewport : NULL,
        .set_scissor = n->has_graphics ? native_set_scissor : NULL,
        .set_stencil_ref = n->has_graphics ? native_set_stencil_ref : NULL,
        .blit_image = n->has_graphics ? native_blit_image : NULL,
        .resolve_image = n->has_graphics ? native_resolve_image : NULL,
        .copy_image_to_buffer = n->has_graphics ? native_copy_image_to_buffer : NULL,
    };
    n->decoder = host_vk_new(&api, fallback);
    if (!n->decoder) goto fail;
    return n;

fail:
    native_destroy_device_objects(n);
    free(n);
    return NULL;
}

const HostGpu *host_vk_native_gpu(HostVkNative *vk) {
    return vk && vk->decoder ? host_vk_gpu(vk->decoder) : NULL;
}

void host_vk_native_free(HostVkNative *vk) {
    if (!vk) return;
    if (vk->decoder) host_vk_free(vk->decoder);
    native_destroy_device_objects(vk);
    free(vk);
}
