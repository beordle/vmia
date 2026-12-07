// ptrace (core/task/ptrace.h, refactor/32-ptrace.md).

#include "core/task/ptrace.h"

#include "core/errno_map.h"
#include "core/instance/process_table.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdatomic.h>

enum {
    LINUX_PTRACE_TRACEME = 0, LINUX_PTRACE_CONT = 7, LINUX_PTRACE_KILL = 8, LINUX_PTRACE_ATTACH = 16,
    LINUX_PTRACE_DETACH = 17, LINUX_PTRACE_SETOPTIONS = 0x4200, LINUX_PTRACE_GETEVENTMSG = 0x4201,
    LINUX_PTRACE_GETSIGINFO = 0x4202, LINUX_PTRACE_SETSIGINFO = 0x4203, LINUX_PTRACE_SEIZE = 0x4206,
    // PTRACE_O_TRACESYSGOOD through PTRACE_O_TRACESECCOMP, PTRACE_O_EXITKILL, PTRACE_O_SUSPEND_SECCOMP.
    SUPPORTED_OPTIONS = 0x7f | (1 << 20) | (1 << 21),
    LINUX_SIGKILL = 9, MAX_SIGNAL = 64,
};

KernelPtraceCredentials kernel_ptrace_credentials(const KernelCredentials *cred) {
    return (KernelPtraceCredentials){
        .uid = cred->uid, .euid = cred->euid, .suid = cred->suid, .fsuid = cred->fsuid,
        .gid = cred->gid, .egid = cred->egid, .sgid = cred->sgid, .fsgid = cred->fsgid,
        .user_namespace = cred->user_namespace, .permitted = cred->cap_permitted, .effective = cred->cap_effective,
    };
}

int kernel_ptrace_may_attach(const KernelCredentials *tracer, const KernelPtraceCredentials *target, int dumpable) {
    if (tracer->user_namespace != target->user_namespace) return -LINUX_EPERM;
    if (kernel_cred_effective_cap(tracer, KERNEL_CAP_SYS_PTRACE)) return 0;
    if (!dumpable || tracer->uid != target->uid || tracer->uid != target->euid || tracer->uid != target->suid ||
        tracer->gid != target->gid || tracer->gid != target->egid || tracer->gid != target->sgid ||
        (target->permitted & ~tracer->cap_permitted)) return -LINUX_EPERM;
    return 0;
}

// ---- The tracee ---------------------------------------------------------------------------------

static KernelPtraceRecord *trace_of(const KernelTask *task, KernelProcessTable **table) {
    *table = task->process ? kernel_process_table(task->process) : NULL;
    if (!*table || !task->work || task->work == &task->own_work) return NULL;
    return kernel_ptable_trace_of(*table, task->work);
}

int kernel_ptrace_traced(const KernelTask *task) {
    KernelProcessTable *table;
    const KernelPtraceRecord *trace = trace_of(task, &table);
    return trace && __atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE) != 0;
}

// Sleeps until the tracer restarts the thread or lets it go (its record's `wake` moves past `seen`
// and it is no longer stopped), its locks let go of meanwhile (KernelProcessTableHost.wait). A
// SIGKILL ends the process meanwhile (its default action is the host's, at once).
static void stay_stopped(KernelTask *task, KernelProcessTable *table, KernelPtraceRecord *trace, uint32_t seen) {
    KernelTask *current = kernel_current;
    kernel_current = task;
    while (__atomic_load_n(&trace->stopped, __ATOMIC_ACQUIRE)) {
        if (!table->host || !table->host->wait) break;
        table->host->wait(table->context, NULL, &trace->wake, seen);
        seen = atomic_load_explicit(&trace->wake, memory_order_acquire);
    }
    kernel_current = current;
}

int kernel_ptrace_signal(KernelTask *task, struct GuestContext *regs, LinuxSignalfdSiginfo *info) {
    int signal = (int)info->ssi_signo;
    KernelProcessTable *table;
    KernelPtraceRecord *trace = trace_of(task, &table);
    if (!trace || signal == LINUX_SIGKILL || !__atomic_load_n(&trace->tracer, __ATOMIC_ACQUIRE)) return signal;
    uint32_t seen;
    if (!kernel_ptable_ptrace_stop(table, task->tid, (signal << 8) | 0x7f, info, 0, &seen)) return signal;
    struct GuestContext *previous = task->regs;
    task->regs = regs; // for the tracer's look at its registers
    stay_stopped(task, table, trace, seen);
    task->regs = previous;
    // As Linux's ptrace_signal: the signal the restart passes on; another than the one that stopped
    // it comes from the tracer, unless the tracer gave its siginfo (PTRACE_SETSIGINFO).
    int resume = __atomic_load_n(&trace->resume, __ATOMIC_ACQUIRE);
    if (resume <= 0 || resume > MAX_SIGNAL) return 0;
    LinuxSignalfdSiginfo left = trace->siginfo;
    if ((int)left.ssi_signo == resume) {
        *info = left;
    } else {
        int32_t tracer = __atomic_load_n(&trace->tracer_tgid, __ATOMIC_ACQUIRE);
        *info = (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)resume, .ssi_code = LINUX_SI_USER,
                                       .ssi_pid = (uint32_t)(tracer > 0 ? tracer : 0)};
    }
    return resume;
}

