// The x86-64 Linux ABI for core/ (abi/guest_abi.h): system call return and restart, and the
// signal frame, laid out as Linux's struct rt_sigframe (arch/x86/include/asm/sigframe.h) with the
// fpstate of the guest's CPU model (abi/signal_layout.h).

#include "abi/x86_64/ptrace.h"
#include "context.h"
#include "../guest_abi.h"
#include "../../core/linux_errno.h"
#include "frame.h"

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
    XSAVE_HEADER = GUEST_X86_XSTATE_LEGACY, XSAVE_HEADER_BYTES = GUEST_X86_XSTATE_HEADER, XSTATE_BV = XSAVE_HEADER,
    X87_SSE = 3, FCW_DEFAULT = 0x37f,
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
               offsetof(RtSigFrame, info) == 312 && sizeof(RtSigFrame) == GUEST_X86_RT_SIGFRAME_BYTES,
               "struct rt_sigframe");
_Static_assert(FXSAVE_SW_BYTES + sizeof(FpxSwBytes) == XSAVE_HEADER, "struct _fpx_sw_bytes");
_Static_assert(offsetof(struct GuestContext, rflags) == 17 * sizeof(uint64_t), "sigcontext order");
// GuestContext's r8 .. rflags as the bytes they are, copied at once: indexing &regs->r8 as an array
// would read past the one field it points into.
#define GENERAL(regs) ((unsigned char *)(regs) + offsetof(struct GuestContext, r8))

static uint64_t program_counter(const GuestContext *regs) { return regs->rip; }
static uint64_t stack_pointer(const GuestContext *regs) { return regs->rsp; }

static void set_stack_pointer(GuestContext *regs, uint64_t sp) { regs->rsp = sp; }

static void arch_prctl_done(GuestContext *regs, uint64_t code) {
    enum { ARCH_SET_GS = 0x1001, ARCH_SET_FS = 0x1002 };
    if (code == ARCH_SET_FS) regs->fs = 0;
    if (code == ARCH_SET_GS) regs->gs = 0;
}

static int64_t syscall_value(const GuestContext *regs) { return (int64_t)regs->rax; }

static void syscall_return(GuestContext *regs, int64_t value) { regs->rax = (uint64_t)value; }

static void syscall_arguments(const GuestContext *regs, uint64_t args[6]) {
    args[0] = regs->rdi;
    args[1] = regs->rsi;
    args[2] = regs->rdx;
    args[3] = regs->r10;
    args[4] = regs->r8;
    args[5] = regs->r9;
}

static void syscall_restart(GuestContext *regs, uint64_t number) {
    regs->rip -= SYSCALL_BYTES;
    regs->rax = number;
}

static void syscall_entry_view(GuestContext *regs) { regs->rax = (uint64_t)-LINUX_ENOSYS; }

// The instruction again, with rax the number (the tracer's orig_rax): the other registers are the
// arguments as the tracer left them.
static void syscall_rerun(GuestContext *regs, uint64_t number) { syscall_restart(regs, number); }

GuestContext *guest_x86_context_save(const GuestContext *regs) {
    GuestContext *saved = malloc(sizeof(*saved) + 63 + regs->xsave_size);
    if (!saved) return NULL;
    saved->xsave = regs->xsave ? (unsigned char *)(((uintptr_t)(saved + 1) + 63) & ~(uintptr_t)63) : NULL;
    guest_context_copy(saved, regs);
    return saved;
}

void guest_x86_context_load(GuestContext *regs, const GuestContext *saved) { guest_context_copy(regs, saved); }

