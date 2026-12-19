#include "core/task/vfork.h"
#include "core/task/seccomp.h"
#include "core/linux_errno.h"
#include "core/task/ptrace.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/timer.h"
#include "core/task/signalfd.h"
#include "abi/guest_abi.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

// What the thread was as the parent, kept while it runs the child.
typedef struct KernelVfork {
    KernelProcess *parent; // the process the thread belongs to
    GuestContext *regs;    // at its clone call
    int32_t tid;
    char comm[16]; // its name: the child's execve names the thread after its program meanwhile
    uint64_t signal_mask;
    LinuxStackT altstack;
    KernelCredentials cred; // the child's set*id calls are its own
    int has_cred;
    struct KernelSeccompFilter *seccomp;
    unsigned seccomp_sync_nnp;
    // The signals pending for the thread as the parent's: those it had when it vforked and those
    // sent to it since (kernel_vfork_thread_pending).
    KernelSignalQueue pending;
    int killed; // the signal that ended the child (kernel_vfork_kill), or 0
    int exited; // the child ended in the table (kernel_vfork_exit)
    // Its side of ptrace, in its clone call (core/task/ptrace.h): the child's is its own, from nothing.
    KernelTraceStop trace_stop;
    TaskRecording recording;
    void *saved;
} KernelVfork;

int kernel_vfork_active(const KernelProcess *process) { return process->vfork != NULL; }

KernelVforkChild *kernel_vfork_child(const KernelProcess *process) {
    // Only kernel_vfork_start makes a vfork child, always as the first member of one.
    return process->vfork ? (KernelVforkChild *)process : NULL;
}

KernelProcess *kernel_vfork_parent(const KernelProcess *process) {
    return process->vfork ? process->vfork->parent : NULL;
}

int32_t kernel_vfork_parent_tid(const KernelProcess *process) { return process->vfork ? process->vfork->tid : 0; }

// Moves every signal pending in `from` to `to`, each number's in the order they came. Neither
// queue is posted to meanwhile (the host keeps its posts out: core/task/vfork.h).
static void move_pending(KernelSignalQueue *from, KernelSignalQueue *to) {
    LinuxSignalfdSiginfo info;
    while (kernel_signal_queue_take(from, ~UINT64_C(0), &info)) kernel_signal_queue_post(to, &info);
}

static KernelVfork *save_parent(KernelTask *task, void *saved) {
    KernelVfork *record = calloc(1, sizeof(*record));
    if (!record || !(record->regs = task->process->abi->context_save(task->regs))) {
        free(record);
        return NULL;
    }
    record->parent = task->process;
    record->signal_mask = task->signal_mask;
    record->altstack = task->altstack;
    record->cred = task->cred;
    record->has_cred = task->has_cred;
    record->seccomp = kernel_seccomp_retain(atomic_load(&task->seccomp));
    record->seccomp_sync_nnp = atomic_load(&task->seccomp_sync_nnp);
    record->tid = task->tid;
    record->trace_stop = task->trace_stop;
    record->recording = task->record;
    memcpy(record->comm, task->comm, sizeof(record->comm));
    record->saved = saved;
    return record;
}

static void *release_record(KernelVfork *record) {
    void *saved = record->saved;
    kernel_seccomp_release(record->seccomp);
    free(record->regs);
    free(record);
    return saved;
}

static void use_descriptors(KernelVforkChild *child, GuestFdTable *table) {
    child->sockets.files = table;
    child->kernel_files.table = table;
}

int kernel_vfork_unshare_files(KernelVforkChild *child, GuestFdTable **shared) {
    GuestFdTable *table = child->kernel_files.table;
    *shared = NULL;
    if (table == &child->files) return 0;
    int error = guest_fd_table_copy(table, &child->files);
    if (error) return error; // the child goes on with the parent's descriptors
    use_descriptors(child, &child->files);
    *shared = table;
    return 0;
}

void kernel_vfork_rejoin_files(KernelVforkChild *child, GuestFdTable *shared) {
    if (!shared) return;
    guest_fd_table_close_all(&child->files);
    use_descriptors(child, shared);
}

