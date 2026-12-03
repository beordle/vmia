#include "vfork.h"
#include "errno_map.h"
#include "sys_process.h"
#include "sys_signal.h"
#include "abi/guest_abi.h"

#include <stdlib.h>
#include <string.h>

typedef struct KernelVfork {
    struct KernelVfork *outer; // the parent was itself a vfork child
    GuestContext *regs;        // at its clone call
    int32_t pid, tid;
    uint64_t signal_mask;
    KernelCredentials cred; // the child's set*id calls are its own
    int has_cred;
    LinuxSigAction actions[64];
    GuestFdTable files;
    void *host;
} KernelVfork;

int kernel_vfork_active(const KernelProcess *process) { return process->vfork != NULL; }

int kernel_vfork_start(KernelTask *task, GuestFdTable *files, void *host) {
    KernelProcess *process = task->process;
    KernelVfork *parent = calloc(1, sizeof(*parent));
    if (!parent || !(parent->regs = process->abi->context_save(task->regs))) {
        free(parent);
        return -LINUX_ENOMEM;
    }
    parent->signal_mask = task->signal_mask;
    parent->cred = task->cred;
    parent->has_cred = task->has_cred;
    parent->pid = process->pid;
    parent->tid = task->tid;
    memcpy(parent->actions, process->actions, sizeof(parent->actions));
    guest_fd_table_copy(files, &parent->files);
    parent->host = host;
    parent->outer = process->vfork;
    process->vfork = parent;
    return 0;
}

static void *release(KernelVfork *parent) {
    void *host = parent->host;
    free(parent->regs);
    free(parent);
    return host;
}

void *kernel_vfork_finish(KernelTask *task, GuestFdTable *files, int64_t *result) {
    KernelProcess *process = task->process;
    KernelVfork *parent = process->vfork;
    process->vfork = parent->outer;
    KernelProcessTable *table = kernel_process_table(process);
    if (table && *result > 0) {
        kernel_ptable_set_host(table, process->pid, *result, 0); // its first thread tells its own
        *result = process->pid;
    } else if (table) {
        kernel_ptable_discard(table, process->pid);
    }
    process->pid = parent->pid;
    task->tid = parent->tid;
    guest_fd_table_restore(files, &parent->files);
    memcpy(process->actions, parent->actions, sizeof(parent->actions));
    task->signal_mask = parent->signal_mask;
    task->cred = parent->cred;
    task->has_cred = parent->has_cred;
    // The child changed the host's routes with its dispositions and its mask.
    kernel_signal_route_all(process);
    process->abi->context_load(task->regs, parent->regs);
    return release(parent);
}

void kernel_vfork_forget(KernelProcess *process, void (*release_host)(void *host)) {
    while (process->vfork) {
        KernelVfork *parent = process->vfork;
        process->vfork = parent->outer;
        guest_fd_table_close_all(&parent->files);
        void *host = release(parent);
        if (release_host) release_host(host);
    }
}
