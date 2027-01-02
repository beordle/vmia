// How a Darwin program's system call begins and ends in its registers (kernel_darwin_call): the
// result in x0 and x1, an error's number in x0 with the carry flag set, a Mach trap's kern_return_t,
// the start a workqueue call gives its thread, and which interrupted calls start again. core/ asks for
// each as it ends the call, before it delivers the call's signals, so that a handler's frame holds
// what the program is to find: the return through KernelPersonality.syscall_return, the restart
// through the process's GuestAbi (kernel_darwin_abi_from).

#include "personality/darwin/syscall.h"
#include "personality/darwin/state.h"
#include "abi/aarch64/context.h"
#include "abi/guest_abi.h"
#include "core/host.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <string.h>

enum {
    DARWIN_FORK = 2, DARWIN_SIGRETURN = 184, DARWIN_WORKQ_KERNRETURN = 368,
    DARWIN_ULOCK_WAIT = 515, DARWIN_ULOCK_WAKE = 516, DARWIN_ULOCK_WAIT2 = 544,
    WORKQ_THREAD_RETURN = 0x40, WORKQ_THREAD_KEVENT_RETURN = 0x100,
    SVC_BYTES = 4,
};
static const uint64_t ULF_NO_ERRNO = 0x1000000;
static const int64_t THREAD_CALLS = 0x80000000; // the machine-dependent ones (thread_set_tsd_base)
static const uint64_t PSTATE_CARRY = UINT64_C(1) << 29;

GuestSyscallResult kernel_darwin_call(KernelTask *task, const DarwinHost *darwin, const GuestSyscall *call,
                                      uint64_t *tls) {
    GuestContext *regs = call->regs;
    const int64_t number = (int64_t)call->number;
    DarwinCallEnd end = {.number = number, .second = regs->x[1]};
    task->regs = regs;
    DarwinAbiThread *dt = kernel_darwin_thread(task);
    __atomic_store_n(&dt->last_pc, regs->pc, __ATOMIC_RELAXED);
    __atomic_store_n(&dt->last_sp, regs->sp, __ATOMIC_RELAXED);
    __atomic_store_n(&dt->last_fp, regs->x[29], __ATOMIC_RELAXED);
    __atomic_store_n(&dt->last_lr, regs->x[30], __ATOMIC_RELAXED);
    GuestSyscallResult result = kernel_darwin_syscall(task, darwin, number, regs->x, tls, &end.second, &end.start);
    if (number == DARWIN_FORK && result.value >= 0) end.second = result.value == 0; // the child's x1 is 1
    kernel_darwin_thread(task)->call_end = end; // now: an execve gave the thread a new state
    return result;
}

// A ulock call whose operation asks for a negative errno in x0 rather than the carry flag.
static int returns_no_errno(int64_t number, uint64_t operation) {
    return (number == DARWIN_ULOCK_WAIT || number == DARWIN_ULOCK_WAKE || number == DARWIN_ULOCK_WAIT2) &&
           (operation & ULF_NO_ERRNO);
}

void kernel_darwin_syscall_return(KernelTask *task, GuestContext *regs, int64_t value) {
    if (!kernel_darwin_active(task->process)) { // a host's Linux program (KernelPersonality.runs)
        task->process->abi->syscall_return(regs, value);
        return;
    }
    const DarwinCallEnd *end = &kernel_darwin_thread(task)->call_end;
    const int64_t number = end->number;
    if (number == DARWIN_SIGRETURN && !value) return; // the registers are the frame's, x0, x1 and the flags too
    if (number < 0) {
        regs->x[0] = value < 0 ? DARWIN_KERN_NOT_SUPPORTED : (uint64_t)value;
    } else if (number >= THREAD_CALLS) {
        regs->x[0] = (uint64_t)value;
    } else if (returns_no_errno(number, regs->orig_x0)) {
        regs->pstate &= ~PSTATE_CARRY;
        regs->x[0] = value < 0 ? (uint64_t)-(int64_t)darwin_abi_errno((int)-value) : (uint64_t)value;
    } else if (value < 0) {
        regs->pstate |= PSTATE_CARRY;
        regs->x[0] = (uint64_t)darwin_abi_errno((int)-value);
    } else {
        regs->pstate &= ~PSTATE_CARRY;
        regs->x[0] = (uint64_t)value;
        regs->x[1] = end->second;
    }
    if (!end->start.pc) return;
    // The thread goes on in its workqueue's entry instead.
    memset(regs->x, 0, sizeof(regs->x));
    memcpy(regs->x, end->start.registers, sizeof(end->start.registers));
    regs->sp = end->start.sp;
    regs->pc = end->start.pc;
    uint64_t bases[2] = {end->start.tls, 0};
    task->process->host->task->thread_bases(task, 1, bases);
}

// Back to the svc #0x80 with x0 as the call found it; x16, the number, is still there.
static void syscall_restart(GuestContext *regs, uint64_t number) {
    regs->pc -= SVC_BYTES;
    regs->x[0] = regs->orig_x0;
    if (number == DARWIN_WORKQ_KERNRETURN && regs->orig_x0 == WORKQ_THREAD_KEVENT_RETURN) {
        // The changes it brought are made: what is left of it is the thread's return.
        regs->x[0] = WORKQ_THREAD_RETURN;
        regs->x[1] = regs->x[2] = 0;
    }
}

// The calls whose wait XNU ends with ERESTART, which SA_RESTART lets start again. The others turn it
// into EINTR themselves (connect, select, poll, kevent, sigsuspend, the semaphores and ulocks).
static GuestRestart restart_kind(uint64_t number) {
    switch (number) {
    case DARWIN_SIGRETURN:
        return GUEST_RESTART_NEVER;
    // read, write, open, wait4, recvmsg, sendmsg, recvfrom, accept, ioctl, fcntl, readv, writev, flock,
    // sendto, pread, pwrite, waitid, openat; then those of them with a _nocancel form
    case 3: case 4: case 5: case 7: case 27: case 28: case 29: case 30: case 54: case 92: case 120: case 121:
    case 131: case 133: case 153: case 154: case 173: case 463:
    case 396: case 397: case 398: case 400: case 401: case 402: case 403: case 404: case 406: case 411: case 412:
    case 413: case 414: case 415: case 416: case 464:
        return GUEST_RESTART_SA_RESTART;
    default:
        return GUEST_RESTART_NO_HANDLER;
    }
}

void kernel_darwin_abi_from(GuestAbi *abi, const GuestAbi *linux_abi) {
    *abi = *linux_abi;
    abi->signal_frame_push = kernel_darwin_signal_frame;
    abi->syscall_restart = syscall_restart;
    abi->restart_kind = restart_kind;
}
