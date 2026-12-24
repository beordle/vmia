// IA-32's Linux ABI on an x86-64 CPU, as Linux's IA32_EMULATION gives it to a 32-bit process
// (abi/guest_abi.h; refactor/57-ia32.md): system call return and restart with IA-32's numbers, and
// the signal frames of arch/x86/kernel/signal_32.c (struct sigframe_ia32 and rt_sigframe_ia32),
// whose fpstate is the 64-bit kernel's image (frame.h) after the i387 header those frames add.
// The registers are x86-64's GuestContext: in compatibility mode the guest's are its low halves.

#include "abi/x86_64/ptrace.h"
#include "frame.h"
#include "../../core/linux_errno.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

enum {
    INT80_BYTES = 2, // int $0x80, cd 80
    PAGE_SIZE = 4096,
    TASK_SIZE = 0xffffe000, // IA32_PAGE_OFFSET
    USER32_CS = 0x23, USER32_DS = 0x2b,
    UC_FP_XSTATE = 1,
    FREGS_BYTES = 112, // struct fregs_state: the i387 header before the image
    X86_FXSR_MAGIC = 0,
    MINSIGSTKSZ_IA32 = 2048,
    NR_SIGRETURN = 119, NR_RT_SIGRETURN = 173,
};
static const uint32_t HANDLER_CLEARS = 0x100 | 0x400 | 0x10000; // TF, DF, RF
static const uint32_t FIX_EFLAGS = 0x1 | 0x4 | 0x10 | 0x40 | 0x80 | 0x100 | 0x400 | 0x800 | 0x10000 | 0x40000;

typedef struct {
    uint16_t gs, gsh, fs, fsh, es, esh, ds, dsh;
    uint32_t di, si, bp, sp, bx, dx, cx, ax, trapno, err, ip;
    uint16_t cs, csh;
    uint32_t flags, sp_at_signal;
    uint16_t ss, ssh;
    uint32_t fpstate, oldmask, cr2;
} SigContext32;

typedef struct {
    uint32_t sp;
    int32_t flags;
    uint32_t size;
} StackT32;

typedef struct {
    uint32_t flags, link;
    StackT32 stack;
    SigContext32 mcontext;
    uint32_t sigmask[2];
} UContext32;

typedef struct {
    uint32_t pretcode;
    int32_t sig;
    uint32_t pinfo, puc;
    LinuxSigInfo32 info;
    UContext32 uc;
    unsigned char retcode[8];
} RtSigFrame32;

typedef struct {
    uint32_t pretcode;
    int32_t sig;
    SigContext32 sc;
    unsigned char fpstate_unused[624]; // struct _fpstate_32, never written: the fpstate goes elsewhere
    uint32_t extramask;
    unsigned char retcode[8];
} SigFrame32;

_Static_assert(sizeof(SigContext32) == 88, "struct sigcontext_32");
_Static_assert(sizeof(UContext32) == 116, "struct ucontext_ia32");
_Static_assert(sizeof(RtSigFrame32) == 268 && offsetof(RtSigFrame32, uc) == 144, "struct rt_sigframe_ia32");
_Static_assert(sizeof(SigFrame32) == 732, "struct sigframe_ia32");

static uint64_t program_counter(const GuestContext *regs) { return (uint32_t)regs->rip; }
static uint64_t stack_pointer(const GuestContext *regs) { return (uint32_t)regs->rsp; }
static void set_stack_pointer(GuestContext *regs, uint64_t sp) { regs->rsp = (uint32_t)sp; }
static int64_t syscall_value(const GuestContext *regs) { return (int32_t)regs->rax; }
static void syscall_return(GuestContext *regs, int64_t value) { regs->rax = (uint32_t)value; }

static void syscall_restart(GuestContext *regs, uint64_t number) {
    regs->rip -= INT80_BYTES;
    regs->rax = (uint32_t)number;
}

static void syscall_entry_view(GuestContext *regs) { regs->rax = (uint32_t)-LINUX_ENOSYS; }
static void syscall_rerun(GuestContext *regs, uint64_t number) { syscall_restart(regs, number); }

