#include "abi/guest_abi.h"
#include "core/task/observe.h"
#include "core/task/policy.h"
#include "core/tty/pty.h"
#include "core/task/sys_process.h"
#include "core/task/ptrace.h"
#include "core/task/timer.h"
#include "core/task/vdso.h"
#include "core/task/sys_cred.h"
#include "core/task/signalfd.h"
#include "core/linux_errno.h"
#include "core/syscall_compat.h"
#include "core/event/futex.h"
#include "core/instance/instance.h"
#include "core/task/signal.h"
#include "abi/guest_abi.h"
#include "core/task/sys_signal.h"
#include "core/personality.h"
#include "core/task/vfork.h"
#include "core/task/sys_exec.h"
#include "core/task/sys_task.h"
#include "core/fd/sys_file.h"
#include "core/fd/fd_events.h"
#include "core/task/pidfd.h"
#include "core/event/park.h"
#include "core/task/vfork.h"

#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>

enum { LINUX_SIGCHLD = 17, LINUX_P_ALL = 0, LINUX_P_PID = 1, LINUX_P_PGID = 2, LINUX_P_PIDFD = 3, RUSAGE_WORDS = 18 };

KernelProcessTable *kernel_process_table(const KernelProcess *process) {
    return process && process->instance ? process->instance->processes : NULL;
}

void kernel_task_name_after(KernelTask *task, const KernelExec *program) {
    const char *slash = strrchr(program->path, '/');
    kernel_task_set_comm(task, slash ? slash + 1 : program->path);
}

int kernel_process_start(KernelTask *task, int64_t host, int64_t host_thread, const KernelExec *program) {
    KernelProcess *process = task->process;
    KernelProcessTable *table = kernel_process_table(process);
    if (!table) return -LINUX_ENOSYS;
    int32_t pid = kernel_ptable_add_process(table, 0, 0, LINUX_SIGCHLD, host, host_thread, NULL);
    if (pid < 0) return pid;
    process->pid = table->self = pid;
    kernel_task_set_tid(task, pid);
    kernel_cred_start(task);
    if (program) {
        kernel_process_show(process, program);
        kernel_task_name_after(task, program);
    }
    return 0;
}

int32_t kernel_process_reserve_outside(KernelProcessTable *table) {
    return kernel_ptable_add_process(table, 0, 0, LINUX_SIGCHLD, 0, 0, NULL);
}

int32_t kernel_process_admit_outside(KernelProcessTable *table, const void *request, size_t size, char *message,
                                     size_t capacity) {
    ControlExec exec;
    KernelIdentity identity;
    int32_t error = kernel_control_exec_decode(request, size, &exec);
    if (error) {
        snprintf(message, capacity, "the request is not one");
        return error;
    }
    if (exec.user && kernel_identity_parse(exec.user, &identity)) {
        snprintf(message, capacity, "--user %s is not UID or UID:GID", exec.user);
        error = -LINUX_EINVAL;
    }
    kernel_control_exec_free(&exec);
    if (error) return error;
    int32_t pid = kernel_process_reserve_outside(table);
    if (pid < 0) snprintf(message, capacity, "the instance has no room for another process");
    return pid;
}

int kernel_process_enter_outside(KernelTask *task, KernelFiles *files, const ControlExec *exec, KernelExec *program,
                                 char *message, size_t capacity) {
    KernelIdentity identity;
    KernelCredentials cred = *kernel_cred_initial();
    if (exec->user && !kernel_identity_parse(exec->user, &identity)) cred = kernel_cred_make(identity.uid, identity.gid);
    kernel_cred_establish(task, &cred);
    KernelTask *was = kernel_current;
    kernel_current = task; // the credentials that look up the directory and open the program
    const char *cwd = exec->cwd ? exec->cwd : "/";
    int error = kernel_files_chdir(files, cwd);
    if (error) {
        snprintf(message, capacity, "-w %s", cwd);
    } else if ((error = kernel_exec_search(files, exec->argv[0], exec->argc, (char *const *)exec->argv, exec->envc,
                                         (char *const *)exec->env, program))) {
        snprintf(message, capacity, "cannot run %s", exec->argv[0]);
    }
    kernel_current = was;
    return error;
}

void kernel_process_show(KernelProcess *process, const KernelExec *program) {
    KernelProcessTable *table = kernel_process_table(process);
    if (table && process->pid > 0)
        kernel_ptable_set_program(table, process->pid, program->path, program->program, program->argc, program->argv, NULL);
}

void kernel_process_sync_nofile(KernelProcess *process, GuestFdTable *table) {
    KernelProcessTable *processes = kernel_process_table(process);
    uint64_t limit[2];
    if (!processes || !table || kernel_ptable_process_nofile(processes, process->pid, limit)) return;
    guest_fd_set_limit(table, limit[0] > (uint64_t)GUEST_FD_LIMIT ? GUEST_FD_LIMIT : (int)limit[0]);
}

void kernel_process_take_nofile(KernelProcess *process, GuestFdTable *table) {
    KernelProcessTable *processes = kernel_process_table(process);
    uint64_t limit[2];
    if (!processes || !table || !kernel_ptable_take_nofile_change(processes, process->pid, limit)) return;
    guest_fd_set_limit(table, limit[0] > (uint64_t)GUEST_FD_LIMIT ? GUEST_FD_LIMIT : (int)limit[0]);
}

void kernel_process_forked(KernelTask *task, int32_t pid, int64_t host, int64_t host_thread) {
    kernel_cpu_forked(task->process);
    kernel_ptrace_forked(task);
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return;
    task->process->pid = table->self = pid;
    kernel_task_set_tid(task, pid);
    kernel_ptable_set_host(table, pid, host, host_thread);
    kernel_cred_adopt(task);
}

// ---- clone --------------------------------------------------------------------------------------

static void store_tid(const GuestMemory *memory, uint64_t address, int32_t tid) {
    // Not a word that a futex waits on (it may lie across two pieces), or memory not the process's
    // own yet that there is no memory to copy (which guest_memory_write does not survive).
    if ((address & 3) || guest_memory_own(memory, address, sizeof tid)) {
        guest_memory_write(memory, address, &tid, sizeof tid);
        return;
    }
    __atomic_store_n((uint32_t *)guest_memory_data(memory, address), (uint32_t)tid, __ATOMIC_RELEASE);
}

