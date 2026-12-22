#ifndef ELF_RUNTIME_WORKER_CROSS_ELF_H
#define ELF_RUNTIME_WORKER_CROSS_ELF_H

// Linux programs of the ARM architectures on a host of another one: a guest thread's CPU and its IR
// JIT (arch/<guest>/lift*.c -> arch/ir/ir_jit.c -> arch/ir/emit_<host>.c), for the worker's engine.
//
// What differs between the guests is a CrossGuest: AArch64 (cross_aarch64_elf.c) and ARM
// (cross_arm_elf.c, refactor/58-arm32.md), the 32-bit ABI an AArch64 process runs as IA-32 is an
// x86-64 one's. Each keeps its CPU state and its struct GuestContext to its own file, so that a
// worker that includes another architecture's context.h can link both.

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/ir/ir_jit.h"
#include "core/guest.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    // Upper bound (in uint64_t words) for a worker's buffer of any CrossGuest's struct GuestContext.
    CROSS_CONTEXT_WORDS = 128,
};

typedef struct CrossGuest {
    const char *name;
    const GuestAbi *abi;
    const IrGuest *ir;
    // The thread's CPU: cpu_bytes at 64-byte alignment, zeroed before init, the state the IR
    // addresses first. `regs` below is the guest's struct GuestContext.
    size_t cpu_bytes;
    void (*init)(void *cpu, const GuestCpuModel *model);
    void (*copied)(void *cpu); // the bytes of another CPU of the guest: its pointers into itself
    void (*start)(void *cpu, uint64_t entry, uint64_t sp);
    void (*clone_returns)(void *cpu, uint64_t stack);
    uint64_t (*get_tls)(const void *cpu);
    void (*set_tls)(void *cpu, uint64_t tls);
    void (*clear_exclusive)(void *cpu);
    void (*save)(void *cpu, void *regs, int for_syscall);
    void (*load)(void *cpu, const void *regs);
    uint64_t (*call)(const void *cpu, uint64_t args[6]); // a system call's number and arguments
    void (*exit)(void *cpu, const IrExit *exit, KernelGuestFault *fault);
    int (*lift)(void *memory, IrBlock *block, uint64_t pc); // fetches with cross_read_code
    uint64_t (*address)(uint64_t pc); // where the code of the block found by `pc` lies
} CrossGuest;

extern const CrossGuest cross_guest_aarch64, cross_guest_arm;
// That of a program of `machine`, GUEST_AARCH64 or GUEST_ARM.
const CrossGuest *cross_guest(GuestMachine machine);

// For the CrossGuests: code at a guest address, and the counter programs read, in nanoseconds.
size_t cross_read_code(void *memory, uint64_t address, unsigned char *out, size_t max);
uint64_t cross_counter(void *ctx);

typedef struct CrossThread CrossThread;

// Makes `process` one of AArch64 (which runs ARM programs too), and `cpu` its CPU: the baseline
// `cpu_name`, or the default one. NULL, or why not, in `error` where it needs a buffer.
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

// Runs up to `max_blocks` IR JIT blocks (caller holds `KSYS_LOCK_MM_READ`).
// Returns 0 on normal slice exit (`*out_ex` populated; `*out_nr`/`out_args` filled on
// `IR_EXIT_SYSCALL`; `*out_fault` filled on `IR_EXIT_FAULT`/`IR_EXIT_TRAP`), or -1 on fatal error.
int cross_thread_run_slice(CrossThread *t, uint64_t max_blocks, IrExit *out_ex, uint64_t *out_nr,
                           uint64_t out_args[6], KernelGuestFault *out_fault);

#endif
