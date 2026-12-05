#include "core/task/ptrace.h"

#include "core/errno_map.h"
#include "core/task/task.h"

enum {
    LINUX_PTRACE_PEEKTEXT = 1, LINUX_PTRACE_PEEKDATA = 2,
    LINUX_PTRACE_CONT = 7, LINUX_PTRACE_GETREGS = 12, LINUX_PTRACE_DETACH = 17,
    LINUX_PTRACE_GETREGSET = 0x4204, LINUX_PTRACE_SEIZE = 0x4206, LINUX_PTRACE_INTERRUPT = 0x4207,
    LINUX_NT_PRSTATUS = 1, LINUX_PTRACE_EVENT_STOP = 128, LINUX_SIGTRAP = 5,
    // Linux's largest general-purpose NT_PRSTATUS regset among the supported guest ABIs.
    MAX_REGISTER_BYTES = 34 * 8,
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

void kernel_ptrace_interrupt_stop(KernelPtraceStop *stop) {
    stop->phase = KERNEL_PTRACE_STOPPED;
    stop->status = (LINUX_PTRACE_EVENT_STOP << 16) | (LINUX_SIGTRAP << 8) | 0x7f;
    stop->report = 1;
}

void kernel_ptrace_exit_stop(KernelPtraceStop *stop, int status) {
    stop->phase = KERNEL_PTRACE_EXITED;
    stop->status = status;
    stop->report = 1;
}

static int register_set(KernelTask *task, const KernelPtraceOps *ops, int32_t tid,
                        uint64_t address, uint64_t data, int indirect) {
    const GuestMemory *memory = task->process->memory;
    unsigned char registers[MAX_REGISTER_BYTES];
    if (ops->register_bytes > sizeof(registers)) return -LINUX_EIO;
    uint64_t iov[2] = {data, ops->register_bytes};
    if (indirect) {
        if (address != LINUX_NT_PRSTATUS) return -LINUX_EINVAL;
        if (guest_copy_in(memory, data, iov, sizeof(iov))) return -LINUX_EFAULT;
        if (iov[1] % sizeof(uint64_t)) return -LINUX_EINVAL;
        if (iov[1] > ops->register_bytes) iov[1] = ops->register_bytes;
    }
    int result = ops->registers(task, tid, registers);
    if (result) return result;
    if (iov[1] && guest_copy_out(memory, iov[0], registers, iov[1])) return -LINUX_EFAULT;
    if (indirect && guest_copy_out(memory, data, iov, sizeof(iov))) return -LINUX_EFAULT;
    return 0;
}

int64_t kernel_ptrace(KernelTask *task, const KernelPtraceOps *ops, const uint64_t args[6]) {
    int32_t tid = (int32_t)args[1];
    if (tid <= 0) return -LINUX_ESRCH;
    uint64_t address = args[2], data = args[3];
    switch (args[0]) {
    case LINUX_PTRACE_SEIZE:
        // No ptrace event options are supported yet.
        if (address || data) return -LINUX_EIO;
        return ops->seize(task, tid);
    case LINUX_PTRACE_INTERRUPT:
        return ops->interrupt(task, tid);
    case LINUX_PTRACE_CONT: case LINUX_PTRACE_DETACH:
        // The stops in this backend are synthetic PTRACE_EVENT_STOPs. They are
        // not signal-delivery-stops, so a valid signal argument has no effect.
        if (data > 64) return -LINUX_EIO;
        return ops->resume(task, tid, args[0] == LINUX_PTRACE_DETACH);
    case LINUX_PTRACE_GETREGS: case LINUX_PTRACE_GETREGSET:
        return register_set(task, ops, tid, address, data, args[0] == LINUX_PTRACE_GETREGSET);
    case LINUX_PTRACE_PEEKTEXT: case LINUX_PTRACE_PEEKDATA: {
        uint64_t word;
        int result = ops->peek(task, tid, address, &word);
        if (result) return result;
        // The raw syscall writes the word to data. libc presents it as the return value.
        return guest_copy_out(task->process->memory, data, &word, sizeof(word)) ? -LINUX_EFAULT : 0;
    }
    default:
        return -LINUX_EIO;
    }
}
