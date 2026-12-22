#ifndef ELF_RUNTIME_ENGINE_WASM_JIT_INSTRUMENT_H
#define ELF_RUNTIME_ENGINE_WASM_JIT_INSTRUMENT_H

// Pure-C zero-AST streaming WebAssembly instrumenter (refactor/54-native-wasm-guest.md,
// refactor/56-host-emit.md). Equivalent to runtime/embed/js/wasm_stream_instrument.mjs:
//   - Optional Custom Section "vmia.meta": 0ms bypass if flags.NEEDS_ASYNC == 0.
//   - Untainted functions without shifted globals: raw memcpy passthrough (zero decode).
//   - Tainted functions: single-pass linear rewriter with operand type-stack spill,
//     dynamic `vmia.__async_base` imported mutable i32 global, br/br_if/br_table depth
//     adjustment, and identical UNWIND/REWIND frame layout for cross-host VMIAWASM parity.

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *bytes; // owned malloc'd buffer (instrumented or verbatim copy on bypass)
    size_t len;
    int instrumented;       // 1 if at least one function was rewritten
    int dynamic_async_base; // 1 if ("vmia", "__async_base") global import was appended
    uint32_t async_global_idx;
    uint32_t async_base; // static asyncBase from vmia.meta when dynamic_async_base == 0

    // Telemetry
    int has_meta;
    int fast_bypass;
    uint32_t total_funcs;
    uint32_t rewritten_funcs;
    size_t passthrough_bytes;
    size_t total_code_bytes;
} WasmJitInstrumentResult;

// Flags for wasm_jit_instrument_ex():
//   0                     : A1 default (byte-for-byte identical to JS wasm_stream_instrument.mjs)
//   WASM_JIT_INST_DYLINK  : Also instrument dylink.0 .so modules without a direct vmia.syscall import
//                           and taint all imported functions of dylink.0 modules.
#define WASM_JIT_INST_DYLINK 1u

// Instruments `raw_bytes[0..raw_len)` for VMIA native WASM UNWIND/REWIND support.
// Returns 0 on success (caller must call wasm_jit_instrument_destroy), -1 on malformed input or OOM.
int wasm_jit_instrument(const uint8_t *raw_bytes, size_t raw_len, WasmJitInstrumentResult *out);
int wasm_jit_instrument_ex(const uint8_t *raw_bytes, size_t raw_len, uint32_t flags, WasmJitInstrumentResult *out);
void wasm_jit_instrument_destroy(WasmJitInstrumentResult *res);

#endif
