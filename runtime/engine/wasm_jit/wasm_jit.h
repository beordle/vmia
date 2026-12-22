#ifndef ELF_RUNTIME_ENGINE_WASM_JIT_WASM_JIT_H
#define ELF_RUNTIME_ENGINE_WASM_JIT_WASM_JIT_H

// Standalone pure-C single-pass WebAssembly -> AArch64 baseline JIT (refactor/56-host-emit.md, M3).
//
// Layer 1B of the native host code generation stack: standard-only, zero host OS headers,
// zero dependency on arch/ir/. Reuses arch/emit/aarch64_asm.h for instruction encoding; the
// host/caller supplies executable memory (MAP_JIT on macOS, mmap/mprotect on Linux).

#include <stddef.h>
#include <stdint.h>

typedef enum {
    WASM_VAL_I32 = 0x7f,
    WASM_VAL_I64 = 0x7e,
    WASM_VAL_F32 = 0x7d,
    WASM_VAL_F64 = 0x7c,
} WasmValType;

typedef enum {
    WASM_TRAP_NONE = 0,
    WASM_TRAP_UNREACHABLE = 1,
    WASM_TRAP_DIV_BY_ZERO = 2,
    WASM_TRAP_INT_OVERFLOW = 3,
    WASM_TRAP_MEM_OOB = 4,
    WASM_TRAP_CALL_INDIRECT_OOB = 5,
    WASM_TRAP_CALL_INDIRECT_NULL = 6,
    WASM_TRAP_CALL_INDIRECT_TYPE = 7,
    WASM_TRAP_STACK_OVERFLOW = 8,
    WASM_TRAP_IMPORT_MISSING = 9,
    WASM_TRAP_IMPORT_ABORT = 10,
    WASM_TRAP_EXCEPTION = 11,
} WasmTrap;

typedef struct {
    uint8_t *params;
    uint32_t param_count;
    uint8_t *results;
    uint32_t result_count;
} WasmFuncType;

typedef struct {
    char *module;
    char *name;
    uint8_t kind; // 0=func, 1=table, 2=mem, 3=global
    uint8_t global_val_type;
    uint8_t global_mut;
    uint32_t type_idx;
} WasmImport;

typedef struct {
    char *name;
    uint8_t kind;
    uint32_t index;
} WasmExport;

typedef struct {
    uint8_t val_type;
    uint8_t mut;
    uint64_t init_bits;
} WasmGlobalDef;

typedef struct {
    const uint8_t *body; // points into module bytes (locals + expr + 0x0b)
    uint32_t body_len;
    uint32_t type_idx;
} WasmFuncDef;

typedef struct {
    uint32_t offset;
    const uint8_t *bytes;
    uint32_t len;
    uint8_t passive;
} WasmDataSeg;

typedef struct {
    uint32_t offset;
    uint32_t *func_indices;
    uint32_t count;
} WasmElemSeg;

typedef struct WasmJitModule {
    uint8_t *raw; // owned copy of .wasm bytes
    size_t raw_len;

    WasmFuncType *types;
    uint32_t type_count;

    WasmImport *imports;
    uint32_t import_count;
    uint32_t import_func_count;
    uint32_t import_global_count;

    uint32_t *func_type_indices; // defined functions only
    uint32_t func_count;         // defined functions only
    WasmFuncDef *funcs;

    uint32_t mem_min_pages;
    uint32_t mem_max_pages;
    int has_memory;
    int has_mem_max;

    uint32_t table_min;
    uint32_t table_max;
    int has_table;

    WasmGlobalDef *globals;
    uint32_t global_count;

    WasmExport *exports;
    uint32_t export_count;

    int32_t start_func; // -1 if none

    WasmElemSeg *elems;
    uint32_t elem_count;

    WasmDataSeg *datas;
    uint32_t data_count;

    // When non-zero, global.get/set dereference inst->global_ptrs[idx] (shared dylink.0 GOT slots).
    int use_global_ptrs;
    // When non-zero, linear memory sits in an 8 GiB (4 GiB + 4 GiB) guard-page reservation;
    // loads/stores omit explicit bounds checks and rely on host fault-trapping -> WASM_TRAP_MEM_OOB.
    int use_guard_pages;
    // When non-zero, emit 100% position-independent AOT code that dispatches C helpers via
    // inst->helpers[] instead of embedding runtime host pointers (zero relocations!).
    int aot_pic;
} WasmJitModule;

struct WasmJitInstance;

// Host import callback: receives instance, import index (0..import_func_count-1), and
// args_and_results[0..max(params,results)). Return 0 on success, non-zero WasmTrap on abort.
typedef int (*WasmJitImportFn)(struct WasmJitInstance *inst, uint32_t import_idx, uint64_t *args_and_results,
                               void *user_ctx);
typedef int (*WasmJitExtCallFn)(struct WasmJitInstance *inst, uint32_t func_idx, uint64_t *args_and_results,
                                void *user_ctx);
typedef int (*WasmJitExtIndirectFn)(struct WasmJitInstance *inst, uint32_t type_idx, uint32_t elem_idx,
                                    uint64_t *args_and_results, void *user_ctx);
typedef uint32_t (*WasmJitExtMemGrowFn)(struct WasmJitInstance *inst, uint32_t delta_pages, void *user_ctx);
typedef uint32_t (*WasmJitExtAtomicNotifyFn)(struct WasmJitInstance *inst, uint32_t addr, uint32_t count,
                                             void *user_ctx);
