// The x86-64 guest's state for the IR tiers (cpu_state.h).

#include "cpu_state.h"
#include "x87.h"

#include <stdlib.h>
#include <string.h>

static const char *slot_name(uint32_t offset) {
    static const char *const gpr[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};
    static const char *const xmm[16] = {"xmm0", "xmm1", "xmm2",  "xmm3",  "xmm4",  "xmm5",  "xmm6",  "xmm7",
                                        "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"};
    if (offset - X86_SLOT_GPR(0) < X86_SLOT_GPR(16) - X86_SLOT_GPR(0) && (offset - X86_SLOT_GPR(0)) % 8 == 0)
        return gpr[(offset - X86_SLOT_GPR(0)) / 8];
    if (offset >= X86_SLOT_XMM(0) && offset < X86_SLOT_XMM(16) && (offset - X86_SLOT_XMM(0)) % 16 == 0)
        return xmm[(offset - X86_SLOT_XMM(0)) / 16];
    switch (offset) {
    case X86_SLOT_RIP: return "rip";
    case X86_SLOT_CF: return "cf";
    case X86_SLOT_PF: return "pf";
    case X86_SLOT_AF: return "af";
    case X86_SLOT_ZF: return "zf";
    case X86_SLOT_SF: return "sf";
    case X86_SLOT_OF: return "of";
    case X86_SLOT_DF: return "df";
    case X86_SLOT_RFLAGS_REST: return "rflags_rest";
    case X86_SLOT_FS_BASE: return "fs_base";
    case X86_SLOT_GS_BASE: return "gs_base";
    case X86_SLOT_MXCSR: return "mxcsr";
    case X86_SLOT_FCW: return "fcw";
    case X86_SLOT_FSW: return "fsw";
    case X86_SLOT_FIP: return "fip";
    case X86_SLOT_XTMP: return "xtmp";
    case X86_SLOT_SCRATCH: return "scratch";
    default: return NULL;
    }
}

const IrGuest x86_ir_guest = {
    .name = "x86-64",
    .state_size = sizeof(X86CpuState),
    .pc_offset = X86_SLOT_RIP,
    .slot_name = slot_name,
    .scratch_offset = X86_SLOT_XTMP,
    .scratch_size = sizeof(((X86CpuState *)0)->xtmp) + sizeof(((X86CpuState *)0)->scratch),
    .flags_offset = X86_SLOT_CF,
    .flags_size = 6u * sizeof(uint32_t),
    .helpers = x86_ir_helpers,
    .helper_count = X86_HELPER_COUNT,
};
_Static_assert(offsetof(X86CpuState, scratch) == offsetof(X86CpuState, xtmp) + 16, "the scratch is one span");
_Static_assert(X86_SLOT_OF + sizeof(uint32_t) == X86_SLOT_CF + 6u * sizeof(uint32_t),
               "x86 arithmetic flag slots are one contiguous span");

void x86_cpu_state_init(X86CpuState *s, const X86CpuEnv *env) {
    memset(s, 0, sizeof *s);
    s->rflags_rest = X86_FLAGS_FIXED;
    uint32_t mxcsr = 0x1f80, mxcsr_mask = 0xffff;
    x86_x87_init(s->fx);
    memcpy(s->fx + X86_FX_MXCSR, &mxcsr, sizeof mxcsr);
    memcpy(s->fx + X86_FX_MXCSR + 4, &mxcsr_mask, sizeof mxcsr_mask);
    s->env = env;
}

void x86_cpu_state_set_env(X86CpuState *s, const X86CpuEnv *env) { s->env = env; }

int x86_cpu_state_restore(X86CpuState *s, GuestContext *ctx, unsigned char xsave[576], const X86CpuEnv *env,
                          const GuestAbi *abi, const unsigned char *encoded, size_t encoded_size,
                          uint64_t fs_base, uint64_t gs_base) {
    enum { USER_CS_ = 0x33, USER_SS_ = 0x2b, XSAVE_X87_SSE_ = 3, ENOTSUP_ = 95, XSTATE_HDR_OFF = 4 + 18 * 8 };
    x86_cpu_state_init(s, env);
    memset(xsave, 0, 576);
    *ctx = (GuestContext){.xsave = xsave, .xsave_size = 576, .xsave_features = XSAVE_X87_SSE_,
                          .cs = USER_CS_, .ss = USER_SS_};
    int err = abi->context_decode(ctx, encoded, encoded_size);
    if (err == -ENOTSUP_ && encoded_size >= XSTATE_HDR_OFF + 8 + 512) {
        // Host-side AVX bits in XSTATE_BV on an x86-64-v2 guest snapshot: trim to legacy x87/SSE.
        unsigned char *trimmed = malloc(encoded_size);
        if (trimmed) {
            memcpy(trimmed, encoded, encoded_size);
            memset(trimmed + XSTATE_HDR_OFF, 0, 8);
            err = abi->context_decode(ctx, trimmed, encoded_size);
            free(trimmed);
        }
    }
    if (err) return err;
    x86_cpu_state_load(s, ctx);
    s->fs_base = fs_base;
    s->gs_base = gs_base;
    return 0;
}