// Each IA-32 call restarts as the x86-64 call it runs as: core asks with that call's number
// (core/task/sys_signal.c), UINT64_MAX for one that has none.
static GuestRestart restart_kind(uint64_t number) {
    return number == UINT64_MAX ? GUEST_RESTART_NO_HANDLER : guest_abi_x86_64.restart_kind(number);
}

// ---- The i387 header (struct fregs_state) -------------------------------------------------------
//
// Linux puts it before the image of an IA-32 frame (convert_from_fxsr), and a sigreturn takes the
// x87 state from it, over the image's (convert_to_fxsr). The image's legacy area is FXSAVE64's:
// FCW 0, FSW 2, abridged FTW 4, FOP 6, FIP 8, FDP 16, ST0..ST7 from 32, 16 bytes apart.

static uint16_t get16(const unsigned char *at) { return (uint16_t)(at[0] | at[1] << 8); }

static uint32_t full_tag_word(const unsigned char *fx) {
    unsigned top = (get16(fx + 2) >> 11) & 7;
    uint32_t tags = 0xffff0000u;
    for (unsigned i = 0; i < 8; ++i) {
        unsigned tag = 3; // empty
        if (fx[4] >> i & 1) {
            const unsigned char *st = fx + 32 + ((i - top) & 7) * 16;
            unsigned exponent = get16(st + 8) & 0x7fff;
            int zero = !memcmp(st, "\0\0\0\0\0\0\0\0", 8);
            tag = exponent == 0x7fff ? 2 : exponent == 0 ? (zero ? 1 : 2) : (st[7] & 0x80 ? 0 : 2);
        }
        tags |= (uint32_t)tag << (2 * i);
    }
    return tags;
}

static void fregs_header(const GuestContext *regs, const unsigned char *fx, unsigned char out[FREGS_BYTES]) {
    uint32_t words[7] = {0xffff0000u | get16(fx), 0xffff0000u | get16(fx + 2), full_tag_word(fx), 0, 0, 0, 0};
    uint64_t fip, fdp;
    memcpy(&fip, fx + 8, sizeof(fip));
    memcpy(&fdp, fx + 16, sizeof(fdp));
    words[3] = (uint32_t)fip;
    words[4] = regs->cs ? regs->cs : USER32_CS; // what a 64-bit kernel has of FCS
    words[5] = (uint32_t)fdp;
    words[6] = 0xffff0000u | (regs->ds ? regs->ds : USER32_DS);
    memcpy(out, words, sizeof(words));
    for (unsigned i = 0; i < 8; ++i) memcpy(out + 28 + i * 10, fx + 32 + i * 16, 10);
    uint16_t status = get16(fx + 2), magic = X86_FXSR_MAGIC;
    memcpy(out + 108, &status, sizeof(status));
    memcpy(out + 110, &magic, sizeof(magic));
}

// The header's x87 state into the engine's legacy area (convert_to_fxsr), x87 then in use.
static void fregs_restore(GuestContext *regs, const unsigned char in[FREGS_BYTES]) {
    unsigned char *fx = regs->xsave;
    uint32_t words[7];
    memcpy(words, in, sizeof(words));
    uint16_t fcw = (uint16_t)words[0], fsw = (uint16_t)words[1], fop = (uint16_t)((words[4] >> 16) & 0x7ff);
    uint8_t ftw = 0;
    for (unsigned i = 0; i < 8; ++i)
        if (((words[2] >> (2 * i)) & 3) != 3) ftw |= (uint8_t)(1u << i);
    uint64_t fip = words[3], fdp = words[5];
    memcpy(fx, &fcw, 2);
    memcpy(fx + 2, &fsw, 2);
    fx[4] = ftw;
    memcpy(fx + 6, &fop, 2);
    memcpy(fx + 8, &fip, 8);
    memcpy(fx + 16, &fdp, 8);
    for (unsigned i = 0; i < 8; ++i) {
        memcpy(fx + 32 + i * 16, in + 28 + i * 10, 10);
        memset(fx + 32 + i * 16 + 10, 0, 6);
    }
    if (regs->xsave_size >= GUEST_X86_XSTATE_LEGACY + GUEST_X86_XSTATE_HEADER) {
        uint64_t bv;
        memcpy(&bv, fx + GUEST_X86_XSTATE_LEGACY, sizeof(bv));
        bv |= 1;
        memcpy(fx + GUEST_X86_XSTATE_LEGACY, &bv, sizeof(bv));
    }
}