static GuestRestart restart_kind(uint64_t number) {
    switch (number) {
    case 15: case 128: // rt_sigreturn, rt_sigtimedwait
        return GUEST_RESTART_NEVER;
    // read, write, ioctl, pread64, pwrite64, readv, writev, sendto, recvfrom, sendmsg, recvmsg,
    // accept, connect, wait4, fcntl, flock, accept4, preadv, pwritev, recvmmsg, sendmmsg, futex, waitid, openat, open,
    // truncate, mq_timedsend, mq_timedreceive
    case 0: case 1: case 16: case 17: case 18: case 19: case 20: case 44: case 45: case 46: case 47:
    case 43: case 42: case 61: case 72: case 73: case 288: case 295: case 296: case 299: case 307: case 202: case 247:
    case 257: case 2: case 76: case 242: case 243:
        return GUEST_RESTART_SA_RESTART;
    default:
        return GUEST_RESTART_NO_HANDLER; // pause, poll, select, nanosleep, epoll_wait, sigsuspend, ...
    }
}

// ---- The fpstate --------------------------------------------------------------------------------
//
// The engine keeps the guest's vector registers in an XSAVE area of the host's standard format
// (GuestContext.xsave: the components in xsave_features, where the host's CPUID puts them). A
// frame holds them as Linux's XSAVE does on a CPU of the guest's model (GuestSignalLayout): an
// FXSAVE image without XSAVE; else an XSAVE image of the model's components at the model's
// offsets, with sw_reserved and FP_XSTATE_MAGIC2. Each component is copied between the two on its
// own, so a component that sits elsewhere on the host lands where the guest's CPUID says.

// What the engine's area holds (XSTATE_BV), or x87 and SSE for an area without a header.
static uint64_t engine_in_use(const GuestContext *regs) {
    uint64_t in_use = X87_SSE;
    if (regs->xsave_size >= XSAVE_HEADER + XSAVE_HEADER_BYTES) memcpy(&in_use, regs->xsave + XSTATE_BV, sizeof(in_use));
    return in_use & (regs->xsave_features | X87_SSE);
}

// Where the engine's area keeps component `c` of `bytes` bytes, or 0 when it does not keep it.
static uint32_t engine_offset(const GuestContext *regs, const GuestX86Xstate *host, unsigned c, uint32_t bytes) {
    if (!(regs->xsave_features >> c & 1) || !(host->features >> c & 1) || host->bytes[c] != bytes) return 0;
    return host->offset[c] + bytes <= regs->xsave_size ? host->offset[c] : 0;
}

// The fpstate of `regs` as `layout` has it, into `image` (the layout's fpstate bytes, zeroed). x87
// and SSE state are always there, in their initial state when the engine's area says so (FXSAVE
// and Linux's XSAVE always write them); the other components of the model when they are in use.
void guest_x86_fpstate_image(const GuestSignalLayout *layout, const GuestContext *regs, unsigned char *image) {
    const GuestX86Xstate *guest = &layout->xstate;
    uint64_t in_use = engine_in_use(regs);
    memcpy(image, regs->xsave, FXSAVE_SW_BYTES); // the legacy area, without the engine's software bytes
    if (!(in_use & 1)) {
        uint16_t fcw = FCW_DEFAULT;
        memset(image, 0, MXCSR);
        memcpy(image, &fcw, sizeof(fcw));
        memset(image + 32, 0, 128); // ST0..ST7
    }
    if (!(in_use & 2)) memset(image + 160, 0, 256); // XMM0..XMM15
    uint16_t fsw;
    memcpy(&fsw, image + 2, sizeof(fsw));
    if (layout->x87_pointers_on_error && !(fsw & 0x80)) memset(image + 6, 0, 18); // FOP, FIP, FDP; ES is bit 7
    if (!guest->features) return;                   // FXSAVE: nothing in the software bytes
    FpxSwBytes sw = {.magic1 = FP_XSTATE_MAGIC1, .extended_size = guest_signal_x86_fpstate_bytes(layout),
                     .xfeatures = guest->features, .xstate_size = guest->size};
    memcpy(image + FXSAVE_SW_BYTES, &sw, sizeof(sw));
    GuestX86Xstate host;
    guest_cpu_x86_host_xstate(&host);
    uint64_t present = X87_SSE; // always, as Linux sets them for programs that change only the legacy area
    for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c) {
        if (!((guest->features & in_use) >> c & 1)) continue;
        uint32_t from = engine_offset(regs, &host, c, guest->bytes[c]);
        if (!from) continue; // a component the engine does not keep is in its initial state
        memcpy(image + guest->offset[c], regs->xsave + from, guest->bytes[c]);
        present |= UINT64_C(1) << c;
    }
    memcpy(image + XSTATE_BV, &present, sizeof(present));
    uint32_t magic2 = FP_XSTATE_MAGIC2;
    memcpy(image + guest->size, &magic2, sizeof(magic2));
}

