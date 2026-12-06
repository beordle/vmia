#include "ptrace.h"
#include "signal_mailbox_internal.h"

#include "core/errno_map.h"
#include "core/event/waiter.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_signal.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

enum { PTRACE_WAIT_NS = 20000000 };
enum { LINUX_WNOTHREAD = 0x20000000, LINUX_SIGKILL = 9 };

static DarwinMailboxMember *owner_of(KernelTask *task, int32_t tid) {
    DarwinMailboxMember *target = darwin_mailbox_member(tid);
    DarwinMailboxMember *tracer = darwin_mailbox_member(task->tid);
    return target && tracer && target->trace.owner == tracer->identity ? target : NULL;
}

void darwin_ptrace_release(DarwinMailboxMember *target) {
    if (!target->trace.owner) return;
    if (target->trace.phase == KERNEL_PTRACE_EXITED) target->pid = 0;
    target->trace = (KernelPtraceStop){0};
    target->read.phase = DARWIN_PTRACE_READ_IDLE;
    darwin_mailbox_tracees_changed(-1);
    darwin_mailbox_changed();
}

static int traceme(KernelTask *task) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = darwin_mailbox_member(task->tid);
    DarwinMailboxMember *parent = target ? darwin_mailbox_member(target->parent) : NULL;
    int result = -LINUX_EPERM;
    if (parent && !target->trace.owner && parent->trace.phase != KERNEL_PTRACE_EXITED &&
        parent->credentials.user_namespace == target->credentials.user_namespace &&
        (!(target->credentials.permitted & ~parent->credentials.permitted) ||
         (parent->credentials.effective & KERNEL_CAP_BIT(KERNEL_CAP_SYS_PTRACE)))) {
        target->trace = (KernelPtraceStop){.owner = parent->identity};
        darwin_mailbox_tracees_changed(1);
        result = 0;
    }
    darwin_mailbox_unlock();
    return result;
}

static int seize(KernelTask *task, int32_t tid, uint32_t options) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = darwin_mailbox_member(tid);
    DarwinMailboxMember *tracer = darwin_mailbox_member(task->tid);
    int result = -LINUX_ESRCH;
    if (target && tracer && target->trace.phase != KERNEL_PTRACE_EXITED &&
        !(kill(target->pid, 0) < 0 && errno == ESRCH)) {
        result = -LINUX_EPERM;
        if (!target->trace.owner && target->pid != tracer->pid)
            result = kernel_ptrace_may_attach(kernel_task_cred(task), &target->credentials, target->dumpable);
        if (!result) {
            target->trace = (KernelPtraceStop){.owner = tracer->identity, .options = options, .seized = 1};
            darwin_mailbox_tracees_changed(1);
        }
    }
    darwin_mailbox_unlock();
    return result;
}

static int interrupt(KernelTask *task, int32_t tid) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = owner_of(task, tid);
    int result = -LINUX_ESRCH;
    if (target && target->trace.phase != KERNEL_PTRACE_EXITED) {
        if (target->trace.phase == KERNEL_PTRACE_RUNNING) {
            target->trace.phase = KERNEL_PTRACE_STOP_REQUESTED;
            darwin_mailbox_changed();
        }
        result = 0;
    }
    darwin_mailbox_unlock();
    return result;
}

static int resume(KernelTask *task, int32_t tid, int detach, int syscall) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = owner_of(task, tid);
    int result = -LINUX_ESRCH;
    if (target && target->trace.phase == KERNEL_PTRACE_STOPPED) {
        if (detach) darwin_ptrace_release(target);
        else {
            target->trace.phase = KERNEL_PTRACE_RUNNING;
            target->trace.report = 0;
            target->trace.syscall = syscall;
            target->read.phase = DARWIN_PTRACE_READ_IDLE;
            darwin_mailbox_changed();
        }
        result = 0;
    }
    darwin_mailbox_unlock();
    return result;
}

static int set_options(KernelTask *task, int32_t tid, uint32_t options) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = owner_of(task, tid);
    int result = -LINUX_ESRCH;
    if (target && target->trace.phase == KERNEL_PTRACE_STOPPED) {
        target->trace.options = options;
        result = 0;
    }
    darwin_mailbox_unlock();
    return result;
}

static int event_message(KernelTask *task, int32_t tid, uint64_t *message) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = owner_of(task, tid);
    int result = -LINUX_ESRCH;
    if (target && target->trace.phase == KERNEL_PTRACE_STOPPED) {
        *message = target->trace.event_message;
        result = 0;
    }
    darwin_mailbox_unlock();
    return result;
}

