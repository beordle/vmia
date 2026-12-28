// The AArch64 Linux ABI for core/ (abi/guest_abi.h): system call return and restart, and the
// signal frame, laid out as Linux's struct rt_sigframe (arch/arm64/kernel/signal.c) with the
// frame record above it, and the records of the guest's CPU model in it (abi/signal_layout.h).

#include "abi/aarch64/ptrace.h"
#include "context.h"
#include "../guest_abi.h"
#include "../../core/linux_errno.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#undef PAGE_SIZE
#undef FPSIMD_MAGIC
#undef ESR_MAGIC
enum {
    SVC_BYTES = 4,
    LINUX_MINSIGSTKSZ = 5120,
    PAGE_SIZE = 16384, // the page size macOS hosts have (guest_abi.h)
    NZCV = 0xf0000000u,
    FPSIMD_MAGIC = 0x46508001u,
    ESR_MAGIC = 0x45535201u,
    RESERVED_BYTES = GUEST_AARCH64_RESERVED_BYTES,
};

// struct fpsimd_context, the first record of the reserved area; a zero header ends the list.
typedef struct {
    uint32_t magic, size;
    uint32_t fpsr, fpcr;
    _Alignas(16) unsigned char vregs[32][16];
} FpsimdContext;

typedef struct {
    uint64_t fault_address;
    uint64_t regs[31], sp, pc, pstate;
    _Alignas(16) unsigned char reserved[RESERVED_BYTES];
} SigContext;

typedef struct {
    uint64_t flags, link;
    LinuxStackT stack;
    uint64_t sigmask;
    unsigned char unused[128 - sizeof(uint64_t)]; // the rest of a 1024-bit sigset_t
    SigContext mcontext;
} UContext;

typedef struct {
    LinuxSigInfo info;
    UContext uc;
} RtSigFrame;

// struct esr_context: the syndrome of the fault the signal reports.
typedef struct {
    uint32_t magic, size;
    uint64_t esr;
} EsrContext;

// What the handler's x29 points at: the interrupted code's frame pointer and return address.
typedef struct {
    uint64_t fp, lr;
} FrameRecord;

_Static_assert(sizeof(FpsimdContext) == GUEST_AARCH64_FPSIMD_BYTES, "struct fpsimd_context");
_Static_assert(sizeof(EsrContext) == GUEST_AARCH64_ESR_BYTES, "struct esr_context");
_Static_assert(sizeof(FrameRecord) == GUEST_AARCH64_FRAME_RECORD_BYTES, "struct frame_record");
_Static_assert(offsetof(RtSigFrame, uc.mcontext) == 304 &&
               offsetof(RtSigFrame, uc.mcontext.reserved) == GUEST_AARCH64_RESERVED_OFFSET &&
               sizeof(RtSigFrame) == GUEST_AARCH64_RT_SIGFRAME_BYTES, "struct rt_sigframe");
_Static_assert(offsetof(struct GuestContext, pstate) == 33 * sizeof(uint64_t), "sigcontext order");

static uint64_t program_counter(const GuestContext *regs) { return regs->pc; }
static uint64_t stack_pointer(const GuestContext *regs) { return regs->sp; }

static void set_stack_pointer(GuestContext *regs, uint64_t sp) { regs->sp = sp; }

static int64_t syscall_value(const GuestContext *regs) { return (int64_t)regs->x[0]; }

static void syscall_return(GuestContext *regs, int64_t value) { regs->x[0] = (uint64_t)value; }

// Linux's arm64 reads the first from orig_x0, the call's first argument (x0 holds its result), which
// args[0] holds already.
static void syscall_arguments(const GuestContext *regs, uint64_t args[6]) {
    for (int i = 1; i < 6; ++i) args[i] = regs->x[i];
}

// x8 still holds the number: only x0, the result, changed.
static void syscall_restart(GuestContext *regs, uint64_t number) {
    (void)number;
    regs->pc -= SVC_BYTES;
    regs->x[0] = regs->orig_x0;
}

// Linux's arm64 shows the registers as the call found them: x0 is its first argument.
static void syscall_entry_view(GuestContext *regs) { (void)regs; }

// The instruction again, with x0 as the tracer left it (not orig_x0, as a restart has it); x8, the
// number, is the register's.
static void syscall_rerun(GuestContext *regs, uint64_t number) {
    (void)number;
    regs->pc -= SVC_BYTES;
    regs->orig_x0 = regs->x[0];
}

static GuestContext *context_save(const GuestContext *regs) {
    GuestContext *saved = malloc(sizeof(*saved) + GUEST_AARCH64_VECTOR_BYTES);
    if (!saved) return NULL;
    saved->v = regs->v ? (unsigned char (*)[16])(saved + 1) : NULL;
    guest_context_copy(saved, regs);
    return saved;
}