int kernel_vfork_start(KernelTask *task, KernelVforkChild *child, uint64_t flags, void *saved) {
    KernelProcess *parent = task->process;
    KernelFiles *files = kernel_task_files(task);
    if (!files || !parent->sockets) return -LINUX_ENOSYS;
    KernelProcess *process = &child->process;
    KernelVfork *record = save_parent(task, saved);
    if (!record) return -LINUX_ENOMEM;
    if (flags & KERNEL_CLONE_SIGHAND) {
        int error = kernel_signal_share_actions(parent, process);
        if (error) {
            release_record(record);
            return error;
        }
    } else {
        kernel_signal_inherit_actions(process, parent);
        if (flags & KERNEL_CLONE_CLEAR_SIGHAND) kernel_signal_clear_actions(process->actions);
    }
    // FD slots and filesystem context have independent lifetimes and sharing rules.
    GuestFdTable *table = flags & KERNEL_CLONE_FILES ? files->table : &child->files;
    int error = kernel_files_inherit(files, &child->kernel_files, table, !!(flags & KERNEL_CLONE_FS));
    if (error) {
        kernel_signal_unshare_actions(process);
        release_record(record);
        return error;
    }
    if (flags & KERNEL_CLONE_FILES) {
        table->shared_owner_pid = guest_fd_lock_owner(table, parent->pid);
    } else if ((error = guest_fd_table_copy(files->table, table))) {
        kernel_files_release(&child->kernel_files);
        kernel_signal_unshare_actions(process);
        release_record(record);
        return error;
    }
    child->sockets = *parent->sockets;
    child->sockets.kernel_files = &child->kernel_files;
    use_descriptors(child, table);
    process->files = &child->kernel_files;
    process->sockets = &child->sockets;
    // The child shares the parent's address space and retains its own process identity.
    process->machine = parent->machine;
    process->pid = parent->pid; // the table's own once kernel_clone_task has it
    process->abi = parent->abi;
    process->host = parent->host;
    process->instance = parent->instance;
    process->mn_sched = parent->mn_sched;
    process->memory = parent->memory;
    process->futex_words = parent->futex_words;
    process->vdso_sigreturn = parent->vdso_sigreturn;
    process->signal_layout = parent->signal_layout;
    atomic_store(&process->ignored, atomic_load(&parent->ignored));
    atomic_store(&process->ignored_caught, atomic_load(&parent->ignored_caught));
    process->shared_locks = parent->shared_locks ? parent->shared_locks : &parent->locks;
    process->vfork = record;
    // What is pending for the thread stays the parent's.
    move_pending(&task->pending, &record->pending);
    task->has_saved_mask = 0;
    kernel_task_unlink(task);
    task->process = process;
    kernel_task_link(task);
    task->trace_stop = (KernelTraceStop){0};
    ++parent->vfork_children;
    process->vfork_next = parent->vfork_first;
    parent->vfork_first = process;
    return 0;
}

int kernel_vfork_killed(const KernelProcess *process) { return process->vfork ? process->vfork->killed : 0; }

void kernel_vfork_kill(KernelProcess *process, int signal) {
    if (process->vfork && !process->vfork->killed) process->vfork->killed = signal;
}

void kernel_vfork_exit(KernelTask *task, int32_t status) {
    KernelVforkChild *child = kernel_vfork_child(task->process);
    if (!child) return;
    KernelProcessTable *table = kernel_process_table(&child->process);
    if (table) kernel_ptable_begin_exit(table, child->process.pid);
    // Private files close before the parent can reap it. A shared table stays with its owner.
    guest_fd_table_close_all(&child->files);
    kernel_process_exit(&child->process, status);
    child->process.vfork->exited = 1;
}

