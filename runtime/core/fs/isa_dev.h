#ifndef ELF_RUNTIME_CORE_FS_ISA_DEV_H
#define ELF_RUNTIME_CORE_FS_ISA_DEV_H

// /dev/vmia-isa (misc 10:241): a thread of a process asks the kernel to run code of another
// instruction set on it, in the same address space (refactor/60-native-bridge.md). The node is in /dev
// only where the instance was started with it (vmia run --isa aarch64) on a host that has the second
// executor (Instance.isa); its requests are the three of core/fs/isa_abi.h.
//
// What is here is what every host shares: the device, the checks of what the guest hands in, the
// state on its way in and out, and Linux's rules for the system calls the other instruction set
// makes (which table, which layouts, how one that a signal interrupted goes on). The host runs the
// code: VMIA_ISA_RUN only takes the state (KernelIsaThread.pending), and the host, once the ioctl's
// locks are let go, runs it and ends the ioctl (kernel_isa_begin .. kernel_isa_end).
//
// The thread's own registers, those of its process's ABI, wait in the ioctl meanwhile, as in any
// system call that blocks: signals are delivered onto them and nowhere else, and a tracer sees them.
// The kernel keeps nothing of the other instruction set between two requests.

#include "abi/guest_abi.h"
#include "core/fd/files.h"
#include "core/fs/isa_abi.h"
#include "core/task/guest_thread.h"
#include "core/types.h"

#include <stdint.h>

struct Instance;
struct KernelTask;

enum {
    KERNEL_ISA_INO = 114,
    KERNEL_ISA_MAJOR = 10,
    KERNEL_ISA_MINOR = 241,
};

// What the host's second executor is, for the instance (Instance.isa): given by a worker that has
// one, before its first guest runs, and never changed.
typedef struct KernelIsa {
    uint32_t isas;             // VMIA_ISA_*
    // The machine of the processes whose threads it runs on (GUEST_X86_64): a process of another (one
    // that is AArch64 throughout) has no second instruction set.
    GuestMachine machine;
    uint64_t hwcap, hwcap2;    // what its CPU model shows a program (vmia_isa_info)
    uint32_t min_signal_stack;
    // How an AArch64 system call that a signal interrupted goes on (GuestAbi.restart_kind).
    GuestRestart (*restart_kind)(uint64_t number);
} KernelIsa;

// What a thread that ran VMIA_ISA_RUN keeps (KernelTask.isa), from its first to its end.
typedef struct KernelIsaThread {
    struct vmia_isa_run run; // the state as the request gave it, and as its end gives it back
    uint64_t user;           // where the caller's structure is
    uint64_t forward[8];     // the forwarded calls of the description the request came through
    uint8_t pending;         // a request was taken: the host runs it (kernel_isa_begin)
    uint8_t running;         // between kernel_isa_begin and kernel_isa_end
    // The last call of the run was interrupted (EINTR) and may start again: `run` has it starting
    // again until a handler that makes it return EINTR is entered (kernel_isa_handler).
    uint8_t interrupted;
    uint8_t restart;         // its GuestRestart
    uint64_t restart_x0;     // and its first argument, which its result replaced
} KernelIsaThread;

void kernel_isa_stat(KernelStat *out);
int kernel_isa_open(struct Instance *instance, uint64_t kflags, KernelOpened *out);
// Whether `resource` is an open /dev/vmia-isa.
int kernel_isa_file(const GuestFdResource *resource);

// Whether `task`'s ioctl took a VMIA_ISA_RUN for the host to run.
int kernel_isa_pending(const struct KernelTask *task);
// The host starts the run the ioctl took, with the ioctl's locks let go: the state to run is
// task->isa->run.
void kernel_isa_begin(struct KernelTask *task);

enum {
    KERNEL_ISA_RETURNED,    // *value is the call's result
    KERNEL_ISA_FORWARDED,   // the call is the caller's to answer: nothing ran (VMIA_ISA_EXIT_SYSCALL)
    // *value is -EINTR, and the run ends here (VMIA_ISA_EXIT_SIGNAL): whether the call starts again
    // is decided as its signal is delivered.
    KERNEL_ISA_INTERRUPTED,
};
// AArch64 system call `number` of `task`, in the other instruction set, with no lock held: Linux's
// AArch64 table and layouts over the process's own memory, descriptors and credentials. Does not
// return when the call ended the thread or the process. The calls that need the caller's registers
// to go on from (clone, clone3, execve, execveat, rt_sigreturn) return ENOSYS unless forwarded.
int kernel_isa_syscall(const KernelThreadHost *host, struct KernelTask *task, uint64_t number, const uint64_t args[6],
                       int64_t *value);

// The run ends, with task->isa->run the state it ended in (its pc after an interrupted call's svc,
// its x0 that call's -EINTR): why (VMIA_ISA_EXIT_*), and the reason's two words.
void kernel_isa_exit(struct KernelTask *task, uint32_t reason, uint32_t info, uint64_t address);
// The run is over, with locks that keep the address space held (the ioctl's again): the state goes
// back to the caller's structure, and what the ioctl returns is 0 or -EFAULT. With `error` (the host
// could not run it: -ENOMEM) nothing is written, and that is what the ioctl returns.
int64_t kernel_isa_end(struct KernelTask *task, int64_t error);
// The ioctl's own end is over (kernel_thread_syscall_end returned): what it left of the run is dropped.
void kernel_isa_settled(struct KernelTask *task);

// core/task/sys_signal.c, as `task` enters a handler with `flags` (SA_*): a call of the run that the
// signal interrupted returns EINTR into the caller's structure, unless it starts again after this
// handler too.
void kernel_isa_handler(struct KernelTask *task, uint64_t flags);
// kernel_task_release.
void kernel_isa_release(struct KernelTask *task);

#endif
