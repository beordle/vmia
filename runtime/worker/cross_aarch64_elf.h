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
// The guests whose blocks an AArch64 instance's translation pool holds (AArch64 and its AArch32
// programs'), for ir_jit_share_load; returns how many.
size_t cross_aarch64_ir_guests(const IrGuest *out[2]);

// Configures `process` (`machine = GUEST_AARCH64`, `abi`, `signal_layout`) and writes AArch64
// auxiliary vector CPU info (`AT_PLATFORM = "aarch64"`, `AT_HWCAP`, `AT_MINSIGSTKSZ`) to `out_aux`;
// for an AArch32 `program` (GUEST_ARM, refactor/58-aarch32.md), the AArch32 ABI (guest_abi_arm32)
// and AArch32's (aarch32_hwcap, "v8l").
int cross_aarch64_configure_process(KernelProcess *process, GuestMachine program, const char *cpu_name,
                                    GuestCpuModel *out_cpu, GuestCpuAux *out_aux,
                                    char *err_buf, size_t err_cap);

// The ABI `process` calls the kernel by while it runs `program` (GUEST_ARM or GUEST_AARCH64), and
// what its auxiliary vector says of `cpu` (cross_aarch64_auxv) into `out_aux`, if not NULL: set at
// each program's start, a first one's or an execve's, which may change between the two.
void cross_aarch64_program_abi(KernelProcess *process, GuestMachine program, const GuestCpuModel *cpu,
                               GuestCpuAux *out_aux);

// What the auxiliary vector says of `cpu` to the program `process` runs: AArch64's (guest_cpu_auxv),
// or an AArch32 program's compat hwcaps and "v8l" (aarch32_hwcap).
void cross_aarch64_auxv(const KernelProcess *process, const GuestCpuModel *cpu, GuestCpuAux *out);

// What the threads of one guest address space share, and what its kernel (core/mm, through the
// worker's ExecHooks) tells them of its changes (refactor/56-host-emit.md, section 7, IrJitSpace). The worker
// that owns the address space owns this, and calls the functions below with the address space
// locked against its threads running (the Linux worker: its lock held for writing; a host fork's
// child keeps the parent's as it is, its memory being the same).
typedef struct CrossAArch64Space {
    IrJitSpace jit;       // the changes by range, and the blocks its threads found (arch/ir/ir_jit.h)
    IrCodeSync code_sync; // what the threads' IC IVAU and cacheflush named (arch/ir/ir_cache.h)
    // The files a shared view was mapped of since the program started (a hash of each one's device
    // and inode, 0 empty): a private executable mapping of one of them shows what the shared view
    // writes, so its code is code a store can change (guest_code_writable), like the view's own.
    uint64_t *shared_files;
    uint32_t shared_cap, shared_len;
    int shared_unknown; // a shared view of a file that has no identity was mapped: any file may be it
} CrossAArch64Space;

// 0, or -1 without memory.
int cross_aarch64_space_init(CrossAArch64Space *space);
void cross_aarch64_space_destroy(CrossAArch64Space *space);
// The address space starts another program (execve): nothing of the old one counts.
void cross_aarch64_space_exec(CrossAArch64Space *space);
// ExecHooks.invalidate: the contents or permissions of [start, start + size) of `memory` are about
// to change. The threads' TLBs forget the range; when it holds memory code runs from, what was
// translated from it is read again.
void cross_aarch64_space_invalidate(CrossAArch64Space *space, const GuestMemory *memory, uint64_t start,
                                    size_t size);
// ExecHooks.shared_view: [start, start + size) of `memory` is a new shared view. Only when a private
// executable mapping shows the same file is any translation touched: that mapping's.
void cross_aarch64_space_shared_view(CrossAArch64Space *space, const GuestMemory *memory, uint64_t start,
                                     size_t size);

// Per-thread AArch64 CPU + IR JIT state for multi-process / multi-thread workers (`linux_x86_64.c`).
CrossAArch64Thread *cross_aarch64_thread_new(GuestMemory *memory, CrossAArch64Space *space,
                                             const GuestCpuModel *cpu,
                                             const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                             void *jit_arena, size_t jit_arena_cap);

