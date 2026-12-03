// The x86-64 Linux ABI for core/ (abi/guest_abi.h): system call return and restart, and the
// signal frame, laid out as Linux's struct rt_sigframe (arch/x86/include/asm/sigframe.h).

#include "context.h"
#include "../guest_abi.h"
#include "../../core/errno_map.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
    SYSCALL_BYTES = 2, // the syscall instruction, 0f 05
    LINUX_MINSIGSTKSZ = 2048,
    PAGE_SIZE = 4096, // as on every x86-64 Linux
    MXCSR = 24, MXCSR_DEFAULT = 0x1f80,
    RED_ZONE = 128,
    UC_FP_XSTATE = 1, UC_SIGCONTEXT_SS = 2, UC_STRICT_RESTORE_SS = 4,
    USER_CS = 0x33, USER_SS = 0x2b,
    FP_XSTATE_MAGIC1 = 0x46505853, FP_XSTATE_MAGIC2 = 0x46505845,
    FXSAVE_SW_BYTES = 464, // where struct _fpx_sw_bytes is in the legacy area
    XSAVE_HEADER = 512,
};
// The flags a handler starts without (TF, DF, RF), and the ones sigreturn takes from the frame
// (FIX_EFLAGS: CF, PF, AF, ZF, SF, TF, DF, OF, RF, AC).
static const uint64_t HANDLER_CLEARS = 0x100 | 0x400 | 0x10000;
static const uint64_t FIX_EFLAGS = 0x1 | 0x4 | 0x10 | 0x40 | 0x80 | 0x100 | 0x400 | 0x800 | 0x10000 | 0x40000;

typedef struct {
    uint64_t general[18]; // GuestContext's r8 .. rflags
    uint16_t cs, gs, fs, ss;
    uint64_t error, trapno, oldmask, cr2;
    uint64_t fpstate;
    uint64_t reserved[8];
} SigContext;

typedef struct {
    uint64_t flags, link;
    LinuxStackT stack;
    SigContext mcontext;
    uint64_t sigmask;
} UContext;

typedef struct {
    uint64_t pretcode; // the restorer: the handler returns into rt_sigreturn
    UContext uc;
    LinuxSigInfo info;
} RtSigFrame;

typedef struct {
    uint32_t magic1, extended_size;
    uint64_t xfeatures;
    uint32_t xstate_size, padding[7];
} FpxSwBytes;

_Static_assert(offsetof(SigContext, fpstate) == 184 && sizeof(SigContext) == 256, "struct sigcontext");
_Static_assert(offsetof(RtSigFrame, uc.mcontext) == 48 && offsetof(RtSigFrame, uc.sigmask) == 304 &&
               offsetof(RtSigFrame, info) == 312 && sizeof(RtSigFrame) == 440, "struct rt_sigframe");
_Static_assert(offsetof(struct GuestContext, rflags) == 17 * sizeof(uint64_t), "sigcontext order");

static uint64_t stack_pointer(const GuestContext *regs) { return regs->rsp; }

static void set_stack_pointer(GuestContext *regs, uint64_t sp) { regs->rsp = sp; }

static int64_t syscall_value(const GuestContext *regs) { return (int64_t)regs->rax; }

static void syscall_return(GuestContext *regs, int64_t value) { regs->rax = (uint64_t)value; }

static void syscall_restart(GuestContext *regs, uint64_t number) {
    regs->rip -= SYSCALL_BYTES;
    regs->rax = number;
}

static GuestContext *context_save(const GuestContext *regs) {
    GuestContext *saved = malloc(sizeof(*saved) + 63 + regs->xsave_size);
    if (!saved) return NULL;
    saved->xsave = regs->xsave ? (unsigned char *)(((uintptr_t)(saved + 1) + 63) & ~(uintptr_t)63) : NULL;
    guest_context_copy(saved, regs);
    return saved;
}

static void context_load(GuestContext *regs, const GuestContext *saved) { guest_context_copy(regs, saved); }

static GuestRestart restart_kind(uint64_t number) {
    switch (number) {
    case 15: case 128: // rt_sigreturn, rt_sigtimedwait
        return GUEST_RESTART_NEVER;
    // read, write, ioctl, pread64, pwrite64, readv, writev, sendto, recvfrom, sendmsg, recvmsg,
    // accept, connect, wait4, fcntl, flock, accept4, preadv, pwritev, futex, waitid, openat, open
    case 0: case 1: case 16: case 17: case 18: case 19: case 20: case 44: case 45: case 46: case 47:
    case 43: case 42: case 61: case 72: case 73: case 288: case 295: case 296: case 202: case 247:
    case 257: case 2:
        return GUEST_RESTART_SA_RESTART;
    default:
        return GUEST_RESTART_NO_HANDLER; // pause, poll, select, nanosleep, epoll_wait, sigsuspend, ...
    }
}