// CLONE_PIDFD: a pidfd of the child `id` in `files`, before the child exists, so that a clone that
// cannot have one fails; the child does not keep it (KERNEL_PIDFD_CLONING). The descriptor, or a
// negative errno.
static int clone_pidfd(KernelProcess *process, KernelProcessTable *table, GuestFdTable *files, int32_t id, int thread) {
    KernelPidRecord child;
    GuestFdResource resource;
    int error = kernel_ptable_get(table, id, &child);
    unsigned flags = KERNEL_PIDFD_CLONING | (thread ? KERNEL_PIDFD_THREAD : 0);
    if (!error) error = kernel_pidfd_create(process->instance, id, child.identity, flags, &resource);
    return error ? error : guest_fd_add(files, resource, GUEST_FD_CLOEXEC);
}

int64_t kernel_clone_task(KernelTask *task, GuestFdTable *files, const KernelCloneArgs *request, int kind,
                          int64_t (*create)(KernelTask *task, int kind, const uint64_t args[6], void *context),
                          void *context) {
    KernelProcess *process = task->process;
    KernelProcessTable *table = kernel_process_table(process);
    const GuestMemory *memory = process->memory;
    uint64_t flags = request->flags;
    int thread = kind == KERNEL_TASK_THREAD;
    unsigned child_options = 0;
    if (flags & KERNEL_CLONE_CLEAR_SIGHAND) child_options |= KERNEL_CHILD_CLEAR_SIGHAND;
    if (flags & KERNEL_CLONE_PARENT) child_options |= KERNEL_CHILD_INHERIT_PARENT;
    int32_t id = thread ? kernel_ptable_add_thread(table, process->pid, task->tid, 0)
                        : kernel_ptable_add_child(table, 0, task->tid, (int)(flags & KERNEL_CSIGNAL), 0, child_options);
    if (id < 0) return id;
    // Traced from its start when the caller's tracer asks for the event (Linux's ptrace_init_task),
    // which the caller stops with once the child is made.
    int32_t parent_tid = task->tid;
    int event = kernel_ptrace_clone_event(thread ? flags & ~(uint64_t)KERNEL_CSIGNAL : flags);
    if (!kernel_ptrace_inherit(task, id, event)) event = 0;
    // The child's credentials are the calling thread's, which may differ from its process's.
    int error = kernel_ptable_establish_cred(table, id, kernel_task_cred(task));
    // So is a thread's scheduling (a process's came with it, from this thread).
    if (!error && thread) error = kernel_ptable_inherit_thread(table, id, task->tid);
    if (!error && (flags & KERNEL_CLONE_NEWUSER)) {
        KernelCredentials child;
        error = kernel_ptable_new_user_namespace(table, id, &child);
    }
    if (!error && (flags & KERNEL_CLONE_NEWPID)) error = kernel_ptable_new_pid_namespace(table, id, process->pid);
    int pidfd = -1;
    if (!error && (flags & KERNEL_CLONE_PIDFD)) {
        pidfd = clone_pidfd(process, table, files, id, thread);
        if (pidfd < 0) error = pidfd;
        // A thread shares the memory: it finds the word written as it starts, as Linux's
        // copy_process writes it before the child runs.
        else if (thread) store_tid(memory, request->pidfd, pidfd);
    }
    const uint64_t args[6] = {flags, request->stack, request->parent_tid, request->child_tid, request->tls,
                              (uint64_t)id};
    int64_t made = error ? error : create(task, kind, args, context);
    if (made < 0) {
        if (pidfd >= 0) guest_fd_close(files, pidfd);
        if (thread) kernel_ptable_remove_thread(table, id);
        else kernel_ptable_discard(table, id);
        return made;
    }
    if (!thread && made == 0 && !(flags & KERNEL_CLONE_VM)) {
        // The fork child, which kernel_process_forked made `id` already. Its copy of the pidfd
        // closed as it learned of the fork (KERNEL_PIDFD_CLONING).
        if (flags & KERNEL_CLONE_CHILD_SETTID) store_tid(memory, request->child_tid, (int32_t)kernel_gettid(task));
        return 0;
    }
    if (pidfd >= 0) {
        kernel_pidfd_cloned(guest_fd_get(files, pidfd));
        // A vfork child runs now, with a copy of the table unless CLONE_FILES shares it.
        KernelVforkChild *child = (flags & KERNEL_CLONE_VM) ? kernel_vfork_child(task->process) : NULL;
        if (child && child->kernel_files.table != files) guest_fd_close(child->kernel_files.table, pidfd);
        // The parent's word, written once the child's memory is its own, as Linux writes it: a fork
        // child finds the word as it was (kernel_clone_guest checked that it can be written).
        if (!thread) store_tid(memory, request->pidfd, pidfd);
    }
    int32_t visible = kernel_ptable_pid_visible(table, process->pid, id);
    if (thread) {
        kernel_ptable_set_host(table, id, 0, made);
    } else if (flags & KERNEL_CLONE_VM) {
        // A vfork child, which runs on this thread in this host process until it calls execve or
        // exits (core/task/vfork.h), as a process of its own, which the task moved to: this host
        // process is its host, whose relay takes what is sent to it (kernel_signal_receive).
        KernelPidRecord self;
        if (!kernel_ptable_get(table, task->tid, &self)) kernel_ptable_set_host(table, id, self.host, self.host_thread);
        task->process->pid = id;
        kernel_task_set_tid(task, id);
    } else {
        kernel_ptable_set_host(table, id, made, 0); // its first thread tells its own (kernel_process_forked)
    }
    // A vfork's stop is made now: the thread runs the child first, and the tracer sees the parent
    // stopped meanwhile, as Linux's does.
    if (event) kernel_ptrace_cloned(task, parent_tid, id, event, (flags & KERNEL_CLONE_VM) && !thread);
    if (flags & KERNEL_CLONE_PARENT_SETTID) store_tid(memory, request->parent_tid, visible);
    if ((flags & KERNEL_CLONE_CHILD_SETTID) && (thread || (flags & KERNEL_CLONE_VM)))
        store_tid(memory, request->child_tid, visible);
    return thread || !(flags & KERNEL_CLONE_VM) ? visible : 0;
}

// ---- execve and exit ----------------------------------------------------------------------------

// The program a parked execve prepared (kernel_park_keep's tag).
static const char prepared_tag = 0;

static void release_prepared(void *kept) {
    kernel_program_release(kept);
    free(kept);
}

