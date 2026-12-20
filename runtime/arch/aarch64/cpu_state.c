// The AArch64 guest's state and IR helpers (cpu_state.h).

#include "cpu_state.h"
#include "advsimd.h"

#include <math.h>
#include <string.h>

static const char *slot_name(uint32_t offset) {
    static const char *const gpr[31] = {
        "x0",  "x1",  "x2",  "x3",  "x4",  "x5",  "x6",  "x7",  "x8",  "x9",  "x10",
        "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21",
        "x22", "x23", "x24", "x25", "x26", "x27", "x28", "x29", "x30",
    };
    static const char *const vnames[32] = {
        "v0",  "v1",  "v2",  "v3",  "v4",  "v5",  "v6",  "v7",  "v8",  "v9",  "v10",
        "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21",
        "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31",
    };
    if (offset - AARCH64_SLOT_X(0) < 31u * 8u && (offset - AARCH64_SLOT_X(0)) % 8u == 0)
        return gpr[(offset - AARCH64_SLOT_X(0)) / 8u];
    if (offset >= AARCH64_SLOT_VREG(0) && offset < AARCH64_SLOT_VREG(32) &&
        (offset - AARCH64_SLOT_VREG(0)) % 16u == 0)
        return vnames[(offset - AARCH64_SLOT_VREG(0)) / 16u];
    switch (offset) {
    case AARCH64_SLOT_SP: return "sp";
    case AARCH64_SLOT_PC: return "pc";
    case AARCH64_SLOT_N: return "n";
    case AARCH64_SLOT_Z: return "z";
    case AARCH64_SLOT_C: return "c";
    case AARCH64_SLOT_V: return "v";
    case AARCH64_SLOT_TPIDR: return "tpidr_el0";
    case AARCH64_SLOT_FPCR: return "fpcr";
    case AARCH64_SLOT_FPSR: return "fpsr";
    case AARCH64_SLOT_EXCL_ADDR: return "excl_addr";
    case AARCH64_SLOT_EXCL_SIZE: return "excl_size";
    case AARCH64_SLOT_SCRATCH: return "scratch";
    default: return NULL;
    }
}

// ---- IR helpers -----------------------------------------------------------------------------------

// MRS of system registers (CNTVCT_EL0, CNTFRQ_EL0, CTR_EL0, DCZID_EL0, ID_AA64*).
static uint64_t helper_mrs(void *state, uint64_t sysreg, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    const AArch64CpuState *s = state;
    switch ((uint32_t)sysreg) {
    case 0xdf01: // CNTVCT_EL0 (op0=3 op1=3 CRn=14 CRm=0 op2=2 -> enc bits [20:5])
    case 0xdf02: // CNTVCT_EL0 (standard encoding 0x5f02 / 0xdf02)
    case 0x5f02:
        return (s->env && s->env->cntvct) ? s->env->cntvct(s->env->ctx) : 0;
    case 0x5f00: // CNTFRQ_EL0
    case 0xdf00:
        return (s->env && s->env->cntfrq) ? s->env->cntfrq : UINT64_C(1000000000);
    case 0x5801: // CTR_EL0: 64-byte I/D cache lines, DIC=0, IDC=0
    case 0xd801:
        return UINT64_C(0x84448004);
    case 0x5807: // DCZID_EL0: BS=4 (64-byte DC ZVA block), DZP=0
    case 0xd807:
        return 4;
    default:
        return 0;
    }
}

// The FP and AdvSIMD helpers: `a` holds the instruction word. Both execute any instruction of the
// "Data processing - scalar floating-point and Advanced SIMD" group (advsimd.c); they keep the two
// numbers that code made ahead of time calls them by. Version 2: every encoding, as the Arm ARM
// computes it (version 1 had a subset, without FPCR or FPSR).
static uint64_t helper_fp_op(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    return (uint64_t)aarch64_advsimd_exec(state, (uint32_t)insn);
}

static uint64_t helper_simd_op(void *state, uint64_t insn, uint64_t b, uint64_t c) {
    (void)b;
    (void)c;
    return (uint64_t)aarch64_advsimd_exec(state, (uint32_t)insn);
}