// ---- The frames ---------------------------------------------------------------------------------

static void sigcontext(const GuestContext *regs, uint64_t fpstate, uint32_t oldmask, SigContext32 *sc) {
    *sc = (SigContext32){
        .gs = regs->gs, .fs = regs->fs, .es = regs->es ? regs->es : USER32_DS, .ds = regs->ds ? regs->ds : USER32_DS,
        .di = (uint32_t)regs->rdi, .si = (uint32_t)regs->rsi, .bp = (uint32_t)regs->rbp, .sp = (uint32_t)regs->rsp,
        .bx = (uint32_t)regs->rbx, .dx = (uint32_t)regs->rdx, .cx = (uint32_t)regs->rcx, .ax = (uint32_t)regs->rax,
        .trapno = (uint32_t)regs->trapno, .err = (uint32_t)regs->error, .ip = (uint32_t)regs->rip,
        .cs = regs->cs ? regs->cs : USER32_CS, .flags = (uint32_t)regs->rflags, .sp_at_signal = (uint32_t)regs->rsp,
        .ss = regs->ss ? regs->ss : USER32_DS, .fpstate = (uint32_t)fpstate, .oldmask = oldmask,
        .cr2 = (uint32_t)regs->cr2,
    };
}

// Linux's ia32_setup_frame and ia32_setup_rt_frame: the fpstate below the stack (64-byte
// aligned, the i387 header before it), then the frame, so that ((sp + 4) & 15) == 0 as after a call.
static int frame_push(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery) {
    const GuestSignalLayout *layout = delivery->layout;
    int rt = (delivery->action.flags & LINUX_SA_SIGINFO) != 0;
    // Without SA_RESTORER the handler returns into the vDSO: core chose its trampoline for the
    // frame (KernelProcess.vdso_sigreturn, vdso_sigreturn_legacy).
    uint64_t restorer = delivery->restorer;
    if (!restorer) return -LINUX_EFAULT;
    uint64_t sp = delivery->stack ? delivery->stack : (uint32_t)regs->rsp;
    uint64_t fpstate = 0;
    size_t image_size = regs->xsave ? guest_signal_x86_fpstate_bytes(layout) : 0;
    if (image_size) {
        sp = (sp - image_size) & ~(uint64_t)(GUEST_X86_FPSTATE_ALIGN - 1);
        sp -= FREGS_BYTES;
        fpstate = sp;
    }
    size_t frame_size = rt ? sizeof(RtSigFrame32) : sizeof(SigFrame32);
    sp = ((sp - frame_size + 4) & ~(uint64_t)15) - 4;
    if (delivery->stack_base && sp <= delivery->stack_base) return -LINUX_EFAULT;
    if (sp >= TASK_SIZE) return -LINUX_EFAULT;
    if (fpstate) {
        unsigned char small[4096];
        size_t size = FREGS_BYTES + image_size;
        unsigned char *bytes = size <= sizeof(small) ? small : malloc(size);
        if (!bytes) return -LINUX_EFAULT;
        memset(bytes, 0, size);
        guest_x86_fpstate_image(layout, regs, bytes + FREGS_BYTES);
        fregs_header(regs, bytes + FREGS_BYTES, bytes);
        int error = guest_copy_out(memory, fpstate, bytes, size);
        if (bytes != small) free(bytes);
        if (error) return -LINUX_EFAULT;
    }
    uint32_t mask_low = (uint32_t)delivery->saved_mask, mask_high = (uint32_t)(delivery->saved_mask >> 32);
    if (rt) {
        RtSigFrame32 frame = {
            .pretcode = (uint32_t)restorer, .sig = delivery->signal,
            .pinfo = (uint32_t)(sp + offsetof(RtSigFrame32, info)), .puc = (uint32_t)(sp + offsetof(RtSigFrame32, uc)),
            .uc = {.flags = layout->xstate.features ? UC_FP_XSTATE : 0,
                   .stack = {.sp = (uint32_t)delivery->altstack.ss_sp, .flags = delivery->altstack.ss_flags,
                             .size = (uint32_t)delivery->altstack.ss_size},
                   .sigmask = {mask_low, mask_high}},
            .retcode = {0xb8, NR_RT_SIGRETURN, 0, 0, 0, 0xcd, 0x80, 0}, // movl $173,%eax; int $0x80
        };
        sigcontext(regs, fpstate, mask_low, &frame.uc.mcontext);
        LinuxSigInfo info;
        kernel_siginfo_encode(&delivery->info, &info);
        kernel_siginfo_to_compat(&info, &frame.info, delivery->info.child_event);
        if (guest_copy_out(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
        regs->rdx = (uint32_t)frame.pinfo;
        regs->rcx = (uint32_t)frame.puc;
    } else {
        SigFrame32 frame = {
            .pretcode = (uint32_t)restorer, .sig = delivery->signal, .extramask = mask_high,
            .retcode = {0x58, 0xb8, NR_SIGRETURN, 0, 0, 0, 0xcd, 0x80}, // popl %eax; movl $119,%eax; int $0x80
        };
        sigcontext(regs, fpstate, mask_low, &frame.sc);
        if (guest_copy_out(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
        regs->rdx = regs->rcx = 0;
    }
    regs->rax = (uint32_t)delivery->signal; // -mregparm=3
    regs->rsp = sp;
    regs->rip = (uint32_t)delivery->action.handler;
    regs->cs = USER32_CS;
    regs->ss = regs->ds = regs->es = USER32_DS;
    regs->rflags &= ~(uint64_t)HANDLER_CLEARS;
    if (regs->xsave) guest_x86_fpstate_init(regs);
    return 0;
}

// Linux's ia32_restore_sigcontext.
static int restore_sigcontext(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                              const SigContext32 *sc) {
    // The engine runs Linux's two user code segments (a handler may return into 64-bit code).
    uint16_t cs = (uint16_t)(sc->cs | 3);
    if ((cs != USER32_CS && cs != 0x33) || (sc->ss | 3) != USER32_DS) return -LINUX_EFAULT;
    regs->gs = sc->gs;
    regs->fs = sc->fs;
    regs->ds = sc->ds;
    regs->es = sc->es;
    regs->rdi = sc->di, regs->rsi = sc->si, regs->rbp = sc->bp, regs->rsp = sc->sp;
    regs->rbx = sc->bx, regs->rdx = sc->dx, regs->rcx = sc->cx, regs->rax = sc->ax;
    regs->rip = sc->ip;
    regs->cs = cs;
    regs->ss = USER32_DS;
    regs->rflags = (regs->rflags & ~(uint64_t)FIX_EFLAGS) | (sc->flags & FIX_EFLAGS);
    if (!regs->xsave) return 0;
    if (!sc->fpstate) {
        guest_x86_fpstate_init(regs); // Linux's fpu__clear_user_states
        return 0;
    }
    if (guest_x86_fpstate_restore(memory, layout, regs, (uint64_t)sc->fpstate + FREGS_BYTES)) return -LINUX_EFAULT;
    unsigned char header[FREGS_BYTES];
    if (guest_copy_in(memory, sc->fpstate, header, sizeof(header))) return -LINUX_EFAULT;
    fregs_restore(regs, header);
    return 0;
}

// rt_sigreturn (173): the frame whose pretcode the handler's ret popped.
static int frame_pop(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs, uint64_t *mask,
                     LinuxStackT *altstack) {
    uint64_t frame_at = (uint32_t)(regs->rsp - 4);
    RtSigFrame32 frame;
    if (guest_copy_in(memory, frame_at, &frame, sizeof(frame))) return -LINUX_EFAULT;
    if (restore_sigcontext(memory, layout, regs, &frame.uc.mcontext)) return -LINUX_EFAULT;
    *mask = frame.uc.sigmask[0] | (uint64_t)frame.uc.sigmask[1] << 32;
    *altstack = (LinuxStackT){.ss_sp = frame.uc.stack.sp, .ss_flags = frame.uc.stack.flags,
                              .ss_size = frame.uc.stack.size};
    return 0;
}

// sigreturn (119): the frame below pretcode and the signal number, which __kernel_sigreturn
// popped. The alternate stack stays as it is (*altstack untouched).
static int frame_pop_legacy(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                            uint64_t *mask, LinuxStackT *altstack) {
    (void)altstack;
    uint64_t frame_at = (uint32_t)(regs->rsp - 8);
    SigFrame32 frame;
    if (guest_copy_in(memory, frame_at, &frame, sizeof(frame))) return -LINUX_EFAULT;
    if (restore_sigcontext(memory, layout, regs, &frame.sc)) return -LINUX_EFAULT;
    *mask = frame.sc.oldmask | (uint64_t)frame.extramask << 32;
    return 0;
}

// ---- ptrace's view (arch/x86/kernel/ptrace.c, getreg32 and putreg32) ---------------------------

// The flags a tracer may change (Linux's FLAG_MASK): CF, PF, AF, ZF, SF, TF, DF, OF, RF, AC.
#define IA32_FLAG_MASK (0x1u | 0x4u | 0x10u | 0x40u | 0x80u | 0x100u | 0x400u | 0x800u | 0x10000u | 0x40000u)

typedef struct {
    uint32_t ebx, ecx, edx, esi, edi, ebp, eax, ds, es, fs, gs, orig_eax, eip, cs, eflags, esp, ss;
} LinuxIa32PtraceRegs; // struct user_regs_struct32: each selector a 16-bit field and 16 of padding

// struct user_i387_ia32_struct (the i387 header without its status word); struct user32, and where
// its u_debugreg are.
enum { IA32_I387_BYTES = 108, IA32_USER_BYTES = 284, IA32_USER_DEBUGREG = 252 };
_Static_assert(sizeof(LinuxIa32PtraceRegs) == 68, "user_regs_struct32");

static void ptrace_regs_get(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out) {
    (void)bases; // IA-32's thread pointers are its segments' bases
    LinuxIa32PtraceRegs view = {
        .ebx = (uint32_t)regs->rbx, .ecx = (uint32_t)regs->rcx, .edx = (uint32_t)regs->rdx,
        .esi = (uint32_t)regs->rsi, .edi = (uint32_t)regs->rdi, .ebp = (uint32_t)regs->rbp,
        .eax = (uint32_t)regs->rax, .ds = regs->ds ? regs->ds : USER32_DS, .es = regs->es ? regs->es : USER32_DS,
        .fs = regs->fs, .gs = regs->gs, .orig_eax = (uint32_t)syscall, .eip = (uint32_t)regs->rip,
        .cs = regs->cs ? regs->cs : USER32_CS, .eflags = (uint32_t)regs->rflags, .esp = (uint32_t)regs->rsp,
        .ss = regs->ss ? regs->ss : USER32_DS,
    };
    memcpy(out, &view, sizeof(view));
}

// A selector a user task may load (Linux's invalid_selector): the null one, or one of privilege 3.
static int user_selector(uint32_t value) { return value <= 0xffff && (!value || (value & 3) == 3); }

static int ptrace_regs_set(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in) {
    (void)bases;
    LinuxIa32PtraceRegs view;
    memcpy(&view, in, sizeof(view));
    uint32_t cs = regs->cs ? regs->cs : USER32_CS, ss = regs->ss ? regs->ss : USER32_DS;
    // A data selector changes as putreg32 lets it (FS and GS bring their bases as the thread's
    // context is loaded again); CS and SS stay what they are: another code segment would be another
    // mode, which the engine does not switch to (refactor/57-ia32.md).
    if (view.cs != cs || view.ss != ss || !user_selector(view.ds) || !user_selector(view.es) ||
        !user_selector(view.fs) || !user_selector(view.gs))
        return -LINUX_EIO;
    regs->rbx = view.ebx, regs->rcx = view.ecx, regs->rdx = view.edx, regs->rsi = view.esi;
    regs->rdi = view.edi, regs->rbp = view.ebp, regs->rax = view.eax;
    regs->ds = (uint16_t)view.ds, regs->es = (uint16_t)view.es, regs->fs = (uint16_t)view.fs;
    regs->gs = (uint16_t)view.gs;
    regs->rip = view.eip, regs->rsp = view.esp;
    regs->rflags = (regs->rflags & ~(uint64_t)IA32_FLAG_MASK) | (view.eflags & IA32_FLAG_MASK);
    *syscall = (int32_t)view.orig_eax; // sign-extended, as putreg32 has it
    return 0;
}

static void ptrace_fpregs_get(const GuestContext *regs, void *out) {
    unsigned char header[FREGS_BYTES], empty[512] = {0};
    empty[0] = 0x7f, empty[1] = 0x03; // an FXSAVE image of a fresh x87 (FCW 0x37f)
    const unsigned char *fx = regs->xsave && regs->xsave_size >= sizeof(empty) ? regs->xsave : empty;
    fregs_header(regs, fx, header);
    memcpy(out, header, IA32_I387_BYTES);
}

static int ptrace_fpregs_set(GuestContext *regs, const void *in) {
    if (!regs->xsave || regs->xsave_size < 512) return -LINUX_EIO;
    unsigned char header[FREGS_BYTES] = {0};
    memcpy(header, in, IA32_I387_BYTES);
    fregs_restore(regs, header);
    return 0;
}

const GuestAbi guest_abi_ia32 = {
    .machine = GUEST_I386,
    .page_size = PAGE_SIZE,
    .task_size = TASK_SIZE,
    .arena_start = 0,
    .arena_end = TASK_SIZE,
    .min_signal_stack = MINSIGSTKSZ_IA32,
    .program_counter = program_counter,
    .stack_pointer = stack_pointer,
    .set_stack_pointer = set_stack_pointer,
    .syscall_value = syscall_value,
    .syscall_return = syscall_return,
    .syscall_restart = syscall_restart,
    .restart_kind = restart_kind,
    .context_save = guest_x86_context_save,
    .context_load = guest_x86_context_load,
    .signal_frame_push = frame_push,
    .signal_frame_pop = frame_pop,
    .signal_frame_pop_legacy = frame_pop_legacy,
    .context_encode = guest_x86_context_encode,
    .context_decode = guest_x86_context_decode,
    // IA-32's view (user_regs_struct32, user_i387_ia32_struct, struct user32): a tracer sees it
    // through PTRACE_GETREGSET, and a 32-bit tracer through GETREGS and PEEKUSER too; a 64-bit one
    // sees x86-64's there (ptrace_other).
    .ptrace_regs_bytes = sizeof(LinuxIa32PtraceRegs),
    .ptrace_fpregs_bytes = IA32_I387_BYTES,
    .ptrace_user_bytes = IA32_USER_BYTES,
    .ptrace_user_debug = IA32_USER_DEBUGREG,
    .ptrace_regs_get = ptrace_regs_get,
    .ptrace_regs_set = ptrace_regs_set,
    .ptrace_fpregs_get = ptrace_fpregs_get,
    .ptrace_fpregs_set = ptrace_fpregs_set,
    .ptrace_xstate_get = guest_x86_xstate_regset_get,
    .ptrace_xstate_set = guest_x86_xstate_regset_set,
    .ptrace_single_step = guest_x86_ptrace_single_step,
    .ptrace_debugreg_get = guest_x86_ptrace_debugreg_get,
    .ptrace_debugreg_set = guest_x86_ptrace_debugreg_set,
    .syscall_entry_view = syscall_entry_view,
    .syscall_rerun = syscall_rerun,
    .audit_arch = 0x40000003, // AUDIT_ARCH_I386
    .ptrace_other = &guest_abi_x86_64,
};
