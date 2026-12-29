#ifndef ELF_RUNTIME_ABI_GUEST_ABI_H
#define ELF_RUNTIME_ABI_GUEST_ABI_H

// One guest architecture's Linux ABI, as core/ sees it (refactor/ARCHITECTURE.md, "abi"): how a
// system call returns and restarts, and the signal frame on the guest's stack. core/ reaches it
// through KernelProcess.abi and never looks inside a GuestContext.
//
// GuestContext is the guest's registers at a safe point (a system call): the engine fills one
// from its own thread state and takes it back afterwards. Each abi/<arch>/context.h defines it
// for its architecture; a worker runs guests of one architecture only.

#include "../core/guest.h"
#include "core/task/signal.h"
#include "signal_layout.h"

typedef struct GuestContext GuestContext;

// A signal on its way into a handler (core/task/sys_signal.c, kernel_signal_deliver).
typedef struct {
    int signal;
    LinuxSigAction action;
    LinuxSignalfdSiginfo info;
    uint64_t restorer;     // where the handler returns to: SA_RESTORER's, or the vDSO's; 0 for none
    uint64_t saved_mask;   // the mask sigreturn restores
    uint64_t stack;        // where the frame goes: the top of the alternate stack, or 0 for below sp
    LinuxStackT altstack;  // the thread's, for uc_stack
    // The bottom of the alternate stack when the frame goes on it (entering it, or on it already),
    // else 0: Linux's x86 kernel lets no frame overflow it (the push fails, and the thread ends
    // with SIGSEGV); its arm64 kernel checks nothing.
    uint64_t stack_base;
    const GuestSignalLayout *layout; // the frame's contents, from the guest's CPU model
    uint64_t fault_esr;              // aarch64: the thread's KernelTask.fault_esr
} KernelSignalDelivery;

// How a system call that a signal interrupted (it returned EINTR) continues, after Linux's
// -ERESTART* codes. Either way it starts again when no handler runs.
typedef enum {
    GUEST_RESTART_NEVER,      // it returns EINTR (rt_sigreturn's result is never an interruption)
    GUEST_RESTART_NO_HANDLER, // a handler makes it return EINTR (ERESTARTNOHAND)
    GUEST_RESTART_SA_RESTART, // so does a handler without SA_RESTART (ERESTARTSYS)
    GUEST_RESTART_ALWAYS,     // it starts again after any handler (ERESTARTNOINTR): what a call that
                              // returns -LINUX_ERESTARTNOINTR asks for, whatever its number
} GuestRestart;