// CRC32 and CRC32C (Arm ARM, "CRC32", "CRC32C"): the bit-reflected CRC of the low 8 << sz bits of
// `data` onto `crc`, with the polynomial 0x04C11DB7 (CRC32) or 0x1EDC6F41 (CRC32C, C set), without
// the initial or final inversion. Reads no state, so a block may call it anywhere.
static uint64_t helper_crc32(void *state, uint64_t crc, uint64_t data, uint64_t kind) {
    (void)state;
    const uint32_t reflected = kind & 4 ? 0x82F63B78u : 0xEDB88320u;
    unsigned bits = 8u << (kind & 3);
    uint32_t value = (uint32_t)crc;
    for (unsigned i = 0; i < bits; ++i) {
        value ^= (uint32_t)(data >> i) & 1u;
        value = (value >> 1) ^ (reflected & (0u - (value & 1u)));
    }
    return value;
}

static const IrHelper helper_mrs_def = {"aarch64_mrs", helper_mrs, IR_HELPER_READS_STATE, AARCH64_HELPER_MRS, 1};
static const IrHelper helper_fp_def = {"aarch64_fp_op", helper_fp_op, IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE,
                                       AARCH64_HELPER_FP_OP, 2};
static const IrHelper helper_simd_def = {"aarch64_simd_op", helper_simd_op,
                                         IR_HELPER_READS_STATE | IR_HELPER_WRITES_STATE, AARCH64_HELPER_SIMD_OP, 2};

static const IrHelper helper_crc32_def = {"aarch64_crc32", helper_crc32, 0, AARCH64_HELPER_CRC32, 1};

const IrHelper *const aarch64_ir_helpers[AARCH64_HELPER_COUNT] = {
    [AARCH64_HELPER_MRS] = &helper_mrs_def,
    [AARCH64_HELPER_FP_OP] = &helper_fp_def,
    [AARCH64_HELPER_SIMD_OP] = &helper_simd_def,
    [AARCH64_HELPER_CRC32] = &helper_crc32_def,
};

const IrGuest aarch64_ir_guest = {
    .name = "aarch64",
    .state_size = sizeof(AArch64CpuState),
    .pc_offset = AARCH64_SLOT_PC,
    .slot_name = slot_name,
    .scratch_offset = AARCH64_SLOT_SCRATCH,
    .scratch_size = sizeof(((AArch64CpuState *)0)->scratch),
    .flags_offset = AARCH64_SLOT_N,
    .flags_size = 4u * sizeof(uint32_t),
    .helpers = aarch64_ir_helpers,
    .helper_count = AARCH64_HELPER_COUNT,
    .pinned_offsets = {AARCH64_SLOT_X(0), AARCH64_SLOT_X(1), AARCH64_SLOT_X(30), AARCH64_SLOT_SP},
    .pinned_count = 4,
    .vpinned_offsets = {AARCH64_SLOT_VREG(0), AARCH64_SLOT_VREG(1), AARCH64_SLOT_VREG(2), AARCH64_SLOT_VREG(3),
                        AARCH64_SLOT_VREG(4), AARCH64_SLOT_VREG(5), AARCH64_SLOT_VREG(6), AARCH64_SLOT_VREG(7)},
    .vpinned_count = 8,
    .stack_offsets = {AARCH64_SLOT_SP, AARCH64_SLOT_X(29)},
    .stack_offset_count = 2,
};
_Static_assert(AARCH64_SLOT_V + sizeof(uint32_t) == AARCH64_SLOT_N + 4u * sizeof(uint32_t),
               "NZCV flag slots are one contiguous span");

void aarch64_cpu_state_init(AArch64CpuState *s, const AArch64CpuEnv *env) {
    memset(s, 0, sizeof *s);
    s->env = env;
}

void aarch64_cpu_state_set_env(AArch64CpuState *s, const AArch64CpuEnv *env) { s->env = env; }

uint64_t aarch64_cpu_state_pstate(const AArch64CpuState *s) {
    return (s->n ? AARCH64_FLAG_N : 0) | (s->z ? AARCH64_FLAG_Z : 0) |
           (s->c ? AARCH64_FLAG_C : 0) | (s->v ? AARCH64_FLAG_V : 0);
}

