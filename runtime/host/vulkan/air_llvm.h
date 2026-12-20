#ifndef VMIA_HOST_VULKAN_AIR_LLVM_H
#define VMIA_HOST_VULKAN_AIR_LLVM_H

#include <stddef.h>

#include "core/gpu/air_spirv.h"

// Route B: Host dynamic libLLVM-C AIR bitcode decoder & SPIR-V 1.3 translator.
// Dynamically loads libLLVM.so.19.1 / libLLVM-19.so / libLLVM.dylib / LLVM-C.dll at runtime
// (zero build-time LLVM dependency, zero host headers leaked into runtime/core/).
// Emits onto the exact same Unified 3-Set + 128B VmiaVkPushConst ABI as Route A (air_spirv.c).

// Returns 1 if host libLLVM is available and loaded, 0 otherwise.
int air_llvm_available(void);

// Parse an Apple AIR bitcode slice using host libLLVM into a canonical AirBcModule.
// Returns 0 on success, <0 if libLLVM is unavailable or parsing fails.
int air_llvm_bc_parse(AirBcModule *out, const void *bc_data, size_t bc_size, const char *preferred_entry);

// Translate a function from an AirMtlb using Route B (host libLLVM -> 3-Set SPIR-V 1.3).
// Returns 0 on success, <0 if libLLVM is unavailable or translation fails (caller falls back to Route A).
int air_llvm_mtlb_translate_to_spirv(const AirMtlb *lib, const char *name, AirSpirvModule *out);

// Specialized Route B translation with concrete Metal [[function_constant(id)]] values:
// folds all .MTL_FC_INIT_<id> globals + air.is_function_constant_defined at compile time and runs
// LLVM's sccp/simplifycfg/adce + always-inline pipeline so 500-BB uber-shaders collapse to ~15 BBs.
int air_llvm_mtlb_translate_to_spirv_specialized(const AirMtlb *lib, const char *name,
                                                 const uint32_t *fc_ids, const char *const *fc_names,
                                                 const uint32_t *fc_vals, uint32_t fc_count,
                                                 AirSpirvModule *out);

#endif
