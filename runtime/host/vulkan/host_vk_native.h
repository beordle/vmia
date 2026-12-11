#ifndef ELF_RUNTIME_HOST_VULKAN_HOST_VK_NATIVE_H
#define ELF_RUNTIME_HOST_VULKAN_HOST_VK_NATIVE_H

// Dynamic native Vulkan / MoltenVK backend for HostVk (HOST_GPU_CAPSET_VULKAN = 26).
// Zero build-time dependency on the Vulkan SDK: loads libvulkan.so.1 / libMoltenVK.dylib /
// vulkan-1.dll via dlopen/LoadLibrary at runtime and wraps a fallback HostGpu (typically HostGles).

#include "core/host_gpu.h"

typedef struct HostVkNative HostVkNative;

// Attempts to load a native Vulkan/MoltenVK ICD and create a compute-capable VkDevice.
// Returns NULL if no host Vulkan runtime or compute device is available (caller keeps `fallback`).
HostVkNative *host_vk_native_new(const HostGpu *fallback);
const HostGpu *host_vk_native_gpu(HostVkNative *vk);
void host_vk_native_free(HostVkNative *vk);

#endif
