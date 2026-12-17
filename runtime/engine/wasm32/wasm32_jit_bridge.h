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
typedef uint32_t (*Wasm32JitExtAtomicNotifyFn)(void *ctx, uint32_t addr, uint32_t count);
typedef int32_t (*Wasm32JitExtAtomicWaitFn)(void *ctx, uint32_t addr, uint64_t expected,
                                            int64_t timeout_ns, int is64);
typedef void (*Wasm32JitGetMemFn)(void *ctx, uint8_t **out_mem, size_t *out_bytes);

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
    Wasm32JitExtAtomicNotifyFn ext_atomic_notify;
    Wasm32JitExtAtomicWaitFn ext_atomic_wait;
    Wasm32JitGetMemFn get_mem;
    void *user_ctx;
    int use_guard_pages;
} Wasm32JitCompileArgs;

typedef struct Wasm32JitAotArgs {
    const void *code_base;
    size_t code_bytes;
    const size_t *func_offsets;
    uint32_t import_func_count;
    uint32_t func_count;

    uint64_t **global_ptrs;
    uint32_t global_count;
    uint64_t *stack_base;
    uint64_t *stack_end;

    Wasm32JitExtCallFn ext_call;
    Wasm32JitExtIndirectFn ext_call_indirect;
    Wasm32JitExtMemGrowFn ext_mem_grow;
    Wasm32JitExtAtomicNotifyFn ext_atomic_notify;
    Wasm32JitExtAtomicWaitFn ext_atomic_wait;
    Wasm32JitGetMemFn get_mem;
    void *user_ctx;
} Wasm32JitAotArgs;

// Returns 1 if the current host architecture supports the unified Wasm32 baseline JIT.
int wasm32_jit_host_supported(void);

// Partially compiles all JIT-supported defined functions of a decoded/instrumented .wasm module
// into args->code_buf[0..args->code_cap). Writes consumed bytes to *out_code_used and compiled
// function count to *out_compiled_count. Returns NULL if unsupported or nothing compiled.
Wasm32JitUnit *wasm32_jit_compile(const Wasm32JitCompileArgs *args, size_t *out_code_used,
                                  uint32_t *out_compiled_count);

// Attaches pre-compiled AArch64 AOT code (zero JIT permissions / zero code generation).
Wasm32JitUnit *wasm32_jit_attach_aot(const Wasm32JitAotArgs *args, uint32_t *out_compiled_count);

void wasm32_jit_destroy(Wasm32JitUnit *unit);

// Returns 1 if defined function `def_func_idx` (0-based) was JIT-compiled.
int wasm32_jit_can_call(const Wasm32JitUnit *unit, uint32_t def_func_idx);

// Updates the live linear memory pointer/size seen by this JIT unit (call after memory.grow).
void wasm32_jit_sync_mem(Wasm32JitUnit *unit, uint8_t *mem, size_t mem_bytes);

// Calls JIT-compiled defined function `def_func_idx` using a thread-private stack-allocated
// WasmJitInstance (safe for concurrent multi-core OS threads sharing the same compiled code).
// If `override_global_ptrs` is non-NULL, uses it instead of the unit's default global_ptrs.
int wasm32_jit_call_def(Wasm32JitUnit *unit, uint32_t def_func_idx, uint8_t *mem, size_t mem_bytes,
                        uint64_t *stack_base, uint64_t *stack_end, uint64_t *sp,
                        uint64_t **override_global_ptrs, uint64_t *args_res);

const char *wasm32_jit_trap_name(int trap);

#endif
