// AArch32's Linux ABI on an AArch64 CPU, as arm64 Linux's CONFIG_COMPAT gives it to a 32-bit ARM
// process (abi/guest_abi.h; refactor/58-aarch32.md): system call return and restart with ARM EABI's
// numbers, and the signal frames of arch/arm64/kernel/signal32.c (struct compat_sigframe and
// compat_rt_sigframe, the VFP state in uc_regspace).
//
// The registers are AArch64's GuestContext, as arm64 Linux keeps a compat task's in pt_regs: r0..r14
// are the low halves of x0..x14 (r13 = SP, r14 = LR), pc the address without the Thumb bit, and
// pstate the AArch32 CPSR (M[4] set: AArch32, T, IT, GE, Q, NZCV). D(2n) and D(2n+1) are the halves
// of V(n); FPSCR is FPSR's status bits and FPCR's control bits.

#include "context.h"
#include "../guest_abi.h"
#include "../../core/linux_errno.h"

#include <stddef.h>
#include <string.h>

enum {
    SVC_ARM_BYTES = 4, SVC_THUMB_BYTES = 2,
    PAGE_SIZE = 4096,
    MINSIGSTKSZ_ARM = 2048,
    VFP_MAGIC = 0x56465001u,
    UC_FLAGS_SIGFRAME = 0x5ac3c35au, // what a non-rt frame's uc_flags holds (arch/arm/kernel/signal.c)
    FPEXC_EN = 1u << 30,
    // FPSCR = FPSR's cumulative and comparison bits, FPCR's control bits (VFP_FPSCR_*_MASK).
    FPSCR_STAT = 0xf800009fu, FPSCR_CTRL = 0x07f79f00u,
};

// CPSR (PSR_AA32_*).
#define PSR_MODE32 0x00000010u // M[4]: AArch32 (USR mode is 0x10)
#define PSR_T 0x00000020u
#define PSR_E 0x00000200u
#define PSR_IT ((3u << 25) | (0x3fu << 10))
#define PSR_GE (0xfu << 16)
#define PSR_Q (1u << 27)
#define PSR_NZCV 0xf0000000u
#define PSR_F 0xff000000u // the flags byte: NZCV, Q, IT[1:0], J
// What a user may hold and sigreturn may restore (valid_user_regs for a compat task): user mode,
// little-endian, the condition flags and the execution state bits.
#define PSR_USER (PSR_NZCV | PSR_Q | PSR_IT | PSR_GE | PSR_T)

typedef struct {
    uint32_t trap_no, error_code, oldmask;
    uint32_t r[16]; // arm_r0..arm_r10, arm_fp, arm_ip, arm_sp, arm_lr, arm_pc
    uint32_t cpsr, fault_address;
} SigContext32;

typedef struct {
    uint32_t sp;
    int32_t flags;
    uint32_t size;
} StackT32;

// struct compat_vfp_sigframe (struct vfp_sigframe on arm): the first record of uc_regspace, after
// which a zero word ends the list.
typedef struct {
    uint32_t magic, size;
    uint64_t fpregs[32];
    uint32_t fpscr;
    uint32_t pad; // struct user_vfp is 8-aligned
    uint32_t fpexc, fpinst, fpinst2;
    uint32_t pad2;
} VfpSigFrame;

typedef struct {
    uint32_t flags, link;
    StackT32 stack;
    SigContext32 mcontext;
    uint32_t sigmask[2];
    int32_t unused[30];
    _Alignas(8) uint32_t regspace[128];
} UContext32;

typedef struct {
    UContext32 uc;
    uint32_t retcode[2];
} SigFrame32;

typedef struct {
    LinuxSigInfo32 info;
    SigFrame32 sig;
} RtSigFrame32;

_Static_assert(sizeof(SigContext32) == 84, "struct compat_sigcontext");
_Static_assert(sizeof(VfpSigFrame) == 288 && offsetof(VfpSigFrame, fpexc) == 272, "struct compat_vfp_sigframe");
_Static_assert(offsetof(UContext32, mcontext) == 20 && offsetof(UContext32, sigmask) == 104 &&
               offsetof(UContext32, regspace) == 232 && sizeof(UContext32) == 744, "struct compat_ucontext");
_Static_assert(sizeof(SigFrame32) == 752 && sizeof(RtSigFrame32) == 880, "struct compat_(rt_)sigframe");

static int thumb(const GuestContext *regs) { return (regs->pstate & PSR_T) != 0; }

