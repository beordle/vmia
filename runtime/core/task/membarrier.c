// membarrier(2), core/task/membarrier.h. Checked against the native kernel by tests/linux/membarrier.c.

#include "core/task/membarrier.h"
#include "core/host.h"
#include "core/linux_errno.h"

enum {
    CMD_QUERY = 0,
    CMD_GLOBAL = 1 << 0,
    CMD_GLOBAL_EXPEDITED = 1 << 1,
    CMD_REGISTER_GLOBAL_EXPEDITED = 1 << 2,
    CMD_PRIVATE_EXPEDITED = 1 << 3,
    CMD_REGISTER_PRIVATE_EXPEDITED = 1 << 4,
    CMD_GET_REGISTRATIONS = 1 << 9,
};

int64_t kernel_sys_membarrier(KernelTask *task, int32_t command, uint32_t flags) {
    KernelProcess *process = task->process;
    const HostThread *host = process->host ? process->host->thread : NULL;
    const unsigned whose = host && host->barriers ? host->barriers(task) : 0;
    if (!whose) return -LINUX_ENOSYS;
    int32_t commands = CMD_GET_REGISTRATIONS;
    if (whose & HOST_BARRIER_PROCESS) commands |= CMD_PRIVATE_EXPEDITED | CMD_REGISTER_PRIVATE_EXPEDITED;
    if (whose & HOST_BARRIER_INSTANCE)
        commands |= CMD_GLOBAL | CMD_GLOBAL_EXPEDITED | CMD_REGISTER_GLOBAL_EXPEDITED;
    if (flags) return -LINUX_EINVAL; // MEMBARRIER_CMD_FLAG_CPU is the RSEQ command's alone
    if (command == CMD_QUERY) return commands;
    if (command < 0 || (command & (command - 1)) || !(command & commands)) return -LINUX_EINVAL;
    switch (command) {
    case CMD_REGISTER_PRIVATE_EXPEDITED:
    case CMD_REGISTER_GLOBAL_EXPEDITED: atomic_fetch_or(&process->membarriers, (uint32_t)command); return 0;
    case CMD_GET_REGISTRATIONS: return (int64_t)atomic_load(&process->membarriers);
    case CMD_PRIVATE_EXPEDITED:
        if (!(atomic_load(&process->membarriers) & CMD_REGISTER_PRIVATE_EXPEDITED)) return -LINUX_EPERM;
        return host->barrier(task, HOST_BARRIER_PROCESS);
    // The expedited one owes a barrier to the registered processes only; more of them do no harm.
    default: return host->barrier(task, HOST_BARRIER_INSTANCE);
    }
}