int kernel_exec_end_threads(KernelTask *task, KernelProgram *program) {
    int result = kernel_signal_stop_others(task, KERNEL_STOP_END);
    if (result != KERNEL_PARK) return result;
    // Without the memory to keep it, the run again prepares the program again: A changed nothing.
    KernelProgram *kept = malloc(sizeof(*kept));
    if (kept) {
        *kept = *program;
        kernel_park_keep(task, kept, release_prepared, &prepared_tag); // releases it if it cannot
    } else {
        kernel_program_release(program);
    }
    *program = (KernelProgram){0};
    return KERNEL_PARK;
}

int kernel_exec_prepared(KernelTask *task, KernelProgram *program) {
    KernelProgram *kept = kernel_park_again(task) ? kernel_park_reclaim(task, &prepared_tag) : NULL;
    if (!kept) return 0;
    *program = *kept;
    free(kept);
    return 1;
}

static void robust_exit(KernelTask *task);

// The credentials the new program runs with (kernel_cred_on_exec), from the set-ID bits and the
// capabilities of the file that runs.
static void exec_credentials(KernelTask *task, const KernelExec *program) {
    KernelStat file = {0};
    if (program->file && kernel_file_stat(program->file, &file)) file = (KernelStat){0};
    kernel_cred_on_exec(task, &file, program->nosuid, program->has_caps ? &program->caps : NULL);
}

void kernel_process_exec(KernelTask *task, const KernelExec *program) {
    if (task->record.log) record_step(task, REC_EXEC, 0);
    kernel_perf_exec(task); // enable_on_exec (core/perf/perf.h)
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) {
        exec_credentials(task, program);
        kernel_task_name_after(task, program);
        return;
    }
    robust_exit(task); // in the old program's memory, still there
    int32_t former = task->tid;
    kernel_ptable_exec(table, task->process->pid, task->tid, program->path);
    kernel_process_show(task->process, program);
    kernel_task_set_tid(task, task->process->pid);
    kernel_ptrace_exec(task, former);
    exec_credentials(task, program);
    kernel_task_name_after(task, program);
}

// A thread or a process ended: its pidfds are readable now, in every process of the instance
// (core/task/pidfd.h).
static void tell_pidfds(Instance *instance) {
    if (instance->wake && instance->task_exits) kernel_wake_notify(instance->wake, instance->task_exits, GUEST_EVENT_IN);
}

void kernel_task_exit(KernelTask *task) {
    if (task->personality_thread && task->process->personality) task->process->personality->thread_exit(task);
    if (task->record.log) record_end(task);
    kernel_perf_task_exit(task); // the thread's last share of its counters, and its events' end
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table) return;
    robust_exit(task);
    kernel_binder_thread_gone(task->process->instance, task->process->pid, task->tid);
    kernel_observe_unbind(task);
    kernel_ptable_remove_thread_status(table, task->tid, task->exit_code);
    tell_pidfds(task->process->instance);
}

void kernel_process_exit(KernelProcess *process, int32_t status) {
    kernel_timers_release(process);
    KernelProcessTable *table = kernel_process_table(process);
    if (table) {
        // What it used, for its parent (RUSAGE_CHILDREN, wait4, SIGCHLD), before it is waitable.
        KernelCpuTime used;
        if (!kernel_process_cpu(process, &used)) kernel_ptable_exit_usage(table, process->pid, used.user_ns, used.system_ns);
        kernel_instance_file_locks_reap(process->instance, process->pid);
        kernel_sysv_process_exit(process->instance, process->pid);
        kernel_binder_process_gone(process->instance, process->pid);
        kernel_ptable_exit(table, process->pid, status);
        tell_pidfds(process->instance);
    }
}

void kernel_task_sleeping(KernelTask *task, int sleeping) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table || task->tid <= 0) return;
    if (task->sleep_tid != task->tid) { // a new tid, or none looked for yet
        task->sleep_tid = task->tid;
        task->sleep_slot = 0;
    }
    KernelPidSleepCall call = {.number = -1}, *published = NULL;
    if (sleeping && task->call) {
        // As Linux's collect_syscall: the number the call was (orig_ax), the rest as the registers
        // are now, which after a signal's frame are the handler's.
        call.number = (int64_t)task->call->number;
        for (int i = 0; i < 6; ++i) call.args[i] = task->call->args[i];
        const GuestAbi *abi = task->process->abi;
        const GuestContext *regs = task->call->regs;
        if (abi && regs) {
            if (abi->syscall_arguments) abi->syscall_arguments(regs, call.args);
            call.sp = abi->stack_pointer(regs);
            call.pc = task->call_pc ? task->call_pc : abi->program_counter(regs);
        }
        published = &call;
    } else if (sleeping && task->regs && task->process->abi) {
        // Outside a call (a stop at a safe point): Linux's "-1 SP PC", of where the guest was.
        call.sp = task->process->abi->stack_pointer(task->regs);
        call.pc = task->process->abi->program_counter(task->regs);
        published = &call;
    }
    kernel_ptable_set_sleeping(table, task->tid, &task->sleep_slot, sleeping, published);
}

void kernel_process_sigchld_changed(KernelProcess *process) {
    KernelProcessTable *table = kernel_process_table(process);
    if (!table) return;
    const LinuxSigAction *action = kernel_signal_action(process, LINUX_SIGCHLD);
    unsigned policy = 0;
    if (action->handler == KERNEL_SIG_IGN) policy |= KERNEL_SIGCHLD_IGNORE;
    if (action->flags & LINUX_SA_NOCLDWAIT) policy |= KERNEL_SIGCHLD_AUTOREAP;
    if (action->flags & LINUX_SA_NOCLDSTOP) policy |= KERNEL_SIGCHLD_NOSTOP;
    kernel_ptable_sigchld(table, process->pid, policy);
}

// ---- Identity -----------------------------------------------------------------------------------

int64_t kernel_getpid(KernelTask *task) {
    return kernel_ptable_pid_visible(kernel_process_table(task->process), task->process->pid, task->process->pid);
}

int64_t kernel_gettid(KernelTask *task) {
    return kernel_ptable_pid_visible(kernel_process_table(task->process), task->process->pid, task->tid);
}