static void context_load(GuestContext *regs, const GuestContext *saved) { guest_context_copy(regs, saved); }

static GuestRestart restart_kind(uint64_t number) {
    switch (number) {
    case 137: case 139: // rt_sigtimedwait, rt_sigreturn
        return GUEST_RESTART_NEVER;
    // fcntl, ioctl, flock, openat, read, write, readv, writev, pread64, pwrite64, preadv, pwritev,
    // waitid, futex, accept, connect, sendto, recvfrom, sendmsg, recvmsg, accept4, recvmmsg, wait4, sendmmsg,
    // truncate, mq_timedsend, mq_timedreceive
    case 25: case 29: case 32: case 56: case 63: case 64: case 65: case 66: case 67: case 68: case 69: case 70:
    case 95: case 98: case 202: case 203: case 206: case 207: case 211: case 212: case 242: case 243: case 260: case 269:
    case 45: case 182: case 183:
        return GUEST_RESTART_SA_RESTART;
    default:
        return GUEST_RESTART_NO_HANDLER; // ppoll, pselect6, nanosleep, epoll_pwait, rt_sigsuspend, ...
    }
}

static int frame_push(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery) {
    if (!delivery->restorer) return -LINUX_EFAULT;
    uint64_t top = delivery->stack ? delivery->stack : regs->sp;
    uint64_t record = (top - sizeof(FrameRecord)) & ~(uint64_t)15;
    uint64_t sp = (record - sizeof(RtSigFrame)) & ~(uint64_t)15;
    if (sp > top) return -LINUX_EFAULT;
    RtSigFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.uc.stack = delivery->altstack;
    frame.uc.sigmask = delivery->saved_mask;
    SigContext *context = &frame.uc.mcontext;
    memcpy(context->regs, regs->x, sizeof(context->regs));
    context->sp = regs->sp;
    context->pc = regs->pc;
    context->pstate = regs->pstate & NZCV;
    // The records Linux writes for a CPU of the model: fpsimd_context, esr_context after a fault,
    // and the zeroed terminator. No model has SVE or SME (guest_signal_layout), so nothing else.
    FpsimdContext fpsimd = {.magic = FPSIMD_MAGIC, .size = sizeof(fpsimd), .fpsr = regs->fpsr, .fpcr = regs->fpcr};
    if (regs->v) memcpy(fpsimd.vregs, regs->v, sizeof(fpsimd.vregs));
    memcpy(context->reserved, &fpsimd, sizeof(fpsimd));
    if (delivery->fault_esr) {
        EsrContext esr = {.magic = ESR_MAGIC, .size = sizeof(esr), .esr = delivery->fault_esr};
        memcpy(context->reserved + sizeof(fpsimd), &esr, sizeof(esr));
    }
    if (delivery->action.flags & LINUX_SA_SIGINFO) kernel_siginfo_encode(&delivery->info, &frame.info);
    FrameRecord link = {.fp = regs->x[29], .lr = regs->x[30]};
    if (guest_copy_out(memory, sp, &frame, sizeof(frame)) || guest_copy_out(memory, record, &link, sizeof(link)))
        return -LINUX_EFAULT;
    regs->x[0] = (uint64_t)delivery->signal;
    if (delivery->action.flags & LINUX_SA_SIGINFO) {
        regs->x[1] = sp + offsetof(RtSigFrame, info);
        regs->x[2] = sp + offsetof(RtSigFrame, uc);
    }
    regs->sp = sp;
    regs->x[29] = record;
    regs->x[30] = delivery->restorer;
    regs->pc = delivery->action.handler;
    return 0;
}

