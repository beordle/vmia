// Several guest processes in one host process (inprocess.h).

#include "core/task/inprocess.h"
#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/task/ptrace.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/timer.h"
#include "core/task/vdso.h"
#include "core/task/vfork.h"

enum { SIGSEGV_ = 11 };

void kernel_inprocess_init(KernelInprocess *inprocess, KernelProcess *root, const KernelInprocessOps *ops,
                           void *context, int64_t host) {
    kernel_process_set_init(&inprocess->set, root);
    inprocess->ops = ops;
    inprocess->context = context;
    inprocess->host = host;
}

int kernel_inprocess_ends_alone(const KernelInprocess *inprocess, const KernelProcess *process) {
    return inprocess && inprocess->ops && process != inprocess->set.root;
}

int kernel_inprocess_end_signal(KernelInprocess *inprocess, KernelProcess *process, int signal) {
    if (!kernel_inprocess_ends_alone(inprocess, process)) return 0;
    kernel_process_end_request(process, signal);
    return 1;
}

// A new process for `task` (its pid `pid`): the host's empty one, with a copy of the state of the
// process `task` runs for. 0 or a negative errno with nothing left.
static int new_child(KernelInprocess *inprocess, KernelTask *task, const GuestHost *host, int32_t pid, uint64_t flags,
                     KernelInprocessChild *child) {
    const KernelInprocessOps *ops = inprocess->ops;
    int error = ops->process_new(inprocess->context, task, child);
    if (error) return error;
    error = kernel_process_fork_state(task, host, child->process, child->task, child->files, child->kernel_files, flags);
    if (error) {
        ops->process_release(inprocess->context, child);
        return error;
    }
    child->process->pid = child->task->tid = pid;
    return 0;
}

// What a child that never ran holds.
static void discard(KernelInprocess *inprocess, KernelInprocessChild *child) {
    kernel_process_fork_release(child->process, child->files, child->kernel_files);
    guest_vdso_clock_detach(child->process->memory);
    kernel_task_release(child->task);
    inprocess->ops->process_release(inprocess->context, child);
}

// Starts the child's first thread once the process is listed: the thread waits for the process's
// locks, held here, until the host listed it. The host thread's identity, or a negative errno with
// the child out of the set again.
static int64_t start(KernelInprocess *inprocess, KernelInprocessChild *child, int at_program) {
    kernel_process_set_add(&inprocess->set, child->process);
    KernelTask holder = {.process = child->process};
    kernel_lock_acquire(&holder, KSYS_LOCK_ALL);
    int64_t thread = inprocess->ops->thread_start(inprocess->context, child, at_program);
    kernel_lock_release(&holder);
    if (thread < 0) kernel_process_set_remove(&inprocess->set, child->process);
    return thread;
}

int64_t kernel_inprocess_fork(KernelInprocess *inprocess, KernelTask *task, const GuestHost *host,
                              const KernelCloneArgs *request, int32_t pid) {
    const KernelInprocessOps *ops = inprocess->ops;
    KernelInprocessChild child = {0};
    int error = new_child(inprocess, task, host, pid, request->flags, &child);
    if (error) return error;
    MmSpace from = ops->space(inprocess->context, task->process), to = ops->space(inprocess->context, child.process);
    error = mm_fork_copy(&to, &from);
    if (!error && ops->space_forked) ops->space_forked(inprocess->context, &child, task->process);
    // CLONE_CHILD_SETTID: in the child's memory, which a host fork's child writes itself
    // (kernel_clone_task).
    if (!error && (request->flags & KERNEL_CLONE_CHILD_SETTID))
        guest_copy_out(child.process->memory, request->child_tid, &pid, sizeof(pid));
    if (!error) error = ops->thread_fork(inprocess->context, task, &child, request);
    int64_t thread = error ? error : start(inprocess, &child, 0);
    if (thread < 0) {
        discard(inprocess, &child);
        return thread;
    }
    return inprocess->host;
}

int64_t kernel_inprocess_exec(KernelInprocess *inprocess, KernelTask *task, const GuestHost *host,
                              const KernelExec *exec, void *program) {
    const KernelInprocessOps *ops = inprocess->ops;
    KernelInprocessChild child = {0};
    int error = new_child(inprocess, task, host, task->process->pid, 0, &child);
    if (error) return error;
    // Past the point of no return: the new program replaces the vfork child's.
    KernelItimerState real; // which execve keeps
    kernel_timers_export_real(task->process, &real);
    kernel_cpu_carry(child.process, task->process); // what the vfork child used is the program's
    kernel_ptrace_take_over(child.task, task); // its execve, which the event carries on
    kernel_process_exec(child.task, exec);
    kernel_ptrace_program_started(child.task);
    guest_fd_close_on_exec(child.files);
    kernel_signal_on_exec(child.task);
    kernel_timers_import_real(child.process, &real);
    KernelTask *caller = kernel_current;
    kernel_current = child.task; // the credentials and AT_SECURE the program is shown
    error = ops->load(inprocess->context, &child, program);
    kernel_current = caller;
    int64_t thread = error ? error : start(inprocess, &child, 1);
    if (thread >= 0) return inprocess->host;
    // It ends as Linux's execve ends it then.
    kernel_vfork_exit(task, SIGSEGV_);
    discard(inprocess, &child);
    return 0;
}

void kernel_inprocess_end(KernelInprocess *inprocess, KernelInprocessChild *child, int exit_code) {
    KernelProcess *process = child->process;
    int32_t status = kernel_process_ending(process);
    if (status < 0) status = (exit_code & 0xff) << 8;
    kernel_process_set_remove(&inprocess->set, process);
    KernelTask holder = {.process = process};
    KernelTask *caller = kernel_current;
    kernel_current = &holder;
    kernel_lock_acquire(&holder, KSYS_LOCK_ALL);
    // A host whose own lock is the process's (KERNEL_LOCKS_HOST: macOS, one for the host process)
    // takes it here: the dispatcher's classes take none there. Nothing in the other modes.
    kernel_lock_host(&holder);
    KernelProcessTable *table = kernel_process_table(process);
    if (table) kernel_ptable_begin_exit(table, process->pid);
    kernel_process_fork_release(process, child->files, child->kernel_files); // its descriptors first
    kernel_process_exit(process, status);
    kernel_lock_release(&holder);
    // Its timers go with its memory: what drives them stopped (the timer thread ended, or the time
    // queue's entry left the scheduler).
    kernel_timers_end(process, NULL);
    kernel_current = caller;
    guest_vdso_clock_detach(process->memory);
    kernel_task_release(child->task);
    inprocess->ops->process_release(inprocess->context, child);
}