int64_t kernel_getppid(KernelTask *task) {
    KernelProcessTable *table = kernel_process_table(task->process);
    int32_t parent = kernel_ptable_parent(table, task->process->pid);
    return parent <= 0 ? 0 : kernel_ptable_pid_visible(table, task->process->pid, parent);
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
    KernelProcessTable *table = kernel_process_table(task->process);
    int32_t caller = task->process->pid;
    if (pid > 0 && !(pid = kernel_ptable_pid_resolve(table, caller, pid))) return -LINUX_ESRCH;
    if (operation == JOB_SET_GROUP && pgid > 0) {
        int32_t group = kernel_ptable_group_resolve(table, caller, pgid);
        if (!group) group = kernel_ptable_pid_resolve(table, caller, pgid);
        if (!group) return -LINUX_EPERM;
        pgid = group;
    }
    int32_t value;
    int error = kernel_ptable_job(table, caller, operation, pid, 0, pgid, &value);
    if (error) return error;
    return kernel_ptable_group_visible(table, caller, value, operation == JOB_GET_SESSION || operation == JOB_SET_SESSION);
}

int32_t kernel_pid_of_host(int64_t host) {
    KernelProcessTable *table = kernel_current ? kernel_process_table(kernel_current->process) : NULL;
    return table ? kernel_ptable_pid_of_host(table, host) : (int32_t)host;
}

int32_t kernel_current_pid(void) { return kernel_current ? kernel_current->process->pid : 0; }

// ---- wait4 and waitid ---------------------------------------------------------------------------

// struct rusage: the CPU times as two timevals, and fourteen counters this kernel leaves at 0.
static void usage_timevals(int64_t dest[4], uint64_t user_ns, uint64_t system_ns) {
    dest[0] = (int64_t)(user_ns / 1000000000);
    dest[1] = (int64_t)(user_ns % 1000000000 / 1000);
    dest[2] = (int64_t)(system_ns / 1000000000);
    dest[3] = (int64_t)(system_ns % 1000000000 / 1000);
}

void kernel_children_usage(KernelProcess *process, int64_t timevals[4]) {
    uint64_t user = 0, system = 0;
    KernelProcessTable *table = kernel_process_table(process);
    if (table) kernel_ptable_children_cpu(table, process->pid, &user, &system);
    usage_timevals(timevals, user, system);
}

static int put_usage(const GuestMemory *memory, uint64_t address, const KernelWaitResult *got) {
    int64_t usage[RUSAGE_WORDS] = {0};
    usage_timevals(usage, got->user_ns, got->system_ns);
    return guest_copy_out(memory, address, usage, sizeof(usage)) ? -LINUX_EFAULT : 0;
}

int64_t kernel_wait4_output(const GuestMemory *memory, uint64_t status, uint64_t usage, const KernelWaitResult *got) {
    if (status && guest_copy_out(memory, status, &got->status, sizeof(got->status))) return -LINUX_EFAULT;
    if (usage && put_usage(memory, usage, got)) return -LINUX_EFAULT;
    return got->pid;
}

int64_t kernel_waitid_output(const GuestMemory *memory, uint64_t address, uint64_t usage, const KernelWaitResult *got) {
    if (got && usage && put_usage(memory, usage, got)) return -LINUX_EFAULT;
    if (address) {
        LinuxSignalfdSiginfo info = {0};
        if (got)
            info = (LinuxSignalfdSiginfo){.ssi_signo = LINUX_SIGCHLD, .ssi_code = got->code, .ssi_pid = (uint32_t)got->pid,
                                          .ssi_uid = (uint32_t)got->uid, .ssi_status = got->value,
                                          .ssi_utime = got->user_ns / 10000000, .ssi_stime = got->system_ns / 10000000};
        LinuxSigInfo out;
        kernel_siginfo_encode(&info, &out);
        if (guest_copy_out(memory, address, &out, sizeof(out))) return -LINUX_EFAULT;
    }
    return 0;
}

int kernel_waitid_selector(uint64_t type, int32_t id, KernelWaitSelector *selector) {
    switch (type) {
    case LINUX_P_ALL: *selector = (KernelWaitSelector){KERNEL_WAIT_ANY, 0}; return 0;
    case LINUX_P_PID:
        if (id <= 0) return -LINUX_EINVAL;
        *selector = (KernelWaitSelector){KERNEL_WAIT_PID, id};
        return 0;
    case LINUX_P_PGID:
        if (id < 0) return -LINUX_EINVAL;
        *selector = (KernelWaitSelector){KERNEL_WAIT_PGID, id};
        return 0;
    default: return -LINUX_EINVAL;
    }
}

// A wait found a child: the signal its change sent this process is pending before the wait
// returns, as on Linux. It went to the table before the child became waitable (deliver).
static int32_t waited(KernelTask *task, KernelProcessTable *table, int32_t found) {
    if (found > 0) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        kernel_signal_receive(table, task->process);
    }
    return found;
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
    int32_t caller = options & KERNEL_WNOTHREAD ? task->tid : process->pid;
    KernelProcessTable *table = kernel_process_table(process);
    // A wait for a child parks (core/event/park.h): it has changed nothing until it finds one.
    int was_open = kernel_park_open(task);
    int32_t found = waited(task, table,
                           kernel_ptable_wait(table, task, caller, kernel_wait4_selector(pid), options | KERNEL_WEXITED, &got));
    kernel_park_close(task, was_open);
    return found <= 0 ? found : kernel_wait4_output(process->memory, args[1], args[3], &got);
}

// P_PIDFD: the child the pidfd `fd` names, as the caller sees it. A nonblocking pidfd waits as
// WNOHANG does (*nonblock).
static int pidfd_selector(KernelProcess *process, const GuestFdTable *files, int32_t fd, KernelWaitSelector *selector,
                          int *nonblock) {
    if (fd < 0) return -LINUX_EINVAL;
    int32_t pid;
    int error = kernel_pidfd_target(files, fd, &pid, nonblock);
    if (error) return error;
    int32_t visible = pid ? kernel_ptable_pid_visible(kernel_process_table(process), process->pid, pid) : 0;
    if (!visible) return -LINUX_ECHILD; // reaped, or not in the caller's namespace: no child of it
    *selector = (KernelWaitSelector){KERNEL_WAIT_PID, visible};
    return 0;
}