static int frame_push(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery) {
    if (!delivery->restorer) return -LINUX_EFAULT; // x86-64 handlers need SA_RESTORER
    uint64_t sp = delivery->stack ? delivery->stack : regs->rsp - RED_ZONE;
    uint64_t fpstate = 0;
    size_t fpstate_size = regs->xsave ? regs->xsave_size + sizeof(uint32_t) : 0;
    if (fpstate_size) {
        sp = (sp - fpstate_size) & ~(uint64_t)63;
        fpstate = sp;
    }
    sp = ((sp - sizeof(RtSigFrame) + 8) & ~(uint64_t)15) - 8; // as after a call
    RtSigFrame frame = {
        .pretcode = delivery->restorer,
        .uc = {
            .flags = UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS | (fpstate ? UC_FP_XSTATE : 0),
            .stack = delivery->altstack,
            .mcontext = {.cs = USER_CS, .ss = USER_SS, .oldmask = delivery->saved_mask, .fpstate = fpstate},
            .sigmask = delivery->saved_mask,
        },
    };
    memcpy(frame.uc.mcontext.general, &regs->r8, sizeof(frame.uc.mcontext.general));
    kernel_siginfo_encode(&delivery->info, &frame.info);
    if (fpstate) {
        // The XSAVE image as Linux writes it: its size and features in the legacy area's
        // software-reserved bytes, and a second magic word after it.
        FpxSwBytes sw = {.magic1 = FP_XSTATE_MAGIC1, .extended_size = (uint32_t)fpstate_size,
                         .xstate_size = (uint32_t)regs->xsave_size};
        memcpy(&sw.xfeatures, regs->xsave + XSAVE_HEADER, sizeof(sw.xfeatures));
        uint32_t magic2 = FP_XSTATE_MAGIC2;
        if (guest_copy_out(memory, fpstate, regs->xsave, regs->xsave_size) ||
            guest_copy_out(memory, fpstate + FXSAVE_SW_BYTES, &sw, sizeof(sw)) ||
            guest_copy_out(memory, fpstate + regs->xsave_size, &magic2, sizeof(magic2)))
            return -LINUX_EFAULT;
    }
    if (guest_copy_out(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    regs->rdi = (uint64_t)delivery->signal;
    regs->rsi = sp + offsetof(RtSigFrame, info);
    regs->rdx = sp + offsetof(RtSigFrame, uc);
    regs->rax = 0;
    regs->rsp = sp;
    regs->rip = delivery->action.handler;
    regs->rflags &= ~HANDLER_CLEARS;
    // The handler starts with the processor's initial floating-point state.
    if (regs->xsave) {
        // Every component in its initial state (XSTATE_BV clear), but MXCSR, which XRSTOR loads
        // whatever XSTATE_BV says.
        uint64_t none = 0;
        uint32_t mxcsr = MXCSR_DEFAULT;
        if (regs->xsave_size >= XSAVE_HEADER + sizeof(none)) memcpy(regs->xsave + XSAVE_HEADER, &none, sizeof(none));
        memcpy(regs->xsave + MXCSR, &mxcsr, sizeof(mxcsr));
    }
    return 0;
}

// What came back from guest memory must not make XRSTOR fault: no reserved MXCSR bits, a
// standard-format header with nothing in its reserved bytes, and only components the engine uses.
static void sanitize_xsave(GuestContext *regs) {
    enum { XCOMP_BV = 520, HEADER_END = 576 };
    uint32_t mxcsr;
    memcpy(&mxcsr, regs->xsave + MXCSR, sizeof(mxcsr));
    mxcsr &= 0xffff; // every x86-64 processor has DAZ; the upper half is reserved
    memcpy(regs->xsave + MXCSR, &mxcsr, sizeof(mxcsr));
    if (regs->xsave_size < HEADER_END) return;
    uint64_t features;
    memcpy(&features, regs->xsave + XSAVE_HEADER, sizeof(features));
    features &= regs->xsave_features;
    memcpy(regs->xsave + XSAVE_HEADER, &features, sizeof(features));
    memset(regs->xsave + XCOMP_BV, 0, HEADER_END - XCOMP_BV);
}

static int frame_pop(const GuestMemory *memory, GuestContext *regs, uint64_t *mask, LinuxStackT *altstack) {
    uint64_t sp = regs->rsp - 8; // the handler's return popped pretcode
    RtSigFrame frame;
    if (guest_copy_in(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    uint64_t flags = regs->rflags;
    memcpy(&regs->r8, frame.uc.mcontext.general, sizeof(frame.uc.mcontext.general));
    regs->rflags = (flags & ~FIX_EFLAGS) | (regs->rflags & FIX_EFLAGS);
    uint64_t fpstate = frame.uc.mcontext.fpstate;
    if (fpstate && regs->xsave) {
        // Only the state the frame holds: the guest may have changed it, but not its size.
        unsigned char legacy[XSAVE_HEADER];
        if (guest_copy_in(memory, fpstate, legacy, sizeof(legacy))) return -LINUX_EFAULT;
        FpxSwBytes sw;
        memcpy(&sw, legacy + FXSAVE_SW_BYTES, sizeof(sw));
        size_t size = sw.magic1 == FP_XSTATE_MAGIC1 && sw.xstate_size <= regs->xsave_size ? sw.xstate_size :
                      sizeof(legacy);
        if (guest_copy_in(memory, fpstate, regs->xsave, size)) return -LINUX_EFAULT;
        sanitize_xsave(regs);
    }
    *mask = frame.uc.sigmask;
    *altstack = frame.uc.stack;
    return 0;
}

const GuestAbi guest_abi_x86_64 = {
    .machine = GUEST_X86_64,
    .page_size = PAGE_SIZE,
    .min_signal_stack = LINUX_MINSIGSTKSZ,
    .stack_pointer = stack_pointer,
    .set_stack_pointer = set_stack_pointer,
    .syscall_value = syscall_value,
    .syscall_return = syscall_return,
    .syscall_restart = syscall_restart,
    .restart_kind = restart_kind,
    .context_save = context_save,
    .context_load = context_load,
    .signal_frame_push = frame_push,
    .signal_frame_pop = frame_pop,
};