CrossAArch64Thread *cross_aarch64_thread_clone(const CrossAArch64Thread *parent,
                                               const void *parent_opaque_regs,
                                               GuestMemory *memory, CrossAArch64Space *space,
                                               const GuestCpuModel *cpu,
                                               const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                               void *jit_arena, size_t jit_arena_cap,
                                               uint64_t stack, uint64_t tls);

void cross_aarch64_thread_free(CrossAArch64Thread *t);

void cross_aarch64_thread_attach_share(CrossAArch64Thread *t, IrJitShare *share);

// Counting how the thread's blocks leave (ir_jit_count_exits).
void cross_aarch64_thread_count_exits(CrossAArch64Thread *t, int on);
// The thread's IR JIT counters since they were last taken, added to `into`: IrJitStats' exits, then
// its exit_misses, then CROSS_AARCH64_JIT_COUNTS more: exit_ras_hits, jit_compiled, shared_hits,
// jit_executed, smc_invalidations, arena_flushes, chain_flushes, links_made, lookups, revalidations,
// evictions, space_hits, unshared.
enum { CROSS_AARCH64_JIT_COUNTS = 13, CROSS_AARCH64_EXIT_COUNTS = 2 * IR_JIT_EXIT_KINDS + CROSS_AARCH64_JIT_COUNTS };
void cross_aarch64_thread_take_counts(CrossAArch64Thread *t, _Atomic uint64_t into[CROSS_AARCH64_EXIT_COUNTS]);

// Starts the program at `entry`: an AArch32 one (refactor/58-aarch32.md) when `aarch32`, whose
// entry's bit 0 says Thumb.
void cross_aarch64_thread_start(CrossAArch64Thread *t, uint64_t entry, uint64_t sp,
                                uint64_t tls, void *opaque_regs, int aarch32);

uint64_t cross_aarch64_thread_get_tls(const CrossAArch64Thread *t);
void cross_aarch64_thread_set_tls(CrossAArch64Thread *t, uint64_t tls);
// Whether the thread runs AArch32 code: its system calls are ARM EABI's (GUEST_ARM).
int cross_aarch64_thread_aarch32(const CrossAArch64Thread *t);

void cross_aarch64_thread_save_regs(CrossAArch64Thread *t, void *opaque_regs, int for_syscall);
void cross_aarch64_thread_load_regs(CrossAArch64Thread *t, const void *opaque_regs, uint64_t tls);

// AArch64 code on a thread of a process of another architecture (core/fs/isa_dev.h,
// refactor/60-native-bridge.md): the thread's whole state from the device's structure and back, as an
// EL0 AArch64 thread's (PSTATE is NZCV alone); the result of the svc the last slice left with; and
// whether the trap the last slice left with (`ex`) is hvc #imm16, which there hands the thread back
// to its caller: then *imm is imm16 and the thread goes on after the instruction.
struct vmia_isa_run;
void cross_aarch64_thread_isa_load(CrossAArch64Thread *t, const struct vmia_isa_run *run);
void cross_aarch64_thread_isa_save(const CrossAArch64Thread *t, struct vmia_isa_run *run);
void cross_aarch64_thread_syscall_result(CrossAArch64Thread *t, int64_t value);
int cross_aarch64_thread_hvc(CrossAArch64Thread *t, const IrExit *ex, uint32_t *imm);

// Runs up to `max_blocks` IR JIT blocks (caller holds `KSYS_LOCK_MM_READ`).
// Returns 0 on normal slice exit (`*out_ex` populated; `*out_nr`/`out_args` filled on
// `IR_EXIT_SYSCALL`; `*out_fault` filled on `IR_EXIT_FAULT`/`IR_EXIT_TRAP`), or -1 on fatal error.
int cross_aarch64_thread_run_slice(CrossAArch64Thread *t, uint64_t max_blocks, IrExit *out_ex,
                                   uint64_t *out_nr, uint64_t out_args[6],
                                   KernelGuestFault *out_fault);

#endif