int64_t kernel_waitid(KernelTask *task, const GuestFdTable *files, const uint64_t args[6]) {
    KernelProcess *process = task->process;
    int32_t id = (int32_t)args[1];
    int options = (int)args[3];
    if (options & ~(KERNEL_WNOHANG | KERNEL_WNOWAIT | KERNEL_WEXITED | KERNEL_WUNTRACED | KERNEL_WCONTINUED |
                    KERNEL_WNOTHREAD | KERNEL_WCLONE | KERNEL_WALL))
        return -LINUX_EINVAL;
    if (!(options & (KERNEL_WEXITED | KERNEL_WUNTRACED | KERNEL_WCONTINUED))) return -LINUX_EINVAL;
    KernelWaitSelector selector;
    int nonblock = 0;
    int error = args[0] == LINUX_P_PIDFD ? pidfd_selector(process, files, id, &selector, &nonblock)
                                         : kernel_waitid_selector(args[0], id, &selector);
    if (error) return error;
    KernelWaitResult got;
    int32_t caller = options & KERNEL_WNOTHREAD ? task->tid : process->pid;
    KernelProcessTable *table = kernel_process_table(process);
    int was_open = kernel_park_open(task);
    int32_t found = waited(task, table, kernel_ptable_wait(table, task, caller, selector,
                                                           nonblock ? options | KERNEL_WNOHANG : options, &got));
    kernel_park_close(task, was_open);
    // A nonblocking pidfd's child not ready yet, where the caller did not ask for WNOHANG itself.
    if (!found && nonblock && !(options & KERNEL_WNOHANG)) return -LINUX_EAGAIN;
    return found < 0 ? found : kernel_waitid_output(process->memory, args[2], args[4], found ? &got : NULL);
}

// ---- Signals ------------------------------------------------------------------------------------

// May `sender` signal `target` (kill(2)'s check_kill_permission)? Its own process always.
int kernel_process_may_signal(const KernelTask *sender, int32_t session,
                              const KernelSignalTarget *target, int signal) {
    const KernelPolicy *policy = kernel_policy_of(sender->process);
    int error = policy ? policy->signal(sender->process, target) : 0;
    if (error) return error;
    if (target->tgid == sender->process->pid) return 0;
    return kernel_cred_may_signal(kernel_task_cred(sender), target->uid, target->suid, signal,
                                  session && target->sid == session);
}

// The process at the root of `process`'s vfork chain: the one its host process is.
static KernelProcess *host_root(KernelProcess *process) {
    for (KernelProcess *parent = kernel_vfork_parent(process); parent; parent = kernel_vfork_parent(parent))
        process = parent;
    return process;
}

int64_t kernel_process_queue_signal(KernelProcessTable *table, KernelTask *sender, const KernelSignalTarget *target,
                                    int32_t tid, const LinuxSignalfdSiginfo *info) {
    LinuxSignalfdSiginfo delivery = *info;
    if (sender) delivery.ssi_pid = (uint32_t)kernel_ptable_pid_visible(table, target->tgid, (int32_t)info->ssi_pid);
    int error = kernel_ptable_queue_signal(table, target->tgid, tid, &delivery);
    // A sender that let go of its locks for a sleep (signal-driven I/O sends with the FD locks let
    // go of) leaves it to the relay, whose doorbell rang.
    if (error || !sender || sender->block_depth) return error;
    // One for a process this host process runs is taken at once: Linux makes a signal to oneself
    // pending before kill returns.
    KernelProcess *root = host_root(sender->process);
    KernelPidRecord self;
    if (!kernel_ptable_get(table, root->pid, &self) && self.host == target->host) {
        kernel_lock_acquire(sender, KSYS_LOCK_SIGNAL);
        kernel_signal_receive(table, root);
    }
    return 0;
}

int64_t kernel_process_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                              const LinuxSignalfdSiginfo *info) {
    KernelProcessTable *table = sender->process->instance->processes;
    KernelPidRecord self;
    int32_t session = kernel_ptable_get(table, sender->process->pid, &self) ? 0 : self.sid;
    int signal = (int)info->ssi_signo;
    if (kind == HOST_SIGNAL_THREAD) {
        if (group && !(group = kernel_ptable_pid_resolve(table, sender->process->pid, group))) return -LINUX_ESRCH;
        target = kernel_ptable_pid_resolve(table, sender->process->pid, target);
        if (!target) return -LINUX_ESRCH;
        KernelSignalTarget thread;
        int error = kernel_ptable_thread_target(table, group, target, &thread);
        if (!error) error = kernel_process_may_signal(sender, session, &thread, signal);
        if (error) return error;
        if (!kernel_ptable_init_signal_allowed(table, sender->process->pid, thread.tgid, signal)) return 0;
        // Nothing left to signal, or not started yet: as if it had arrived and been dropped.
        if (thread.zombie || !thread.host) return 0;
        error = (int)kernel_process_queue_signal(table, sender, &thread, thread.id, info);
        // A thread that is gone is dying: Linux's do_send_specific pretends it died after the
        // signal came.
        return error == -LINUX_ESRCH ? 0 : error;
    }
    // One process, or a group or everyone (a table's worth).
    KernelSignalTarget one, *targets = &one;
    int capacity = 1;
    if (target <= 0) {
        if (!(targets = malloc(KERNEL_PID_SLOTS * sizeof(*targets)))) return -LINUX_ENOMEM;
        capacity = KERNEL_PID_SLOTS;
    }
    int count = kernel_ptable_kill_targets(table, sender->process->pid, target, targets, capacity);
    assert(count <= capacity); // it fills at most `capacity` targets
    int64_t result = count < 0 ? count : -LINUX_ESRCH;
    int sent = 0;
    for (int index = 0; index < count; ++index) {
        // A group or everyone: those the sender may not signal are left out, and EPERM only when
        // that is all of them.
        int64_t error = kernel_process_may_signal(sender, session, &targets[index], signal);
        if (!error && !targets[index].zombie && targets[index].host &&
            kernel_ptable_init_signal_allowed(table, sender->process->pid, targets[index].tgid, signal))
            error = kernel_process_queue_signal(table, sender, &targets[index], 0, info);
        // The table still has the process, but it is ending: Linux's kill finds a process until
        // its parent reaps it, and a signal to one that is exiting, or a zombie, succeeds and
        // does nothing.
        if (error == -LINUX_ESRCH) error = 0;
        if (!error) sent = 1;
        else result = error;
    }
    if (targets != &one) free(targets);
    return sent ? 0 : result;
}

