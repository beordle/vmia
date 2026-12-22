#ifndef ELF_RUNTIME_WORKER_CROSS_GUEST_H
#define ELF_RUNTIME_WORKER_CROSS_GUEST_H

// The guests of the ARM architectures as a worker that runs them through the IR sees them, whichever
// executes the IR: its JIT (cross_elf.h) or the interpreter and the wasm encoder (wasm_cross.h).
//
// What differs between them is a CrossGuest: AArch64 (cross_aarch64_elf.c) and ARM
// (cross_arm_elf.c, refactor/58-arm32.md), the 32-bit ABI an AArch64 process runs as IA-32 is an
// x86-64 one's. Each keeps its CPU state and its struct GuestContext to its own file, so that a
// worker that includes another architecture's context.h can link both.

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/ir/ir_interp.h"
#include "core/guest.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdint.h>

enum {
    // Upper bound (in uint64_t words) for a worker's buffer of any CrossGuest's struct GuestContext.
    CROSS_CONTEXT_WORDS = 128,
};

// Where a lift's code comes from, and how far a block goes.
typedef struct {
    void *ctx;
    size_t (*fetch)(void *ctx, uint64_t address, unsigned char *out, size_t max);
    unsigned max_insns; // 0: the front end's own
    int stop_at_call;
} CrossLift;

typedef struct CrossGuest {
    const char *name;
    const GuestAbi *abi;
    const IrGuest *ir;
    // The thread's CPU: cpu_bytes at 64-byte alignment, zeroed before init, the state the IR
    // addresses first. `regs` below is the guest's struct GuestContext.
    size_t cpu_bytes;
    // `counter`: what the programs read as the virtual counter, in nanoseconds.
    void (*init)(void *cpu, const GuestCpuModel *model, uint64_t (*counter)(void *));
    void (*copied)(void *cpu); // the bytes of another CPU of the guest: its pointers into itself
    void (*start)(void *cpu, uint64_t entry, uint64_t sp);
    void (*clone_returns)(void *cpu, uint64_t stack);
    uint64_t (*get_tls)(const void *cpu);
    void (*set_tls)(void *cpu, uint64_t tls);
    void (*clear_exclusive)(void *cpu);
    void (*save)(void *cpu, void *regs, int for_syscall);
    void (*load)(void *cpu, const void *regs);
    uint64_t (*pc)(const void *cpu);
    uint64_t (*call)(const void *cpu, uint64_t args[6]); // a system call's number and arguments
    void (*call_returned)(void *cpu, uint64_t value, uint64_t pc); // its result, and where it goes on
    void (*exit)(void *cpu, const IrExit *exit, KernelGuestFault *fault);
    // The block at `pc`, its code from fetch(ctx, address, ...).
    int (*lift)(IrBlock *block, uint64_t pc, const CrossLift *from);
    uint64_t pc_tags; // the bits of a pc, by which a block is found, that are not of its code's address
    unsigned align_shift;             // of its instructions
} CrossGuest;

extern const CrossGuest cross_guest_aarch64, cross_guest_arm;
// That of a program of `machine`, GUEST_AARCH64 or GUEST_ARM.
const CrossGuest *cross_guest(GuestMachine machine);

#endif