// Every component in its initial state, but MXCSR, which XRSTOR loads whatever XSTATE_BV says.
void guest_x86_fpstate_init(GuestContext *regs) {
    uint64_t none = 0;
    uint32_t mxcsr = MXCSR_DEFAULT;
    if (regs->xsave_size >= XSAVE_HEADER + XSAVE_HEADER_BYTES) {
        memcpy(regs->xsave + XSTATE_BV, &none, sizeof(none));
        memset(regs->xsave + XSTATE_BV + sizeof(none), 0, XSAVE_HEADER_BYTES - sizeof(none));
    }
    memcpy(regs->xsave + MXCSR, &mxcsr, sizeof(mxcsr));
}

// sigreturn's half (Linux's __fpu_restore_sig): the fpstate at `fpstate` back into the engine's
// area. With valid software bytes and FP_XSTATE_MAGIC2, the components they name that the model
// has, as XSTATE_BV says; otherwise, and without XSAVE, the legacy area alone (FXRSTOR). Every
// other component starts over in its initial state, the ones the model lacks among them: a frame
// cannot give the guest state its CPU does not have. What a CPU of the model refuses to load (a
// reserved MXCSR bit; a component its XCR0 lacks, a compacted or dirty header) fails: -EFAULT,
// for which sigreturn ends the thread with SIGSEGV, as Linux does.
int guest_x86_fpstate_restore(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                           uint64_t fpstate) {
    const GuestX86Xstate *guest = &layout->xstate;
    unsigned char legacy[XSAVE_HEADER];
    if (guest_copy_in(memory, fpstate, legacy, sizeof(legacy))) return -LINUX_EFAULT;
    uint32_t mxcsr;
    memcpy(&mxcsr, legacy + MXCSR, sizeof(mxcsr));
    if (mxcsr & ~UINT32_C(0xffff)) return -LINUX_EFAULT; // every x86-64 CPU has DAZ; the rest is reserved
    uint64_t restore = X87_SSE, present = X87_SSE;
    if (guest->features) {
        FpxSwBytes sw;
        memcpy(&sw, legacy + FXSAVE_SW_BYTES, sizeof(sw));
        uint32_t magic2 = 0;
        int extended = sw.magic1 == FP_XSTATE_MAGIC1 && sw.xstate_size >= XSAVE_HEADER + XSAVE_HEADER_BYTES &&
                       sw.xstate_size <= guest->size && sw.xstate_size <= sw.extended_size;
        if (extended && guest_copy_in(memory, fpstate + sw.xstate_size, &magic2, sizeof(magic2)))
            return -LINUX_EFAULT;
        if (extended && magic2 == FP_XSTATE_MAGIC2) {
            unsigned char header[XSAVE_HEADER_BYTES];
            if (guest_copy_in(memory, fpstate + XSAVE_HEADER, header, sizeof(header))) return -LINUX_EFAULT;
            memcpy(&present, header, sizeof(present));
            for (size_t i = sizeof(present); i < sizeof(header); ++i)
                if (header[i]) return -LINUX_EFAULT;
            if (present & ~guest->features) return -LINUX_EFAULT;
            restore = sw.xfeatures & guest->features;
            present &= restore;
        }
    }
    if (!(restore & 6)) mxcsr = MXCSR_DEFAULT; // neither SSE nor AVX restored: MXCSR starts over too
    GuestX86Xstate host;
    guest_cpu_x86_host_xstate(&host);
    unsigned char *area = regs->xsave;
    uint64_t loaded = present & X87_SSE;
    for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c) {
        if (!(present >> c & 1)) continue;
        uint32_t to = engine_offset(regs, &host, c, guest->bytes[c]);
        if (!to) continue; // one the engine does not keep starts over
        if (guest_copy_in(memory, fpstate + guest->offset[c], area + to, guest->bytes[c])) return -LINUX_EFAULT;
        loaded |= UINT64_C(1) << c;
    }
    memcpy(area, legacy, FXSAVE_SW_BYTES);
    memcpy(area + MXCSR, &mxcsr, sizeof(mxcsr));
    if (regs->xsave_size >= XSAVE_HEADER + XSAVE_HEADER_BYTES) {
        memcpy(area + XSTATE_BV, &loaded, sizeof(loaded));
        memset(area + XSTATE_BV + sizeof(loaded), 0, XSAVE_HEADER_BYTES - sizeof(loaded));
    }
    return 0;
}

