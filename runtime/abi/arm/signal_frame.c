// ARM's Linux ABI (EABI) for the programs an AArch64 process runs in AArch32 state, as arm64's
// compat layer gives it (abi/guest_abi.h; refactor/58-arm32.md): system call return and restart,
// the signal frames of arch/arm64/kernel/signal32.c (struct compat_sigframe and
// compat_rt_sigframe) with their VFP record, and the registers as ptrace and snapshots see them.

#include "abi/arm/context.h"
#include "abi/guest_abi.h"
#include "core/linux_errno.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
    PAGE_SIZE = 4096,
    MINSIGSTKSZ_ARM = 2048,
    SIGNAL_BUS = 7, SIGNAL_SEGV = 11,
    CPSR_IT = ARM_CPSR_IT_LOW | ARM_CPSR_IT_HIGH,
};
static const uint32_t CPSR_FLAGS = ARM_CPSR_N | ARM_CPSR_Z | ARM_CPSR_C | ARM_CPSR_V | ARM_CPSR_Q | ARM_CPSR_GE |
                                   ARM_CPSR_IT_LOW | ARM_CPSR_IT_HIGH | ARM_CPSR_T;

typedef struct {
    uint32_t trap_no, error_code, oldmask;
    uint32_t r[16], cpsr;
    uint32_t fault_address;
} SigContext;

typedef struct {
    uint32_t sp;
    int32_t flags;
    uint32_t size;
} StackT;

typedef struct {
    uint32_t magic, size;
    uint64_t d[32];
    uint32_t fpscr, reserved;
    uint32_t fpexc, fpinst, fpinst2, pad;
} VfpRecord;

typedef struct {
    uint32_t flags, link;
    StackT stack;
    SigContext mcontext;
    uint32_t sigmask[2];
    uint32_t unused[30];
    _Alignas(8) VfpRecord vfp; // uc_regspace: the records, then a zero magic
    uint32_t end_magic, end_size;
    unsigned char regspace[512 - sizeof(VfpRecord) - 8];
} UContext;

typedef struct {
    UContext uc;
    uint32_t retcode[2];
} SigFrame;

typedef struct {
    LinuxSigInfo32 info;
    SigFrame sig;
} RtSigFrame;

enum { VFP_MAGIC = 0x56465001, LEGACY_FLAGS = 0x5ac3c35a };
_Static_assert(sizeof(SigContext) == 84, "struct compat_sigcontext");
_Static_assert(sizeof(VfpRecord) == 288 && offsetof(VfpRecord, fpexc) == 272, "struct compat_vfp_sigframe");
_Static_assert(offsetof(UContext, vfp) == 232 && sizeof(UContext) == 744, "struct compat_ucontext");

static uint64_t program_counter(const GuestContext *regs) { return regs->r[15]; }
static uint64_t stack_pointer(const GuestContext *regs) { return regs->r[13]; }
static void set_stack_pointer(GuestContext *regs, uint64_t sp) { regs->r[13] = (uint32_t)sp; }
static int64_t syscall_value(const GuestContext *regs) { return (int32_t)regs->r[0]; }
static void syscall_return(GuestContext *regs, int64_t value) { regs->r[0] = (uint32_t)value; }

static void syscall_arguments(const GuestContext *regs, uint64_t args[6]) {
    for (int i = 1; i < 6; ++i) args[i] = regs->r[i];
}

static void before_svc(GuestContext *regs) { regs->r[15] -= regs->cpsr & ARM_CPSR_T ? 2 : 4; }

// r7 still holds the number: only r0, the result, changed.
static void syscall_restart(GuestContext *regs, uint64_t number) {
    (void)number;
    before_svc(regs);
    regs->r[0] = regs->orig_r0;
}

static void syscall_entry_view(GuestContext *regs) { (void)regs; }

static void syscall_rerun(GuestContext *regs, uint64_t number) {
    (void)number;
    before_svc(regs);
    regs->orig_r0 = regs->r[0];
}

static GuestContext *context_save(const GuestContext *regs) {
    GuestContext *saved = malloc(sizeof(*saved) + GUEST_ARM_VECTOR_BYTES);
    if (!saved) return NULL;
    saved->d = regs->d ? (unsigned char (*)[8])(saved + 1) : NULL;
    guest_context_copy(saved, regs);
    return saved;
}

static void context_load(GuestContext *regs, const GuestContext *saved) { guest_context_copy(regs, saved); }

// ---- The frames ---------------------------------------------------------------------------------