static uint64_t program_counter(const GuestContext *regs) { return (uint32_t)regs->pc; }
static uint64_t stack_pointer(const GuestContext *regs) { return (uint32_t)regs->x[13]; }
static void set_stack_pointer(GuestContext *regs, uint64_t sp) { regs->x[13] = (uint32_t)sp; }
static int64_t syscall_value(const GuestContext *regs) { return (int32_t)regs->x[0]; }
static void syscall_return(GuestContext *regs, int64_t value) { regs->x[0] = (uint32_t)value; }

// r7 still holds the number: only r0, the result, changed. Back by the size of the SVC that made
// the call, Thumb's or ARM's.
static void syscall_restart(GuestContext *regs, uint64_t number) {
    (void)number;
    regs->pc = (uint32_t)(regs->pc - (thumb(regs) ? SVC_THUMB_BYTES : SVC_ARM_BYTES));
    regs->x[0] = (uint32_t)regs->orig_x0;
}

// arm64 Linux shows a compat task's registers as the call found them, as its own.
static void syscall_entry_view(GuestContext *regs) { (void)regs; }

static void syscall_rerun(GuestContext *regs, uint64_t number) {
    (void)number;
    regs->pc = (uint32_t)(regs->pc - (thumb(regs) ? SVC_THUMB_BYTES : SVC_ARM_BYTES));
    regs->orig_x0 = (uint32_t)regs->x[0];
}

// Each ARM call restarts as the AArch64 call it runs as: core asks with that call's number, as for
// IA-32 (core/task/sys_signal.c), UINT64_MAX for one that has none.
static GuestRestart restart_kind(uint64_t number) {
    return number == UINT64_MAX ? GUEST_RESTART_NO_HANDLER : guest_abi_aarch64.restart_kind(number);
}

// ---- Signal frames (compat_setup_sigframe, compat_restore_sigframe) ----------------------------

static void save_vfp(const GuestContext *regs, VfpSigFrame *vfp) {
    memset(vfp, 0, sizeof(*vfp));
    vfp->magic = VFP_MAGIC;
    vfp->size = sizeof(*vfp);
    if (regs->v)
        for (unsigned i = 0; i < 16; ++i) memcpy(&vfp->fpregs[2 * i], regs->v[i], 16); // D2n, D2n+1 = V(n)
    vfp->fpscr = (regs->fpsr & FPSCR_STAT) | (regs->fpcr & FPSCR_CTRL);
    vfp->fpexc = FPEXC_EN;
}

static int restore_vfp(GuestContext *regs, const VfpSigFrame *vfp) {
    if (vfp->magic != VFP_MAGIC || vfp->size != sizeof(*vfp)) return -LINUX_EFAULT;
    if (regs->v)
        for (unsigned i = 0; i < 16; ++i) memcpy(regs->v[i], &vfp->fpregs[2 * i], 16);
    regs->fpsr = vfp->fpscr & FPSCR_STAT;
    regs->fpcr = vfp->fpscr & FPSCR_CTRL;
    return 0;
}

static void save_sigframe(const GuestContext *regs, const KernelSignalDelivery *delivery, UContext32 *uc) {
    SigContext32 *sc = &uc->mcontext;
    for (unsigned i = 0; i < 15; ++i) sc->r[i] = (uint32_t)regs->x[i];
    sc->r[15] = (uint32_t)regs->pc;
    sc->cpsr = (uint32_t)regs->pstate;
    // error_code is the fault's syndrome (thread.fault_code); fault_address what si_addr reports.
    sc->error_code = (uint32_t)delivery->fault_esr;
    int signal = delivery->signal;
    if (signal == 4 || signal == 5 || signal == 7 || signal == 8 || signal == 11) // ILL, TRAP, BUS, FPE, SEGV
        sc->fault_address = (uint32_t)delivery->info.ssi_addr;
    sc->oldmask = (uint32_t)delivery->saved_mask;
    uc->sigmask[0] = (uint32_t)delivery->saved_mask;
    uc->sigmask[1] = (uint32_t)(delivery->saved_mask >> 32);
    VfpSigFrame vfp;
    save_vfp(regs, &vfp);
    memcpy(uc->regspace, &vfp, sizeof(vfp)); // the zero end_magic after it is the memset's
}

