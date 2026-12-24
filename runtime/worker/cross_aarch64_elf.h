#ifndef ELF_RUNTIME_WORKER_CROSS_AARCH64_ELF_H
#define ELF_RUNTIME_WORKER_CROSS_AARCH64_ELF_H

// Cross-architecture Linux AArch64 ELF runtime on non-AArch64 hosts (e.g. x86-64 Linux/macOS/Windows)
// using VMIA's pure-C SSA IR JIT (arch/aarch64/lift.c -> arch/ir/ir_jit.c -> arch/ir/emit_x86_64.c)
// and core/'s linux_aarch64_syscall() table (refactor/56-host-emit.md, Path B2).
//
// Deliberately keeps AArch64CpuState / abi/aarch64/context.h private to cross_aarch64_elf.c so
// x86-64 workers (which include abi/x86_64/context.h) can link and call it with zero type clashes.

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/ir/ir_jit.h"
#include "core/guest.h"
#include "core/task/darwin_syscall.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    // Upper bound (in uint64_t words) for stack-allocated AArch64 `struct GuestContext` buffers
    // inside non-AArch64 workers that cannot include `abi/aarch64/context.h` directly.
    CROSS_AARCH64_CONTEXT_WORDS = 128,
};

typedef struct CrossAArch64Thread CrossAArch64Thread;

// Runs an already-loaded AArch64 Linux ELF program (entry PC, initial SP) in `task` over `memory`
// using `emit_fn` (e.g. ir_x64_emit_jit) and caller-supplied executable arena `jit_arena[0..jit_arena_cap)`.
// Returns the guest exit status (0..255), or 125 on runner/trap error (with diagnostic in err_buf).
int cross_aarch64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                               void *jit_arena, size_t jit_arena_cap,
                               char *err_buf, size_t err_cap);

// 4 KiB-page Linux AArch64 GuestAbi for 4 KiB-page non-AArch64 hosts (e.g. Linux x86-64).
const GuestAbi *cross_aarch64_guest_abi_4k(void);

// Returns `&aarch64_ir_guest` without exposing `AArch64CpuState` / `abi/aarch64/context.h` to x86-64 workers.
const IrGuest *cross_aarch64_ir_guest(void);

// Configures `process` (`machine = GUEST_AARCH64`, `abi`, `signal_layout`) and writes AArch64
// auxiliary vector CPU info (`AT_PLATFORM = "aarch64"`, `AT_HWCAP`, `AT_MINSIGSTKSZ`) to `out_aux`.
int cross_aarch64_configure_process(KernelProcess *process, const char *cpu_name,
                                    GuestCpuModel *out_cpu, GuestCpuAux *out_aux,
                                    char *err_buf, size_t err_cap);

// Per-thread AArch64 CPU + IR JIT state for multi-process / multi-thread workers (`linux_x86_64.c`).
CrossAArch64Thread *cross_aarch64_thread_new(GuestMemory *memory, _Atomic uint64_t *map_gen,
                                             const GuestCpuModel *cpu,
                                             const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                             void *jit_arena, size_t jit_arena_cap);

CrossAArch64Thread *cross_aarch64_thread_clone(const CrossAArch64Thread *parent,
                                               const void *parent_opaque_regs,
                                               GuestMemory *memory, _Atomic uint64_t *map_gen,
                                               const GuestCpuModel *cpu,
                                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                               void *jit_arena, size_t jit_arena_cap,
                                               uint64_t stack, uint64_t tls);

void cross_aarch64_thread_free(CrossAArch64Thread *t);

void cross_aarch64_thread_attach_share(CrossAArch64Thread *t, IrJitShare *share);

void cross_aarch64_thread_start(CrossAArch64Thread *t, uint64_t entry, uint64_t sp,
                                uint64_t tls, void *opaque_regs);

uint64_t cross_aarch64_thread_get_tls(const CrossAArch64Thread *t);
void cross_aarch64_thread_set_tls(CrossAArch64Thread *t, uint64_t tls);

void cross_aarch64_thread_save_regs(CrossAArch64Thread *t, void *opaque_regs, int for_syscall);
void cross_aarch64_thread_load_regs(CrossAArch64Thread *t, const void *opaque_regs, uint64_t tls);

// Darwin (arm64e Mach-O) mode & opaque-register helpers for non-AArch64 workers.
void cross_aarch64_thread_set_darwin(CrossAArch64Thread *t, int darwin);
void cross_aarch64_thread_set_direct_mmu(CrossAArch64Thread *t, int direct_mmu);
void cross_aarch64_thread_sync_direct_gpins(CrossAArch64Thread *t, const uint64_t gpins[4]);
void cross_aarch64_darwin_load_start(CrossAArch64Thread *t, const DarwinThreadStart *start);
void cross_aarch64_darwin_recover_pc(KernelTask *task, void *opaque_regs);
GuestSyscallResult cross_aarch64_darwin_syscall(KernelTask *task, const DarwinHost *host,
                                                void *opaque_regs, uint64_t *tls_io,
                                                int64_t *out_number, uint64_t *out_second,
                                                DarwinThreadStart *out_cont, uint64_t *out_saved_pc);
void cross_aarch64_darwin_apply_result(void *opaque_regs, uint64_t saved_pc, int64_t number,
                                       GuestSyscallResult result, uint64_t second_result,
                                       const DarwinThreadStart *cont, uint64_t *tls_io);

// Runs up to `max_blocks` IR JIT blocks (caller holds `KSYS_LOCK_MM_READ`).
// Returns 0 on normal slice exit (`*out_ex` populated; `*out_nr`/`out_args` filled on
// `IR_EXIT_SYSCALL`; `*out_fault` filled on `IR_EXIT_FAULT`/`IR_EXIT_TRAP`), or -1 on fatal error.
int cross_aarch64_thread_run_slice(CrossAArch64Thread *t, uint64_t max_blocks, IrExit *out_ex,
                                   uint64_t *out_nr, uint64_t out_args[6],
                                   KernelGuestFault *out_fault);

#endif
