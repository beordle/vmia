#ifndef ELF_RUNTIME_ENGINE_WASM_JIT_SNAPSHOT_H
#define ELF_RUNTIME_ENGINE_WASM_JIT_SNAPSHOT_H

// Portable "VMIAWASM" v1 binary snapshot codec (refactor/54-native-wasm-guest.md,
// refactor/56-host-emit.md). Byte-for-byte compatible with runtime/embed/js/vmia.mjs
// encodeNativeWasmSnapshot / decodeNativeWasmSnapshot so snapshots migrate losslessly
// between browser/Node vmia.wasm, macOS Apple Silicon (AArch64 JIT), and Linux x86-64 JIT.
//
// Wire layout (all integers little-endian):
//   [0..8)   "VMIAWASM"
//   [8..12)  u32 version = 1
//   [12..16) u32 async_base
//   [16..20) u32 mem_bytes        (multiple of 65536)
//   [20..24) u32 raw_wasm_len
//   [24..28) u32 non_zero_pages
//   [...]    raw_wasm_bytes       (uninstrumented .wasm module)
//   [...]    non_zero_pages * { u32 page_idx, uint8_t data[65536] }

#include "engine/wasm_jit/wasm_jit.h"

#include <stddef.h>
#include <stdint.h>

enum {
    VMIAWASM_SNAPSHOT_VERSION = 1,
    VMIAWASM_PAGE_BYTES = 65536,
    VMIAWASM_HEADER_BYTES = 28,
};

typedef struct {
    uint32_t page_idx;
    const uint8_t *data; // points into WasmJitSnapshot.backing (VMIAWASM_PAGE_BYTES)
} WasmJitSnapshotPage;

typedef struct {
    uint8_t *backing; // owned copy of the encoded snapshot buffer
    size_t backing_len;

    uint32_t version;
    uint32_t async_base;
    uint32_t mem_bytes;

    const uint8_t *raw_wasm; // points into backing
    uint32_t raw_wasm_len;

    WasmJitSnapshotPage *pages;
    uint32_t page_count;
} WasmJitSnapshot;

// Returns 1 if `bytes[0..len)` starts with the 8-byte "VMIAWASM" magic.
int wasm_jit_snapshot_is_magic(const uint8_t *bytes, size_t len);

// Encodes a portable VMIAWASM v1 snapshot into a newly malloc'd buffer (`*out_bytes`, `*out_len`).
// Caller frees `*out_bytes` with free(). Returns 0 on success, -1 on error.
int wasm_jit_snapshot_encode(const uint8_t *raw_wasm, size_t raw_wasm_len, const uint8_t *mem, size_t mem_bytes,
                             uint32_t async_base, uint8_t **out_bytes, size_t *out_len);

// Decodes and strictly validates a VMIAWASM v1 snapshot. Returns 0 on success, -1 on error.
int wasm_jit_snapshot_decode(const uint8_t *bytes, size_t len, WasmJitSnapshot *out);
void wasm_jit_snapshot_destroy(WasmJitSnapshot *snap);

// Restores linear memory from `snap` into `inst` (grows memory if smaller than snap->mem_bytes,
// clears all pages to 0, then copies non-zero pages). Returns 0 on success, -1 on error.
int wasm_jit_snapshot_apply_mem(const WasmJitSnapshot *snap, WasmJitInstance *inst);

#endif