// PTRACE_GETREGSET(NT_X86_XSTATE): the guest's XSAVE image (without FP_XSTATE_MAGIC2), with
// sw_reserved populated as Linux's copy_xstate_to_uabi_buf does.
size_t guest_x86_xstate_regset_get(const GuestContext *regs, const GuestSignalLayout *layout, void *out, size_t capacity) {
    if (!layout || !layout->xstate.features || !regs->xsave || regs->xsave_size < XSAVE_HEADER) return 0;
    const GuestX86Xstate *guest = &layout->xstate;
    if (guest->size < XSAVE_HEADER + XSAVE_HEADER_BYTES || guest->size > capacity) return 0;
    unsigned char *image = out;
    memset(image, 0, guest->size);
    uint64_t in_use = engine_in_use(regs);
    memcpy(image, regs->xsave, FXSAVE_SW_BYTES);
    if (!(in_use & 1)) {
        uint16_t fcw = FCW_DEFAULT;
        memset(image, 0, MXCSR);
        memcpy(image, &fcw, sizeof(fcw));
        memset(image + 32, 0, 128);
    }
    if (!(in_use & 2)) memset(image + 160, 0, 256);
    uint16_t fsw;
    memcpy(&fsw, image + 2, sizeof(fsw));
    if (layout->x87_pointers_on_error && !(fsw & 0x80)) memset(image + 6, 0, 18);
    FpxSwBytes sw = {.magic1 = FP_XSTATE_MAGIC1, .extended_size = guest_signal_x86_fpstate_bytes(layout),
                     .xfeatures = guest->features, .xstate_size = guest->size};
    memcpy(image + FXSAVE_SW_BYTES, &sw, sizeof(sw));
    GuestX86Xstate host;
    guest_cpu_x86_host_xstate(&host);
    uint64_t present = X87_SSE;
    for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c) {
        if (!((guest->features & in_use) >> c & 1)) continue;
        uint32_t from = engine_offset(regs, &host, c, guest->bytes[c]);
        if (!from) continue;
        memcpy(image + guest->offset[c], regs->xsave + from, guest->bytes[c]);
        present |= UINT64_C(1) << c;
    }
    memcpy(image + XSTATE_BV, &present, sizeof(present));
    return guest->size;
}

