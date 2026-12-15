#ifndef ELF_RUNTIME_WORKER_NATIVE_WASM_H
#define ELF_RUNTIME_WORKER_NATIVE_WASM_H

// Host-independent native WebAssembly guest runner (refactor/54-native-wasm-guest.md,
// refactor/56-host-emit.md, A2).
//
// Bridges `engine/wasm_jit/` directly to `core/` Linux syscalls (`linux_aarch64_syscall`)
// via zero-copy `GuestMemory.fixed_backing` pointing at `WasmJitInstance.mem`.
// Host workers (darwin_aarch64, linux_x86_64, linux_aarch64) supply executable memory
// allocation/W^X callbacks and the target JIT compiler (`wasm_jit_compile_{a64,x64}`).

#include "core/guest.h"
#include "core/task/task.h"
#include "engine/wasm_jit/snapshot.h"
#include "engine/wasm_jit/wasm_jit.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    void *(*alloc_exec)(size_t bytes, void *ctx);
    void (*begin_write)(void *buf, size_t bytes, void *ctx);
    void (*end_write)(void *buf, size_t code_bytes, size_t alloc_bytes, void *ctx);
    void (*free_exec)(void *buf, size_t bytes, void *ctx);
    int (*compile)(const WasmJitModule *mod, void *buf, size_t cap_bytes, WasmJitCompiled *out);
    // Optional live snapshot hooks (A3):
    //   should_snapshot(ctx): returns non-zero when a snapshot has been requested.
    //   on_snapshot(bytes, len, ctx): delivers encoded VMIAWASM v1 bytes; returns non-zero to
    //     exit the guest cleanly (--exit / CHECKPOINT_COMMIT), or 0 to rewind and keep running.
    //   refuse_snapshot(why, ctx): cancels a pending snapshot request cleanly without hanging.
    int (*should_snapshot)(void *ctx);
    int (*on_snapshot)(const uint8_t *snap_bytes, size_t snap_len, void *ctx);
    void (*refuse_snapshot)(const char *why, void *ctx);
} NativeWasmExecOps;

// Returns 1 if `bytes[0..len)` begins with the WebAssembly binary magic "\0asm".
int native_wasm_is_magic(const uint8_t *bytes, size_t len);

// Runs a native WebAssembly guest (from raw .wasm bytes or a restored VMIAWASM v1 snapshot)
// on `task` using zero-copy `GuestMemory` backed by linear memory.
// Returns the Linux exit status (0..255) on normal completion, or 125 on VMIA load/JIT error.
int native_wasm_run_task(KernelTask *task, const uint8_t *raw_wasm, size_t raw_len, const NativeWasmExecOps *ops,
                         void *ops_ctx, const WasmJitSnapshot *restore_snap, char *err_buf, size_t err_cap);

#endif
