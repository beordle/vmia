// Dynamic native Vulkan 1.1 / MoltenVK compute backend for HostVk (HOST_GPU_CAPSET_VULKAN = 26).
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

#define VK_SUCCESS 0
#define VK_STRUCTURE_TYPE_APPLICATION_INFO 0
#define VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO 1
#define VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO 2
#define VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO 3
#define VK_STRUCTURE_TYPE_SUBMIT_INFO 4
#define VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO 5
#define VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO 12
#define VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO 16
#define VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO 18
#define VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO 29
#define VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO 30
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO 32
#define VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO 33
#define VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO 34
#define VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET 35
#define VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO 39
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO 40
#define VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO 42

#define VK_QUEUE_COMPUTE_BIT 0x00000002u
#define VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT 0x00000002u
#define VK_MEMORY_PROPERTY_HOST_COHERENT_BIT 0x00000004u
#define VK_BUFFER_USAGE_TRANSFER_SRC_BIT 0x00000001u
#define VK_BUFFER_USAGE_TRANSFER_DST_BIT 0x00000002u
#define VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT 0x00000010u
#define VK_BUFFER_USAGE_STORAGE_BUFFER_BIT 0x00000020u
#define VK_SHARING_MODE_EXCLUSIVE 0u
#define VK_SHADER_STAGE_COMPUTE_BIT 0x00000020u
#define VK_DESCRIPTOR_TYPE_STORAGE_BUFFER 7u
#define VK_PIPELINE_BIND_POINT_COMPUTE 1u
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
    uint32_t sType;
    const void *pNext;
    VkDescriptorSet dstSet;
    uint32_t dstBinding;
    uint32_t dstArrayElement;
    uint32_t descriptorCount;
    uint32_t descriptorType;
    const void *pImageInfo;
    const VkDescriptorBufferInfo *pBufferInfo;
    const void *pTexelBufferView;
} VkWriteDescriptorSet;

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
#define MAX_STORAGE_BINDINGS 16

typedef struct {
    uint32_t id;
    VkBuffer buf;
    VkDeviceMemory mem;
    void *mapped;
    uint64_t size;
} NativeBuf;

typedef struct {
    uint32_t id;
    VkShaderModule mod;
} NativeShader;

typedef struct {
    uint32_t id;
    VkPipeline pipe;
} NativePipe;

struct HostVkNative {
    void *lib;
    HostVk *decoder;

    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;

    VkCommandPool cmd_pool;
    VkCommandBuffer cmd_buf;
    VkDescriptorPool desc_pool;
    VkDescriptorSetLayout set_layout;
    VkPipelineLayout pipe_layout;
    VkDescriptorSet desc_set;

    VkPhysicalDevicePropertiesCompat props;
    VkPhysicalDeviceMemoryProperties mem_props;

    NativeBuf bufs[MAX_NATIVE_BUFS];
    NativeShader shaders[MAX_NATIVE_SHADERS];
    NativePipe pipes[MAX_NATIVE_PIPES];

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
        .usage = usage | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                 VK_BUFFER_USAGE_TRANSFER_DST_BIT,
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
    n->pDestroyPipeline(n->device, p->pipe, NULL);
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

static int32_t native_wait_idle(void *ctx) {
    HostVkNative *n = ctx;
    return n->pQueueWaitIdle(n->queue) == VK_SUCCESS ? 0 : -4; // VK_ERROR_DEVICE_LOST
}

static void native_destroy_device_objects(HostVkNative *n) {
    if (n->device && n->pQueueWaitIdle && n->queue) n->pQueueWaitIdle(n->queue);
    for (size_t i = 0; i < MAX_NATIVE_PIPES; ++i)
        if (n->pipes[i].pipe && n->pDestroyPipeline) n->pDestroyPipeline(n->device, n->pipes[i].pipe, NULL);
    for (size_t i = 0; i < MAX_NATIVE_SHADERS; ++i)
        if (n->shaders[i].mod && n->pDestroyShaderModule) n->pDestroyShaderModule(n->device, n->shaders[i].mod, NULL);
    for (size_t i = 0; i < MAX_NATIVE_BUFS; ++i) {
        if (n->bufs[i].mapped && n->pUnmapMemory) n->pUnmapMemory(n->device, n->bufs[i].mem);
        if (n->bufs[i].buf && n->pDestroyBuffer) n->pDestroyBuffer(n->device, n->bufs[i].buf, NULL);
        if (n->bufs[i].mem && n->pFreeMemory) n->pFreeMemory(n->device, n->bufs[i].mem, NULL);
    }
    if (n->cmd_pool && n->pDestroyCommandPool) n->pDestroyCommandPool(n->device, n->cmd_pool, NULL);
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
    for (uint32_t d = 0; d < ndev && !found; ++d) {
        uint32_t nqf = 0;
        n->pGetPhysicalDeviceQueueFamilyProperties(devs[d], &nqf, NULL);
        if (nqf == 0) continue;
        if (nqf > 16) nqf = 16;
        VkQueueFamilyProperties qfs[16];
        n->pGetPhysicalDeviceQueueFamilyProperties(devs[d], &nqf, qfs);
        for (uint32_t q = 0; q < nqf; ++q) {
            if (qfs[q].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                n->phys = devs[d];
                n->queue_family = q;
                found = 1;
                break;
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