// PTRACE_SETREGSET(NT_X86_XSTATE): validates the XSAVE header (unsupported xstate_bv bits,
// non-zero xcomp_bv or reserved bytes, reserved MXCSR bits -> -EINVAL) and loads into regs->xsave.
int guest_x86_xstate_regset_set(GuestContext *regs, const GuestSignalLayout *layout, const void *in, size_t size) {
    if (!layout || !layout->xstate.features || !regs->xsave || regs->xsave_size < XSAVE_HEADER) return -LINUX_ENODEV;
    const GuestX86Xstate *guest = &layout->xstate;
    if (size < XSAVE_HEADER + XSAVE_HEADER_BYTES) return -LINUX_EINVAL;
    const unsigned char *src = in;
    uint32_t mxcsr;
    memcpy(&mxcsr, src + MXCSR, sizeof(mxcsr));
    if (mxcsr & ~UINT32_C(0xffff)) return -LINUX_EINVAL;
    uint64_t present;
    memcpy(&present, src + XSTATE_BV, sizeof(present));
    if (present & ~guest->features) return -LINUX_EINVAL;
    for (size_t i = sizeof(present); i < XSAVE_HEADER_BYTES; ++i)
        if (src[XSAVE_HEADER + i]) return -LINUX_EINVAL;
    GuestX86Xstate host;
    guest_cpu_x86_host_xstate(&host);
    unsigned char *area = regs->xsave;
    uint64_t loaded = present & X87_SSE;
    for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c) {
        if (!(present >> c & 1)) continue;
        if (guest->offset[c] + guest->bytes[c] > size) return -LINUX_EINVAL;
        uint32_t to = engine_offset(regs, &host, c, guest->bytes[c]);
        if (!to) continue;
        memcpy(area + to, src + guest->offset[c], guest->bytes[c]);
        loaded |= UINT64_C(1) << c;
    }
    memcpy(area, src, FXSAVE_SW_BYTES);
    memcpy(area + MXCSR, &mxcsr, sizeof(mxcsr));
    if (regs->xsave_size >= XSAVE_HEADER + XSAVE_HEADER_BYTES) {
        memcpy(area + XSTATE_BV, &loaded, sizeof(loaded));
        memset(area + XSTATE_BV + sizeof(loaded), 0, XSAVE_HEADER_BYTES - sizeof(loaded));
    }
    return 0;
}