int64_t kernel_process_jetsam_kill(KernelTask *caller, int32_t target_pid) {
    if (!caller || !caller->process || !caller->process->instance || target_pid <= 1)
        return -LINUX_ESRCH;
    KernelProcessTable *table = caller->process->instance->processes;
    if (!table) return -LINUX_ESRCH;
    KernelSignalTarget one;
    int count = kernel_ptable_kill_targets(table, 1, target_pid, &one, 1);
    if (count <= 0) return count < 0 ? count : -LINUX_ESRCH;
    if (one.zombie || !one.host) return 0;
    LinuxSignalfdSiginfo info = {.ssi_signo = 9, .ssi_code = LINUX_SI_KERNEL};
    int64_t err = kernel_process_queue_signal(table, NULL, &one, 0, &info);
    return err == -LINUX_ESRCH ? 0 : err;
}

// ---- Futexes whose words hold tids --------------------------------------------------------------

void kernel_process_program_installed(KernelProcess *process, const GuestAbi *abi, GuestAddress vdso) {
    GuestAddress sigreturn = {0}, legacy = {0};
    if (abi->machine == GUEST_AARCH32) {
        sigreturn.value = GUEST_AARCH32_VECTORS_BASE + GUEST_AARCH32_SIGRETURN_OFFSET;
    } else if (vdso.value && abi->machine == GUEST_I386) {
        sigreturn = guest_vdso_ia32_rt_sigreturn(vdso);
        legacy = guest_vdso_ia32_sigreturn(vdso);
    } else if (vdso.value && abi->machine == GUEST_AARCH64) {
        sigreturn = guest_vdso_arm64_sigreturn(vdso);
    }
    process->abi = abi;
    process->vdso_sigreturn = sigreturn.value;
    process->vdso_sigreturn_legacy = legacy.value;
}

// struct robust_list_head: three pointer-wide words (a 32-bit ABI's compat_robust_list_head 12 bytes).
static size_t robust_width(const KernelProcess *process) {
    return process->abi && guest_machine_is_32bit(process->abi->machine) ? 4 : 8;
}

KernelFutexWords *kernel_futex_words(const KernelProcess *process) {
    return kernel_process_table(process) ? process->futex_words : NULL;
}

int64_t kernel_futex_pi_call(KernelTask *task, const uint64_t args[6]) {
    KernelProcess *process = task->process;
    // core/ reads and writes the word itself: futex's class takes no lock (core/syscall_table.c).
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    return kernel_futex_pi(kernel_futex_words(process), task, process->memory, args, (uint32_t)task->tid,
                           kernel_process_table(process));
}

int64_t kernel_set_robust_list(KernelTask *task, uint64_t head, uint64_t size) {
    if (size != 3 * (kernel_compat_call(task) ? 4 : 8)) return -LINUX_EINVAL;
    return kernel_ptable_set_robust_list(kernel_process_table(task->process), task->tid, head);
}

int64_t kernel_get_robust_list(KernelTask *task, int32_t tid, uint64_t head_out, uint64_t size_out) {
    KernelProcess *process = task->process;
    KernelProcessTable *table = kernel_process_table(process);
    KernelPidRecord target;
    if (tid < 0) return -LINUX_ESRCH;
    int error = kernel_ptable_get(table, tid ? tid : task->tid, &target);
    if (error) return error;
    // Another user's threads are not the caller's to look at: ptrace's permission with the
    // caller's real ids (PTRACE_MODE_READ_REALCREDS).
    const KernelCredentials *mine = kernel_task_cred(task);
    const KernelCredentials *theirs = &target.cred;
    if (tid && !kernel_cred_capable(mine, KERNEL_CAP_SYS_PTRACE) &&
        (mine->uid != theirs->uid || mine->uid != theirs->euid || mine->uid != theirs->suid ||
         mine->gid != theirs->gid || mine->gid != theirs->egid || mine->gid != theirs->sgid))
        return -LINUX_EPERM;
    size_t width = kernel_compat_call(task) ? 4 : 8;
    uint64_t size = 3 * width;
    if (guest_copy_out(process->memory, size_out, &size, width) ||
        guest_copy_out(process->memory, head_out, &target.robust_list, width))
        return -LINUX_EFAULT;
    return 0;
}

// The robust list of `task`, which ends or calls execve: walked, and gone.
static void robust_exit(KernelTask *task) {
    KernelProcess *process = task->process;
    KernelFutexWords *words = kernel_futex_words(process);
    KernelPidRecord record;
    if (!words || kernel_ptable_get(kernel_process_table(process), task->tid, &record) || !record.robust_list) return;
    kernel_futex_exit_robust_list(words, process->memory, record.robust_list, (uint32_t)task->tid,
                                  robust_width(process));
    kernel_ptable_set_robust_list(kernel_process_table(process), task->tid, 0);
}

static void robust_list_ends(void *context, int32_t tid, uint64_t head) {
    KernelProcess *process = context;
    kernel_futex_exit_robust_list(process->futex_words, process->memory, head, (uint32_t)tid, robust_width(process));
}

void kernel_process_robust_exit(KernelProcess *process) {
    if (kernel_futex_words(process))
        kernel_ptable_take_robust_lists(kernel_process_table(process), process->pid, 0, robust_list_ends, process);
}

void kernel_process_robust_gone(KernelProcess *process, int64_t host, int64_t keeper) {
    if (!kernel_instance_keeping(process->instance, host, keeper)) return;
    if (kernel_futex_words(process))
        kernel_ptable_take_robust_lists(kernel_process_table(process), 0, host, robust_list_ends, process);
    kernel_instance_kept(process->instance, host, keeper);
}

// ---- Terminals ----------------------------------------------------------------------------------

enum {
    LINUX_SIGINT = 2, LINUX_SIGQUIT = 3, LINUX_SIGTSTP = 20, LINUX_SIGTTIN = 21, LINUX_SIGTTOU = 22,
    LINUX_ISIG = 0x1, LINUX_TOSTOP = 0x100, LINUX_VINTR = 0, LINUX_VQUIT = 1, LINUX_VSUSP = 10,
    TERMIOS_LFLAG = 12, TERMIOS_CC = 17, TERMIOS_SIZE = 36,
};

// The id of the table's terminal that `resource` is, for a process with a table; else 0.
static uint32_t terminal_of(const KernelTask *task, const GuestFdResource *resource, int *master) {
    *master = 0;
    if (!task || !kernel_process_table(task->process) || !resource->ops || !resource->ops->terminal) return 0;
    return resource->ops->terminal(resource->metadata, master);
}

