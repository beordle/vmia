#ifndef ELF_RUNTIME_ARCH_AARCH64_CPU_STATE_H
#define ELF_RUNTIME_ARCH_AARCH64_CPU_STATE_H

// The AArch64 guest's state as the IR tiers keep it: the structure the IR's GET and PUT read and
// write at fixed offsets (aarch64_ir_guest). Meets GuestContext (abi/aarch64/context.h) at safe
// points (signals, syscalls, snapshots).

#include "../ir/ir.h"
#include "../ir/ir_interp.h"
#include "../../abi/aarch64/context.h"
#include "../../abi/cpu_model.h"
#include "../../abi/guest_abi.h"

#include <stddef.h>
#include <stdint.h>

// NZCV bits in PSTATE (bits 31..28).
enum {
    AARCH64_FLAG_N = 1u << 31,
    AARCH64_FLAG_Z = 1u << 30,
    AARCH64_FLAG_C = 1u << 29,
    AARCH64_FLAG_V = 1u << 28,
};

// What guest helpers need from the engine (CNTVCT_EL0, CPU ID registers).
typedef struct AArch64CpuEnv {
    const GuestCpuModel *cpu;
    uint64_t (*cntvct)(void *ctx);
    uint64_t cntfrq; // counter frequency in Hz (default 1000000000 = 1 GHz)
    void *ctx;
} AArch64CpuEnv;

typedef enum {
    AARCH64_EXIT_MISS = 0,
    AARCH64_EXIT_SYSCALL,
    AARCH64_EXIT_TRAP,
    AARCH64_EXIT_PREEMPT,
    AARCH64_EXIT_INVALIDATED,
} AArch64ExitKind;

typedef struct AArch64CpuState {
    uint64_t x[31]; // X0..X30
    uint64_t sp;
    uint64_t pc;
    uint32_t n, z, c, v; // 0 or 1 each
    uint64_t tpidr_el0;
    uint32_t fpcr, fpsr;
    _Alignas(16) unsigned char vreg[32][16]; // V0..V31 (128-bit NEON/FP registers)
    // Exclusive monitor for LDXR/LDAXR/STXR/STLXR (and pair forms LDXP/STXP).
    uint64_t excl_addr;
    uint64_t excl_val[2];
    uint32_t excl_size; // 0 = no active reservation
    uint32_t reserved;
    // IR scratch span (never outlives one instruction).
    _Alignas(16) unsigned char scratch[64];
    uint32_t exit_kind; // AArch64ExitKind
    uint32_t preempt;
    uint64_t exit_info[4]; // [0]=sig, [1]=si_code, [2]=si_addr, [3]=esr
    // The code IC IVAU named since the IR JIT last took it (IrGuest.code_sync_offset): the NOT of
    // the lowest line, the end of the highest; 0, 0 for none.
    uint64_t sync_nlo, sync_hi;
    const AArch64CpuEnv *env;
} AArch64CpuState;

#define AARCH64_SLOT_X(r) ((uint32_t)(offsetof(AArch64CpuState, x) + 8u * (unsigned)(r)))
#define AARCH64_SLOT_SP ((uint32_t)offsetof(AArch64CpuState, sp))
#define AARCH64_SLOT_PC ((uint32_t)offsetof(AArch64CpuState, pc))
#define AARCH64_SLOT_N ((uint32_t)offsetof(AArch64CpuState, n))
#define AARCH64_SLOT_Z ((uint32_t)offsetof(AArch64CpuState, z))
#define AARCH64_SLOT_C ((uint32_t)offsetof(AArch64CpuState, c))
#define AARCH64_SLOT_V ((uint32_t)offsetof(AArch64CpuState, v))
#define AARCH64_SLOT_TPIDR ((uint32_t)offsetof(AArch64CpuState, tpidr_el0))
#define AARCH64_SLOT_FPCR ((uint32_t)offsetof(AArch64CpuState, fpcr))
#define AARCH64_SLOT_FPSR ((uint32_t)offsetof(AArch64CpuState, fpsr))
#define AARCH64_SLOT_VREG(r) ((uint32_t)(offsetof(AArch64CpuState, vreg) + 16u * (unsigned)(r)))
#define AARCH64_SLOT_EXCL_ADDR ((uint32_t)offsetof(AArch64CpuState, excl_addr))
#define AARCH64_SLOT_EXCL_VAL0 ((uint32_t)offsetof(AArch64CpuState, excl_val))
#define AARCH64_SLOT_EXCL_VAL1 ((uint32_t)(offsetof(AArch64CpuState, excl_val) + 8u))
#define AARCH64_SLOT_EXCL_SIZE ((uint32_t)offsetof(AArch64CpuState, excl_size))
#define AARCH64_SLOT_SCRATCH ((uint32_t)offsetof(AArch64CpuState, scratch))
#define AARCH64_SLOT_SYNC_NLO ((uint32_t)offsetof(AArch64CpuState, sync_nlo))
#define AARCH64_SLOT_SYNC_HI ((uint32_t)offsetof(AArch64CpuState, sync_hi))

enum {
    AARCH64_HELPER_MRS = 0,
    AARCH64_HELPER_FP_OP,
    AARCH64_HELPER_SIMD_OP,
    AARCH64_HELPER_CRC32, // CRC32{B,H,W,X} and CRC32C{B,H,W,X}: a = the CRC, b = the data, c = sz | C << 2
    AARCH64_HELPER_COUNT,
};

extern const IrHelper *const aarch64_ir_helpers[AARCH64_HELPER_COUNT];
extern const IrGuest aarch64_ir_guest;

void aarch64_cpu_state_init(AArch64CpuState *s, const AArch64CpuEnv *env);
void aarch64_cpu_state_set_env(AArch64CpuState *s, const AArch64CpuEnv *env);
uint64_t aarch64_cpu_state_pstate(const AArch64CpuState *s);
void aarch64_cpu_state_set_pstate(AArch64CpuState *s, uint64_t pstate);
void aarch64_cpu_state_save(const AArch64CpuState *s, GuestContext *ctx);
void aarch64_cpu_state_load(AArch64CpuState *s, const GuestContext *ctx);

int aarch64_cpu_exit(AArch64CpuState *s, const IrExit *exit);
int aarch64_cpu_run_block(AArch64CpuState *s, IrInterp *in, const IrBlock *b, const IrMemory *mem);

#endif