static void fill_ucontext(const GuestContext *regs, const KernelSignalDelivery *delivery, UContext *uc) {
    SigContext *sc = &uc->mcontext;
    memcpy(sc->r, regs->r, sizeof(sc->r));
    sc->cpsr = regs->cpsr;
    sc->oldmask = (uint32_t)delivery->saved_mask;
    if (delivery->signal == SIGNAL_SEGV || delivery->signal == SIGNAL_BUS)
        sc->fault_address = (uint32_t)delivery->info.ssi_addr;
    uc->sigmask[0] = (uint32_t)delivery->saved_mask;
    uc->sigmask[1] = (uint32_t)(delivery->saved_mask >> 32);
    uc->vfp.magic = VFP_MAGIC;
    uc->vfp.size = sizeof(uc->vfp);
    uc->vfp.fpscr = regs->fpscr;
    uc->vfp.fpexc = 1u << 30; // enabled
    if (regs->d) memcpy(uc->vfp.d, regs->d, sizeof(uc->vfp.d));
}

static int frame_push(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery) {
    if (!delivery->restorer) return -LINUX_EFAULT;
    int rt = (delivery->action.flags & LINUX_SA_SIGINFO) != 0;
    uint32_t top = delivery->stack ? (uint32_t)delivery->stack : regs->r[13];
    size_t size = rt ? sizeof(RtSigFrame) : sizeof(SigFrame);
    if (top < size) return -LINUX_EFAULT;
    uint32_t sp = (uint32_t)(top - size) & ~7u;
    RtSigFrame frame;
    memset(&frame, 0, sizeof(frame));
    fill_ucontext(regs, delivery, &frame.sig.uc);
    if (rt) {
        LinuxSigInfo info;
        kernel_siginfo_encode(&delivery->info, &info);
        kernel_siginfo_to_compat32(&info, &frame.info, delivery->info.child_event);
        frame.sig.uc.stack = (StackT){.sp = (uint32_t)delivery->altstack.ss_sp, .flags = delivery->altstack.ss_flags,
                                      .size = (uint32_t)delivery->altstack.ss_size};
    } else {
        frame.sig.uc.flags = LEGACY_FLAGS;
    }
    if (guest_copy_out(memory, sp, rt ? (const void *)&frame : (const void *)&frame.sig, size)) return -LINUX_EFAULT;
    regs->r[0] = (uint32_t)delivery->signal;
    if (rt) {
        regs->r[1] = sp + (uint32_t)offsetof(RtSigFrame, info);
        regs->r[2] = sp + (uint32_t)offsetof(RtSigFrame, sig);
    }
    uint32_t handler = (uint32_t)delivery->action.handler;
    regs->r[13] = sp;
    regs->r[14] = (uint32_t)delivery->restorer;
    regs->r[15] = handler & (handler & 1 ? ~1u : ~3u);
    regs->cpsr = (regs->cpsr & ~(uint32_t)(ARM_CPSR_T | CPSR_IT)) | (handler & 1 ? ARM_CPSR_T : 0);
    return 0;
}

static int restore(const UContext *uc, GuestContext *regs, uint64_t *mask) {
    if (uc->vfp.magic != VFP_MAGIC || uc->vfp.size != sizeof(uc->vfp)) return -LINUX_EFAULT;
    memcpy(regs->r, uc->mcontext.r, sizeof(regs->r));
    regs->cpsr = (uc->mcontext.cpsr & CPSR_FLAGS) | ARM_CPSR_USER;
    regs->fpscr = uc->vfp.fpscr;
    if (regs->d) memcpy(regs->d, uc->vfp.d, sizeof(uc->vfp.d));
    *mask = uc->sigmask[0] | (uint64_t)uc->sigmask[1] << 32;
    return 0;
}

static int frame_pop(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs, uint64_t *mask,
                     LinuxStackT *altstack) {
    (void)layout;
    RtSigFrame frame;
    if (regs->r[13] & 7 || guest_copy_in(memory, regs->r[13], &frame, sizeof(frame)) ||
        restore(&frame.sig.uc, regs, mask))
        return -LINUX_EFAULT;
    const StackT *stack = &frame.sig.uc.stack;
    *altstack = (LinuxStackT){.ss_sp = stack->sp, .ss_flags = stack->flags, .ss_size = stack->size};
    return 0;
}

static int frame_pop_legacy(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                            uint64_t *mask, LinuxStackT *altstack) {
    (void)layout, (void)altstack;
    SigFrame frame;
    if (regs->r[13] & 7 || guest_copy_in(memory, regs->r[13], &frame, sizeof(frame))) return -LINUX_EFAULT;
    return restore(&frame.uc, regs, mask);
}

// ---- The registers in a snapshot (GuestAbi.context_encode) --------------------------------------
//
// Record format 1, little-endian: u32 format; r0..r15, cpsr, the system call's original r0, fpscr
// (u32 each); D0..D31 (8 bytes each).

enum { RECORD_FORMAT = 1, RECORD_WORDS = 1 + 16 + 3, RECORD_BYTES = RECORD_WORDS * 4 + GUEST_ARM_VECTOR_BYTES };