uint64_t x86_cpu_state_rflags(const X86CpuState *s) {
    return s->rflags_rest | (s->cf ? X86_FLAG_CF : 0) | (s->pf ? X86_FLAG_PF : 0) | (s->af ? X86_FLAG_AF : 0) |
           (s->zf ? X86_FLAG_ZF : 0) | (s->sf ? X86_FLAG_SF : 0) | (s->of ? X86_FLAG_OF : 0) |
           (s->df ? X86_FLAG_DF : 0);
}

void x86_cpu_state_set_rflags(X86CpuState *s, uint64_t rflags) {
    s->cf = (rflags & X86_FLAG_CF) != 0;
    s->pf = (rflags & X86_FLAG_PF) != 0;
    s->af = (rflags & X86_FLAG_AF) != 0;
    s->zf = (rflags & X86_FLAG_ZF) != 0;
    s->sf = (rflags & X86_FLAG_SF) != 0;
    s->of = (rflags & X86_FLAG_OF) != 0;
    s->df = (rflags & X86_FLAG_DF) != 0;
    s->rflags_rest = (rflags & X86_FLAGS_KEPT) | X86_FLAGS_FIXED;
}

// GuestContext names its registers; the state numbers them.
#define CONTEXT_GPRS(X)                                                                            \
    X(0, rax) X(1, rcx) X(2, rdx) X(3, rbx) X(4, rsp) X(5, rbp) X(6, rsi) X(7, rdi) X(8, r8) X(9, r9) \
    X(10, r10) X(11, r11) X(12, r12) X(13, r13) X(14, r14) X(15, r15)

enum { XSAVE_HEADER = 512, XSAVE_LEGACY_COMPONENTS = 3 }; // x87 and SSE: XSTATE_BV bits 0 and 1

void x86_cpu_state_save(const X86CpuState *s, GuestContext *ctx) {
#define SAVE_GPR(n, name) ctx->name = s->gpr[n];
    CONTEXT_GPRS(SAVE_GPR)
#undef SAVE_GPR
    ctx->rip = s->rip;
    ctx->rflags = x86_cpu_state_rflags(s);
    if (ctx->xsave && ctx->xsave_size >= sizeof s->fx) {
        memcpy(ctx->xsave, s->fx, sizeof s->fx);
        if (ctx->xsave_size >= XSAVE_HEADER + 8) {
            uint64_t bv;
            memcpy(&bv, ctx->xsave + XSAVE_HEADER, sizeof bv);
            bv |= XSAVE_LEGACY_COMPONENTS;
            memcpy(ctx->xsave + XSAVE_HEADER, &bv, sizeof bv);
        }
    }
}

void x86_cpu_state_load(X86CpuState *s, const GuestContext *ctx) {
#define LOAD_GPR(n, name) s->gpr[n] = ctx->name;
    CONTEXT_GPRS(LOAD_GPR)
#undef LOAD_GPR
    s->rip = ctx->rip;
    x86_cpu_state_set_rflags(s, ctx->rflags);
    if (ctx->xsave && ctx->xsave_size >= sizeof s->fx) {
        memcpy(s->fx, ctx->xsave, sizeof s->fx);
        if (ctx->xsave_size >= XSAVE_HEADER + 8) {
            uint64_t bv;
            memcpy(&bv, ctx->xsave + XSAVE_HEADER, sizeof bv);
            if (!(bv & 1)) x86_x87_init(s->fx);
            if (!(bv & 2)) memset(s->fx + X86_FX_XMM, 0, 256);
        }
        x86_x87_normalize(s->fx);
    }
}

