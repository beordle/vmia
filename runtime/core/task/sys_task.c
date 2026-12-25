#include "core/personality.h"
#include "core/task/sys_task.h"
#include "core/task/observe.h"
#include "core/task/ptrace.h"
#include "core/task/seccomp.h"
#include "core/task/call_memory.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_process.h"
#include "core/instance/process_table.h"
#include "core/host.h"
#include "core/fs/isa_dev.h"
#include "core/fs/mount_space.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

_Thread_local KernelTask *kernel_current;

enum {
    LINUX_SIGCHLD = 17,
    // The tid bookkeeping core/ does for any task (core/syscall.c, clone_guest), and SETTLS, which the
    // host applies to the new task.
    TID_FLAGS = KERNEL_CLONE_SETTLS | KERNEL_CLONE_PARENT_SETTID | KERNEL_CLONE_CHILD_CLEARTID |
                KERNEL_CLONE_CHILD_SETTID,
    // Linux requires VM and signal handlers for CLONE_THREAD. Sharing files
    // and the filesystem context is independent; debuggerd uses neither.
    THREAD_REQUIRED = KERNEL_CLONE_VM | KERNEL_CLONE_SIGHAND | KERNEL_CLONE_THREAD,
    THREAD_ALLOWED = THREAD_REQUIRED | KERNEL_CLONE_FS | KERNEL_CLONE_FILES |
                     KERNEL_CLONE_SYSVSEM | KERNEL_CLONE_DETACHED | TID_FLAGS | KERNEL_CLONE_PIDFD,
    UNIMPLEMENTED_NAMESPACES = KERNEL_CLONE_NEWNS | KERNEL_CLONE_NEWCGROUP | KERNEL_CLONE_NEWUTS |
                               KERNEL_CLONE_NEWIPC | KERNEL_CLONE_NEWNET,
    ADMIN_NAMESPACES = UNIMPLEMENTED_NAMESPACES | KERNEL_CLONE_NEWPID,
    // A process gets copies; CLONE_VM only with CLONE_VFORK.
    PROCESS_ALLOWED = KERNEL_CSIGNAL | KERNEL_CLONE_VM | KERNEL_CLONE_VFORK | KERNEL_CLONE_SYSVSEM | KERNEL_CLONE_FS |
                      KERNEL_CLONE_FILES | KERNEL_CLONE_SIGHAND | KERNEL_CLONE_PARENT |
                      KERNEL_CLONE_DETACHED | KERNEL_CLONE_NEWUSER | ADMIN_NAMESPACES | TID_FLAGS |
                      KERNEL_CLONE_PIDFD,
};

static int clone_kind(uint64_t flags) {
    // Linux's own rules (kernel/fork.c, copy_process).
    if ((flags & KERNEL_CSIGNAL) > 64) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_THREAD) && !(flags & KERNEL_CLONE_SIGHAND)) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_SIGHAND) && !(flags & KERNEL_CLONE_VM)) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_FS) && (flags & (KERNEL_CLONE_NEWNS | KERNEL_CLONE_NEWUSER))) return -LINUX_EINVAL;
    // Not with the CLONE_DETACHED that once shared its bit. A thread's is a pidfd of that thread
    // (PIDFD_THREAD), as Linux 6.9 and later make.
    if ((flags & KERNEL_CLONE_PIDFD) && (flags & KERNEL_CLONE_DETACHED)) return -LINUX_EINVAL;
    // What this kernel does not carry out fails as what a Linux kernel built without it fails:
    // EINVAL, as copy_namespaces answers a namespace the configuration lacks. clone itself exists,
    // so ENOSYS would be wrong.
    if (flags & KERNEL_CLONE_THREAD) {
        if ((flags & THREAD_REQUIRED) != THREAD_REQUIRED || (flags & ~(uint64_t)THREAD_ALLOWED))
            return -LINUX_EINVAL;
        return KERNEL_TASK_THREAD;
    }
    if (flags & ~(uint64_t)PROCESS_ALLOWED) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_VM) && !(flags & KERNEL_CLONE_VFORK)) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_NEWUSER) && (flags & (KERNEL_CLONE_VM | KERNEL_CLONE_VFORK))) return -LINUX_EINVAL;
    if ((flags & KERNEL_CLONE_NEWPID) && (flags & KERNEL_CLONE_VM)) return -LINUX_EINVAL;
    return KERNEL_TASK_PROCESS;
}