void *kernel_vfork_join(KernelTask *task, int64_t *result) {
    KernelProcess *child = task->process;
    KernelVfork *record = child->vfork;
    KernelProcess *parent = record->parent;
    // Stop the child's timer thread while child->vfork is still active and before re-attaching
    // task to parent->tasks, since kernel_timers_end drops locks to join the timer thread.
    kernel_timers_end(child, task);
    KernelProcessTable *table = kernel_process_table(child);
    if (record->exited) {
        *result = child->pid;
    } else if (table && *result > 0) {
        kernel_ptable_set_host(table, child->pid, *result, 0); // its first thread tells its own
        *result = child->pid;
    } else if (table) {
        kernel_ptable_discard(table, child->pid);
    }
    kernel_task_unlink(task);
    if (task->record.log && task->record.current.identity != record->recording.current.identity) record_end(task);
    task->process = parent;
    task->record.defer = 1;
    kernel_task_link(task);
    task->record = record->recording;
    --parent->vfork_children;
    for (KernelProcess **link = &parent->vfork_first; *link; link = &(*link)->vfork_next)
        if (*link == child) {
            *link = child->vfork_next;
            break;
        }
    child->vfork_next = NULL;
    // What the child left pending for itself is gone with it; the parent's is the thread's again.
    kernel_signal_queue_clear(&task->pending);
    move_pending(&record->pending, &task->pending);
    kernel_task_set_tid(task, record->tid);
    // Back in its clone, which its tracer sees end (the stop made for it meanwhile, then
    // PTRACE_EVENT_VFORK_DONE, then its exit stop: kernel_ptrace_after_call).
    task->trace_stop = record->trace_stop;
    if (*result > 0) kernel_ptrace_vfork_done(task, (int32_t)*result);
    if (memcmp(task->comm, record->comm, sizeof(record->comm))) kernel_task_set_comm(task, record->comm);
    task->signal_mask = record->signal_mask;
    task->altstack = record->altstack;
    task->has_saved_mask = 0;
    task->cred = record->cred;
    task->has_cred = record->has_cred;
    kernel_seccomp_release(atomic_exchange(&task->seccomp, record->seccomp));
    record->seccomp = NULL;
    atomic_store(&task->seccomp_sync_nnp, record->seccomp_sync_nnp);
    child->vfork = NULL;
    kernel_signal_unshare_actions(child);
    // The host caught every signal meanwhile; the parent's dispositions say again.
    kernel_signal_route_all(parent);
    kernel_signal_stop_woken(parent); // an execve or a freeze that waits for the thread
    parent->abi->context_load(task->regs, record->regs);
    return release_record(record);
}

int kernel_vfork_release(KernelVforkChild *child) {
    kernel_signal_unshare_actions(&child->process);
    kernel_files_release(&child->kernel_files);
    guest_fd_table_close_all(&child->files);
    kernel_signalfd_process_end(&child->process);
    return 1;
}

int kernel_vfork_abandon(KernelVforkChild *child) {
    KernelVfork *record = child->process.vfork;
    child->process.vfork = NULL;
    kernel_timers_forget(&child->process); // no thread of this host process runs them
    release_record(record);
    return kernel_vfork_release(child);
}

void kernel_vfork_become(KernelTask *task, KernelProcess *own, void (*release)(void *saved, KernelVforkChild *child)) {
    KernelProcess *child = task->process;
    // The others' vfork children are gone with their threads.
    int routed = own->vfork_children != 0;
    own->vfork_children = 0;
    own->vfork_first = NULL;
    kernel_signal_unshare_actions(own);
    if (child == own) {
        if (routed) kernel_signal_route_all(own);
        return;
    }
    own->pid = child->pid;
    kernel_signal_inherit_actions(own, child);
    memcpy(&own->shared_pending, &child->shared_pending, sizeof(own->shared_pending));
    kernel_signalfd_process_moved(own, child);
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
    kernel_timers_move(own, child); // the child's own: this host process runs them now
    task->process = own;
    kernel_task_link(task);
    // Each record of the chain names the process it was made in; the innermost is the child's.
    // The task's own queue is the child's, which goes on in this process; the parents' are not.
    KernelProcess *storage = child;
    for (KernelVfork *record = child->vfork; record;) {
        KernelProcess *parent = record->parent;
        KernelVfork *outer = parent != own ? parent->vfork : NULL;
        storage->vfork = NULL;
        kernel_timers_forget(storage); // an outer one's, which no thread here runs
        void *saved = release_record(record);
        if (release) release(saved, (KernelVforkChild *)storage);
        storage = parent;
        record = outer;
    }
    kernel_signal_route_all(own);
}

static KernelVfork *parent_record(const KernelTask *task, const KernelProcess *process) {
    for (const KernelProcess *child = task->process; child->vfork; child = child->vfork->parent)
        if (child->vfork->parent == process) return child->vfork;
    return NULL;
}

KernelSignalQueue *kernel_vfork_thread_pending(KernelTask *task, const KernelProcess *process) {
    if (task->process == process) return &task->pending;
    KernelVfork *record = parent_record(task, process);
    return record ? &record->pending : NULL;
}

uint64_t kernel_vfork_thread_mask(const KernelTask *task, const KernelProcess *process) {
    if (task->process == process) return task->signal_mask;
    const KernelVfork *record = parent_record(task, process);
    return record ? record->signal_mask : 0;
}
