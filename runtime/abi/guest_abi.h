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
#include "../core/signal.h"

typedef struct GuestContext GuestContext;

// A signal on its way into a handler (core/sys_signal.c, kernel_signal_deliver).
typedef struct {
    int signal;
    LinuxSigAction action;
    LinuxSignalfdSiginfo info;
    uint64_t restorer;     // where the handler returns to: SA_RESTORER's, or the vDSO's; 0 for none
    uint64_t saved_mask;   // the mask sigreturn restores
    uint64_t stack;        // where the frame goes: the top of the alternate stack, or 0 for below sp
    LinuxStackT altstack;  // the thread's, for uc_stack
} KernelSignalDelivery;

// How a system call that a signal interrupted (it returned EINTR) continues, after Linux's
// -ERESTART* codes. Either way it starts again when no handler runs.
typedef enum {
    GUEST_RESTART_NEVER,      // it returns EINTR (rt_sigreturn's result is never an interruption)
    GUEST_RESTART_NO_HANDLER, // a handler makes it return EINTR (ERESTARTNOHAND)
    GUEST_RESTART_SA_RESTART, // so does a handler without SA_RESTART (ERESTARTSYS)
} GuestRestart;

typedef struct GuestAbi {
    GuestMachine machine;
    size_t min_signal_stack; // MINSIGSTKSZ: the smallest alternate stack sigaltstack takes
    uint64_t (*stack_pointer)(const GuestContext *regs);
    void (*set_stack_pointer)(GuestContext *regs, uint64_t sp);
    // The system call's result register.
    int64_t (*syscall_value)(const GuestContext *regs);
    void (*syscall_return)(GuestContext *regs, int64_t value);
    // Makes `regs` execute system call `number` again: back to the instruction, the number restored.
    void (*syscall_restart)(GuestContext *regs, uint64_t number);
    GuestRestart (*restart_kind)(uint64_t number);
    // A copy of `regs` that keeps their vector state too, in one allocation the caller frees; or
    // NULL. And back, into registers that have their own vector storage.
    GuestContext *(*context_save)(const GuestContext *regs);
    void (*context_load)(GuestContext *regs, const GuestContext *saved);
    // Writes the frame on the guest's stack and points `regs` at the handler. 0 or -EFAULT.
    int (*signal_frame_push)(const GuestMemory *memory, GuestContext *regs, const KernelSignalDelivery *delivery);
    // rt_sigreturn: `regs` as the frame at its stack pointer saved them, with the mask and the
    // alternate stack it saved. 0 or -EFAULT.
    int (*signal_frame_pop)(const GuestMemory *memory, GuestContext *regs, uint64_t *mask, LinuxStackT *altstack);
} GuestAbi;

extern const GuestAbi guest_abi_x86_64;
extern const GuestAbi guest_abi_aarch64;

#endif
