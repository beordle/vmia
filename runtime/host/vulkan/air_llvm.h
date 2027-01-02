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

typedef struct {
    const void *bc_data;
    size_t bc_size;
    const char *name;
} AirLlvmLinkedFn;

typedef struct {
    uint8_t bytes[16];
    uint32_t len;
} AirLlvmFcVal;

// Specialized Route B translation with concrete Metal [[function_constant(id)]] values:
// folds all .MTL_FC_INIT_<id> globals + air.is_function_constant_defined at compile time and runs
// LLVM's sccp/simplifycfg/adce + always-inline pipeline so 500-BB uber-shaders collapse to ~15 BBs.
int air_llvm_mtlb_translate_to_spirv_specialized(const AirMtlb *lib, const char *name,
                                                 const uint32_t *fc_ids, const char *const *fc_names,
                                                 const uint32_t *fc_vals, uint32_t fc_count,
                                                 AirSpirvModule *out);

// Specialized Route B translation with full 16-byte vector function constants (e.g. uint4 shader_state)
// and optional linked MTLLinkedFunctions / *.MTL_VISIBLE_FN_REF bitcode modules.
int air_llvm_mtlb_translate_to_spirv_linked(const AirMtlb *lib, const char *name,
                                            const uint32_t *fc_ids, const char *const *fc_names,
                                            const AirLlvmFcVal *fc_raw, uint32_t fc_count,
                                            const AirLlvmLinkedFn *linked_fns, uint32_t linked_count,
                                            AirSpirvModule *out);

typedef struct {
    uint32_t kind;
    uint32_t flags;
    uint64_t value0;
    uint64_t value1;
    const char *name;
    const uint32_t *args;
    uint32_t arg_count;
} AirLlvmStitchNode;

// Synthesize an LLVM IR compute kernel from a Metal MTLFunctionStitchingGraph, link and inline
// its stitchable AIR bitcode functions, and emit SPIR-V 1.3 onto the unified 3-Set ABI.
int air_llvm_stitch_graph_to_spirv(const AirLlvmLinkedFn *funcs, uint32_t func_count,
                                   const char *graph_name,
                                   const AirLlvmStitchNode *nodes, uint32_t node_count,
                                   AirSpirvModule *out);

// Extract Metal reflection metadata (VmiaGpuReflArg + VmiaGpuReflMember binary blob) for a function.
int air_llvm_extract_func_reflection(const AirMtlb *lib, const char *name,
                                     void *out_buf, size_t out_cap, size_t *out_len);

#endif