static int frame_pop(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs, uint64_t *mask,
                     LinuxStackT *altstack) {
    (void)layout; // fpsimd_context is the only state a frame of any model gives back
    if (regs->sp & 15) return -LINUX_EFAULT; // as Linux's rt_sigreturn
    RtSigFrame frame;
    if (guest_copy_in(memory, regs->sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    const SigContext *context = &frame.uc.mcontext;
    FpsimdContext fpsimd;
    memcpy(&fpsimd, context->reserved, sizeof(fpsimd));
    if (fpsimd.magic != FPSIMD_MAGIC || fpsimd.size != sizeof(fpsimd)) return -LINUX_EFAULT;
    memcpy(regs->x, context->regs, sizeof(regs->x));
    regs->sp = context->sp;
    regs->pc = context->pc;
    regs->pstate = context->pstate & NZCV;
    regs->fpsr = fpsimd.fpsr;
    regs->fpcr = fpsimd.fpcr;
    if (regs->v) memcpy(regs->v, fpsimd.vregs, sizeof(fpsimd.vregs));
    *mask = frame.uc.sigmask;
    *altstack = frame.uc.stack;
    return 0;
}

// ---- The registers in a snapshot (GuestAbi.context_encode) --------------------------------------
//
// Record format 1, little-endian: u32 format; x0..x30, sp, pc, pstate and the system call's
// original x0 (u64 each); FPSR and FPCR (u32 each); V0..V31 (16 bytes each).

enum { CONTEXT_RECORD_FORMAT = 1, CONTEXT_RECORD_BYTES = 4 + 35 * 8 + 2 * 4 + GUEST_AARCH64_VECTOR_BYTES };

static void put(unsigned char *out, uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) out[i] = (unsigned char)(value >> (8 * i));
}

static uint64_t get(const unsigned char *in, int bytes) {
    uint64_t value = 0;
    for (int i = 0; i < bytes; ++i) value |= (uint64_t)in[i] << (8 * i);
    return value;
}

static size_t context_encode(const GuestContext *regs, unsigned char *out, size_t capacity) {
    if (capacity < CONTEXT_RECORD_BYTES) return CONTEXT_RECORD_BYTES;
    unsigned char *cursor = out;
    put(cursor, CONTEXT_RECORD_FORMAT, 4);
    cursor += 4;
    for (int i = 0; i < 31; ++i, cursor += 8) put(cursor, regs->x[i], 8);
    const uint64_t special[] = {regs->sp, regs->pc, regs->pstate, regs->orig_x0};
    for (int i = 0; i < 4; ++i, cursor += 8) put(cursor, special[i], 8);
    put(cursor, regs->fpsr, 4);
    put(cursor + 4, regs->fpcr, 4);
    cursor += 8;
    if (regs->v) memcpy(cursor, regs->v, GUEST_AARCH64_VECTOR_BYTES);
    else memset(cursor, 0, GUEST_AARCH64_VECTOR_BYTES);
    return CONTEXT_RECORD_BYTES;
}

static int context_decode(GuestContext *regs, const unsigned char *in, size_t size) {
    if (size < CONTEXT_RECORD_BYTES || get(in, 4) != CONTEXT_RECORD_FORMAT) return -LINUX_EINVAL;
    const unsigned char *cursor = in + 4;
    for (int i = 0; i < 31; ++i, cursor += 8) regs->x[i] = get(cursor, 8);
    regs->sp = get(cursor, 8);
    regs->pc = get(cursor + 8, 8);
    regs->pstate = get(cursor + 16, 8) & NZCV;
    regs->orig_x0 = get(cursor + 24, 8);
    cursor += 32;
    regs->fpsr = (uint32_t)get(cursor, 4);
    regs->fpcr = (uint32_t)get(cursor + 4, 4);
    cursor += 8;
    if (regs->v) memcpy(regs->v, cursor, GUEST_AARCH64_VECTOR_BYTES);
    return 0;
}

// audit_arch is AUDIT_ARCH_AARCH64.
#define GUEST_ABI_AARCH64(PAGE) { \
    .machine = GUEST_AARCH64, \
    .page_size = (PAGE), \
    .task_size = UINT64_C(1) << 48, \
    .arena_start = UINT64_C(0x8000000000), \
    .arena_end = UINT64_C(0x8200000000), \
    .min_signal_stack = LINUX_MINSIGSTKSZ, \
    .program_counter = program_counter, \
    .stack_pointer = stack_pointer, \
    .set_stack_pointer = set_stack_pointer, \
    .syscall_value = syscall_value, \
    .syscall_return = syscall_return, \
    .syscall_arguments = syscall_arguments, \
    .syscall_restart = syscall_restart, \
    .restart_kind = restart_kind, \
    .context_save = context_save, \
    .context_load = context_load, \
    .signal_frame_push = frame_push, \
    .signal_frame_pop = frame_pop, \
    .context_encode = context_encode, \
    .context_decode = context_decode, \
    .ptrace_regs_bytes = LINUX_AARCH64_REGS_BYTES, \
    .ptrace_fpregs_bytes = LINUX_AARCH64_FPREGS_BYTES, \
    .ptrace_regs_get = guest_aarch64_ptrace_regs_get, \
    .ptrace_regs_set = guest_aarch64_ptrace_regs_set, \
    .ptrace_fpregs_get = guest_aarch64_ptrace_fpregs_get, \
    .ptrace_fpregs_set = guest_aarch64_ptrace_fpregs_set, \
    .syscall_entry_view = syscall_entry_view, \
    .syscall_rerun = syscall_rerun, \
    .audit_arch = 0xc00000b7, \
}

const GuestAbi guest_abi_aarch64 = GUEST_ABI_AARCH64(PAGE_SIZE);
const GuestAbi guest_abi_aarch64_4k = GUEST_ABI_AARCH64(4096);
