#ifndef VMIA_HOST_VULKAN_GPU_VK_H
#define VMIA_HOST_VULKAN_GPU_VK_H

#include "core/gpu/gpu.h"

// Cross-platform Vulkan KernelGpuBackend (Linux native GPU / Mesa Lavapipe CPU Vulkan,
// Windows vulkan-1.dll, macOS MoltenVK). Zero Vulkan SDK build dependency, zero LLVM dependency:
// translates Metal MTLB/AIR bitcode to SPIR-V 1.3 via core/gpu/air_spirv.h and compiles real
// VkShaderModule objects on the host Vulkan device.
//
// Returns &kernel_gpu_vulkan_backend if a host Vulkan ICD + device is available, or NULL if
// unavailable (caller falls back to &kernel_gpu_soft_backend).
const KernelGpuBackend *kernel_gpu_vulkan_backend_probe(void);

extern const KernelGpuBackend kernel_gpu_vulkan_backend;

#endif