int kernel_clone_check_namespaces(const KernelTask *task, uint64_t flags) {
    // Linux checks against the child's user namespace. When CLONE_NEWUSER is
    // requested, creation of that namespace installs the child's credentials
    // before the process table checks permission to create the PID namespace.
    if ((flags & ADMIN_NAMESPACES) && !(flags & KERNEL_CLONE_NEWUSER) &&
        !kernel_cred_effective_cap(kernel_task_cred(task), KERNEL_CAP_SYS_ADMIN))
        return -LINUX_EPERM;
    if (flags & UNIMPLEMENTED_NAMESPACES) return -LINUX_EINVAL;
    if ((flags & (KERNEL_CLONE_NEWUSER | KERNEL_CLONE_NEWPID)) && !kernel_process_table(task->process))
        return -LINUX_EINVAL;
    return 0;
}

int kernel_clone_decode(GuestMachine machine, const uint64_t raw[6], KernelCloneArgs *out) {
    *out = (KernelCloneArgs){
        .flags = raw[0],
        .stack = raw[1],
        .parent_tid = raw[2],
        .child_tid = machine == GUEST_AARCH64 ? raw[4] : raw[3],
        .tls = machine == GUEST_AARCH64 ? raw[3] : raw[4],
    };
    // clone's CLONE_PIDFD writes the descriptor where CLONE_PARENT_SETTID would write the tid.
    if (out->flags & KERNEL_CLONE_PIDFD) {
        if (out->flags & KERNEL_CLONE_PARENT_SETTID) return -LINUX_EINVAL;
        out->pidfd = out->parent_tid;
    }
    return clone_kind(out->flags);
}

typedef struct {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls;
    uint64_t set_tid, set_tid_size, cgroup;
} LinuxClone3Args;

_Static_assert(offsetof(LinuxClone3Args, set_tid) == 64, "clone3 version 0 size");
_Static_assert(offsetof(LinuxClone3Args, cgroup) == 80, "clone3 version 1 size");
_Static_assert(sizeof(LinuxClone3Args) == 88, "clone3 version 2 size");

int kernel_clone3_decode(const GuestMemory *memory, uint64_t task_size, uint64_t address, uint64_t size,
                         KernelCloneArgs *out) {
    if (size > memory->page_size) return -LINUX_E2BIG;
    if (size < offsetof(LinuxClone3Args, set_tid)) return -LINUX_EINVAL;
    LinuxClone3Args args;
    int error = guest_copy_struct_in(memory, address, size, &args, sizeof(args));
    if (error) return error;
    if (args.flags & (KERNEL_CSIGNAL | KERNEL_CLONE_DETACHED)) return -LINUX_EINVAL;
    const uint64_t conflicting = KERNEL_CLONE_SIGHAND | KERNEL_CLONE_CLEAR_SIGHAND;
    if ((args.flags & conflicting) == conflicting) return -LINUX_EINVAL;
    if (args.exit_signal > 64 ||
        ((args.flags & (KERNEL_CLONE_PARENT | KERNEL_CLONE_THREAD)) && args.exit_signal)) return -LINUX_EINVAL;
    if (args.set_tid || args.set_tid_size) return -LINUX_EINVAL;
    if (!!args.stack != !!args.stack_size || args.stack > task_size || args.stack_size > task_size - args.stack)
        return -LINUX_EINVAL;
    *out = (KernelCloneArgs){
        .flags = args.flags | args.exit_signal,
        .stack = args.stack + args.stack_size,
        .parent_tid = args.parent_tid,
        .child_tid = args.child_tid,
        .tls = args.tls,
        .pidfd = args.flags & KERNEL_CLONE_PIDFD ? args.pidfd : 0,
    };
    if ((args.flags & KERNEL_CLONE_PIDFD) && (args.flags & KERNEL_CLONE_PARENT_SETTID) && args.pidfd == args.parent_tid)
        return -LINUX_EINVAL;
    return clone_kind(out->flags & ~KERNEL_CLONE_CLEAR_SIGHAND);
}