static int frame_push(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery) {
    int rt = (delivery->action.flags & LINUX_SA_SIGINFO) != 0;
    size_t size = rt ? sizeof(RtSigFrame32) : sizeof(SigFrame32);
    uint64_t top = delivery->stack ? delivery->stack : (uint32_t)regs->x[13];
    uint64_t sp = (top - size) & ~(uint64_t)7;
    if (sp > top || (delivery->stack_base && sp < delivery->stack_base)) return -LINUX_EFAULT;
    uint32_t handler = (uint32_t)delivery->action.handler;
    int handler_thumb = handler & 1;
    // Where the handler returns: SA_RESTORER's, or the sigpage's code for this kind of frame in the
    // handler's instruction set (compat_setup_return: words 0 and 2 sigreturn in ARM and Thumb, 3
    // and 5 rt_sigreturn).
    uint64_t retcode;
    if (delivery->action.flags & LINUX_SA_RESTORER) {
        retcode = (uint32_t)delivery->action.restorer;
    } else {
        if (!delivery->restorer) return -LINUX_EFAULT;
        unsigned index = (unsigned)handler_thumb << 1;
        if (rt) index += 3;
        retcode = delivery->restorer + (index << 2) + (unsigned)handler_thumb;
    }
    RtSigFrame32 frame;
    memset(&frame, 0, sizeof(frame));
    SigFrame32 *sig = &frame.sig;
    if (rt) {
        LinuxSigInfo info;
        kernel_siginfo_encode(&delivery->info, &info);
        kernel_siginfo_to_compat(&info, &frame.info, delivery->info.child_event);
        sig->uc.stack = (StackT32){.sp = (uint32_t)delivery->altstack.ss_sp, .flags = delivery->altstack.ss_flags,
                                   .size = (uint32_t)delivery->altstack.ss_size};
    } else {
        sig->uc.flags = UC_FLAGS_SIGFRAME;
    }
    save_sigframe(regs, delivery, &sig->uc);
    const void *bytes = rt ? (const void *)&frame : (const void *)sig;
    if (guest_copy_out(memory, sp, bytes, size)) return -LINUX_EFAULT;
    // The handler starts in its own instruction set, outside any IT block, with the flags byte clear.
    uint32_t cpsr = ((uint32_t)regs->pstate & ~(PSR_F | PSR_E | PSR_IT | PSR_T)) | PSR_MODE32;
    if (handler_thumb) cpsr |= PSR_T;
    regs->x[0] = (uint32_t)delivery->signal;
    if (rt) {
        regs->x[1] = (uint32_t)(sp + offsetof(RtSigFrame32, info));
        regs->x[2] = (uint32_t)(sp + offsetof(RtSigFrame32, sig.uc));
    }
    regs->x[13] = (uint32_t)sp;
    regs->x[14] = (uint32_t)retcode;
    regs->pc = handler & ~1u;
    regs->pstate = cpsr;
    return 0;
}

static int restore_sigframe(GuestContext *regs, const UContext32 *uc, uint64_t *mask) {
    VfpSigFrame vfp;
    memcpy(&vfp, uc->regspace, sizeof(vfp));
    if (restore_vfp(regs, &vfp)) return -LINUX_EFAULT;
    const SigContext32 *sc = &uc->mcontext;
    for (unsigned i = 0; i < 15; ++i) regs->x[i] = sc->r[i];
    regs->pc = sc->r[15];
    // Anything but a user-mode AArch32 CPSR is forced back to one (valid_user_regs): the frame
    // cannot raise the privilege or leave AArch32.
    regs->pstate = (sc->cpsr & PSR_USER) | PSR_MODE32;
    if (regs->pstate & PSR_T) regs->pc &= ~(uint64_t)1;
    else regs->pc &= ~(uint64_t)3;
    *mask = uc->sigmask[0] | (uint64_t)uc->sigmask[1] << 32;
    return 0;
}