static int syscall_info(KernelTask *task, int32_t tid, KernelPtraceSyscallInfo *info) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = owner_of(task, tid);
    int result = -LINUX_ESRCH;
    if (target && target->trace.phase == KERNEL_PTRACE_STOPPED) {
        const LinuxX86PtraceRegs *regs = &target->registers;
        info->arch = UINT32_C(0xc000003e); // AUDIT_ARCH_X86_64
        info->ip = regs->rip;
        info->sp = regs->rsp;
        if (((target->trace.status >> 8) & 0xff) == (5 | 0x80)) {
            if (target->trace.point == KERNEL_PTRACE_SYSCALL_ENTRY) {
                info->op = 1;
                info->entry.number = regs->orig_rax;
                info->entry.args[0] = regs->rdi;
                info->entry.args[1] = regs->rsi;
                info->entry.args[2] = regs->rdx;
                info->entry.args[3] = regs->r10;
                info->entry.args[4] = regs->r8;
                info->entry.args[5] = regs->r9;
            } else if (target->trace.point == KERNEL_PTRACE_SYSCALL_EXIT) {
                info->op = 2;
                info->exit.result = (int64_t)regs->rax;
                info->exit.is_error = regs->rax >= (uint64_t)-4095;
            }
        }
        result = 0;
    }
    darwin_mailbox_unlock();
    return result;
}

void darwin_ptrace_inherit(int32_t parent_tid, int32_t child_tid, KernelPtraceEvent event) {
    if (!darwin_mailbox_has_tracees()) return;
    darwin_mailbox_lock();
    DarwinMailboxMember *parent = darwin_mailbox_member(parent_tid);
    DarwinMailboxMember *child = darwin_mailbox_member(child_tid);
    if (parent && child && !child->trace.owner && kernel_ptrace_traces_event(&parent->trace, event)) {
        child->trace = (KernelPtraceStop){.owner = parent->trace.owner, .options = parent->trace.options,
                                        .seized = parent->trace.seized, .newborn = 1};
        darwin_mailbox_tracees_changed(1);
    }
    darwin_mailbox_unlock();
}

int darwin_ptrace_active(void) { return darwin_mailbox_has_tracees(); }

static int registers(KernelTask *task, int32_t tid, void *out) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = owner_of(task, tid);
    int result = -LINUX_ESRCH;
    if (target && target->trace.phase == KERNEL_PTRACE_STOPPED) {
        memcpy(out, &target->registers, sizeof(target->registers));
        result = 0;
    }
    darwin_mailbox_unlock();
    return result;
}

void darwin_ptrace_wait_change(KernelTask *task, uint32_t seen) {
    kernel_block_begin(task);
    darwin_mailbox_wait(seen, darwin_mailbox_has_tracees() ? PTRACE_WAIT_NS : 0);
    kernel_block_end(task);
}

static int peek(KernelTask *task, int32_t tid, uint64_t address, uint64_t *word) {
    darwin_mailbox_lock();
    DarwinMailboxMember *target = owner_of(task, tid);
    if (!target || target->trace.phase != KERNEL_PTRACE_STOPPED) {
        darwin_mailbox_unlock();
        return -LINUX_ESRCH;
    }
    target->read.phase = DARWIN_PTRACE_READ_REQUESTED;
    target->read.address = address;
    uint64_t id = target->identity;
    darwin_mailbox_changed();
    int result = -LINUX_ESRCH;
    while ((target = owner_of(task, tid)) && target->identity == id && target->trace.phase == KERNEL_PTRACE_STOPPED) {
        if (target->read.phase == DARWIN_PTRACE_READ_DONE) {
            result = target->read.result;
            *word = target->read.word;
            target->read.phase = DARWIN_PTRACE_READ_IDLE;
            break;
        }
        if (kernel_signal_deliverable(task)) {
            target->read.phase = DARWIN_PTRACE_READ_IDLE;
            result = -LINUX_EINTR;
            break;
        }
        uint32_t seen = darwin_mailbox_generation();
        darwin_mailbox_unlock();
        darwin_ptrace_wait_change(task, seen);
        darwin_mailbox_lock();
    }
    darwin_mailbox_unlock();
    return result;
}

