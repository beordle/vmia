#ifndef VMIA_ENGINE_WASM32_JIT_BRIDGE_H
#define VMIA_ENGINE_WASM32_JIT_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

typedef struct Wasm32JitUnit Wasm32JitUnit;

// Trap code returned by Wasm32JitExtCallFn / Wasm32JitExtIndirectFn when a Wasm EH exception
// is active on the parent Wasm32Vm (matches WASM_TRAP_EXCEPTION in engine/wasm_jit/wasm_jit.h).
#define WASM32_JIT_TRAP_ABORT     10
#define WASM32_JIT_TRAP_EXCEPTION 11

typedef int (*Wasm32JitExtCallFn)(void *ctx, uint32_t func_idx, uint64_t *args_res, uint64_t *caller_sp);
typedef int (*Wasm32JitExtIndirectFn)(void *ctx, uint32_t type_idx, uint32_t elem_idx,
                                      uint64_t *args_res, uint64_t *caller_sp);
typedef uint32_t (*Wasm32JitExtMemGrowFn)(void *ctx, uint32_t delta_pages);

typedef struct Wasm32JitCompileArgs {
    const uint8_t *wasm_bytes;
    size_t wasm_len;
    uint8_t *code_buf;
    size_t code_cap;
    void (*write_begin)(void *host_ctx);
    void (*write_end)(void *host_ctx, void *ptr, size_t len);
    void *host_ctx;

    uint64_t **global_ptrs;
    uint32_t global_count;
    uint64_t *stack_base;
    uint64_t *stack_end;

    Wasm32JitExtCallFn ext_call;
    Wasm32JitExtIndirectFn ext_call_indirect;
    Wasm32JitExtMemGrowFn ext_mem_grow;
    void *user_ctx;
    int use_guard_pages;
} Wasm32JitCompileArgs;

// Returns 1 if the current host architecture supports the unified Wasm32 baseline JIT.
int wasm32_jit_host_supported(void);

// Partially compiles all JIT-supported defined functions of a decoded/instrumented .wasm module
// into args->code_buf[0..args->code_cap). Writes consumed bytes to *out_code_used and compiled
// function count to *out_compiled_count. Returns NULL if unsupported or nothing compiled.
Wasm32JitUnit *wasm32_jit_compile(const Wasm32JitCompileArgs *args, size_t *out_code_used,
                                  uint32_t *out_compiled_count);

void wasm32_jit_destroy(Wasm32JitUnit *unit);

// Returns 1 if defined function `def_func_idx` (0-based) was JIT-compiled.
int wasm32_jit_can_call(const Wasm32JitUnit *unit, uint32_t def_func_idx);

// Updates the live linear memory pointer/size seen by this JIT unit (call after memory.grow).
void wasm32_jit_sync_mem(Wasm32JitUnit *unit, uint8_t *mem, size_t mem_bytes);

// Calls JIT-compiled defined function `def_func_idx` with operand stack starting at `sp`.
// Returns 0 on normal return, or non-zero WasmTrap code on trap/abort/exception.
int wasm32_jit_call_def(Wasm32JitUnit *unit, uint32_t def_func_idx, uint8_t *mem, size_t mem_bytes,
                        uint64_t *sp, uint64_t *args_res);

const char *wasm32_jit_trap_name(int trap);

#endif