static int frame_push(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery) {
    if (!delivery->restorer) return -LINUX_EFAULT; // x86-64 handlers need SA_RESTORER
    const GuestSignalLayout *layout = delivery->layout;
    uint64_t sp = delivery->stack ? delivery->stack : regs->rsp - RED_ZONE;
    uint64_t fpstate = 0;
    size_t fpstate_size = regs->xsave ? guest_signal_x86_fpstate_bytes(layout) : 0;
    if (fpstate_size) {
        sp = (sp - fpstate_size) & ~(uint64_t)(GUEST_X86_FPSTATE_ALIGN - 1);
        fpstate = sp;
    }
    sp = ((sp - sizeof(RtSigFrame)) & ~(uint64_t)15) - 8; // as after a call
    // Linux's x86 kernel lets no frame overflow the alternate stack: the thread ends with SIGSEGV.
    if (delivery->stack_base && sp <= delivery->stack_base) return -LINUX_EFAULT;
    RtSigFrame frame = {
        .pretcode = delivery->restorer,
        .uc = {
            .flags = UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS | (layout->xstate.features ? UC_FP_XSTATE : 0),
            .stack = delivery->altstack,
            .mcontext = {.cs = regs->cs ? regs->cs : USER_CS, .ss = regs->ss ? regs->ss : USER_SS,
                         .fs = regs->compat_mode ? regs->fs : 0, .gs = regs->compat_mode ? regs->gs : 0,
                         .oldmask = delivery->saved_mask, .fpstate = fpstate,
                         .trapno = regs->trapno, .error = regs->error, .cr2 = regs->cr2},
            .sigmask = delivery->saved_mask,
        },
    };
    memcpy(frame.uc.mcontext.general, GENERAL(regs), sizeof(frame.uc.mcontext.general));
    kernel_siginfo_encode(&delivery->info, &frame.info);
    if (fpstate) {
        unsigned char small[4096];
        unsigned char *image = fpstate_size <= sizeof(small) ? small : malloc(fpstate_size);
        if (!image) return -LINUX_EFAULT;
        memset(image, 0, fpstate_size);
        guest_x86_fpstate_image(layout, regs, image);
        int error = guest_copy_out(memory, fpstate, image, fpstate_size);
        if (image != small) free(image);
        if (error) return -LINUX_EFAULT;
    }
    if (guest_copy_out(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    regs->rdi = (uint64_t)delivery->signal;
    regs->rsi = sp + offsetof(RtSigFrame, info);
    regs->rdx = sp + offsetof(RtSigFrame, uc);
    regs->rax = 0;
    regs->rsp = sp;
    regs->rip = delivery->action.handler;
    regs->cs = USER_CS;
    regs->rflags &= ~HANDLER_CLEARS;
    // The handler starts with the processor's initial floating-point state.
    if (regs->xsave) guest_x86_fpstate_init(regs);
    return 0;
}

static int frame_pop(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs, uint64_t *mask,
                     LinuxStackT *altstack) {
    uint64_t sp = regs->rsp - 8; // the handler's return popped pretcode
    RtSigFrame frame;
    if (guest_copy_in(memory, sp, &frame, sizeof(frame))) return -LINUX_EFAULT;
    if (regs->compat_mode) {
        uint16_t selector = frame.uc.mcontext.cs;
        if (selector != USER_CS && selector != 0x23) return -LINUX_EFAULT;
        regs->cs = selector;
    }
    uint64_t flags = regs->rflags;
    memcpy(GENERAL(regs), frame.uc.mcontext.general, sizeof(frame.uc.mcontext.general));
    regs->rflags = (flags & ~FIX_EFLAGS) | (regs->rflags & FIX_EFLAGS);
    uint64_t fpstate = frame.uc.mcontext.fpstate;
    if (regs->xsave) {
        // Without an fpstate the registers start over (Linux's fpu__clear_user_states).
        if (!fpstate) guest_x86_fpstate_init(regs);
        else if (guest_x86_fpstate_restore(memory, layout, regs, fpstate)) return -LINUX_EFAULT;
    }
    *mask = frame.uc.sigmask;
    *altstack = frame.uc.stack;
    return 0;
}

// ---- The registers in a snapshot (GuestAbi.context_encode) --------------------------------------
//
// Record format 1, little-endian: u32 format; the 18 general registers in GuestContext's order;
// u64 the XSAVE components that follow; the legacy area (x87 and SSE, 512 bytes, FXSAVE's layout,
// which every x86-64 CPU shares); then each further component in the set, in number order, in
// its architectural size. Where a component sits in an XSAVE area is the host CPU's business
// (CPUID 0xd, guest_cpu_x86_host_xstate), so the record leaves it out: a snapshot restores on any
// CPU that has the components, whatever its layout.

enum { CONTEXT_RECORD_FORMAT = 1, LEGACY_BYTES = GUEST_X86_XSTATE_LEGACY };

// The components the record carries beyond the legacy area, with their architectural sizes:
// AVX's upper halves, and AVX-512's opmask, upper ZMM halves and ZMM16..31.
static const struct {
    unsigned component;
    uint32_t size;
} components[] = {{2, 256}, {5, 64}, {6, 512}, {7, 1024}};

// Where the engine's area keeps components[index], or 0 when it cannot.
static uint32_t component_offset(const GuestContext *regs, unsigned index) {
    GuestX86Xstate host;
    guest_cpu_x86_host_xstate(&host);
    GuestContext all = *regs;
    all.xsave_features = ~UINT64_C(0); // whether the engine keeps it is the caller's to check
    return engine_offset(&all, &host, components[index].component, components[index].size);
}

static void put64(unsigned char *out, uint64_t value) {
    for (int i = 0; i < 8; ++i) out[i] = (unsigned char)(value >> (8 * i));
}

static uint64_t get64(const unsigned char *in) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) value |= (uint64_t)in[i] << (8 * i);
    return value;
}

