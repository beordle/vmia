#include "sys_process.h"
#include "errno_map.h"
#include "instance.h"
#include "signal.h"
#include "sys_signal.h"
#include "waiter.h"

#include <stdlib.h>

enum { LINUX_SIGCHLD = 17, LINUX_P_ALL = 0, LINUX_P_PID = 1, LINUX_P_PGID = 2, RUSAGE_WORDS = 18 };

KernelProcessTable *kernel_process_table(const KernelProcess *process) {
    return process && process->instance ? process->instance->processes : NULL;
}

int kernel_process_start(KernelTask *task, int64_t host, int64_t host_thread, const KernelExec *program) {
    KernelProcess *process = task->process;
    KernelProcessTable *table = kernel_process_table(process);
    if (!table) return -LINUX_ENOSYS;
    int32_t pid = kernel_ptable_add_process(table, 0, 0, LINUX_SIGCHLD, host, host_thread, NULL);
    if (pid < 0) return pid;
    process->pid = task->tid = table->self = pid;
    if (program) kernel_process_show(process, program);
    return 0;
}

void kernel_process_show(KernelProcess *process, const KernelExec *program) {
    KernelProcessTable *table = kernel_process_table(process);
    if (table && process->pid > 0)
        kernel_ptable_set_program(table, process->pid, program->path, program->program, program->argc, program->argv);
}

void kernel_process_forked(KernelTask *task, int32_t pid, int64_t host, int64_t host_thread) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return;
    task->process->pid = task->tid = table->self = pid;
    kernel_ptable_set_host(table, pid, host, host_thread);
}

// ---- clone --------------------------------------------------------------------------------------

static void store_tid(const GuestMemory *memory, uint64_t address, int32_t tid) {
    __atomic_store_n((uint32_t *)guest_memory_data(memory, address), (uint32_t)tid, __ATOMIC_RELEASE);
}

int64_t kernel_clone_task(KernelTask *task, const KernelCloneArgs *request, int kind,
                          int64_t (*create)(KernelTask *task, int kind, const uint64_t args[6], void *context),
                          void *context) {
    KernelProcess *process = task->process;
    KernelProcessTable *table = kernel_process_table(process);
    const GuestMemory *memory = process->memory;
    uint64_t flags = request->flags;
    int thread = kind == KERNEL_TASK_THREAD;
    int32_t id = thread ? kernel_ptable_add_thread(table, process->pid, 0)
                        : kernel_ptable_add_process(table, 0, process->pid, (int)(flags & KERNEL_CSIGNAL), 0, 0, NULL);
    if (id < 0) return id;
    const uint64_t args[6] = {flags, request->stack, request->parent_tid, request->child_tid, request->tls,
                              (uint64_t)id};
    int64_t made = create(task, kind, args, context);
    if (made < 0) {
        if (thread) kernel_ptable_remove_thread(table, id);
        else kernel_ptable_discard(table, id);
        return made;
    }
    if (!thread && made == 0 && !(flags & KERNEL_CLONE_VM)) {
        // The fork child, which kernel_process_forked made `id` already.
        if (flags & KERNEL_CLONE_CHILD_SETTID) store_tid(memory, request->child_tid, task->tid);
        return 0;
    }
    if (thread) {
        kernel_ptable_set_host(table, id, 0, made);
    } else if (flags & KERNEL_CLONE_VM) {
        // A vfork child, which runs on this thread in this host process until it calls execve or
        // exits (core/vfork.h): signals for it reach this thread meanwhile.
        KernelPidRecord self;
        if (!kernel_ptable_get(table, task->tid, &self)) kernel_ptable_set_host(table, id, self.host, self.host_thread);
        process->pid = task->tid = id;
    } else {
        kernel_ptable_set_host(table, id, made, 0); // its first thread tells its own (kernel_process_forked)
    }
    if (flags & KERNEL_CLONE_PARENT_SETTID) store_tid(memory, request->parent_tid, id);
    if ((flags & KERNEL_CLONE_CHILD_SETTID) && (thread || (flags & KERNEL_CLONE_VM)))
        store_tid(memory, request->child_tid, id);
    return thread || !(flags & KERNEL_CLONE_VM) ? id : 0;
}

// ---- execve and exit ----------------------------------------------------------------------------

