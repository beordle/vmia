#include "abi/darwin/signal.h"
#include "abi/aarch64/context.h"
#include "core/linux_errno.h"
#include "core/task/signal.h"

#include <stddef.h>
#include <string.h>

#undef si_pid
#undef si_uid
#undef si_status
#undef si_addr
typedef struct {
    int32_t si_signo;
    int32_t si_errno;
    int32_t si_code;
    int32_t si_pid;
    uint32_t si_uid;
    int32_t si_status;
    uint64_t si_addr;
    uint8_t pad[72];
} DarwinArm64SigInfo;
_Static_assert(sizeof(DarwinArm64SigInfo) == 104, "Darwin siginfo_t size");

typedef struct {
    uint64_t ss_sp;
    uint64_t ss_size;
    int32_t ss_flags;
    uint32_t pad;
} DarwinArm64Stack;
_Static_assert(sizeof(DarwinArm64Stack) == 24, "Darwin stack_t size");

typedef struct {
    int32_t uc_onstack;
    uint32_t uc_sigmask;
    DarwinArm64Stack uc_stack;
    uint64_t uc_link;
    uint64_t uc_mcsize;
    uint64_t uc_mcontext;
} DarwinArm64UContext;
_Static_assert(sizeof(DarwinArm64UContext) == 56, "Darwin ucontext_t size");

typedef struct {
    struct {
        uint64_t far;
        uint32_t esr;
        uint32_t exception;
    } es;
    struct {
        uint64_t x[29];
        uint64_t fp;
        uint64_t lr;
        uint64_t sp;
        uint64_t pc;
        uint32_t cpsr;
        uint32_t flags;
    } ss;
    struct {
        uint8_t v[512];
        uint32_t fpsr;
        uint32_t fpcr;
        uint64_t pad;
    } ns;
} DarwinArm64MContext;
_Static_assert(sizeof(DarwinArm64MContext) == 816, "Darwin mcontext64 size");

typedef struct {
    DarwinArm64UContext context;
    DarwinArm64SigInfo info;
    DarwinArm64MContext machine;
} DarwinArm64SignalFrame;

int darwin_arm64_signal_frame_push(const GuestMemory *memory, GuestContext *regs,
                                   const KernelSignalDelivery *d, uint32_t darwin_saved_mask,
                                   int darwin_signo, int32_t darwin_status) {
    enum {
        RED_ZONE = 128,
        UC_FLAVOR = 30,
        DARWIN_SS_DISABLE = 4,
        DARWIN_SI_USER = 0x10001,
    };
    uint64_t top = d->stack ? d->stack : regs->sp;
    if (!d->action.restorer || top < sizeof(DarwinArm64SignalFrame) + RED_ZONE) return -LINUX_EFAULT;
    uint64_t sp = (top - RED_ZONE - sizeof(DarwinArm64SignalFrame)) & ~UINT64_C(15);
    if (sp < d->stack_base) return -LINUX_EFAULT;
    DarwinArm64SignalFrame frame = {0};
    DarwinArm64UContext *uc = &frame.context;
    uc->uc_sigmask = darwin_saved_mask;
    uc->uc_onstack = !!(d->altstack.ss_flags & LINUX_SS_ONSTACK);
    uc->uc_stack.ss_sp = d->altstack.ss_sp;
    uc->uc_stack.ss_size = d->altstack.ss_size;
    uc->uc_stack.ss_flags = d->altstack.ss_size ? uc->uc_onstack : DARWIN_SS_DISABLE;
    uc->uc_mcsize = sizeof(frame.machine);
    uc->uc_mcontext = sp + offsetof(DarwinArm64SignalFrame, machine);
    frame.info.si_signo = darwin_signo;
    frame.info.si_code = (d->info.ssi_code == LINUX_SI_USER || d->info.ssi_code == LINUX_SI_TKILL)
                             ? DARWIN_SI_USER
                             : d->info.ssi_code;
    frame.info.si_pid = (int32_t)d->info.ssi_pid;
    frame.info.si_uid = d->info.ssi_uid;
    frame.info.si_status = darwin_status;
    frame.info.si_addr = d->info.ssi_addr;
    memcpy(frame.machine.ss.x, regs->x, sizeof(frame.machine.ss.x));
    frame.machine.ss.fp = regs->x[29];
    frame.machine.ss.lr = regs->x[30];
    frame.machine.ss.sp = regs->sp;
    frame.machine.ss.pc = regs->pc;
    frame.machine.ss.cpsr = (uint32_t)regs->pstate;
    frame.machine.es.far = d->info.ssi_addr;
    frame.machine.es.esr = (uint32_t)d->fault_esr;
    frame.machine.ns.fpsr = regs->fpsr;
    frame.machine.ns.fpcr = regs->fpcr;
    if (regs->v) memcpy(frame.machine.ns.v, regs->v, sizeof(frame.machine.ns.v));
    if (guest_copy_out(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    regs->sp = sp;
    regs->pc = d->action.restorer;
    regs->x[0] = d->action.handler;
    regs->x[1] = UC_FLAVOR;
    regs->x[2] = (uint64_t)darwin_signo;
    regs->x[3] = sp + offsetof(DarwinArm64SignalFrame, info);
    regs->x[4] = sp + offsetof(DarwinArm64SignalFrame, context);
    regs->x[5] = 0;
    return 0;
}

int darwin_arm64_signal_frame_pop(const GuestMemory *memory, GuestContext *regs,
                                  uint64_t ucontext_addr, uint32_t *out_darwin_sigmask) {
    if (!memory || !regs) return -LINUX_EINVAL;
    DarwinArm64UContext uc;
    DarwinArm64MContext mc;
    if (guest_copy_in(memory, ucontext_addr, &uc, sizeof(uc)) ||
        uc.uc_mcsize != sizeof(mc) ||
        guest_copy_in(memory, uc.uc_mcontext, &mc, sizeof(mc)))
        return -LINUX_EFAULT;
    if (mc.ss.pc & 3) return -LINUX_EINVAL;
    memcpy(regs->x, mc.ss.x, sizeof(mc.ss.x));
    regs->x[29] = mc.ss.fp;
    regs->x[30] = mc.ss.lr;
    regs->sp = mc.ss.sp;
    regs->pc = mc.ss.pc;
    regs->pstate = mc.ss.cpsr & 0xf0000000u;
    regs->fpsr = mc.ns.fpsr;
    regs->fpcr = mc.ns.fpcr;
    if (regs->v) memcpy(regs->v, mc.ns.v, sizeof(mc.ns.v));
    if (out_darwin_sigmask) *out_darwin_sigmask = uc.uc_sigmask;
    return 0;
}

void darwin_arm64_thread_state_from_regs(const GuestContext *regs, uint32_t out[68]) {
    typedef struct {
        uint64_t x[29];
        uint64_t fp;
        uint64_t lr;
        uint64_t sp;
        uint64_t pc;
        uint32_t cpsr;
        uint32_t flags;
    } ArmThreadState64;
    _Static_assert(sizeof(ArmThreadState64) == 68 * sizeof(uint32_t), "ARM_THREAD_STATE64 size");
    ArmThreadState64 ts = {0};
    if (regs) {
        memcpy(ts.x, regs->x, sizeof(ts.x));
        ts.fp = regs->x[29];
        ts.lr = regs->x[30];
        ts.sp = regs->sp;
        ts.pc = regs->pc;
        ts.cpsr = (uint32_t)regs->pstate;
    }
    memcpy(out, &ts, sizeof(ts));
}