static void put32(unsigned char *out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out[i] = (unsigned char)(value >> (8 * i));
}

static uint32_t get32(const unsigned char *in) {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value |= (uint32_t)in[i] << (8 * i);
    return value;
}

size_t guest_x86_context_encode(const GuestContext *regs, unsigned char *out, size_t capacity) {
    uint64_t features = 0;
    if (regs->xsave && regs->xsave_size >= XSAVE_HEADER + XSAVE_HEADER_BYTES) {
        memcpy(&features, regs->xsave + XSTATE_BV, sizeof(features));
        features &= regs->xsave_features;
    }
    size_t size = 4 + 18 * 8 + 8 + LEGACY_BYTES + 8 + 9 * 4;
    for (size_t i = 0; i < sizeof(components) / sizeof(components[0]); ++i)
        if (features & (UINT64_C(1) << components[i].component)) size += components[i].size;
    if (size > capacity) return size;
    unsigned char *cursor = out;
    uint32_t format = CONTEXT_RECORD_FORMAT;
    for (int i = 0; i < 4; ++i) *cursor++ = (unsigned char)(format >> (8 * i));
    const unsigned char *general = GENERAL(regs);
    for (int i = 0; i < 18; ++i, cursor += 8) {
        uint64_t value;
        memcpy(&value, general + 8 * i, 8);
        put64(cursor, value);
    }
    put64(cursor, features & ~(uint64_t)X87_SSE); // x87 and SSE are in the legacy area, always
    cursor += 8;
    if (regs->xsave) memcpy(cursor, regs->xsave, LEGACY_BYTES);
    else memset(cursor, 0, LEGACY_BYTES);
    cursor += LEGACY_BYTES;
    for (size_t i = 0; i < sizeof(components) / sizeof(components[0]); ++i) {
        if (!(features & (UINT64_C(1) << components[i].component))) continue;
        uint32_t offset = component_offset(regs, (unsigned)i);
        if (offset) memcpy(cursor, regs->xsave + offset, components[i].size);
        else memset(cursor, 0, components[i].size);
        cursor += components[i].size;
    }
    // Segment selectors (CS=0x23/0x33, SS, FS, GS) and 32-bit set_thread_area GDT TLS entries.
    uint64_t segs = (uint64_t)regs->cs | ((uint64_t)regs->ss << 16) | ((uint64_t)regs->fs << 32) |
                    ((uint64_t)regs->gs << 48);
    put64(cursor, segs);
    cursor += 8;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j, cursor += 4) put32(cursor, regs->compat_tls[i][j]);
    }
    return size;
}

