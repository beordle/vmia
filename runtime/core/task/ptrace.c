#include "core/task/ptrace.h"

#include "core/linux_errno.h"
#include "core/task/task.h"

enum {
    LINUX_PTRACE_TRACEME = 0, LINUX_PTRACE_PEEKTEXT = 1, LINUX_PTRACE_PEEKDATA = 2,
    LINUX_PTRACE_CONT = 7, LINUX_PTRACE_GETREGS = 12, LINUX_PTRACE_DETACH = 17, LINUX_PTRACE_SYSCALL = 24,
    LINUX_PTRACE_SETOPTIONS = 0x4200, LINUX_PTRACE_GETEVENTMSG = 0x4201,
    LINUX_PTRACE_GETREGSET = 0x4204, LINUX_PTRACE_SEIZE = 0x4206, LINUX_PTRACE_INTERRUPT = 0x4207,
    LINUX_PTRACE_GET_SYSCALL_INFO = 0x420e, LINUX_NT_PRSTATUS = 1, LINUX_SIGTRAP = 5, LINUX_SIGSTOP = 19,
    SUPPORTED_OPTIONS = (1u << (KERNEL_PTRACE_EVENT_EXIT + 1)) - 1,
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

int kernel_ptrace_traces_event(const KernelPtraceStop *stop, KernelPtraceEvent event) {
    return stop->owner && event >= KERNEL_PTRACE_EVENT_FORK && event <= KERNEL_PTRACE_EVENT_EXIT &&
           (stop->options & (1u << event));
}

int kernel_ptrace_publish(KernelPtraceStop *stop, KernelPtracePoint point, KernelPtraceEvent event, uint64_t message) {
    if (!stop->owner || stop->phase == KERNEL_PTRACE_EXITED || stop->phase == KERNEL_PTRACE_STOPPED) return 0;
    int signal = LINUX_SIGTRAP;
    switch (point) {
    case KERNEL_PTRACE_INTERRUPT:
        if (stop->phase != KERNEL_PTRACE_STOP_REQUESTED) return 0;
        event = KERNEL_PTRACE_EVENT_STOP;
        break;
    case KERNEL_PTRACE_INITIAL_SIGNAL:
        if (stop->seized || stop->options || message != LINUX_SIGSTOP) return 0;
        signal = (int)message;
        message = 0;
        break;
    case KERNEL_PTRACE_CHILD:
        if (!stop->newborn) return 0;
        stop->newborn = 0;
        event = stop->seized ? KERNEL_PTRACE_EVENT_STOP : 0;
        signal = stop->seized ? LINUX_SIGTRAP : LINUX_SIGSTOP;
        break;
    case KERNEL_PTRACE_SYSCALL_ENTRY: case KERNEL_PTRACE_SYSCALL_EXIT:
        if (!stop->syscall) return 0;
        if (stop->options & KERNEL_PTRACE_TRACESYSGOOD) signal |= 0x80;
        break;
    case KERNEL_PTRACE_EVENT:
        if (!kernel_ptrace_traces_event(stop, event)) {
            // Legacy TRACEME delivers a plain trap on exec even without TRACEEXEC.
            if (event != KERNEL_PTRACE_EVENT_EXEC || stop->seized) return 0;
            event = 0;
            message = 0;
        }
        break;
    }
    stop->phase = KERNEL_PTRACE_STOPPED;
    stop->status = (event << 16) | (signal << 8) | 0x7f;
    stop->point = point;
    stop->event_message = message;
    stop->report = 1;
    return 1;
}

size_t kernel_ptrace_syscall_info_size(const KernelPtraceSyscallInfo *info) {
    switch (info->op) {
    case 1: return offsetof(KernelPtraceSyscallInfo, entry.args) + sizeof(info->entry.args);
    case 2: return offsetof(KernelPtraceSyscallInfo, exit.is_error) + sizeof(info->exit.is_error);
    default: return offsetof(KernelPtraceSyscallInfo, entry);
    }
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
    if (args[0] == LINUX_PTRACE_TRACEME) return ops->traceme(task);
    int32_t tid = (int32_t)args[1];
    if (tid <= 0) return -LINUX_ESRCH;
    uint64_t address = args[2], data = args[3];
    switch (args[0]) {
    case LINUX_PTRACE_SEIZE:
        if (address || (data & ~(uint64_t)SUPPORTED_OPTIONS)) return -LINUX_EIO;
        return ops->seize(task, tid, (uint32_t)data);
    case LINUX_PTRACE_SETOPTIONS:
        if (data & ~(uint64_t)SUPPORTED_OPTIONS) return -LINUX_EINVAL;
        return ops->options(task, tid, (uint32_t)data);
    case LINUX_PTRACE_GETEVENTMSG: {
        uint64_t message;
        int result = ops->event_message(task, tid, &message);
        if (result) return result;
        return guest_copy_out(task->process->memory, data, &message, sizeof(message)) ? -LINUX_EFAULT : 0;
    }
    case LINUX_PTRACE_GET_SYSCALL_INFO: {
        KernelPtraceSyscallInfo info = {0};
        int result = ops->syscall_info(task, tid, &info);
        if (result) return result;
        size_t size = kernel_ptrace_syscall_info_size(&info);
        size_t copy = address < size ? (size_t)address : size;
        if (copy && guest_copy_out(task->process->memory, data, &info, copy)) return -LINUX_EFAULT;
        return (int64_t)size;
    }
    case LINUX_PTRACE_INTERRUPT:
        return ops->interrupt(task, tid);
    case LINUX_PTRACE_CONT: case LINUX_PTRACE_DETACH: case LINUX_PTRACE_SYSCALL:
        // The stops in this backend are synthetic PTRACE_EVENT_STOPs. They are
        // not signal-delivery-stops, so a valid signal argument has no effect.
        if (data > 64) return -LINUX_EIO;
        return ops->resume(task, tid, args[0] == LINUX_PTRACE_DETACH, args[0] == LINUX_PTRACE_SYSCALL);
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
