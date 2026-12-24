#ifndef ELF_RUNTIME_WORKER_CROSS_ELF_H
#define ELF_RUNTIME_WORKER_CROSS_ELF_H

// Linux programs of the ARM architectures on a host of another one: a guest thread's CPU and its IR
// JIT (arch/<guest>/lift*.c -> arch/ir/ir_jit.c -> arch/ir/emit_<host>.c), for the worker's engine.
// The guests are cross_guest.h's.

#include "arch/ir/ir_jit.h"
#include "core/task/exec_hooks.h"
#include "worker/cross_guest.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct CrossThread CrossThread;

// `cpu`, the CPU of an AArch64 guest (which runs ARM programs too): the baseline `cpu_name`, or the
// default one. NULL, or why not, in `error` where it needs a buffer.
const char *cross_cpu_model(const char *cpu_name, GuestCpuModel *cpu, char *error, size_t capacity);
// Makes `process` one of AArch64 (which runs ARM programs too), and `cpu` its CPU
// (cross_cpu_model). NULL, or why not.
const char *cross_configure_process(KernelProcess *process, const char *cpu_name, GuestCpuModel *cpu,
                                    char *error, size_t capacity);

// What the threads of one guest address space share, and what its kernel (core/mm, through
// cross_exec_hooks) tells them of its changes (refactor/56-host-emit.md, section 7, IrJitSpace). The
// worker that owns the address space owns this, and changes it with the address space locked against
// its threads running (a host fork's child keeps the parent's as it is, its memory being the same).
typedef struct CrossSpace {
    GuestMemory *memory;
    IrJitSpace jit;       // the changes by range, and the blocks its threads found (arch/ir/ir_jit.h)
    IrCodeSync code_sync; // what the threads' IC IVAU and cacheflush named (arch/ir/ir_cache.h)
    // The files a shared view was mapped of since the program started (a hash of each one's device
    // and inode, 0 empty): a private executable mapping of one of them shows what the shared view
    // writes, so its code is code a store can change (region_code_writable), like the view's own.
    uint64_t *shared_files;
    uint32_t shared_cap, shared_len;
    int shared_unknown; // a shared view of a file that has no identity was mapped: any file may be it
} CrossSpace;

// 0, or -1 without memory.
int cross_space_init(CrossSpace *space, GuestMemory *memory);
void cross_space_destroy(CrossSpace *space);
// The address space starts another program (execve): nothing of the old one counts.
void cross_space_exec(CrossSpace *space);
// The address space is a copy of `parent`'s made in the host process, whose shared views this one did
// not see mapped.
void cross_space_fork(CrossSpace *child, const CrossSpace *parent);
// The contents or permissions of [start, start + size) are about to change. The threads' TLBs forget
// the range; when it holds memory code runs from, what was translated from it is read again.
void cross_space_invalidate(CrossSpace *space, uint64_t start, size_t size);
// The hooks of an address space whose programs the JIT runs (exec_hooks_set, exec_hooks_also): their
// backend is its CrossSpace. A new shared view touches the translations of a private executable
// mapping that shows the same file, and of no other.
extern const ExecHooks cross_exec_hooks;

CrossThread *cross_thread_new(const CrossGuest *guest, CrossSpace *space, const GuestCpuModel *model,
                              const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn, void *jit_arena,
                              size_t jit_arena_cap);
// One that returns 0 from the parent's clone, with the registers `regs` (NULL: as the parent's CPU has them).
CrossThread *cross_thread_clone(const CrossThread *parent, const void *regs, CrossSpace *space,
                                const GuestCpuModel *model, const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                                void *jit_arena, size_t jit_arena_cap, uint64_t stack, uint64_t tls);
void cross_thread_free(CrossThread *t);
void cross_thread_attach_share(CrossThread *t, IrJitShare *share);
// Counting how the thread's blocks leave (ir_jit_count_exits).
void cross_thread_count_exits(CrossThread *t, int on);
// The thread's IR JIT counters since they were last taken, added to `into`: IrJitStats' exits, then
// its exit_misses, then CROSS_JIT_COUNTS more: exit_ras_hits, jit_compiled, shared_hits,
// jit_executed, smc_invalidations, arena_flushes, chain_flushes, links_made, lookups, revalidations,
// evictions, space_hits, unshared.
enum { CROSS_JIT_COUNTS = 13, CROSS_EXIT_COUNTS = 2 * IR_JIT_EXIT_KINDS + CROSS_JIT_COUNTS };
void cross_thread_take_counts(CrossThread *t, _Atomic uint64_t into[CROSS_EXIT_COUNTS]);

// A program of `guest`, which need not be what the thread ran before, at its entry. 0 or -ENOMEM.
int cross_thread_start(CrossThread *t, const CrossGuest *guest, uint64_t entry, uint64_t sp, uint64_t tls,
                       void *regs);

// Whether the thread's guest memory is the host's at the same addresses (IrBlock.direct), asked of the
// thread before its program runs; a clone's is its parent's. The host's fault handler is then
// ir_x64_direct_fault's caller.
void cross_thread_set_direct(CrossThread *t, int direct);

uint64_t cross_thread_get_tls(const CrossThread *t);
void cross_thread_set_tls(CrossThread *t, uint64_t tls);
void cross_thread_save_regs(CrossThread *t, void *regs, int for_syscall);
void cross_thread_load_regs(CrossThread *t, const void *regs, uint64_t tls);

// What runs a thread: its worker, which each function is handed `context` of. The thread's TLS is the
// CPU's (cross_thread_get_tls) and no register of `regs`.
typedef struct {
    int (*interrupted)(void *context); // whether a kick asks for a safe point
    // The registers go on as these leave them, unless the thread ends there. An execve's call ends in
    // the registers of the program cross_thread_start started.
    void (*safe_point)(void *context, GuestContext *regs, const KernelGuestFault *fault);
    void (*syscall)(void *context, GuestSyscall *call);
    void (*failed)(void *context) __attribute__((noreturn)); // the JIT cannot go on
    void (*ran)(void *context); // some blocks ran, whatever ended them (cross_thread_take_counts). Optional
} CrossRunHost;
// Runs `t`, the calling host thread's and `task`'s, from where its CPU is. Holds no lock at a call of
// the host's.
_Noreturn void cross_thread_run(CrossThread *t, KernelTask *task, const CrossRunHost *host, void *context);

// The thread run by hand, for a worker whose thread is another architecture's in between
// (refactor/60-native-bridge.md). Up to `max_blocks` of the JIT's blocks, with the address space held
// (KSYS_LOCK_MM_READ). 0, with *out_ex how they ended, a system call's number and arguments, a
// fault's or trap's signal; -1 when the JIT cannot go on.
int cross_thread_run_slice(CrossThread *t, uint64_t max_blocks, IrExit *out_ex, uint64_t *out_nr,
                           uint64_t out_args[6], KernelGuestFault *out_fault);
void *cross_thread_cpu(CrossThread *t); // the guest's (CrossGuest)
void cross_thread_call_returned(CrossThread *t, int64_t value); // the system call the last slice ended in

#endif