typedef struct GuestAbi {
    GuestMachine machine;
    // The guest's page size (AT_PAGESZ), the unit of its mappings: 4 KiB on x86-64, 16 KiB on
    // aarch64. It belongs to the guest architecture, not to the host, so that a process lays out
    // its memory the same way on every host and a snapshot taken on one host restores on another
    // (refactor/04-kernel.md, 4e). Each worker sets GuestMemory.page_size to it.
    size_t page_size;
    // Where Linux's user address space ends (TASK_SIZE_MAX): no mapping, stack or FS base of a
    // process goes past it. x86-64: 2^47 less a page; aarch64 (48-bit VA): 2^48.
    uint64_t task_size;
    // The portable guest address arena [arena_start, arena_end) that every host of this
    // architecture can map identically for automatic placements (PIE, stack, interpreter, vDSO,
    // anonymous mmap), so snapshots migrate across OSes without address-space conflicts.
    uint64_t arena_start, arena_end;
    // MINSIGSTKSZ: the smallest alternate stack sigaltstack takes, Linux's constant for the
    // architecture (2048, 5120), whatever the CPU. A frame larger than the stack is caught when it
    // is pushed (KernelSignalDelivery.stack_base); AT_MINSIGSTKSZ tells the guest what it takes.
    size_t min_signal_stack;
    uint64_t (*program_counter)(const GuestContext *regs);
    uint64_t (*stack_pointer)(const GuestContext *regs);
    void (*set_stack_pointer)(GuestContext *regs, uint64_t sp);
    // The system call's result register.
    int64_t (*syscall_value)(const GuestContext *regs);
    void (*syscall_return)(GuestContext *regs, int64_t value);
    // After an arch_prctl `code` that succeeded: one that set the base of FS or GS left the null
    // selector in that segment register (Linux's do_arch_prctl_64), which a later change of the TLS
    // descriptor it named no longer reaches. NULL but for x86-64.
    void (*arch_prctl_done)(GuestContext *regs, uint64_t code);
    // The six arguments of a system call as Linux's syscall_get_arguments reads them from the
    // registers now (after a signal's frame, the handler's), over `args`, which holds the call's
    // own: x86-64's rdi, rsi, rdx, r10, r8, r9; AArch64's x1 to x5, its first being orig_x0, the
    // call's first argument still. NULL where the registers are not the guest's.
    void (*syscall_arguments)(const GuestContext *regs, uint64_t args[6]);
    // Makes `regs` execute system call `number` again: back to the instruction, the number restored.
    void (*syscall_restart)(GuestContext *regs, uint64_t number);
    GuestRestart (*restart_kind)(uint64_t number);
    // A copy of `regs` that keeps their vector state too, in one allocation the caller frees; or
    // NULL. And back, into registers that have their own vector storage.
    GuestContext *(*context_save)(const GuestContext *regs);
    void (*context_load)(GuestContext *regs, const GuestContext *saved);
    // Writes the frame on the guest's stack, laid out as delivery->layout says, and points `regs` at
    // the handler. 0 or -EFAULT.
    int (*signal_frame_push)(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery);
    // rt_sigreturn: `regs` as the frame at its stack pointer saved them, with the mask and the
    // alternate stack it saved; of the vector state only what `layout` lets a frame hold. 0 or
    // -EFAULT (also for state a CPU of the model would refuse to load).
    int (*signal_frame_pop)(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                            uint64_t *mask, LinuxStackT *altstack);
    // IA-32's sigreturn (not rt_): the frame a handler without SA_SIGINFO got, which holds no
    // alternate stack (*altstack is left alone). NULL for an ABI without one.
    int (*signal_frame_pop_legacy)(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                                   uint64_t *mask, LinuxStackT *altstack);
    // Snapshots (core/snapshot/snapshot.h): the registers as a record that does not depend on the host,
    // little-endian, with the vector state in the architecture's own layout rather than the host
    // CPU's (refactor/11-snapshot.md). encode returns the record's size, and writes it only when
    // that is at most `capacity` (GUEST_CONTEXT_RECORD_MAX always is). decode fills `regs`, whose
    // vector storage is the engine's, and returns 0 or a negative Linux errno: -LINUX_EINVAL for a
    // record it cannot read, -LINUX_ENOTSUP for state this host cannot hold.
    size_t (*context_encode)(const GuestContext *regs, unsigned char *out, size_t capacity);
    int (*context_decode)(GuestContext *regs, const unsigned char *in, size_t size);
    // ptrace (core/task/ptrace.h): the registers as Linux's NT_PRSTATUS (x86-64's user_regs_struct,
    // aarch64's user_pt_regs) and NT_PRFPREG (user_fpregs_struct, user_fpsimd_state), of
    // ptrace_regs_bytes and ptrace_fpregs_bytes. `bases` are the thread pointer registers a
    // GuestContext does not hold (x86-64's FS and GS bases), `syscall` what orig_rax shows (-1 out of
    // a system call). The setters check what Linux's check (-EIO, -EINVAL) and change nothing then.
    size_t ptrace_regs_bytes, ptrace_fpregs_bytes;
    // x86-64's struct user, which PTRACE_PEEKUSER and POKEUSER address: its size, its registers
    // first (NT_PRSTATUS), its debug registers (8 words) at ptrace_user_debug. An ABI whose Linux has
    // neither those requests nor PTRACE_GETREGS and its kin (AArch64) has 0.
    size_t ptrace_user_bytes, ptrace_user_debug;
    void (*ptrace_regs_get)(const GuestContext *regs, const uint64_t bases[2], int64_t syscall, void *out);
    int (*ptrace_regs_set)(GuestContext *regs, uint64_t bases[2], int64_t *syscall, const void *in);
    void (*ptrace_fpregs_get)(const GuestContext *regs, void *out);
    int (*ptrace_fpregs_set)(GuestContext *regs, const void *in);
    // NT_X86_XSTATE (0x202): returns the XSAVE image size written into `out` (at most `capacity`),
    // or 0 when the ABI or CPU model has no XSTATE regset (core returns -ENODEV / -EINVAL).
    size_t (*ptrace_xstate_get)(const GuestContext *regs, const GuestSignalLayout *layout, void *out, size_t capacity);
    int (*ptrace_xstate_set)(GuestContext *regs, const GuestSignalLayout *layout, const void *in, size_t size);
    // PTRACE_SINGLESTEP: with `enable` 1 sets the trap flag and returns whether it was already set;
    // with `enable` 0 clears it. NULL when the architecture does not support single-stepping (-EIO).
    int (*ptrace_single_step)(GuestContext *regs, int enable);
    // PTRACE_PEEKUSER and POKEUSER of u_debugreg[index] (0..7), as Linux's ptrace_get_debugreg and
    // ptrace_set_debugreg: `debugreg` is what the thread holds (zeroed at first), `slot[i]` the
    // breakpoint Linux would hold for DRi (0: none). Set returns 0, -EIO (DR4, DR5) or -EINVAL (an
    // address or a DR7 that Linux's hw_breakpoint refuses), and changes nothing when it fails.
    uint64_t (*ptrace_debugreg_get)(const uint64_t debugreg[8], unsigned index);
    int (*ptrace_debugreg_set)(uint64_t debugreg[8], uint8_t slot[4], unsigned index, uint64_t value);
    // ptrace's system call stops (core/task/ptrace.h). A call stopped before it runs shows its tracer
    // what Linux's shows there (syscall_entry_view: x86-64's rax is -ENOSYS, AArch64's registers are
    // as the call found them), and then runs again from its instruction as system call `number`,
    // with the registers its tracer left (syscall_rerun). audit_arch is PTRACE_GET_SYSCALL_INFO's
    // `arch` (AUDIT_ARCH_*).
    void (*syscall_entry_view)(GuestContext *regs);
    // The other ABI a process of this machine may run (x86-64's is IA-32, IA-32's x86-64), or NULL.
    // ptrace shows a tracee's registers as the tracer's ABI has them for PTRACE_GETREGS and PEEKUSER,
    // and as the tracee's own for PTRACE_GETREGSET (Linux's task_user_regset_view of one or the other).
    const struct GuestAbi *ptrace_other;
    void (*syscall_rerun)(GuestContext *regs, uint64_t number);
    uint32_t audit_arch;
} GuestAbi;

