#ifndef ELF_RUNTIME_HOST_WASM_VK_H
#define ELF_RUNTIME_HOST_WASM_VK_H

// WebAssembly host bridge for Vulkan Compute forwarding (HOST_GPU_CAPSET_VULKAN = 26).
// Imports module "vk" supplied by embed/web/webgpu_vk.mjs (stubbed to 0 in headless Node).

#include "host/vulkan/host_vk.h"

const HostVkApi *wasm_vk_api(void);
int wasm_vk_available(void);

#endif