// The terminal's modes (a pseudo-terminal master's are its replica's), with its local modes in
// *local: 0, or -1 when it has none.
static int terminal_modes(const GuestFdResource *resource, unsigned char termios[TERMIOS_SIZE], uint32_t *local) {
    if (!resource->ops->ioctl || resource->ops->ioctl(resource->metadata, KERNEL_TCGETS, termios) < 0) return -1;
    memcpy(local, termios + TERMIOS_LFLAG, sizeof(*local));
    return 0;
}

// Whether the terminal's local modes have TOSTOP.
static int stops_output(const GuestFdResource *resource) {
    unsigned char termios[TERMIOS_SIZE];
    uint32_t local;
    return !terminal_modes(resource, termios, &local) && (local & LINUX_TOSTOP);
}

int kernel_terminal_access(KernelTask *task, const GuestFdResource *resource, KernelTerminalAccess access) {
    int master;
    uint32_t id = terminal_of(task, resource, &master);
    if (!id || master) return 0;
    KernelProcessTable *table = kernel_process_table(task->process);
    int32_t pid = task->process->pid, group;
    // Only the caller's controlling terminal, with a foreground group that is not the caller's.
    int background = kernel_ptable_terminal_background(table, pid, id);
    if (!background || kernel_ptable_job(table, pid, JOB_GET_GROUP, 0, 0, 0, &group)) return 0;
    if (access == KERNEL_TERMINAL_WRITE && !stops_output(resource)) return 0;
    int signal = access == KERNEL_TERMINAL_READ ? LINUX_SIGTTIN : LINUX_SIGTTOU;
    if (__atomic_load_n(&task->process->actions[signal - 1].handler, __ATOMIC_ACQUIRE) == KERNEL_SIG_IGN ||
        (task->signal_mask & (UINT64_C(1) << (signal - 1))))
        return access == KERNEL_TERMINAL_READ ? -LINUX_EIO : 0;
    // An orphaned group would stay stopped, with nobody of its session to continue it.
    if (background == 2) return -LINUX_EIO;
    kernel_kill(task, -(int64_t)group, (uint64_t)signal);
    return -LINUX_EINTR;
}

int64_t kernel_terminal_ioctl(KernelTask *task, const GuestFdResource *resource, uint32_t request, int32_t *value) {
    int master;
    uint32_t id = terminal_of(task, resource, &master);
    if (!id) return -LINUX_ENOSYS;
    enum GuestJobOperation operation;
    switch (request) {
    case KERNEL_TIOCGPGRP: operation = JOB_TTY_GET_GROUP; break;
    case KERNEL_TIOCGSID: operation = JOB_TTY_GET_SESSION; break;
    case KERNEL_TIOCSPGRP: operation = JOB_TTY_SET_GROUP; break;
    case KERNEL_TIOCSCTTY: operation = JOB_TTY_ATTACH; break;
    case KERNEL_TIOCNOTTY: operation = JOB_TTY_DETACH; break;
    default: return -LINUX_ENOSYS;
    }
    // The master reads its replica's group and session from outside them; it is no session's
    // controlling terminal.
    if (master && operation != JOB_TTY_GET_GROUP && operation != JOB_TTY_GET_SESSION) return -LINUX_ENOTTY;
    if (operation == JOB_TTY_SET_GROUP) {
        int error = kernel_terminal_access(task, resource, KERNEL_TERMINAL_CHANGE);
        if (error) return error;
    }
    int32_t argument = operation == JOB_TTY_SET_GROUP ? *value : 0, answer;
    int error = kernel_ptable_job(kernel_process_table(task->process), task->process->pid, operation, master, id,
                                  argument, &answer);
    if (!error && (operation == JOB_TTY_GET_GROUP || operation == JOB_TTY_GET_SESSION)) *value = answer;
    return error;
}

uint32_t kernel_terminal_inherit(KernelTask *task, const GuestFdResource *resource) {
    int32_t ignored, master;
    uint32_t id = terminal_of(task, resource, &master);
    return id && !master && !kernel_terminal_ioctl(task, resource, KERNEL_TIOCSCTTY, &ignored) ? id : 0;
}

void kernel_terminal_opened(KernelTask *task, const GuestFdResource *resource) {
    int master;
    uint32_t id = terminal_of(task, resource, &master);
    int32_t ignored;
    // A session leader without one takes it, unless another session has it (JOB_TTY_ATTACH's
    // refusals): nothing to report either way.
    if (id && !master)
        kernel_ptable_job(kernel_process_table(task->process), task->process->pid, JOB_TTY_ATTACH, 0, id, 0, &ignored);
}

int64_t kernel_terminal_controlling(KernelTask *task) {
    KernelProcessTable *table = task ? kernel_process_table(task->process) : NULL;
    int32_t id;
    if (!table) return -LINUX_ENOSYS;
    int error = kernel_ptable_job(table, task->process->pid, JOB_TTY_CURRENT, 0, 0, 0, &id);
    return error ? error : (int64_t)(uint32_t)id;
}

void kernel_terminal_typed(KernelTask *task, const GuestFdResource *resource, const void *bytes, size_t count) {
    int master;
    uint32_t id = terminal_of(task, resource, &master);
    unsigned char termios[TERMIOS_SIZE];
    uint32_t local;
    if (!id || !master || !count || terminal_modes(resource, termios, &local) || !(local & LINUX_ISIG)) return;
    if (kernel_pty_file(resource)) return; // the instance's own: its line discipline signals itself
    const unsigned char *control = termios + TERMIOS_CC, *typed = bytes;
    for (size_t index = 0; index < count; ++index) {
        unsigned char byte = typed[index];
        int signal = !byte                           ? 0 // a disabled character (_POSIX_VDISABLE)
                     : byte == control[LINUX_VINTR] ? LINUX_SIGINT
                     : byte == control[LINUX_VQUIT] ? LINUX_SIGQUIT
                     : byte == control[LINUX_VSUSP] ? LINUX_SIGTSTP
                                                    : 0;
        if (signal) kernel_ptable_signal_foreground(kernel_process_table(task->process), id, signal);
    }
}

int kernel_terminal_signal_reaches(const KernelProcess *process, uint32_t terminal) {
    const KernelProcessTable *table = kernel_process_table(process);
    return !table || !terminal || kernel_ptable_in_foreground(table, process->pid, terminal);
}

// ---- A fork child in the host process that forks (refactor/22-single-process.md, section 15) -----