// Linux's signals and codes on x86-64, and the exceptions behind them (sigcontext's trapno).
enum {
    SIGILL_ = 4, SIGTRAP_ = 5, SIGBUS_ = 7, SIGFPE_ = 8, SIGSEGV_ = 11,
    ILL_ILLOPN_ = 2, FPE_INTDIV_ = 1, SEGV_MAPERR_ = 1, SEGV_ACCERR_ = 2, BUS_ADRERR_ = 2, SI_KERNEL_ = 0x80,
    FPE_FLTDIV_ = 3, FPE_FLTOVF_ = 4, FPE_FLTUND_ = 5, FPE_FLTRES_ = 6, FPE_FLTINV_ = 7,
    TRAP_DE = 0, TRAP_BP = 3, TRAP_UD = 6, TRAP_SS = 12, TRAP_GP = 13, TRAP_PF = 14, TRAP_MF = 16,
    PF_PROT = 1, PF_WRITE = 2, PF_USER = 4, PF_INSTR = 16,
};

// Linux's si_code of #MF (fpu__exception_code): the first of the unmasked exceptions pending, in
// its order.
static uint64_t x87_error_code(const X86CpuState *s) {
    unsigned fcw = (unsigned)(s->fx[0] | s->fx[1] << 8), fsw = (unsigned)(s->fx[2] | s->fx[3] << 8);
    unsigned e = fsw & ~fcw;
    if (e & 0x01) return FPE_FLTINV_;
    if (e & 0x04) return FPE_FLTDIV_;
    if (e & 0x08) return FPE_FLTOVF_;
    if (e & 0x12) return FPE_FLTUND_;
    if (e & 0x20) return FPE_FLTRES_;
    return 0;
}

static void trap(X86CpuState *s, uint64_t signal, uint64_t code, uint64_t addr, uint64_t trapno, uint64_t error) {
    s->exit_kind = X86_EXIT_TRAP;
    s->exit_info[0] = signal;
    s->exit_info[1] = code;
    s->exit_info[2] = addr;
    s->exit_info[3] = trapno | error << 32;
}

int x86_cpu_run_block(X86CpuState *s, IrInterp *in, const IrBlock *b, const IrMemory *mem) {
    IrExit exit;
    if (ir_interp_run(in, b, s, mem, &exit)) return -1;
    return x86_cpu_exit(s, &exit);
}

int x86_cpu_exit(X86CpuState *s, const IrExit *e) {
    IrExit exit = *e;
    memset(s->exit_info, 0, sizeof s->exit_info);
    switch ((IrExitKind)exit.kind) {
    case IR_EXIT_JUMP: s->exit_kind = X86_EXIT_MISS; break;
    case IR_EXIT_SYSCALL: s->exit_kind = X86_EXIT_SYSCALL; break;
    case IR_EXIT_FAULT:
        // A non-canonical address is the CPU's #GP before any page is looked at, #SS in the
        // stack's segment (Linux: SIGBUS).
        if (exit.fault != IR_FAULT_GENERAL && exit.stack && (uint64_t)((int64_t)(exit.info << 16) >> 16) != exit.info) {
            trap(s, SIGBUS_, SI_KERNEL_, 0, TRAP_SS, 0);
        } else if (exit.fault == IR_FAULT_BUS) {
            trap(s, SIGBUS_, BUS_ADRERR_, exit.info, TRAP_PF, PF_USER | (exit.write ? PF_WRITE : 0));
        } else if (exit.fault == IR_FAULT_GENERAL || (uint64_t)((int64_t)(exit.info << 16) >> 16) != exit.info) {
            trap(s, SIGSEGV_, SI_KERNEL_, 0, TRAP_GP, 0);
        } else {
            int prot = exit.fault == IR_FAULT_ACCERR;
            trap(s, SIGSEGV_, prot ? SEGV_ACCERR_ : SEGV_MAPERR_, exit.info, TRAP_PF,
                 (prot ? PF_PROT : 0) | (exit.write ? PF_WRITE : 0) | PF_USER);
        }
        break;
    case IR_EXIT_TRAP:
        switch ((IrTrapKind)exit.trap) {
        case IR_TRAP_DIVIDE: trap(s, SIGFPE_, FPE_INTDIV_, exit.pc, TRAP_DE, 0); break;
        case IR_TRAP_BREAKPOINT: trap(s, SIGTRAP_, SI_KERNEL_, 0, TRAP_BP, 0); break;
        case IR_TRAP_GENERAL: trap(s, SIGSEGV_, SI_KERNEL_, 0, TRAP_GP, 0); break;
        case IR_TRAP_FETCH: trap(s, SIGSEGV_, SEGV_MAPERR_, exit.info, TRAP_PF, PF_USER | PF_INSTR); break;
        case IR_TRAP_FLOAT: trap(s, SIGFPE_, x87_error_code(s), exit.pc, TRAP_MF, 0); break;
        default: trap(s, SIGILL_, ILL_ILLOPN_, exit.pc, TRAP_UD, 0); break; // illegal, unimplemented
        }
        break;
    }
    return (int)s->exit_kind;
}