void aarch64_cpu_state_set_pstate(AArch64CpuState *s, uint64_t pstate) {
    s->n = (pstate & AARCH64_FLAG_N) != 0;
    s->z = (pstate & AARCH64_FLAG_Z) != 0;
    s->c = (pstate & AARCH64_FLAG_C) != 0;
    s->v = (pstate & AARCH64_FLAG_V) != 0;
}

void aarch64_cpu_state_save(const AArch64CpuState *s, GuestContext *ctx) {
    memcpy(ctx->x, s->x, sizeof s->x);
    ctx->sp = s->sp;
    ctx->pc = s->pc;
    ctx->pstate = aarch64_cpu_state_pstate(s);
    ctx->fpcr = s->fpcr;
    ctx->fpsr = s->fpsr;
    if (ctx->v) memcpy(ctx->v, s->vreg, GUEST_AARCH64_VECTOR_BYTES);
}

void aarch64_cpu_state_load(AArch64CpuState *s, const GuestContext *ctx) {
    memcpy(s->x, ctx->x, sizeof s->x);
    s->sp = ctx->sp;
    s->pc = ctx->pc;
    aarch64_cpu_state_set_pstate(s, ctx->pstate);
    s->fpcr = ctx->fpcr;
    s->fpsr = ctx->fpsr;
    if (ctx->v) memcpy(s->vreg, ctx->v, GUEST_AARCH64_VECTOR_BYTES);
    // ARMv8 architectural CLREX on exception entry/return (syscall, fault, signal delivery, sigreturn).
    s->excl_addr = 0;
    s->excl_val[0] = 0;
    s->excl_val[1] = 0;
    s->excl_size = 0;
}

enum {
    SIGILL_ = 4,
    SIGTRAP_ = 5,
    SIGBUS_ = 7,
    SIGSEGV_ = 11,
    ILL_ILLOPC_ = 1,
    TRAP_BRKPT_ = 1,
    SEGV_MAPERR_ = 1,
    SEGV_ACCERR_ = 2,
    BUS_ADRERR_ = 2,
};

static void trap(AArch64CpuState *s, uint64_t sig, uint64_t code, uint64_t addr) {
    s->exit_kind = AARCH64_EXIT_TRAP;
    s->exit_info[0] = sig;
    s->exit_info[1] = code;
    s->exit_info[2] = addr;
    s->exit_info[3] = 0;
}

int aarch64_cpu_exit(AArch64CpuState *s, const IrExit *e) {
    IrExit exit = *e;
    memset(s->exit_info, 0, sizeof s->exit_info);
    switch ((IrExitKind)exit.kind) {
    case IR_EXIT_JUMP: s->exit_kind = AARCH64_EXIT_MISS; break;
    case IR_EXIT_SYSCALL: s->exit_kind = AARCH64_EXIT_SYSCALL; break;
    case IR_EXIT_FAULT:
        if (exit.fault == IR_FAULT_BUS) trap(s, SIGBUS_, BUS_ADRERR_, exit.info);
        else trap(s, SIGSEGV_, exit.fault == IR_FAULT_ACCERR ? SEGV_ACCERR_ : SEGV_MAPERR_, exit.info);
        break;
    case IR_EXIT_TRAP:
        switch ((IrTrapKind)exit.trap) {
        case IR_TRAP_BREAKPOINT: trap(s, SIGTRAP_, TRAP_BRKPT_, s->pc); break;
        case IR_TRAP_FETCH: trap(s, SIGSEGV_, SEGV_MAPERR_, exit.info); break;
        case IR_TRAP_ILLEGAL:
        case IR_TRAP_UNIMPLEMENTED:
        default:
            trap(s, SIGILL_, ILL_ILLOPC_, s->pc);
            s->exit_info[3] = exit.info;
            break;
        }
        break;
    default: trap(s, SIGILL_, ILL_ILLOPC_, s->pc); break;
    }
    return (int)s->exit_kind;
}

int aarch64_cpu_run_block(AArch64CpuState *s, IrInterp *in, const IrBlock *b, const IrMemory *mem) {
    IrExit exit;
    if (ir_interp_run(in, b, s, mem, &exit)) return -1;
    return aarch64_cpu_exit(s, &exit);
}