KernelCloneArgs kernel_clone_fork(int vfork) {
    return (KernelCloneArgs){
        .flags = LINUX_SIGCHLD | (vfork ? KERNEL_CLONE_VM | KERNEL_CLONE_VFORK : 0),
    };
}

typedef struct KernelTaskFdTable {
    _Atomic unsigned refs;
    GuestFdTable table;
} KernelTaskFdTable;

void kernel_task_clone(KernelTask *child, const KernelTask *parent, int thread) {
    *child = (KernelTask){.process = parent->process, .signal_mask = parent->signal_mask, .cred = parent->cred,
                          .has_cred = parent->has_cred, .secure_exec = parent->secure_exec, .perf = parent->perf};
    memcpy(child->comm, parent->comm, sizeof(child->comm)); // the host's new thread has its creator's too
    atomic_store(&child->seccomp, kernel_seccomp_retain(atomic_load(&parent->seccomp)));
    atomic_store(&child->seccomp_sync_nnp, atomic_load(&parent->seccomp_sync_nnp));
    if (thread && parent->private_files.fs && parent->files_owner == parent->process) {
        kernel_files_inherit(&parent->private_files, &child->private_files, parent->private_files.table, 1);
        child->files_owner = child->process;
    }
    if (thread && parent->private_fd_table) {
        child->private_fd_table = parent->private_fd_table;
        atomic_fetch_add(&child->private_fd_table->refs, 1);
    }
}

static void release_private_files(KernelTask *task) {
    kernel_files_release(&task->private_files);
    if (task->private_fd_table && atomic_fetch_sub(&task->private_fd_table->refs, 1) == 1) {
        guest_fd_table_close_all(&task->private_fd_table->table);
        free(task->private_fd_table);
    }
    task->private_files = (KernelFiles){0};
    task->private_fd_table = NULL;
}

int kernel_task_clone_files(KernelTask *child, const KernelTask *parent, uint64_t flags) {
    if ((flags & (KERNEL_CLONE_FILES | KERNEL_CLONE_FS)) == (KERNEL_CLONE_FILES | KERNEL_CLONE_FS)) return 0;
    KernelFiles *source = kernel_task_files(parent);
    if (!source) return -LINUX_ENOSYS;
    KernelTaskFdTable *private = NULL;
    GuestFdTable *table = source->table;
    if (!(flags & KERNEL_CLONE_FILES)) {
        private = calloc(1, sizeof(*private));
        if (!private) return -LINUX_ENOMEM;
        atomic_store(&private->refs, 1);
        guest_fd_table_init(&private->table);
        if (guest_fd_table_copy(source->table, &private->table)) {
            free(private);
            return -LINUX_ENOMEM;
        }
        table = &private->table;
    }
    KernelFiles copy = {0};
    int error = kernel_files_inherit(source, &copy, table, !!(flags & KERNEL_CLONE_FS));
    if (error) {
        if (private) {
            guest_fd_table_close_all(&private->table);
            free(private);
        }
        return error;
    }
    release_private_files(child);
    child->private_files = copy;
    child->private_fd_table = private;
    if (!private && parent->private_fd_table) {
        child->private_fd_table = parent->private_fd_table;
        atomic_fetch_add(&child->private_fd_table->refs, 1);
    }
    child->files_owner = child->process;
    return 0;
}

void kernel_task_set_comm(KernelTask *task, const char *name) {
    size_t length = strnlen(name, sizeof(task->comm) - 1);
    memcpy(task->comm, name, length);
    memset(task->comm + length, 0, sizeof(task->comm) - length);
    if (task->record.log) record_step(task, REC_NAME, 0);
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table && task->tid > 0) kernel_ptable_set_comm(table, task->tid, task->comm);
    const Host *host = task->process->host;
    if (host && host->thread && host->thread->named) host->thread->named(task, task->comm);
}