// rt_sigreturn (173): the rt frame at the stack pointer, which must be 8-aligned as it was pushed.
static int frame_pop(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs, uint64_t *mask,
                     LinuxStackT *altstack) {
    (void)layout;
    uint64_t sp = (uint32_t)regs->x[13];
    if (sp & 7) return -LINUX_EFAULT;
    RtSigFrame32 frame;
    if (guest_copy_in(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    if (restore_sigframe(regs, &frame.sig.uc, mask)) return -LINUX_EFAULT;
    *altstack = (LinuxStackT){.ss_sp = frame.sig.uc.stack.sp, .ss_flags = frame.sig.uc.stack.flags,
                              .ss_size = frame.sig.uc.stack.size};
    return 0;
}

// sigreturn (119): the frame a handler without SA_SIGINFO got. The alternate stack stays as it is.
static int frame_pop_legacy(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                            uint64_t *mask, LinuxStackT *altstack) {
    (void)layout;
    (void)altstack;
    uint64_t sp = (uint32_t)regs->x[13];
    if (sp & 7) return -LINUX_EFAULT;
    SigFrame32 frame;
    if (guest_copy_in(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    return restore_sigframe(regs, &frame.uc, mask);
}

// The same GuestContext as AArch64's: its copies and its snapshot record are AArch64's.
static GuestContext *context_save(const GuestContext *regs) { return guest_abi_aarch64.context_save(regs); }
static void context_load(GuestContext *regs, const GuestContext *saved) { guest_abi_aarch64.context_load(regs, saved); }

// ---- ptrace's view (arch/arm64/kernel/ptrace.c, compat_gpr_get and compat_vfp_get) -------------
//
// NT_PRSTATUS of a compat task is 18 words: r0..r15, cpsr, orig_r0. NT_ARM_VFP is D0..D31 and
// FPSCR (VFP_STATE_SIZE); a compat task has no NT_PRFPREG, so core's NT_PRFPREG view of this ABI is
// NT_ARM_VFP's until core names that regset itself (refactor/58-aarch32.md, section 5).

enum { ARM_REGS_WORDS = 18, ARM_VFP_BYTES = 32 * 8 + 4 };

static void ptrace_regs_get(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out) {
    (void)bases;
    (void)syscall; // orig_r0 is what the call found in r0, in or out of one
    uint32_t view[ARM_REGS_WORDS];
    for (unsigned i = 0; i < 15; ++i) view[i] = (uint32_t)regs->x[i];
    view[15] = (uint32_t)regs->pc;
    view[16] = (uint32_t)regs->pstate;
    view[17] = (uint32_t)regs->orig_x0;
    memcpy(out, view, sizeof(view));
}

static int ptrace_regs_set(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in) {
    (void)bases;
    (void)syscall;
    uint32_t view[ARM_REGS_WORDS];
    memcpy(view, in, sizeof(view));
    for (unsigned i = 0; i < 15; ++i) regs->x[i] = view[i];
    regs->pc = view[15];
    regs->pstate = (view[16] & PSR_USER) | PSR_MODE32;
    regs->orig_x0 = view[17];
    return 0;
}

static void ptrace_fpregs_get(const GuestContext *regs, void *out) {
    VfpSigFrame vfp;
    save_vfp(regs, &vfp);
    memcpy(out, vfp.fpregs, sizeof(vfp.fpregs));
    memcpy((unsigned char *)out + sizeof(vfp.fpregs), &vfp.fpscr, sizeof(vfp.fpscr));
}

static int ptrace_fpregs_set(GuestContext *regs, const void *in) {
    VfpSigFrame vfp;
    save_vfp(regs, &vfp);
    memcpy(vfp.fpregs, in, sizeof(vfp.fpregs));
    memcpy(&vfp.fpscr, (const unsigned char *)in + sizeof(vfp.fpregs), sizeof(vfp.fpscr));
    return restore_vfp(regs, &vfp);
}

const GuestAbi guest_abi_arm32 = {
    .machine = GUEST_ARM,
    .page_size = PAGE_SIZE,
    .task_size = UINT64_C(0x100000000), // TASK_SIZE_32 with 4 KiB pages
    .arena_start = 0,
    .arena_end = UINT64_C(0xffff0000), // below the vectors page
    .min_signal_stack = MINSIGSTKSZ_ARM,
    .program_counter = program_counter,
    .stack_pointer = stack_pointer,
    .set_stack_pointer = set_stack_pointer,
    .syscall_value = syscall_value,
    .syscall_return = syscall_return,
    .syscall_restart = syscall_restart,
    .restart_kind = restart_kind,
    .signal_frame_push = frame_push,
    .signal_frame_pop = frame_pop,
    .signal_frame_pop_legacy = frame_pop_legacy,
    .context_save = context_save,
    .context_load = context_load,
    // No snapshot record yet: AArch64's keeps NZCV alone of PSTATE, and an AArch32 thread's CPSR
    // (T, IT, GE, Q) would be lost; a snapshot of an AArch32 program is refused (58-aarch32.md).
    .ptrace_regs_bytes = ARM_REGS_WORDS * 4,
    .ptrace_fpregs_bytes = ARM_VFP_BYTES,
    .ptrace_regs_get = ptrace_regs_get,
    .ptrace_regs_set = ptrace_regs_set,
    .ptrace_fpregs_get = ptrace_fpregs_get,
    .ptrace_fpregs_set = ptrace_fpregs_set,
    .syscall_entry_view = syscall_entry_view,
    .syscall_rerun = syscall_rerun,
    .audit_arch = 0x40000028, // AUDIT_ARCH_ARM
    .ptrace_other = &guest_abi_aarch64,
};
