#ifndef ELF_RUNTIME_WORKER_WASM_DUAL_A64_H
#define ELF_RUNTIME_WORKER_WASM_DUAL_A64_H

// Isolated AArch64 execution bridge for the unified dual-ISA WebAssembly worker (vmia.wasm).
// Kept in its own translation unit so abi/aarch64/context.h and abi/x86_64/context.h never
// collide on `struct GuestContext`.

#include "abi/cpu_model.h"
#include "arch/ir/ir.h"
#include "arch/ir/ir_interp.h"
#include "core/guest.h"
#include "core/task/program.h"
#include "host/nommu/paged_space.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct WasmDualA64 WasmDualA64;
struct GuestAbi;
struct GuestFdTable;
struct Instance;
struct KernelTask;

enum {
    WASM_DUAL_A64_MISS = 0,
    WASM_DUAL_A64_SYSCALL = 1,
    WASM_DUAL_A64_TRAP = 2,
};

WasmDualA64 *wasm_dual_a64_new(void);
void wasm_dual_a64_free(WasmDualA64 *a);
void wasm_dual_a64_env_init(uint64_t (*cntvct)(void *));

const struct GuestAbi *wasm_dual_a64_abi(void);
const GuestCpuModel *wasm_dual_a64_cpu_model(void);
const IrGuest *wasm_dual_a64_ir_guest(void);
void *wasm_dual_a64_cpu_state(WasmDualA64 *a);
struct GuestContext *wasm_dual_a64_regs(WasmDualA64 *a);
uint64_t wasm_dual_a64_pc(const WasmDualA64 *a);
void wasm_dual_a64_clear_tls(WasmDualA64 *a);

int wasm_dual_a64_install_program(WasmDualA64 *a, NommuSpace *space, struct Instance *instance,
                                  KernelProgram *program, size_t stack_bytes);
void wasm_dual_a64_save_regs(WasmDualA64 *a);
void wasm_dual_a64_load_regs(WasmDualA64 *a);
void wasm_dual_a64_call_from_regs(WasmDualA64 *a, GuestSyscall *call);
void wasm_dual_a64_fork_state(WasmDualA64 *dst, const WasmDualA64 *src, uint64_t stack, int set_tls, uint64_t tls);

int wasm_dual_a64_lift(void *ctx, size_t (*fetch)(void *, uint64_t, unsigned char *, size_t), IrBlock *b, uint64_t pc);
int wasm_dual_a64_exit(WasmDualA64 *a, const IrExit *exit, int fault_out[2], uint64_t *fault_addr_out);
uint64_t wasm_dual_a64_fast_syscall(WasmDualA64 *a, struct KernelTask *task, struct GuestFdTable *files,
                                    uint64_t next_pc, const int *lazy_pending, _Atomic int *kicked);

#endif