const KernelPtraceOps darwin_ptrace_ops = {
    .traceme = traceme, .seize = seize, .options = set_options, .interrupt = interrupt, .resume = resume,
    .registers = registers, .peek = peek, .event_message = event_message, .syscall_info = syscall_info,
    .register_bytes = sizeof(LinuxX86PtraceRegs),
};

void darwin_ptrace_kick(KernelProcess *process) {
    if (!darwin_mailbox_has_tracees()) return;
    darwin_mailbox_lock();
    for (DarwinMailboxMember *member = darwin_mailbox_members(),
                             *end = member + DARWIN_MAILBOX_MEMBERS; member < end; ++member) {
        if (member->pid != process->pid || member->trace.phase != KERNEL_PTRACE_STOP_REQUESTED) continue;
        for (KernelTask *task = process->tasks; task; task = task->next_task) {
            if (task->tid != member->tid) continue;
            if (!atomic_exchange_explicit(&task->debug_stop_requested, 1, memory_order_acq_rel))
                process->host->thread->interrupt(task);
            break;
        }
    }
    darwin_mailbox_unlock();
    for (KernelTask *task = process->tasks; task; task = task->next_task) {
        if (atomic_load_explicit(&task->debug_stop_requested, memory_order_acquire)) kernel_task_interrupt(task);
    }
}

static void read_word(KernelTask *access, uint64_t id, int32_t tid, uint64_t address) {
    uint64_t word = 0;
    kernel_lock_acquire(access, KSYS_LOCK_MM_READ);
    int result = guest_copy_in(access->process->memory, address, &word, sizeof(word)) ? -LINUX_EIO : 0;
    kernel_lock_release(access);

    kernel_lock_acquire(access, KSYS_LOCK_SIGNAL);
    darwin_mailbox_lock();
    DarwinMailboxMember *target = darwin_mailbox_member(tid);
    if (target && target->identity == id && target->trace.phase == KERNEL_PTRACE_STOPPED &&
        target->read.phase == DARWIN_PTRACE_READ_REQUESTED && target->read.address == address) {
        target->read.word = word;
        target->read.result = result;
        target->read.phase = DARWIN_PTRACE_READ_DONE;
        darwin_mailbox_changed();
    }
    darwin_mailbox_unlock();
    kernel_lock_release(access);
}

int darwin_ptrace_stop(KernelTask *task, const LinuxX86PtraceRegs *regs,
                      KernelPtracePoint point, KernelPtraceEvent event, uint64_t message) {
    if (!darwin_mailbox_has_tracees()) return 0;

    kernel_block_begin(task);
    KernelTask access = {.process = task->process};
    kernel_lock_acquire(&access, KSYS_LOCK_SIGNAL);
    darwin_mailbox_lock();
    DarwinMailboxMember *target = darwin_mailbox_member(task->tid);
    uint64_t id = target ? target->identity : 0;
    uint64_t owner = target ? target->trace.owner : 0;
    int published = target && kernel_ptrace_publish(&target->trace, point, event, message);
    if (published) {
        target->registers = *regs;
        darwin_mailbox_changed();
    }
    while (published && (target = darwin_mailbox_member(task->tid)) && target->identity == id &&
           target->trace.owner == owner && target->trace.phase == KERNEL_PTRACE_STOPPED &&
           !(kernel_signal_deliverable(task) & (UINT64_C(1) << (LINUX_SIGKILL - 1)))) {
        int read = target->read.phase == DARWIN_PTRACE_READ_REQUESTED;
        uint64_t address = target->read.address;
        uint32_t seen = darwin_mailbox_generation();
        darwin_mailbox_unlock();
        kernel_lock_release(&access);
        if (read) read_word(&access, id, task->tid, address);
        else darwin_mailbox_wait(seen, PTRACE_WAIT_NS);
        kernel_lock_acquire(&access, KSYS_LOCK_SIGNAL);
        darwin_mailbox_lock();
    }
    // A repeated kick may have arrived while the task was publishing its stop.
    // Keep a new interrupt set if CONT and another INTERRUPT raced with this stop.
    if (!target || target->trace.phase != KERNEL_PTRACE_STOP_REQUESTED)
        atomic_store_explicit(&task->debug_stop_requested, 0, memory_order_release);
    darwin_mailbox_unlock();
    kernel_lock_release(&access);
    kernel_block_end(task);
    return published;
}

