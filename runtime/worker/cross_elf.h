#ifndef ELF_RUNTIME_WORKER_CROSS_ELF_H
#define ELF_RUNTIME_WORKER_CROSS_ELF_H

// Linux programs of the ARM architectures on a host of another one: a guest thread's CPU and its IR
// JIT (arch/<guest>/lift*.c -> arch/ir/ir_jit.c -> arch/ir/emit_<host>.c), for the worker's engine.
// The guests are cross_guest.h's.

#include "arch/ir/ir_jit.h"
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

CrossThread *cross_thread_new(const CrossGuest *guest, GuestMemory *memory, _Atomic uint64_t *map_gen,
                              const GuestCpuModel *model, const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                              void *jit_arena, size_t jit_arena_cap);
// One that returns 0 from the parent's clone, with the registers `regs` (NULL: as the parent's CPU has them).
CrossThread *cross_thread_clone(const CrossThread *parent, const void *regs, GuestMemory *memory,
                                _Atomic uint64_t *map_gen, const GuestCpuModel *model, const IrJitExecOps *exec_ops,
                                IrJitEmitFn emit_fn, void *jit_arena, size_t jit_arena_cap, uint64_t stack,
                                uint64_t tls);
void cross_thread_free(CrossThread *t);
void cross_thread_attach_share(CrossThread *t, IrJitShare *share);

// A program of `guest`, which need not be what the thread ran before, at its entry. 0 or -ENOMEM.
int cross_thread_start(CrossThread *t, const CrossGuest *guest, uint64_t entry, uint64_t sp, uint64_t tls,
                       void *regs);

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
} CrossRunHost;
// Runs `t`, the calling host thread's and `task`'s, from where its CPU is. Holds no lock at a call of
// the host's.
_Noreturn void cross_thread_run(CrossThread *t, KernelTask *task, const CrossRunHost *host, void *context);

#endif