int guest_x86_context_decode(GuestContext *regs, const unsigned char *in, size_t size) {
    if (size < 4 + 18 * 8 + 8 + LEGACY_BYTES) return -LINUX_EINVAL;
    uint32_t format = (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
    if (format != CONTEXT_RECORD_FORMAT) return -LINUX_EINVAL;
    const unsigned char *cursor = in + 4;
    unsigned char *general = GENERAL(regs);
    for (int i = 0; i < 18; ++i, cursor += 8) {
        uint64_t value = get64(cursor);
        memcpy(general + 8 * i, &value, 8);
    }
    uint64_t features = get64(cursor);
    cursor += 8;
    if (!regs->xsave || regs->xsave_size < XSAVE_HEADER + XSAVE_HEADER_BYTES) return features ? -LINUX_ENOTSUP : 0;
    // Components the host does not save cannot be restored: the CPU model check keeps such a
    // snapshot from getting here.
    if (features & ~regs->xsave_features) return -LINUX_ENOTSUP;
    memset(regs->xsave, 0, regs->xsave_size);
    memcpy(regs->xsave, cursor, LEGACY_BYTES);
    cursor += LEGACY_BYTES;
    uint64_t present = features | X87_SSE;
    memcpy(regs->xsave + XSTATE_BV, &present, sizeof(present));
    for (size_t i = 0; i < sizeof(components) / sizeof(components[0]); ++i) {
        if (!(features & (UINT64_C(1) << components[i].component))) continue;
        if ((size_t)(cursor - in) + components[i].size > size) return -LINUX_EINVAL;
        uint32_t offset = component_offset(regs, (unsigned)i);
        if (!offset) return -LINUX_ENOTSUP;
        memcpy(regs->xsave + offset, cursor, components[i].size);
        cursor += components[i].size;
    }
    // What XRSTOR would refuse: reserved MXCSR bits (the header is clean, it was zeroed).
    uint32_t mxcsr;
    memcpy(&mxcsr, regs->xsave + MXCSR, sizeof(mxcsr));
    mxcsr &= 0xffff;
    memcpy(regs->xsave + MXCSR, &mxcsr, sizeof(mxcsr));
    if ((size_t)(cursor - in) + 8 <= size) {
        uint64_t segs = get64(cursor);
        cursor += 8;
        regs->cs = (uint16_t)(segs & 0xffffu);
        regs->ss = (uint16_t)((segs >> 16) & 0xffffu);
        regs->fs = (uint16_t)((segs >> 32) & 0xffffu);
        regs->gs = (uint16_t)((segs >> 48) & 0xffffu);
    }
    if ((size_t)(cursor - in) + 9 * 4 <= size) {
        for (int i = 0; i < 3; ++i) {
            for (int j = 0; j < 3; ++j, cursor += 4) regs->compat_tls[i][j] = get32(cursor);
        }
    }
    return 0;
}

const GuestAbi guest_abi_x86_64 = {
    .machine = GUEST_X86_64,
    .page_size = PAGE_SIZE,
    .task_size = (UINT64_C(1) << 47) - PAGE_SIZE,
    .arena_start = UINT64_C(16) << 40,
    .arena_end = UINT64_C(80) << 40,
    .min_signal_stack = LINUX_MINSIGSTKSZ,
    .program_counter = program_counter,
    .stack_pointer = stack_pointer,
    .set_stack_pointer = set_stack_pointer,
    .arch_prctl_done = arch_prctl_done,
    .syscall_value = syscall_value,
    .syscall_return = syscall_return,
    .syscall_arguments = syscall_arguments,
    .syscall_restart = syscall_restart,
    .restart_kind = restart_kind,
    .context_save = guest_x86_context_save,
    .context_load = guest_x86_context_load,
    .signal_frame_push = frame_push,
    .signal_frame_pop = frame_pop,
    .context_encode = guest_x86_context_encode,
    .context_decode = guest_x86_context_decode,
    .ptrace_regs_bytes = sizeof(LinuxX86PtraceRegs),
    .ptrace_fpregs_bytes = LINUX_X86_FPREGS_BYTES,
    .ptrace_user_bytes = LINUX_X86_USER_BYTES,
    .ptrace_user_debug = LINUX_X86_USER_DEBUGREG,
    .ptrace_regs_get = guest_x86_ptrace_regs_get,
    .ptrace_regs_set = guest_x86_ptrace_regs_set,
    .ptrace_fpregs_get = guest_x86_ptrace_fpregs_get,
    .ptrace_fpregs_set = guest_x86_ptrace_fpregs_set,
    .ptrace_xstate_get = guest_x86_xstate_regset_get,
    .ptrace_xstate_set = guest_x86_xstate_regset_set,
    .ptrace_single_step = guest_x86_ptrace_single_step,
    .ptrace_debugreg_get = guest_x86_ptrace_debugreg_get,
    .ptrace_debugreg_set = guest_x86_ptrace_debugreg_set,
    .ptrace_other = &guest_abi_ia32,
    .syscall_entry_view = syscall_entry_view,
    .syscall_rerun = syscall_rerun,
    .audit_arch = 0xc000003e, // AUDIT_ARCH_X86_64
};
