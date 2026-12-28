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
// Select AIR->SPIR-V translation backend: 0 = auto (prefer Route B libLLVM if present, else Route A pure-C),
// 1 = force Route A (pure-C air_mtlb.c), 2 = force Route B (host dynamic libLLVM air_llvm.c).
void kernel_gpu_vulkan_set_air_mode(int mode);
void kernel_gpu_vulkan_set_trace(int level);
void kernel_gpu_vulkan_set_cache_dir(const char *dir);

const KernelGpuBackend *kernel_gpu_vulkan_backend_probe(void);

extern const KernelGpuBackend kernel_gpu_vulkan_backend;

// Pure-GPU zero-copy present on Android via AHardwareBuffer + VK_ANDROID_external_memory_android_hardware_buffer.
// Returns 1 if presented on GPU, 0 to fall back to CPU scanout.
int kernel_gpu_vulkan_present_ahb(const void *pixels_va, uint32_t width, uint32_t height, const char *state_dir);

#endif
