#ifndef ELF_RUNTIME_WORKER_CROSS_AARCH64_ELF_H
#define ELF_RUNTIME_WORKER_CROSS_AARCH64_ELF_H

// Cross-architecture Linux AArch64 ELF runner on non-AArch64 hosts (e.g. x86-64 Linux/macOS/Windows)
// using VMIA's pure-C SSA IR JIT (arch/aarch64/lift.c -> arch/ir/ir_jit.c -> arch/ir/emit_x86_64.c)
// and core/'s linux_aarch64_syscall() table (refactor/56-host-emit.md, Path B2).
//
// Deliberately keeps AArch64CpuState / abi/aarch64/context.h private to cross_aarch64_elf.c so
// x86-64 workers (which include abi/x86_64/context.h) can link and call it with zero type clashes.

#include "arch/ir/ir_jit.h"
#include "core/guest.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdint.h>

// Runs an already-loaded AArch64 Linux ELF program (entry PC, initial SP) in `task` over `memory`
// using `emit_fn` (e.g. ir_x64_emit) and caller-supplied executable arena `jit_arena[0..jit_arena_cap)`.
// Returns the guest exit status (0..255), or 125 on runner/trap error (with diagnostic in err_buf).
int cross_aarch64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                               void *jit_arena, size_t jit_arena_cap,
                               char *err_buf, size_t err_cap);

#endif