int kernel_process_fork_state(KernelTask *task, KernelProcess *child, KernelTask *child_task,
                              GuestFdTable *table, KernelFiles *files, uint64_t flags) {
    KernelProcess *parent = task->process;
    guest_fd_table_init(table);
    // First: what it makes goes with the child, whatever fails later.
    kernel_process_inherit_kind(child, parent);
    int personality_error = parent->personality ? parent->personality->process_forked(child, parent) : 0;
    if (personality_error) return personality_error;
    KernelFiles *parent_files = kernel_task_files(task);
    int error = 0;
    if (flags & KERNEL_CLONE_FILES) error = kernel_files_share_table(parent_files);
    if (error) return error;
    GuestFdTable *child_table = flags & KERNEL_CLONE_FILES ? parent_files->table : table;
    if (!(flags & KERNEL_CLONE_FILES) && (error = guest_fd_table_copy(parent_files->table, table))) return error;
    error = kernel_files_inherit(parent_files, files, child_table, !!(flags & KERNEL_CLONE_FS));
    if (error) {
        guest_fd_table_close_all(table);
        return error;
    }
    if (!(flags & KERNEL_CLONE_FILES)) {
        for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1))
            if (kernel_pidfd_cloning(guest_fd_get(table, fd))) guest_fd_close(table, fd);
    }
    kernel_signal_inherit_actions(child, parent);
    if (flags & KERNEL_CLONE_CLEAR_SIGHAND) kernel_signal_clear_actions(child->actions);
    child->host = parent->host;
    child->instance = parent->instance;
    child->mn_sched = parent->mn_sched;
    child->sched = parent->sched; // the same host process, on the same scheduler
    // A host that keeps a process's futex words with its own futex table gave the child its own.
    if (!child->futex_words) child->futex_words = parent->futex_words;
    atomic_store(&child->ignored, atomic_load(&parent->ignored));
    atomic_store(&child->ignored_caught, atomic_load(&parent->ignored_caught));
    kernel_task_clone(child_task, task, 0);
    child_task->process = child;
    child_task->altstack = task->altstack;
    return 0;
}

void kernel_process_fork_release(KernelProcess *child, GuestFdTable *table, KernelFiles *files) {
    guest_fd_table_close_all(table);
    kernel_files_release(files);
    kernel_signal_unshare_actions(child);
    kernel_signalfd_process_end(child); // no signalfd reads for it now
}

// ---- reboot(2) ----------------------------------------------------------------------------------

enum {
    REBOOT_MAGIC1 = 0xfee1dead,
    REBOOT_MAGIC2 = 672274793,
    REBOOT_MAGIC2A = 85072278,
    REBOOT_MAGIC2B = 369367448,
    REBOOT_MAGIC2C = 537993216,
    REBOOT_RESTART = 0x01234567,
    REBOOT_HALT = 0xcdef0123,
    REBOOT_CAD_ON = 0x89abcdef,
    REBOOT_CAD_OFF = 0,
    REBOOT_POWER_OFF = 0x4321fedc,
    REBOOT_RESTART2 = 0xa1b2c3d4,
    REBOOT_SW_SUSPEND = 0xd000fce2,
    REBOOT_KEXEC = 0x45584543,
    REBOOT_SIGHUP = 1, // a restart: the namespace's init ends as by SIGHUP
    REBOOT_SIGINT = 2, // a halt or a power off: as by SIGINT
};

int64_t kernel_reboot(KernelTask *task, const uint64_t args[4]) {
    KernelProcess *process = task->process;
    if (!kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_BOOT)) return -LINUX_EPERM;
    uint32_t magic1 = (uint32_t)args[0], magic2 = (uint32_t)args[1], command = (uint32_t)args[2];
    if (magic1 != REBOOT_MAGIC1 || (magic2 != REBOOT_MAGIC2 && magic2 != REBOOT_MAGIC2A &&
                                    magic2 != REBOOT_MAGIC2B && magic2 != REBOOT_MAGIC2C))
        return -LINUX_EINVAL;
    KernelProcessTable *table = kernel_process_table(process);
    int nested = table && kernel_ptable_pidns_id(table, process->pid);
    int signal;
    switch (command) {
    case REBOOT_RESTART:
    case REBOOT_RESTART2: signal = REBOOT_SIGHUP; break;
    case REBOOT_HALT:
    case REBOOT_POWER_OFF: signal = REBOOT_SIGINT; break;
    // Ctrl-Alt-Del reaches no instance: the setting is taken, and does nothing.
    case REBOOT_CAD_ON:
    case REBOOT_CAD_OFF: return nested ? -LINUX_EINVAL : 0;
    case REBOOT_SW_SUSPEND: return nested ? -LINUX_EINVAL : -LINUX_ENOSYS; // no hibernation
    default: return -LINUX_EINVAL; // KEXEC too: no kernel image is ever loaded
    }
    if (!table) return -LINUX_ENOSYS; // a process alone has no namespace to end (refactor/43-android-devices.md)
    Instance *instance = process->instance;
    if (!nested) {
        // The instance's own namespace: the machine, to the guest. Its log says why, as Linux's.
        char reason[256] = "", line[300];
        if (command == REBOOT_RESTART2) {
            int error = guest_copy_string(process->memory, args[3], reason, sizeof(reason));
            if (error && error != -LINUX_ENAMETOOLONG) return error;
            reason[sizeof(reason) - 1] = 0;
        }
        int length = command == REBOOT_RESTART2
                         ? snprintf(line, sizeof(line), "reboot: Restarting system with command '%s'", reason)
                     : command == REBOOT_RESTART ? snprintf(line, sizeof(line), "reboot: Restarting system")
                     : command == REBOOT_HALT    ? snprintf(line, sizeof(line), "reboot: System halted")
                                                 : snprintf(line, sizeof(line), "reboot: Power down");
        if (instance->kmsg) kernel_kmsg_append(instance, 0, 0, line, (size_t)length, 1); // KERN_EMERG
    }
    KernelSignalTarget init;
    int error = kernel_ptable_reboot(table, process->pid, signal, &init);
    if (error) return error;
    // Its init goes, and with it the namespace (send_sig(SIGKILL, child_reaper, 1)); the caller
    // goes too (do_exit(0)).
    LinuxSignalfdSiginfo info = {.ssi_signo = 9, .ssi_code = (int32_t)LINUX_SI_KERNEL};
    error = (int)kernel_process_queue_signal(table, task, &init, 0, &info);
    if (error && error != -LINUX_ESRCH) return error;
    return KERNEL_REBOOT_EXIT;
}
