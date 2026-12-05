#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/errno_map.h"
#include "core/task/sys_signal.h"

_Thread_local KernelTask *kernel_current;

enum {
    LINUX_SIGCHLD = 17,
    // The tid bookkeeping core/ does for any task (core/syscall.c, clone_guest), and SETTLS, which the
    // host applies to the new task.
    TID_FLAGS = KERNEL_CLONE_SETTLS | KERNEL_CLONE_PARENT_SETTID | KERNEL_CLONE_CHILD_CLEARTID |
                KERNEL_CLONE_CHILD_SETTID,
    // A thread shares everything a host thread shares. SYSVSEM's undo lists are per process here
    // anyway; DETACHED is ignored by Linux.
    THREAD_REQUIRED = KERNEL_CLONE_VM | KERNEL_CLONE_FS | KERNEL_CLONE_FILES | KERNEL_CLONE_SIGHAND |
                      KERNEL_CLONE_THREAD,
    THREAD_ALLOWED = THREAD_REQUIRED | KERNEL_CLONE_SYSVSEM | KERNEL_CLONE_DETACHED | TID_FLAGS,
    // A process gets copies; CLONE_VM only with CLONE_VFORK.
    PROCESS_ALLOWED = KERNEL_CSIGNAL | KERNEL_CLONE_VM | KERNEL_CLONE_VFORK | KERNEL_CLONE_SYSVSEM | KERNEL_CLONE_FS |
                      KERNEL_CLONE_DETACHED | KERNEL_CLONE_NEWUSER | KERNEL_CLONE_NEWPID | TID_FLAGS,
};

int kernel_clone_decode(GuestMachine machine, const uint64_t raw[6], KernelCloneArgs *out) {
    uint64_t flags = raw[0];
    *out = (KernelCloneArgs){
        .flags = flags,
        .stack = raw[1],
        .parent_tid = raw[2],
        .child_tid = machine == GUEST_AARCH64 ? raw[4] : raw[3],
        .tls = machine == GUEST_AARCH64 ? raw[3] : raw[4],
    };
    // Linux's own rules (kernel/fork.c, copy_process).
    if ((flags & KERNEL_CLONE_THREAD) && !(flags & KERNEL_CLONE_SIGHAND)) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_SIGHAND) && !(flags & KERNEL_CLONE_VM)) return -LINUX_EINVAL;
    // What this kernel does not carry out fails as what a Linux kernel built without it fails:
    // EINVAL, as copy_namespaces answers a namespace the configuration lacks. clone itself exists,
    // so ENOSYS would be wrong.
    if (flags & KERNEL_CLONE_THREAD) {
        if ((flags & THREAD_REQUIRED) != THREAD_REQUIRED || (flags & ~(uint64_t)THREAD_ALLOWED))
            return -LINUX_EINVAL;
        return KERNEL_TASK_THREAD;
    }
    if (flags & ~(uint64_t)PROCESS_ALLOWED) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_VM) && !(flags & KERNEL_CLONE_VFORK)) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_FS) && !(flags & KERNEL_CLONE_VM)) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_NEWUSER) && (flags & (KERNEL_CLONE_VM | KERNEL_CLONE_VFORK))) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_NEWPID) && (flags & KERNEL_CLONE_VM)) return -LINUX_EINVAL;
    return KERNEL_TASK_PROCESS;
}

KernelCloneArgs kernel_clone_fork(int vfork) {
    return (KernelCloneArgs){
        .flags = LINUX_SIGCHLD | (vfork ? KERNEL_CLONE_VM | KERNEL_CLONE_VFORK : 0),
    };
}

void kernel_task_clone(KernelTask *child, const KernelTask *parent) {
    *child = (KernelTask){.process = parent->process, .signal_mask = parent->signal_mask, .cred = parent->cred,
                          .has_cred = parent->has_cred};
    atomic_store(&child->seccomp, kernel_seccomp_retain(atomic_load(&parent->seccomp)));
    atomic_store(&child->seccomp_sync_nnp, atomic_load(&parent->seccomp_sync_nnp));
}

void kernel_task_link(KernelTask *task) {
    task->next_task = task->process->tasks;
    task->process->tasks = task;
}

void kernel_task_unlink(KernelTask *task) {
    for (KernelTask **link = &task->process->tasks; *link; link = &(*link)->next_task) {
        if (*link != task) continue;
        *link = task->next_task;
        task->next_task = NULL;
        kernel_signal_stop_woken(task->process);
        return;
    }
}

void kernel_task_alone(KernelTask *task) {
    task->next_task = NULL;
    task->process->tasks = task;
}
