#ifndef ELF_RUNTIME_WORKER_CROSS_X86_64_ELF_H
#define ELF_RUNTIME_WORKER_CROSS_X86_64_ELF_H

// Cross-architecture Linux x86-64 ELF runtime on non-x86-64 hosts (e.g. macOS Apple Silicon,
// Linux AArch64) using VMIA's pure-C SSA IR JIT (arch/x86_64/lift.c -> arch/ir/ir_jit.c ->
// arch/ir/emit_aarch64.c) and core/'s linux_x86_64_syscall() table (refactor/56-host-emit.md, Path B4).
//
// Deliberately keeps X86CpuState / abi/x86_64/context.h private to cross_x86_64_elf.c so
// AArch64 workers (which include abi/aarch64/context.h) can link and call it with zero type clashes.

#include "arch/ir/ir_jit.h"
#include "core/guest.h"
#include "core/task/task.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include "core/task/inprocess.h"
#include "host/darwin/darwin_guest.h"
#include "host/darwin/window_memory.h"
#endif

#include <stddef.h>
#include <stdint.h>

// Runs an already-loaded x86-64 Linux ELF program (entry PC, initial SP) in `task` over `memory`
// using `emit_fn` (e.g. ir_a64_emit_jit) and caller-supplied executable arena `jit_arena[0..jit_arena_cap)`.
// Returns the guest exit status (0..255), or 125 on runner/trap error (with diagnostic in err_buf).
int cross_x86_64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                              const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                              void *jit_arena, size_t jit_arena_cap,
                              char *err_buf, size_t err_cap);

#if defined(__APPLE__) && defined(__aarch64__)
// Full multi-process (in-process fork/vfork/execve), multi-thread (clone CLONE_THREAD with per-thread
// MAP_JIT + IrJitFastCtx synchronized via map_gen), dynamic-ELF (PT_INTERP + vDSO), and Linux x86-64
// signal-frame (rt_sigaction/rt_sigreturn/sigaltstack/SIGSEGV) runtime for `vmia run --engine ir-jit`.
extern const DarwinGuestEngine cross_x86_64_darwin_guest_engine;

// Validates `--cpu` (defaulting to x86-64-v3-crypto on IR JIT) and publishes the model to
// `darwin_guest_show_cpu` + `kernel_signal_set_cpu` before `aarch64_guest_first_program` builds
// the initial stack's `AT_HWCAP` / `AT_MINSIGSTKSZ`. Returns NULL on success or an error string.
const char *cross_x86_64_darwin_choose_cpu(const char *cpu_name);

// Claims WORKER_CACHE_READ_FD / WORKER_CACHE_WRITE_FD onto private high descriptors and closes
// descriptors 10/11 immediately at worker startup before guest descriptors or PTYs are opened.
void cross_x86_64_darwin_take_cache_fds(int read_fd, int write_fd);

void cross_x86_64_darwin_start_inprocess(KernelInprocess *inprocess);

int cross_x86_64_darwin_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                            const char *cpu_name, int diagnostic_fd, int trace);
#endif

#endif
