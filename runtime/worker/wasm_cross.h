#ifndef ELF_RUNTIME_WORKER_WASM_CROSS_H
#define ELF_RUNTIME_WORKER_WASM_CROSS_H

// A thread of an AArch64 or ARM program in the WebAssembly worker of every guest (vmia.wasm): its CPU
// and registers, of a CrossGuest (cross_guest.h). In a unit of its own, away from
// abi/x86_64/context.h's struct GuestContext.

#include "arch/ir/ir.h"
#include "core/guest.h"
#include "core/task/program.h"
#include "host/nommu/paged_space.h"
#include "worker/cross_guest.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct WasmCross WasmCross;
struct GuestFdTable;
struct Instance;
struct KernelTask;

enum {
    WASM_CROSS_MISS = 0,
    WASM_CROSS_SYSCALL = 1,
    WASM_CROSS_TRAP = 2,
};

// The CPU every such program sees, and its counter. Once, before any program.
void wasm_cross_init(uint64_t (*counter)(void *));
const GuestCpuModel *wasm_cross_cpu_model(void);

WasmCross *wasm_cross_new(void);
void wasm_cross_free(WasmCross *a);
void *wasm_cross_cpu_state(WasmCross *a);
struct GuestContext *wasm_cross_regs(WasmCross *a);
uint64_t wasm_cross_pc(const WasmCross *a);
uint64_t wasm_cross_get_tls(const WasmCross *a);
void wasm_cross_set_tls(WasmCross *a, uint64_t tls);

// Loads `program`, an AArch64 or ARM one, into `space`, empty, and resets the thread's CPU to its start.
int wasm_cross_install_program(WasmCross *a, NommuSpace *space, struct Instance *instance, KernelProgram *program,
                               size_t stack_bytes);
void wasm_cross_save_regs(WasmCross *a);
void wasm_cross_load_regs(WasmCross *a);
void wasm_cross_call_from_regs(WasmCross *a, GuestSyscall *call);
GuestSyscallResult wasm_cross_syscall(struct KernelTask *task, const GuestSyscall *call);
// `dst` as `src` with 0 returned from its fork or clone. 0 or -ENOMEM.
int wasm_cross_fork_state(WasmCross *dst, const WasmCross *src, uint64_t stack, int set_tls, uint64_t tls);

int wasm_cross_exit(WasmCross *a, const IrExit *exit, int fault_out[2], uint64_t *fault_addr_out);
uint64_t wasm_cross_fast_syscall(WasmCross *a, struct KernelTask *task, struct GuestFdTable *files,
                                 uint64_t next_pc, const int *lazy_pending, _Atomic int *kicked);

#endif