int kernel_exec_end_threads(KernelTask *task) {
    // A thread may not see a kick that comes before its host call starts to sleep: the ones left
    // are interrupted again after this long.
    enum { KICK_AGAIN_NS = 10 * 1000 * 1000 };
    KernelProcess *process = task->process;
    if (task->exiting) return -LINUX_EINTR;
    if (process->tasks == task && !task->next_task) return 0;
    KernelThreadBlocker ended;
    kernel_blocker_init(&ended);
    process->threads_ended = &ended;
    kernel_signal_end_others(task);
    while (!task->exiting && (process->tasks != task || task->next_task)) {
        // Reset under the list's locks: a thread that leaves after this wakes the wait below.
        kernel_blocker_reset(&ended);
        kernel_block_begin(task);
        int woken = kernel_blocker_wait_until(&ended, kernel_clock_monotonic_ns() + KICK_AGAIN_NS);
        kernel_block_end(task);
        if (woken == -LINUX_ETIMEDOUT && !task->exiting) kernel_signal_end_others(task);
    }
    process->threads_ended = NULL;
    kernel_blocker_destroy(&ended);
    return task->exiting ? -LINUX_EINTR : 0;
}

void kernel_process_exec(KernelTask *task, const KernelExec *program) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return;
    kernel_ptable_exec(table, task->process->pid, task->tid, program->path);
    kernel_process_show(task->process, program);
    task->tid = task->process->pid;
}

void kernel_task_exit(KernelTask *task) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table && task->tid != task->process->pid) kernel_ptable_remove_thread(table, task->tid);
}

void kernel_process_exit(KernelProcess *process, int32_t status) {
    KernelProcessTable *table = kernel_process_table(process);
    if (table) kernel_ptable_exit(table, process->pid, status);
}

void kernel_process_sigchld_changed(KernelProcess *process) {
    KernelProcessTable *table = kernel_process_table(process);
    if (!table) return;
    const LinuxSigAction *action = kernel_signal_action(process, LINUX_SIGCHLD);
    kernel_ptable_flag(table, process->pid, KERNEL_PID_NOCLDWAIT,
                       action->handler == KERNEL_SIG_IGN || (action->flags & LINUX_SA_NOCLDWAIT));
}

// ---- Identity -----------------------------------------------------------------------------------

int64_t kernel_getpid(KernelTask *task) { return task->process->pid; }
int64_t kernel_gettid(KernelTask *task) { return task->tid; }

int64_t kernel_getppid(KernelTask *task) {
    int32_t parent = kernel_ptable_parent(kernel_process_table(task->process), task->process->pid);
    return parent < 0 ? 0 : parent;
}

