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
    _Alignas(16) unsigned char scratch[128];
    uint32_t exit_kind; // AArch64ExitKind
    uint32_t preempt;
    uint64_t exit_info[4]; // [0]=sig, [1]=si_code, [2]=si_addr, [3]=esr
    // The code IC IVAU named since the IR JIT last took it (IrGuest.code_sync_offset): the NOT of
    // the lowest line, the end of the highest; 0, 0 for none.
    uint64_t sync_nlo, sync_hi;
    // AArch32 (A32/T32) code of a compat program (arch/aarch32/, refactor/58-aarch32.md section 3)
    // runs over this same state, as the architecture maps it: R0..R12 are the low halves of
    // x[0..12] (the upper halves kept 0), SP is x[13], LR x[14]; NZCV are n, z, c, v. pc is then a
    // key (arch/aarch32/lift.h): the address, the T bit in bit 0, ITSTATE in bits 32..39 when an
    // instruction inside an IT block comes next. What AArch64 has no place for is here.
    uint64_t tpidrro_el0; // TPIDRURO (MRC p15, 0, Rt, c13, c0, 3), set by the ARM set_tls call
    uint32_t aarch32;     // 1 while the thread is in AArch32: pc is a key, save/load use the CPSR
    uint32_t ge;          // APSR.GE[3:0] (parallel add/sub, SEL)
    uint32_t q;           // APSR.Q, 0 or 1 (sticky saturation)
    uint32_t a32_reserved;
    // Darwin programs' (AArch64LiftOptions.darwin): S3_6_C15_C1_5, the thread's own copy of the
    // access permissions of its MAP_JIT memory, and the matrix coprocessor's registers (amx.h),
    // allocated by the first instruction that uses them and freed by aarch64_cpu_state_destroy.
    uint64_t guest_aprr;
    struct AArch64AmxState *amx;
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
#define AARCH64_SLOT_TPIDRRO ((uint32_t)offsetof(AArch64CpuState, tpidrro_el0))
#define AARCH64_SLOT_GE ((uint32_t)offsetof(AArch64CpuState, ge))
#define AARCH64_SLOT_Q ((uint32_t)offsetof(AArch64CpuState, q))
#define AARCH64_SLOT_GUEST_APRR ((uint32_t)offsetof(AArch64CpuState, guest_aprr))

enum {
    AARCH64_HELPER_MRS = 0,
    AARCH64_HELPER_FP_OP,
    AARCH64_HELPER_SIMD_OP,
    AARCH64_HELPER_CRC32, // CRC32{B,H,W,X} and CRC32C{B,H,W,X}: a = the CRC, b = the data, c = sz | C << 2
    AARCH64_HELPER_AMX,       // a matrix coprocessor instruction: a = the word; memory is in the scratch
    AARCH64_HELPER_AMX_STORE, // what one stores, into the scratch: a = the word
    AARCH64_HELPER_COUNT,
};

extern const IrHelper *const aarch64_ir_helpers[AARCH64_HELPER_COUNT];
extern const IrGuest aarch64_ir_guest;
// The helpers of aarch64_ir_helpers by name, for the table of another front end over this state
// (AArch32's, arch/aarch32/guest.c), which keeps their numbers; and the lowering of
// AARCH64_HELPER_SIMD_OP's calls (IrGuest.simd_call).
extern const IrHelper aarch64_helper_fp_op, aarch64_helper_simd_op, aarch64_helper_crc32;
int aarch64_simd_call(uint16_t id, uint64_t a, uint64_t b, uint64_t c, IrSimdCall *out);

// Init makes a state of what may be anything; destroy frees what the state came to own.
void aarch64_cpu_state_init(AArch64CpuState *s, const AArch64CpuEnv *env);
void aarch64_cpu_state_destroy(AArch64CpuState *s);
void aarch64_cpu_state_set_env(AArch64CpuState *s, const AArch64CpuEnv *env);
// PSTATE as GuestContext keeps it: NZCV for AArch64; for AArch32 (s->aarch32) the CPSR as arm64
// Linux gives a compat task: M[4:0] = 0x10 (User, PSR_MODE32_BIT), T at bit 5, IT[1:0] at 26:25
// and IT[7:2] at 15:10, GE at 19:16, Q at 27, NZCV at 31:28.
uint64_t aarch64_cpu_state_pstate(const AArch64CpuState *s);
void aarch64_cpu_state_set_pstate(AArch64CpuState *s, uint64_t pstate);
// Save writes the AArch32 CPSR into ctx->pstate and the address without the T bit into ctx->pc
// when the state is AArch32; load switches the state to AArch32 (pc a key again, T, IT, GE, Q)
// when bit 4 of ctx->pstate is set, else to AArch64. tpidrro_el0 is not in GuestContext.
void aarch64_cpu_state_save(const AArch64CpuState *s, GuestContext *ctx);
void aarch64_cpu_state_load(AArch64CpuState *s, const GuestContext *ctx);

int aarch64_cpu_exit(AArch64CpuState *s, const IrExit *exit);
int aarch64_cpu_run_block(AArch64CpuState *s, IrInterp *in, const IrBlock *b, const IrMemory *mem);

#endif