enum { GUEST_CONTEXT_RECORD_MAX = 4096 };

// Where an AArch32 program's address space ends for what the kernel places: the vectors page, which holds
// the kernel's helpers (core/task/vdso.h, guest_aarch32_vectors_build), lies there.
#define GUEST_AARCH32_TASK_SIZE UINT64_C(0xffff0000)

// Whether a host whose pages are `host_page` bytes can run guests of `abi`: its pages must divide
// the guest's, so that each guest page is whole host pages that map, unmap and change protection
// together. NULL when it can; otherwise why not, for the worker to report before the guest starts.
static inline const char *guest_abi_check_host_page(const GuestAbi *abi, size_t host_page) {
    if (host_page && host_page <= abi->page_size && !(abi->page_size % host_page)) return NULL;
    return abi->machine == GUEST_AARCH64 ? "the host's page size does not divide the aarch64 guest's 16 KiB pages"
                                         : "the host's page size does not divide the x86-64 guest's 4 KiB pages";
}

extern const GuestAbi guest_abi_x86_64;
extern const GuestAbi guest_abi_ia32; // abi/x86_64/ia32.c, refactor/57-ia32.md
extern const GuestAbi guest_abi_aarch64;
extern const GuestAbi guest_abi_aarch32; // abi/aarch64/aarch32.c, refactor/58-aarch32.md
// The same with 4 KiB pages, for a host of 4 KiB pages that runs its programs through the IR's JIT.
extern const GuestAbi guest_abi_aarch64_4k;

#endif
