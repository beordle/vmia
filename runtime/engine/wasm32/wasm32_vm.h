#ifndef VMIA_ENGINE_WASM32_VM_H
#define VMIA_ENGINE_WASM32_VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Portable pure-C11 native WebAssembly32 execution engine for desktop VMIA hosts
// (macOS, Linux, Windows). Zero external dependencies, standard C headers only.
//
// Supports:
//   - Wasm32 MVP + sign-ext + saturating trunc + bulk-memory + mutable-globals
//   - Wasm Exception Handling (try_table / throw / throw_ref) for setjmp/longjmp & C++ EH
//   - Single-threaded atomics (0xfe) so -pthread binaries run cleanly
//   - LLVM dylink.0 dynamic linking (dlopen / dlsym / dlclose / dladdr + caller-aware RTLD_NEXT)
//   - Deterministic streaming Asyncify & VMIAWASM v1/v2/v3 snapshot interop with vmia.wasm

#define WASM32_MAGIC0 0x00u
#define WASM32_MAGIC1 0x61u
#define WASM32_MAGIC2 0x73u
#define WASM32_MAGIC3 0x6du

static inline int wasm32_is_magic(const uint8_t *bytes, size_t size) {
    return size >= 8 && bytes[0] == WASM32_MAGIC0 && bytes[1] == WASM32_MAGIC1 &&
           bytes[2] == WASM32_MAGIC2 && bytes[3] == WASM32_MAGIC3;
}

static inline int wasm32_is_snapshot_magic(const uint8_t *bytes, size_t size) {
    return size >= 8 && bytes[0] == 'V' && bytes[1] == 'M' && bytes[2] == 'I' && bytes[3] == 'A' &&
           bytes[4] == 'W' && bytes[5] == 'A' && bytes[6] == 'S' && bytes[7] == 'M';
}

typedef struct Wasm32Vm Wasm32Vm;

typedef struct Wasm32HostOps {
    void *ctx;
    // Execute a Linux aarch64-ABI syscall (or VMIA private syscall 0x564d0005 for argv/envp).
    // Set *exited = 1 and *exit_code = status if the process terminated (exit/exit_group).
    int64_t (*syscall)(void *ctx, Wasm32Vm *vm, int64_t nr, int64_t a0, int64_t a1,
                       int64_t a2, int64_t a3, int64_t a4, int64_t a5,
                       int *exited, int *exit_code);
    // Read a file from the guest VFS (for dlopen / NEEDED .so / /proc/self/environ).
    // Caller frees *out_bytes with free(). Returns 0 on success, -1 on error.
    int (*read_vfs_file)(void *ctx, const char *path, uint8_t **out_bytes, size_t *out_size);
    // Optional: check if a snapshot has been requested at the current syscall boundary.
    // Returns 1 to capture snapshot (and set *exit_after_snap = 1 to exit after saving).
    int (*check_snapshot)(void *ctx, int *exit_after_snap);
    // Optional: called with encoded VMIAWASM v3 snapshot bytes once captured.
    void (*on_snapshot)(void *ctx, const uint8_t *snap_bytes, size_t snap_size);
    // Optional: host-supplied executable JIT code arena (MAP_JIT on macOS, RWX mmap on Linux).
    // When NULL, the engine runs purely in the portable interpreter.
    uint8_t *jit_code_base;
    size_t jit_code_cap;
    void (*jit_write_begin)(void *ctx);
    void (*jit_write_end)(void *ctx, void *ptr, size_t len);
    // Optional: 8 GiB (4 GiB address space + 4 GiB guard) virtual memory reservation for
    // zero-bounds-check JIT loads/stores with host SIGSEGV/SIGBUS/VEH OOB fault trapping.
    uint8_t *(*mem_reserve)(void *ctx, size_t *out_reserved_bytes);
    int (*mem_commit)(void *ctx, uint8_t *base, size_t old_bytes, size_t new_bytes);
    void (*mem_release)(void *ctx, uint8_t *base, size_t reserved_bytes);
    int (*jit_call_guarded)(void *ctx, int (*fn)(void *), void *arg,
                            uint8_t *mem_base, size_t mem_reserved);
    // Optional: host multi-core OS threading & futex for -pthread wasm32 guests.
    int (*spawn_thread)(void *ctx, void (*entry)(void *), void *arg);
    void (*lock_vm)(void *ctx);
    void (*unlock_vm)(void *ctx);
    int64_t (*futex_op)(void *ctx, uint8_t *mem, size_t mem_bytes, uint32_t addr,
                        int op, uint32_t val, uint32_t timeout_addr);
} Wasm32HostOps;

// Create a VM instance bound to host callbacks.
Wasm32Vm *wasm32_vm_create(const Wasm32HostOps *ops);
void wasm32_vm_destroy(Wasm32Vm *vm);

// Seed LD_LIBRARY_PATH search directories (colon-separated) before execution.
void wasm32_vm_set_ld_library_path(Wasm32Vm *vm, const char *ld_path);

// Set argv[0] / main program path (used by dladdr()).
void wasm32_vm_set_main_path(Wasm32Vm *vm, const char *main_path);

// Access live guest linear memory (for direct GuestMemory read/write in syscalls).
uint8_t *wasm32_vm_memory(Wasm32Vm *vm, size_t *out_bytes);

// Load a raw (uninstrumented) wasm32 binary and run _start() to completion.
// If enable_asyncify != 0, instruments with VMIA streaming Asyncify so snapshots can be taken.
// Returns process exit status (0..255), or 125 on internal load/trap error.
int wasm32_vm_run(Wasm32Vm *vm, const uint8_t *raw_wasm, size_t raw_size,
                  int enable_asyncify, char *err_buf, size_t err_cap);

// Restore a VMIAWASM v1/v2/v3 snapshot (produced by browser/Node vmia.wasm or native vmia)
// and resume execution to completion. Returns process exit status (0..255), or 125 on error.
int wasm32_vm_restore_and_run(Wasm32Vm *vm, const uint8_t *snap_bytes, size_t snap_size,
                              char *err_buf, size_t err_cap);

#endif
