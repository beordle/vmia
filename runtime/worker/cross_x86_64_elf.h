#ifndef ELF_RUNTIME_WORKER_CROSS_X86_64_ELF_H
#define ELF_RUNTIME_WORKER_CROSS_X86_64_ELF_H

// Cross-architecture Linux x86-64 ELF runner on non-x86-64 hosts (e.g. macOS Apple Silicon,
// Linux AArch64) using VMIA's pure-C SSA IR JIT (arch/x86_64/lift.c -> arch/ir/ir_jit.c ->
// arch/ir/emit_aarch64.c) and core/'s linux_x86_64_syscall() table (refactor/56-host-emit.md, Path B4).
//
// Deliberately keeps X86CpuState / abi/x86_64/context.h private to cross_x86_64_elf.c so
// AArch64 workers (which include abi/aarch64/context.h) can link and call it with zero type clashes.

#include "arch/ir/ir_jit.h"
#include "core/guest.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdint.h>

// Runs an already-loaded x86-64 Linux ELF program (entry PC, initial SP) in `task` over `memory`
// using `emit_fn` (e.g. ir_a64_emit) and caller-supplied executable arena `jit_arena[0..jit_arena_cap)`.
// Returns the guest exit status (0..255), or 125 on runner/trap error (with diagnostic in err_buf).
int cross_x86_64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                              const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                              void *jit_arena, size_t jit_arena_cap,
                              char *err_buf, size_t err_cap);

#endif