static size_t context_encode(const GuestContext *regs, unsigned char *out, size_t capacity) {
    if (capacity < RECORD_BYTES) return RECORD_BYTES;
    uint32_t words[RECORD_WORDS] = {RECORD_FORMAT};
    memcpy(words + 1, regs->r, sizeof(regs->r));
    words[17] = regs->cpsr, words[18] = regs->orig_r0, words[19] = regs->fpscr;
    memcpy(out, words, sizeof(words));
    if (regs->d) memcpy(out + sizeof(words), regs->d, GUEST_ARM_VECTOR_BYTES);
    else memset(out + sizeof(words), 0, GUEST_ARM_VECTOR_BYTES);
    return RECORD_BYTES;
}

static int context_decode(GuestContext *regs, const unsigned char *in, size_t size) {
    uint32_t words[RECORD_WORDS];
    if (size < RECORD_BYTES) return -LINUX_EINVAL;
    memcpy(words, in, sizeof(words));
    if (words[0] != RECORD_FORMAT) return -LINUX_EINVAL;
    memcpy(regs->r, words + 1, sizeof(regs->r));
    regs->cpsr = (words[17] & CPSR_FLAGS) | ARM_CPSR_USER, regs->orig_r0 = words[18], regs->fpscr = words[19];
    if (regs->d) memcpy(regs->d, in + sizeof(words), GUEST_ARM_VECTOR_BYTES);
    return 0;
}

// ---- ptrace's view ------------------------------------------------------------------------------

// struct pt_regs of arch/arm: r0..r15, cpsr, orig_r0.
enum { PTRACE_REGS_BYTES = 18 * 4, PTRACE_VFP_BYTES = GUEST_ARM_VECTOR_BYTES + 4 };

static void ptrace_regs_get(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out) {
    (void)bases, (void)syscall;
    uint32_t view[18];
    memcpy(view, regs->r, sizeof(regs->r));
    view[16] = regs->cpsr, view[17] = regs->orig_r0;
    memcpy(out, view, sizeof(view));
}

static int ptrace_regs_set(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in) {
    (void)bases, (void)syscall;
    uint32_t view[18];
    memcpy(view, in, sizeof(view));
    memcpy(regs->r, view, sizeof(regs->r));
    regs->cpsr = (view[16] & CPSR_FLAGS) | ARM_CPSR_USER;
    regs->orig_r0 = view[17];
    return 0;
}

// The VFP registers as NT_ARM_VFP has them: D0..D31, FPSCR.
static void ptrace_fpregs_get(const GuestContext *regs, void *out) {
    memset(out, 0, PTRACE_VFP_BYTES);
    if (regs->d) memcpy(out, regs->d, GUEST_ARM_VECTOR_BYTES);
    memcpy((unsigned char *)out + GUEST_ARM_VECTOR_BYTES, &regs->fpscr, 4);
}

static int ptrace_fpregs_set(GuestContext *regs, const void *in) {
    if (regs->d) memcpy(regs->d, in, GUEST_ARM_VECTOR_BYTES);
    memcpy(&regs->fpscr, (const unsigned char *)in + GUEST_ARM_VECTOR_BYTES, 4);
    return 0;
}

const GuestAbi guest_abi_arm = {
    .machine = GUEST_ARM,
    .page_size = PAGE_SIZE,
    .task_size = GUEST_ARM_TASK_SIZE,
    .arena_start = 0,
    .arena_end = GUEST_ARM_TASK_SIZE,
    .min_signal_stack = MINSIGSTKSZ_ARM,
    .program_counter = program_counter,
    .stack_pointer = stack_pointer,
    .set_stack_pointer = set_stack_pointer,
    .syscall_value = syscall_value,
    .syscall_return = syscall_return,
    .syscall_arguments = syscall_arguments,
    .syscall_restart = syscall_restart,
    .restart_kind = guest_restart_x86_64, // its calls run as x86-64's (core/syscall_compat32.c)
    .context_save = context_save,
    .context_load = context_load,
    .signal_frame_push = frame_push,
    .signal_frame_pop = frame_pop,
    .signal_frame_pop_legacy = frame_pop_legacy,
    .context_encode = context_encode,
    .context_decode = context_decode,
    .ptrace_regs_bytes = PTRACE_REGS_BYTES,
    .ptrace_fpregs_bytes = PTRACE_VFP_BYTES,
    .ptrace_regs_get = ptrace_regs_get,
    .ptrace_regs_set = ptrace_regs_set,
    .ptrace_fpregs_get = ptrace_fpregs_get,
    .ptrace_fpregs_set = ptrace_fpregs_set,
    .syscall_entry_view = syscall_entry_view,
    .syscall_rerun = syscall_rerun,
    .audit_arch = 0x40000028, // AUDIT_ARCH_ARM
};