// ---- The tracer ---------------------------------------------------------------------------------

// The canonical tid of the thread the caller names `visible` (its pid namespace's), or -ESRCH.
static int32_t target_of(KernelTask *task, KernelProcessTable *table, int64_t visible) {
    if ((int32_t)visible <= 0) return -LINUX_ESRCH;
    int32_t target = kernel_ptable_pid_resolve(table, task->process->pid, (int32_t)visible);
    return target > 0 ? target : -LINUX_ESRCH;
}

// ptrace_attach's permission: the tracer's real credentials against the target's, and whether its
// process is dumpable.
static int may_attach(KernelTask *task, KernelProcessTable *table, int32_t target) {
    KernelPidRecord thread, process;
    if (kernel_ptable_get(table, target, &thread) || kernel_ptable_get(table, thread.tgid, &process))
        return -LINUX_ESRCH;
    KernelPtraceCredentials cred = kernel_ptrace_credentials(&thread.cred);
    return kernel_ptrace_may_attach(kernel_task_cred(task), &cred, (int)process.dumpable);
}

static int64_t attach(KernelTask *task, KernelProcessTable *table, int64_t pid, int how, uint64_t options) {
    int32_t target = target_of(task, table, pid);
    if (target < 0) return target;
    if (how == KERNEL_PTRACE_SEIZE && (options & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EINVAL;
    int error = may_attach(task, table, target);
    if (error) return error;
    return kernel_ptable_ptrace_attach(table, task->tid, target, how, (uint32_t)options, kernel_task_cred(task));
}

int64_t kernel_sys_ptrace(KernelTask *task, const uint64_t args[6]) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return -LINUX_ENOSYS;
    const GuestMemory *memory = task->process->memory;
    int64_t request = (int64_t)args[0], pid = (int64_t)args[1];
    uint64_t address = args[2], data = args[3];
    if (request == LINUX_PTRACE_TRACEME) {
        KernelPidRecord self;
        if (kernel_ptable_get(table, task->tid, &self)) return -LINUX_ESRCH;
        return kernel_ptable_ptrace_attach(table, 0, task->tid, KERNEL_PTRACE_TRACEME, 0, kernel_task_cred(task));
    }
    if (request == LINUX_PTRACE_ATTACH) return attach(task, table, pid, KERNEL_PTRACE_ATTACH, 0);
    if (request == LINUX_PTRACE_SEIZE) {
        if (address) return -LINUX_EIO;
        return attach(task, table, pid, KERNEL_PTRACE_SEIZE, data);
    }
    int32_t target = target_of(task, table, pid);
    if (target < 0) return target;
    switch (request) {
    case LINUX_PTRACE_KILL: {
        // As Linux: SIGKILL, whether it is stopped or not.
        KernelPidRecord thread;
        if (kernel_ptable_ptrace_get(table, task->tid, target, 0, NULL) || kernel_ptable_get(table, target, &thread))
            return -LINUX_ESRCH;
        const LinuxSignalfdSiginfo kill = {.ssi_signo = LINUX_SIGKILL, .ssi_code = 0x80}; // SI_KERNEL
        kernel_ptable_queue_signal(table, thread.tgid, 0, &kill);
        return 0;
    }
    case LINUX_PTRACE_CONT: case LINUX_PTRACE_DETACH:
        if (data > MAX_SIGNAL) return -LINUX_EIO;
        return kernel_ptable_ptrace_resume(table, task->tid, target, request == LINUX_PTRACE_DETACH, (int)data);
    case LINUX_PTRACE_SETOPTIONS: case LINUX_PTRACE_GETEVENTMSG: case LINUX_PTRACE_GETSIGINFO:
    case LINUX_PTRACE_SETSIGINFO: {
        if (request == LINUX_PTRACE_SETOPTIONS && (data & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EINVAL;
        LinuxSigInfo given;
        if (request == LINUX_PTRACE_SETSIGINFO && guest_copy_in(memory, data, &given, sizeof(given)))
            return -LINUX_EFAULT;
        KernelPtraceRecord *trace;
        int error = kernel_ptable_ptrace_get(table, task->tid, target, 1, &trace);
        if (error) return error;
        uint64_t message = trace->message;
        LinuxSignalfdSiginfo siginfo = trace->siginfo;
        if (request == LINUX_PTRACE_SETOPTIONS) trace->options = (uint32_t)data;
        if (request == LINUX_PTRACE_SETSIGINFO) kernel_siginfo_decode(&given, &trace->siginfo, 0);
        kernel_ptable_ptrace_done(table);
        if (request == LINUX_PTRACE_GETEVENTMSG)
            return guest_copy_out(memory, data, &message, sizeof(message)) ? -LINUX_EFAULT : 0;
        if (request == LINUX_PTRACE_GETSIGINFO) {
            if (!siginfo.ssi_signo) return -LINUX_EINVAL; // not a signal-delivery-stop
            LinuxSigInfo out;
            kernel_siginfo_encode(&siginfo, &out);
            return guest_copy_out(memory, data, &out, sizeof(out)) ? -LINUX_EFAULT : 0;
        }
        return 0;
    }
    default:
        return -LINUX_EIO;
    }
}