int darwin_ptrace_wait(KernelTask *task, int32_t tid, int options, int *status, int *has_tracees, uint32_t *seen) {
    *has_tracees = 0;
    // Snapshot before the checks. Native child status and synthetic ptrace
    // stops both advance the doorbell, even before a tracer has attached.
    *seen = darwin_mailbox_generation();
    if (!darwin_mailbox_has_tracees()) return 0;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    darwin_mailbox_lock();
    DarwinMailboxMember *caller = darwin_mailbox_member(task->tid);
    // A positive wait names a TID. Group waits use the guest worker's group.
    int32_t group = tid == 0 && caller ? caller->group : -tid;
    int32_t found = 0;
    for (DarwinMailboxMember *target = darwin_mailbox_members(),
                             *end = target + DARWIN_MAILBOX_MEMBERS; caller && target < end; ++target) {
        if (!target->pid || !target->trace.owner || (tid > 0 && target->tid != tid) ||
            (tid <= 0 && tid != -1 && target->group != group)) continue;
        for (DarwinMailboxMember *tracer = darwin_mailbox_members(); tracer < end; ++tracer) {
            if (tracer->pid != caller->pid || tracer->identity != target->trace.owner ||
                ((options & LINUX_WNOTHREAD) && tracer != caller)) continue;
            *has_tracees = 1;
            if (!target->trace.report) break;
            *status = target->trace.status;
            found = target->tid;
            target->trace.report = 0;
            if (target->trace.phase == KERNEL_PTRACE_EXITED) darwin_ptrace_release(target);
            break;
        }
        if (found) break;
    }
    *seen = darwin_mailbox_generation();
    darwin_mailbox_unlock();
    return found;
}

int darwin_ptrace_dumpable(KernelTask *task, int set) {
    if (set < 0) return !task->process->nondumpable;
    task->process->nondumpable = !set;
    darwin_mailbox_lock();
    for (DarwinMailboxMember *member = darwin_mailbox_members(),
                             *end = member + DARWIN_MAILBOX_MEMBERS; member < end; ++member) {
        if (member->pid != task->process->pid) continue;
        member->dumpable = set;
        if (!set && member->trace.owner) darwin_ptrace_release(member);
    }
    darwin_mailbox_unlock();
    return 0;
}

void darwin_ptrace_disown(uint64_t identity) {
    if (!darwin_mailbox_has_tracees()) return;
    for (DarwinMailboxMember *member = darwin_mailbox_members(),
                             *end = member + DARWIN_MAILBOX_MEMBERS; member < end; ++member) {
        if (member->pid && member->trace.owner == identity) darwin_ptrace_release(member);
    }
}

int darwin_ptrace_member_exited(DarwinMailboxMember *target, int status) {
    if (!target->trace.owner) return 0;
    if (target->trace.phase == KERNEL_PTRACE_EXITED) return 1;
    DarwinMailboxMember *tracer = NULL;
    DarwinMailboxMember *members = darwin_mailbox_members();
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i) {
        if (members[i].pid && members[i].identity == target->trace.owner) {
            tracer = &members[i];
            break;
        }
    }
    // The tracer can obtain its own child leader's exit from native wait4.
    if (!tracer || (target->tid == target->pid && target->parent == tracer->pid)) {
        darwin_ptrace_release(target);
        return 0;
    }
    kernel_ptrace_exit_stop(&target->trace, status);
    target->read.phase = DARWIN_PTRACE_READ_IDLE;
    darwin_mailbox_changed();
    return 1;
}

void darwin_ptrace_credentials_changed(KernelTask *task, DarwinMailboxMember *member,
                                      const KernelPtraceCredentials *next) {
    const KernelPtraceCredentials *old = &member->credentials;
    if (old->euid != next->euid || old->egid != next->egid || old->fsuid != next->fsuid ||
        old->fsgid != next->fsgid || (next->permitted & ~old->permitted)) {
        task->process->nondumpable = 1;
        DarwinMailboxMember *members = darwin_mailbox_members();
        for (size_t j = 0; j < DARWIN_MAILBOX_MEMBERS; ++j) {
            DarwinMailboxMember *peer = &members[j];
            if (peer->pid != member->pid) continue;
            peer->dumpable = 0;
            darwin_ptrace_release(peer);
        }
    }
    if (old->uid != next->uid || old->gid != next->gid || old->suid != next->suid || old->sgid != next->sgid ||
        old->user_namespace != next->user_namespace || old->permitted != next->permitted ||
        old->effective != next->effective || old->euid != next->euid || old->egid != next->egid) {
        darwin_ptrace_disown(member->identity);
        darwin_ptrace_release(member);
    }
}
