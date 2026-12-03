#include "vfork.h"
#include "errno_map.h"
#include "sys_process.h"
#include "sys_signal.h"
#include "sys_task.h"
#include "abi/guest_abi.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct KernelVfork {
    struct KernelVfork *outer; // the older form: the parent was itself a vfork child
    KernelProcess *parent;     // kernel_vfork_split: the process the thread belongs to
    GuestContext *regs;        // at its clone call
    int32_t pid, tid;
    uint64_t signal_mask;
    LinuxStackT altstack;
    KernelCredentials cred; // the child's set*id calls are its own
    int has_cred;
    // The older form: the parent's dispositions and descriptors, which the child had meanwhile.
    LinuxSigAction actions[64];
    GuestFdTable files;
    void *host;
} KernelVfork;

int kernel_vfork_active(const KernelProcess *process) { return process->vfork != NULL; }

KernelProcess *kernel_vfork_parent(const KernelProcess *process) {
    return process->vfork ? process->vfork->parent : NULL;
}

// What the parent's thread must find as it left it.
static KernelVfork *save_parent(KernelTask *task, void *host) {
    KernelVfork *parent = calloc(1, sizeof(*parent));
    if (!parent || !(parent->regs = task->process->abi->context_save(task->regs))) {
        free(parent);
        return NULL;
    }
    parent->signal_mask = task->signal_mask;
    parent->altstack = task->altstack;
    parent->cred = task->cred;
    parent->has_cred = task->has_cred;
    parent->pid = task->process->pid;
    parent->tid = task->tid;
    parent->host = host;
    return parent;
}

static void restore_thread(KernelTask *task, const KernelVfork *parent) {
    task->tid = parent->tid;
    task->signal_mask = parent->signal_mask;
    task->altstack = parent->altstack;
    task->has_saved_mask = 0;
    task->cred = parent->cred;
    task->has_cred = parent->has_cred;
}

static void *release(KernelVfork *parent) {
    void *host = parent->host;
    free(parent->regs);
    free(parent);
    return host;
}

// ---- The child as a process of its own ----------------------------------------------------------

int kernel_vfork_split(KernelTask *task, KernelProcess *child, void *host) {
    KernelProcess *parent = task->process;
    KernelVfork *record = save_parent(task, host);
    if (!record) return -LINUX_ENOMEM;
    record->parent = parent;
    // What it runs in is the parent's; what it does with signals starts as the parent's.
    child->machine = parent->machine;
    child->pid = parent->pid; // the table's own once kernel_clone_task has it
    child->abi = parent->abi;
    child->host = parent->host;
    child->instance = parent->instance;
    child->memory = parent->memory;
    child->futex_words = parent->futex_words;
    memcpy(child->actions, parent->actions, sizeof(child->actions));
    child->vdso_sigreturn = parent->vdso_sigreturn;
    child->signal_layout = parent->signal_layout;
    atomic_store(&child->ignored, atomic_load(&parent->ignored));
    atomic_store(&child->ignored_caught, atomic_load(&parent->ignored_caught));
    child->shared_locks = parent->shared_locks ? parent->shared_locks : &parent->locks;
    child->vfork = record;
    kernel_task_unlink(task);
    task->process = child;
    kernel_task_link(task);
    ++parent->vfork_children;
    return 0;
}

void *kernel_vfork_join(KernelTask *task, int64_t *result) {
    KernelProcess *child = task->process;
    KernelVfork *record = child->vfork;
    KernelProcess *parent = record->parent;
    KernelProcessTable *table = kernel_process_table(child);
    if (table && *result > 0) {
        kernel_ptable_set_host(table, child->pid, *result, 0); // its first thread tells its own
        *result = child->pid;
    } else if (table) {
        kernel_ptable_discard(table, child->pid);
    }
    kernel_task_unlink(task);
    task->process = parent;
    kernel_task_link(task);
    --parent->vfork_children;
    child->vfork = NULL;
    restore_thread(task, record);
    // The host caught every signal meanwhile; the parent's dispositions say again.
    kernel_signal_route_all(parent);
    kernel_signal_stop_woken(parent); // an execve or a freeze that waits for the thread
    parent->abi->context_load(task->regs, record->regs);
    return release(record);
}

void kernel_vfork_become(KernelTask *task, KernelProcess *own, void (*release_host)(void *host, KernelProcess *process)) {
    KernelProcess *child = task->process;
    // The others' vfork children are gone with their threads.
    int routed = own->vfork_children != 0;
    own->vfork_children = 0;
    if (child == own) {
        if (routed) kernel_signal_route_all(own);
        return;
    }
    own->pid = child->pid;
    memcpy(own->actions, child->actions, sizeof(own->actions));
    memcpy(&own->shared_pending, &child->shared_pending, sizeof(own->shared_pending));
    own->signalfds = child->signalfds;
    child->signalfds = NULL;
    atomic_store(&own->ignored, atomic_load(&child->ignored));
    atomic_store(&own->ignored_caught, atomic_load(&child->ignored_caught));
    atomic_store(&own->forward_signals, 0u);
    atomic_store(&own->freezing, 0u);
    atomic_store(&own->job_stop, 0u);
    atomic_store(&own->job_continued, 0u);
    atomic_store(&own->stop_reported, 0u);
    own->vfork = NULL;
    own->stop_waiter = NULL;
    own->tasks = NULL;
    task->process = own;
    kernel_task_link(task);
    // Each record of the chain names the process it was made in; the innermost is the child's.
    KernelProcess *storage = child;
    for (KernelVfork *record = child->vfork; record;) {
        KernelProcess *parent = record->parent;
        KernelVfork *outer = parent != own ? parent->vfork : NULL;
        storage->vfork = NULL;
        void *host = release(record);
        if (release_host) release_host(host, storage);
        storage = parent;
        record = outer;
    }
    kernel_signal_route_all(own);
}

// ---- The older form: the child takes over its parent's process ----------------------------------

int kernel_vfork_start(KernelTask *task, GuestFdTable *files, void *host) {
    KernelProcess *process = task->process;
    KernelVfork *parent = save_parent(task, host);
    if (!parent) return -LINUX_ENOMEM;
    memcpy(parent->actions, process->actions, sizeof(parent->actions));
    guest_fd_table_copy(files, &parent->files);
    parent->outer = process->vfork;
    process->vfork = parent;
    return 0;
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
    guest_fd_table_restore(files, &parent->files);
    memcpy(process->actions, parent->actions, sizeof(parent->actions));
    restore_thread(task, parent);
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