KernelFiles *kernel_task_files(const KernelTask *task) {
    return task->private_files.fs && task->files_owner == task->process
               ? (KernelFiles *)&task->private_files : task->process->files;
}

static int has_own_files(const KernelTask *task) {
    return task->private_files.fs && task->files_owner == task->process;
}

int kernel_task_fork_prepare_files(KernelTask *task, int32_t child, int undo) {
    KernelFiles *process = task->process->files;
    return kernel_files_fork_prepare_with(process, has_own_files(task) ? &task->private_files : NULL, child, undo);
}

void kernel_task_files_become_process(KernelTask *task, KernelFiles *files, GuestFdTable *table) {
    if (!has_own_files(task)) return;
    KernelFiles *mine = &task->private_files;
    KernelTaskFdTable *own = task->private_fd_table;
    if (own && mine->table == &own->table) {
        // The thread's own descriptors become the process's; the process's go, letting go of the
        // holds the parent took for them (kernel_task_fork_prepare_files).
        if (atomic_load(&own->refs) == 1) {
            guest_fd_table_restore(table, &own->table);
        } else {
            guest_fd_table_close_all(table);
            guest_fd_table_copy(&own->table, table);
        }
        mine->table = table;
    }
    // The process's context (cwd, root, mounts) goes too, and the thread's is the process's.
    kernel_files_move(files, mine, table);
    task->private_files = (KernelFiles){0};
    task->private_fd_table = NULL;
    if (own && atomic_fetch_sub(&own->refs, 1) == 1) {
        guest_fd_table_close_all(&own->table);
        free(own);
    }
}

uint32_t kernel_process_personality(const KernelProcess *process) {
    const KernelPersonality *personality = process->personality;
    return personality && personality->runs(process) ? personality->number : KERNEL_PERSONALITY_LINUX;
}

void kernel_task_release(KernelTask *task) {
    release_private_files(task);
    kernel_seccomp_clear(task);
    kernel_park_release(task);
    kernel_call_memory_release(task);
    kernel_isa_release(task);
    linux_syscall_stats_release(task);
    // What its personality still holds for it goes with it, on the ways that never end the thread.
    if (task->personality_thread && task->process && task->process->personality)
        task->process->personality->thread_exit(task);
    free(task->personality_thread);
    task->personality_thread = NULL;
    task->cred_override = NULL;
}

void kernel_task_link(KernelTask *task) {
    kernel_cpu_lock(task->process);
    task->next_task = task->process->tasks;
    task->process->tasks = task;
    kernel_cpu_join(task);
    kernel_cpu_unlock(task->process);
    kernel_observe_bind(task);
    kernel_ptrace_program_started(task);
}

void kernel_task_publish_mountns(const KernelTask *task) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (table && task->tid > 0)
        kernel_ptable_set_mountns(table, task->tid, kernel_mount_space_inode(kernel_task_files(task)));
}

void kernel_task_set_tid(KernelTask *task, int32_t tid) {
    task->tid = tid;
    kernel_task_publish_mountns(task);
    kernel_observe_bind(task);
    kernel_ptrace_program_started(task);
}

void kernel_task_unlink(KernelTask *task) {
    kernel_cpu_lock(task->process);
    int found = 0;
    for (KernelTask **link = &task->process->tasks; *link; link = &(*link)->next_task) {
        if (*link != task) continue;
        *link = task->next_task;
        task->next_task = NULL;
        kernel_cpu_leave(task);
        found = 1;
        break;
    }
    kernel_cpu_unlock(task->process);
    if (found) {
        kernel_signal_stop_woken(task->process);
        kernel_signal_retarget(task->process); // what it was to take, another takes
    }
}

void kernel_task_alone(KernelTask *task) {
    kernel_cpu_lock(task->process);
    task->next_task = NULL;
    task->process->tasks = task;
    kernel_cpu_join(task);
    kernel_cpu_unlock(task->process);
    kernel_observe_bind(task);
    kernel_ptrace_program_started(task);
}