typedef int32_t (*WasmJitExtAtomicWaitFn)(struct WasmJitInstance *inst, uint32_t addr, uint64_t expected,
                                          int64_t timeout_ns, int is64, void *user_ctx);

typedef int (*WasmJitEntryFn)(struct WasmJitInstance *inst, uint64_t *args_and_results);

typedef struct WasmJitCompiled {
    const WasmJitModule *module;
    uintptr_t code_base;
    size_t code_bytes;
    // Byte offsets from code_base for each defined function (0..module->func_count-1).
    size_t *func_offsets;
    uint32_t func_count;
} WasmJitCompiled;

typedef struct WasmJitInstance {
    const WasmJitModule *module;
    const WasmJitCompiled *compiled;

    // Linear memory (owned, 64 KiB page granularity).
    uint8_t *mem;
    uint64_t mem_size;      // bytes
    uint32_t mem_max_pages; // 65536 if unspecified

    // Globals (raw 64-bit bit patterns, or indirect pointers when module->use_global_ptrs != 0).
    uint64_t *globals;
    uint64_t **global_ptrs;
    uint32_t global_count;

    // Indirect call table: func index (UINT32_MAX = null).
    uint32_t *table;
    uint32_t table_len;

    // Function dispatch table for all functions (imports + defined):
    //   fn_ptrs[idx] = native entry for defined funcs, NULL for imports.
    uintptr_t *fn_ptrs;
    uint32_t *fn_type_indices;
    uint32_t total_funcs;

    // Virtual operand + local stack (uint64_t slots).
    uint64_t *stack;
    uint64_t *stack_end;
    uint64_t *sp; // current top of stack (for nested calls)

    // Host import & external VM dispatchers (NULL for standalone WasmJitInstance).
    WasmJitImportFn import_fn;
    WasmJitExtCallFn ext_call;
    WasmJitExtIndirectFn ext_call_indirect;
    WasmJitExtMemGrowFn ext_mem_grow;
    WasmJitExtAtomicNotifyFn ext_atomic_notify;
    WasmJitExtAtomicWaitFn ext_atomic_wait;
    void *import_ctx;

    // Position-independent AOT helper dispatch table (indexed by WasmJitHelperId).
    const uintptr_t *helpers;

    // Last trap code (WasmTrap).
    uint32_t last_trap;
} WasmJitInstance;

// Parses a .wasm binary into `mod` (copies `bytes`). Returns 0 on success, -1 on error.
int wasm_jit_module_parse(WasmJitModule *mod, const uint8_t *bytes, size_t len);
void wasm_jit_module_destroy(WasmJitModule *mod);

// Finds an exported function index (0..total_funcs-1) by name, or -1 if not found.
int32_t wasm_jit_module_find_export_func(const WasmJitModule *mod, const char *name);
// Finds an imported function index (0..import_func_count-1) by (module, name), or -1.
int32_t wasm_jit_module_find_import_func(const WasmJitModule *mod, const char *module_name, const char *name);
// Finds an imported global index (0..import_global_count-1) by (module, name), or -1.
int32_t wasm_jit_module_find_import_global(const WasmJitModule *mod, const char *module_name, const char *name);

// Compiles all defined functions in `mod` into AArch64 machine code at `code_buf[0..cap_words)`.
// Caller is responsible for W^X / icache flush before executing. Returns 0 or -1 on error/overflow.
int wasm_jit_compile_a64(const WasmJitModule *mod, uint32_t *code_buf, size_t cap_words, WasmJitCompiled *out);
// Partial compilation: compiles every supported function; unsupported functions get func_offsets[i] == SIZE_MAX.
int wasm_jit_compile_a64_partial(const WasmJitModule *mod, uint32_t *code_buf, size_t cap_words, WasmJitCompiled *out,
                                 uint32_t *out_compiled_count);

// Compiles all defined functions in `mod` into x86-64 (System V AMD64 ABI) machine code at
// `code_buf[0..cap_bytes)`. Returns 0 or -1 on error/overflow.
int wasm_jit_compile_x64(const WasmJitModule *mod, uint8_t *code_buf, size_t cap_bytes, WasmJitCompiled *out);
int wasm_jit_compile_x64_partial(const WasmJitModule *mod, uint8_t *code_buf, size_t cap_bytes, WasmJitCompiled *out,
                                 uint32_t *out_compiled_count);
void wasm_jit_compiled_destroy(WasmJitCompiled *comp);

// Initializes a runnable instance (allocates linear memory, globals, table, operand stack,
// applies active data/elem segments). Returns 0 or -1.
int wasm_jit_instance_init(WasmJitInstance *inst, const WasmJitCompiled *comp, WasmJitImportFn import_fn,
                           void *import_ctx);
void wasm_jit_instance_destroy(WasmJitInstance *inst);

// Calls function `func_idx` (import or defined) with `args_and_results`.
// Returns 0 on success, or non-zero WasmTrap on trap.
int wasm_jit_call(WasmJitInstance *inst, uint32_t func_idx, uint64_t *args_and_results);

// Grows linear memory by `delta_pages`. Returns previous page count, or UINT32_MAX (-1) on failure.
uint32_t wasm_jit_memory_grow(WasmJitInstance *inst, uint32_t delta_pages);

// Returns the PIC AOT helper dispatch table for AArch64 / x86-64 (assigned to inst->helpers).
const uintptr_t *wasm_jit_a64_helpers(void);
const uintptr_t *wasm_jit_x64_helpers(void);

#endif
