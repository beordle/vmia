#ifndef ELF_RUNTIME_CORE_TASK_GUEST_THREAD_H
#define ELF_RUNTIME_CORE_TASK_GUEST_THREAD_H

// What a guest thread does between its engine's runs of guest code, the same on every host: the
// end of its system call (signals delivered, a vfork child's end, an exit), its safe points (the
// signals another thread sent it, a fault of its instruction, a freeze for a snapshot), and its
// death of a signal. The host gives what only it can do (KernelThreadHost): end the thread, the
// guest process or the host process, and end a vfork child; core decides when.

#include "core/guest.h"
#include "core/task/inprocess.h"

#include <stdint.h>

struct KernelTask;
struct GuestContext;

typedef struct {
    // Where the host keeps the guest processes it runs beside its root (core/task/inprocess.h),
    // which end alone: NULL there while it runs only the root.
    KernelInprocess *const *inprocess;
    // The calling thread ends with `status`, called without locks: the last thread of a process
    // ends it (alone, or the host process with the root's).
    void (*thread_exit)(struct KernelTask *task, int status) __attribute__((noreturn));
    // exit_group of the host process's root: the host process ends with `status`. Without locks.
    void (*process_exit)(struct KernelTask *task, int status) __attribute__((noreturn));
    // The host process ends of `signal`, as the root's death (the host's default action).
    void (*process_dies)(struct KernelTask *task, int signal) __attribute__((noreturn));
    // The vfork child `task` runs ends with wait status `status` (core/task/vfork.h): in the
    // process table alone, or as a host process of its own; the thread is the parent's again.
    // With KSYS_LOCK_ALL held. Returns what the parent's clone returns.
    int64_t (*vfork_end)(struct KernelTask *task, int32_t status);
    // Optional: the guest process `process` ends of `signal` (kernel_thread_die), before it does,
    // for what follows it from outside (a debugger's session, engine/shadow/gdb_rsp.h).
    void (*dying)(const struct KernelProcess *process, int signal);
} KernelThreadHost;

// Whether `process` ends alone: a guest process of the host process other than its root.
int kernel_thread_ends_alone(const KernelThreadHost *host, const KernelProcess *process);

// The guest process of `task` ends of `signal` (alone, or the host process with it), with its
// signal class's locks held; the thread ends.
_Noreturn void kernel_thread_die(const KernelThreadHost *host, struct KernelTask *task, int signal);

// The end of `task`'s system call `call`, which the dispatcher answered with `result` and its
// locks held. A vfork child that exits ends; the call's restart and signals are delivered into
// call->regs (a successful execve's: the new program's entry state, which the host put there as it
// replaced the image, core/task/execve.h); the thread or process ends when the call ended it.
// Returns with no locks held.
void kernel_thread_syscall_end(const KernelThreadHost *host, struct KernelTask *task, const GuestSyscall *call,
                               GuestSyscallResult result);

// The end of a system call of `task` that was made with no registers of its process's ABI: one of
// another instruction set (core/fs/isa_dev.h), whose result and restart are its caller's to place.
// The dispatcher's locks are let go of; the thread or process ends when the call (or another
// thread's execve, or a signal's default action) ended it. Nothing is delivered: the thread's own
// registers are where its signals go, at the end of the call they wait in.
void kernel_thread_syscall_end_bare(const KernelThreadHost *host, struct KernelTask *task, GuestSyscallResult result);

// A safe point of `task`, with its guest registers in `regs`: its pending signals delivered, or
// the signal of `fault` (NULL: none); its end, when another thread's execve or a signal's
// default action ended it; where it stays while its process is frozen (kernel_signal_park).
void kernel_thread_safe_point(const KernelThreadHost *host, struct KernelTask *task, struct GuestContext *regs,
                              const KernelGuestFault *fault);

#endif