int64_t kernel_child_subreaper(KernelTask *task, int set, uint64_t argument) {
    KernelProcess *process = task->process;
    int was = kernel_ptable_flag(kernel_process_table(process), process->pid, KERNEL_PID_SUBREAPER,
                                 set ? argument != 0 : -1);
    if (was < 0 || set) return was < 0 ? was : 0;
    int32_t value = was;
    return guest_copy_out(process->memory, argument, &value, sizeof(value)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_job_control(KernelTask *task, enum GuestJobOperation operation, int32_t pid, int32_t pgid) {
    int32_t value;
    int error = kernel_ptable_job(kernel_process_table(task->process), task->process->pid, operation, pid, 0, pgid,
                                  &value);
    return error ? error : value;
}

int32_t kernel_pid_of_host(int64_t host) {
    KernelProcessTable *table = kernel_current ? kernel_process_table(kernel_current->process) : NULL;
    return table ? kernel_ptable_pid_of_host(table, host) : (int32_t)host;
}

int32_t kernel_current_pid(void) { return kernel_current ? kernel_current->process->pid : 0; }

// ---- wait4 and waitid ---------------------------------------------------------------------------

// struct rusage: the CPU times as two timevals, and fourteen counters this kernel leaves at 0.
static int put_usage(const GuestMemory *memory, uint64_t address, const KernelWaitResult *got) {
    int64_t usage[RUSAGE_WORDS] = {
        (int64_t)(got->user_ns / 1000000000), (int64_t)(got->user_ns % 1000000000 / 1000),
        (int64_t)(got->system_ns / 1000000000), (int64_t)(got->system_ns % 1000000000 / 1000),
    };
    return guest_copy_out(memory, address, usage, sizeof(usage)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_wait4(KernelTask *task, const uint64_t args[6]) {
    KernelProcess *process = task->process;
    int32_t pid = (int32_t)args[0];
    int options = (int)args[2];
    if (options & ~(KERNEL_WNOHANG | KERNEL_WUNTRACED | KERNEL_WCONTINUED | KERNEL_WNOTHREAD | KERNEL_WCLONE |
                    KERNEL_WALL))
        return -LINUX_EINVAL;
    if (pid == INT32_MIN) return -LINUX_ESRCH;
    KernelWaitResult got;
    int32_t found = kernel_ptable_wait(kernel_process_table(process), task, process->pid, pid,
                                       options | KERNEL_WEXITED, &got);
    if (found <= 0) return found;
    if (args[1] && guest_copy_out(process->memory, args[1], &got.status, sizeof(got.status))) return -LINUX_EFAULT;
    if (args[3] && put_usage(process->memory, args[3], &got)) return -LINUX_EFAULT;
    return found;
}

int64_t kernel_waitid(KernelTask *task, const uint64_t args[6]) {
    KernelProcess *process = task->process;
    int32_t id = (int32_t)args[1];
    int options = (int)args[3];
    if (options & ~(KERNEL_WNOHANG | KERNEL_WNOWAIT | KERNEL_WEXITED | KERNEL_WUNTRACED | KERNEL_WCONTINUED |
                    KERNEL_WNOTHREAD | KERNEL_WCLONE | KERNEL_WALL))
        return -LINUX_EINVAL;
    if (!(options & (KERNEL_WEXITED | KERNEL_WUNTRACED | KERNEL_WCONTINUED))) return -LINUX_EINVAL;
    int32_t pid;
    switch (args[0]) {
    case LINUX_P_ALL: pid = -1; break;
    case LINUX_P_PID:
        if (id <= 0) return -LINUX_EINVAL;
        pid = id;
        break;
    case LINUX_P_PGID:
        if (id < 0) return -LINUX_EINVAL;
        pid = -id; // 0: the caller's group, as wait4's 0
        break;
    default: return -LINUX_EINVAL; // P_PIDFD: there are no pidfds
    }
    KernelWaitResult got = {0};
    int32_t found = kernel_ptable_wait(kernel_process_table(process), task, process->pid, pid, options, &got);
    if (found < 0) return found;
    if (args[2]) {
        // Without a child ready (WNOHANG), si_signo and si_pid read 0.
        LinuxSignalfdSiginfo info = {0};
        if (found)
            info = (LinuxSignalfdSiginfo){.ssi_signo = LINUX_SIGCHLD, .ssi_code = got.code, .ssi_pid = (uint32_t)got.pid,
                                          .ssi_uid = (uint32_t)got.uid, .ssi_status = got.value,
                                          .ssi_utime = got.user_ns / 10000000, .ssi_stime = got.system_ns / 10000000};
        LinuxSigInfo out;
        kernel_siginfo_encode(&info, &out);
        if (guest_copy_out(process->memory, args[2], &out, sizeof(out))) return -LINUX_EFAULT;
    }
    if (args[4] && put_usage(process->memory, args[4], &got)) return -LINUX_EFAULT;
    return 0;
}

// ---- Signals ------------------------------------------------------------------------------------

int64_t kernel_process_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                              const LinuxSignalfdSiginfo *info) {
    KernelProcessTable *table = kernel_process_table(sender->process);
    const HostProc *proc = sender->process->host->proc;
    if (kind == HOST_SIGNAL_THREAD) {
        KernelSignalTarget thread;
        int error = kernel_ptable_thread_target(table, group, target, &thread);
        if (error) return error;
        // Nothing left to signal, or not started yet: as if it had arrived and been dropped.
        if (thread.zombie || !thread.host || !thread.host_thread) return 0;
        return proc->send_signal(sender, kind, (int32_t)thread.host_thread, (int32_t)thread.host, info);
    }
    // One process, or a group or everyone (a table's worth).
    KernelSignalTarget one, *targets = &one;
    int capacity = 1;
    if (target <= 0) {
        if (!(targets = malloc(KERNEL_PID_SLOTS * sizeof(*targets)))) return -LINUX_ENOMEM;
        capacity = KERNEL_PID_SLOTS;
    }
    int count = kernel_ptable_kill_targets(table, sender->process->pid, target, targets, capacity);
    int64_t result = count < 0 ? count : -LINUX_ESRCH;
    int sent = 0;
    for (int index = 0; index < count; ++index) {
        int64_t error = targets[index].zombie || !targets[index].host
                            ? 0
                            : proc->send_signal(sender, kind, (int32_t)targets[index].host, 0, info);
        if (!error) sent = 1;
        else result = error;
    }
    if (targets != &one) free(targets);
    return sent ? 0 : result;
}
