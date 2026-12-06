#include "signal_mailbox.h"
#include "signal_mailbox_internal.h"
#include "ptrace.h"
#include "core/errno_map.h"
#include "core/task/sys_cred.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { MESSAGES = 512, UL_COMPARE_AND_WAIT_SHARED = 3, ULF_WAKE_ALL = 0x100 };

extern int __ulock_wait2(uint32_t operation, void *address, uint64_t value, uint64_t timeout_ns, uint64_t value2);
extern int __ulock_wake(uint32_t operation, void *address, uint64_t value);

typedef struct {
    int32_t pid, tid; // tid 0 is process-directed
    uint64_t order;
    LinuxSignalfdSiginfo info;
} Message;

static struct {
    _Atomic uint32_t next_tid, generation, tracees;
    uint64_t next_message, next_identity;
    KernelPerfGate perf_gate; // read at each system call: on the page the header is on
    DarwinMailboxMember members[DARWIN_MAILBOX_MEMBERS];
    Message messages[MESSAGES];
    DarwinPerfArea perf; // untouched until the first perf_event_open
} *mailbox;
static int lock_fd = -1;
static _Atomic unsigned alarm_pending;
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "posting an alarm from a host signal handler must be lock-free");

static void catch_alarm(int signal) {
    (void)signal;
    int saved_errno = errno;
    // The relay takes the guest's locks and wakes a blocked guest thread outside this handler.
    atomic_store_explicit(&alarm_pending, 1, memory_order_release);
    atomic_fetch_add_explicit(&mailbox->generation, 1, memory_order_release);
    __ulock_wake(UL_COMPARE_AND_WAIT_SHARED | ULF_WAKE_ALL, &mailbox->generation, 0);
    errno = saved_errno;
}

// POSIX record locks belong to the locking process even when the descriptor is inherited across
// fork. The local SIGNAL lock serializes its threads, and exit releases the cross-process lock.
static void record_lock(short type) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_len = 1};
    while (fcntl(lock_fd, F_SETLKW, &lock) < 0) {
        if (errno != EINTR) abort();
    }
}

void darwin_mailbox_lock(void) { record_lock(F_WRLCK); }
void darwin_mailbox_unlock(void) { record_lock(F_UNLCK); }

DarwinMailboxMember *darwin_mailbox_members(void) { return mailbox->members; }

DarwinMailboxMember *darwin_mailbox_member(int32_t tid) {
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i) {
        DarwinMailboxMember *member = &mailbox->members[i];
        if (member->pid && member->tid == tid) return member;
    }
    return NULL;
}

uint32_t darwin_mailbox_generation(void) {
    return atomic_load_explicit(&mailbox->generation, memory_order_acquire);
}

int darwin_mailbox_has_tracees(void) {
    return atomic_load_explicit(&mailbox->tracees, memory_order_acquire) != 0;
}

void darwin_mailbox_tracees_changed(int delta) {
    atomic_fetch_add_explicit(&mailbox->tracees, delta, memory_order_release);
}

void darwin_mailbox_changed(void) {
    atomic_fetch_add_explicit(&mailbox->generation, 1, memory_order_release);
    __ulock_wake(UL_COMPARE_AND_WAIT_SHARED | ULF_WAKE_ALL, &mailbox->generation, 0);
}

void darwin_mailbox_wait(uint32_t seen, uint64_t timeout_ns) {
    __ulock_wait2(UL_COMPARE_AND_WAIT_SHARED, &mailbox->generation, seen, timeout_ns, 0);
}

void darwin_signal_mailbox_wake_waiters(void) { darwin_mailbox_changed(); }

static void catch_child(int signal) {
    (void)signal;
    int saved_errno = errno;
    darwin_signal_mailbox_wake_waiters();
    errno = saved_errno;
}

int darwin_signal_mailbox_init(void) {
    char path[] = "/private/tmp/elfrun-signals.XXXXXX";
    lock_fd = mkstemp(path);
    if (lock_fd < 0) return -linux_errno_from_posix(errno);
    if (unlink(path) || fcntl(lock_fd, F_SETFD, FD_CLOEXEC)) {
        int error = errno;
        close(lock_fd);
        return -linux_errno_from_posix(error);
    }
    mailbox = mmap(NULL, sizeof(*mailbox), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (mailbox == MAP_FAILED) {
        int error = errno;
        close(lock_fd);
        return -linux_errno_from_posix(error);
    }
    atomic_init(&mailbox->next_tid, 1u << 20);
    atomic_init(&mailbox->generation, 0);
    atomic_init(&mailbox->tracees, 0);
    struct sigaction action = {.sa_handler = catch_alarm, .sa_flags = SA_RESTART};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL)) return -linux_errno_from_posix(errno);
    action.sa_handler = catch_child;
    if (sigaction(SIGCHLD, &action, NULL)) return -linux_errno_from_posix(errno);
    sigset_t unblocked;
    sigemptyset(&unblocked);
    sigaddset(&unblocked, SIGALRM);
    sigaddset(&unblocked, SIGCHLD);
    int error = pthread_sigmask(SIG_UNBLOCK, &unblocked, NULL);
    if (error) return -linux_errno_from_posix(error);
    return 0;
}

int32_t darwin_signal_mailbox_tid(void) {
    uint32_t tid = atomic_load_explicit(&mailbox->next_tid, memory_order_relaxed);
    while (tid <= INT_MAX) {
        if (atomic_compare_exchange_weak_explicit(&mailbox->next_tid, &tid, tid + 1,
                                                  memory_order_relaxed, memory_order_relaxed))
            return (int32_t)tid;
    }
    return -LINUX_EAGAIN;
}

static void remove_members(int32_t pid, int32_t tid, const int *status) {
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i) {
        DarwinMailboxMember *member = &mailbox->members[i];
        if (member->pid != pid || (tid && tid != member->tid)) continue;
        darwin_ptrace_disown(member->identity);
        if (status && darwin_ptrace_member_exited(member, *status)) continue;
        darwin_ptrace_release(member);
        member->pid = 0;
    }
    for (size_t i = 0; i < MESSAGES; ++i) {
        Message *message = &mailbox->messages[i];
        if (message->pid == pid && (!tid || tid == message->tid)) message->pid = 0;
    }
}

void darwin_signal_mailbox_remove(int32_t pid, int32_t tid) {
    darwin_mailbox_lock();
    remove_members(pid, tid, NULL);
    darwin_mailbox_unlock();
}

void darwin_signal_mailbox_exit(int32_t pid, int32_t tid, int status) {
    darwin_mailbox_lock();
    remove_members(pid, tid, &status);
    darwin_mailbox_unlock();
}

static DarwinMailboxMember *free_member(void) {
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i)
        if (!mailbox->members[i].pid) return &mailbox->members[i];
    // An orphan or forcibly killed worker may leave a record until this family needs space.
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i) {
        int32_t pid = mailbox->members[i].pid;
        if (kill(pid, 0) < 0 && errno == ESRCH) {
            if (mailbox->members[i].trace.phase == KERNEL_PTRACE_EXITED) continue;
            remove_members(pid, 0, NULL);
            return &mailbox->members[i];
        }
    }
    return NULL;
}

void darwin_signal_mailbox_perf(KernelPerfGate **gate, DarwinPerfArea **area) {
    *gate = &mailbox->perf_gate;
    *area = &mailbox->perf;
}

int darwin_signal_mailbox_add(KernelTask *task, int32_t session, int32_t group) {
    const KernelCredentials *cred = kernel_task_cred(task);
    darwin_mailbox_lock();
    DarwinMailboxMember *member = free_member();
    if (member) {
        *member = (DarwinMailboxMember){
            .tid = task->tid, .parent = getppid(), .session = session, .group = group,
            .identity = ++mailbox->next_identity,
            .credentials = kernel_ptrace_credentials(cred), .dumpable = !task->process->nondumpable,
        };
        member->pid = task->process->pid;
    }
    darwin_mailbox_unlock();
    return member ? 0 : -LINUX_EAGAIN;
}

void darwin_signal_mailbox_update(KernelTask *task) {
    const KernelCredentials *cred = kernel_task_cred(task);
    darwin_mailbox_lock();
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i) {
        DarwinMailboxMember *member = &mailbox->members[i];
        if (member->pid != task->process->pid || member->tid != task->tid) continue;
        KernelPtraceCredentials next = kernel_ptrace_credentials(cred);
        darwin_ptrace_credentials_changed(task, member, &next);
        member->credentials = next;
        break;
    }
    darwin_mailbox_unlock();
}

void darwin_signal_mailbox_session(int32_t pid, int32_t session) {
    darwin_mailbox_lock();
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i) {
        DarwinMailboxMember *member = &mailbox->members[i];
        if (member->pid != pid || member->trace.phase == KERNEL_PTRACE_EXITED) continue;
        member->session = member->group = session;
    }
    darwin_mailbox_unlock();
}

static int enqueue(const DarwinMailboxMember *member, int32_t tid, const LinuxSignalfdSiginfo *info) {
    if (!info->ssi_signo) return 0;
    Message *free = NULL;
    for (size_t i = 0; i < MESSAGES; ++i) {
        Message *message = &mailbox->messages[i];
        if (!message->pid && !free) free = message;
        if (info->ssi_signo < KERNEL_SIGRTMIN && message->pid == member->pid &&
            message->tid == tid && message->info.ssi_signo == info->ssi_signo) return 0;
    }
    if (!free) return -LINUX_EAGAIN;
    *free = (Message){.tid = tid, .order = ++mailbox->next_message, .info = *info};
    free->pid = member->pid;
    atomic_fetch_add_explicit(&mailbox->generation, 1, memory_order_release);
    return 1;
}

int darwin_signal_mailbox_post(KernelTask *sender, int32_t session, HostSignalTarget kind, int32_t target,
                               int32_t group, const LinuxSignalfdSiginfo *info) {
    int process_signal = kind == HOST_SIGNAL_PROCESS;
    if (process_signal && target <= 0) return -LINUX_ENOSYS;
    int32_t pid = process_signal ? target : group;
    int result = -LINUX_ESRCH;
    const DarwinMailboxMember *chosen = NULL;
    darwin_mailbox_lock();
    for (size_t i = 0; i < DARWIN_MAILBOX_MEMBERS; ++i) {
        const DarwinMailboxMember *member = &mailbox->members[i];
        if (!member->pid || member->trace.phase == KERNEL_PTRACE_EXITED || (pid && member->pid != pid)) continue;
        if (!process_signal && member->tid != target) continue;
        if (!chosen) chosen = member;
        if (member->tid != target) continue;
        chosen = member;
        break;
    }
    if (chosen && !(kill(chosen->pid, 0) < 0 && errno == ESRCH)) {
        result = kernel_cred_may_signal(kernel_task_cred(sender), chosen->credentials.uid, chosen->credentials.suid,
                                        (int)info->ssi_signo, session == chosen->session);
        if (!result) {
            result = enqueue(chosen, process_signal ? 0 : chosen->tid, info);
            if (result >= 0 && info->ssi_signo == 18) (void)kill(chosen->pid, SIGCONT);
        }
    }
    darwin_mailbox_unlock();
    if (result == 1) {
        __ulock_wake(UL_COMPARE_AND_WAIT_SHARED | ULF_WAKE_ALL, &mailbox->generation, 0);
        return 0;
    }
    return result;
}

static int take_message(int32_t pid, Message *out, uint32_t *seen) {
    darwin_mailbox_lock();
    *seen = atomic_load_explicit(&mailbox->generation, memory_order_acquire);
    Message *next = NULL;
    for (size_t i = 0; i < MESSAGES; ++i) {
        Message *message = &mailbox->messages[i];
        if (message->pid == pid && (!next || message->order < next->order)) next = message;
    }
    if (next) {
        *out = *next;
        next->pid = 0;
    }
    darwin_mailbox_unlock();
    return next != NULL;
}

static void *relay(void *argument) {
    KernelProcess *process = argument;
    KernelTask relay_task = {.process = process};
    for (;;) {
        uint32_t seen;
        Message message;
        kernel_lock_acquire(&relay_task, KSYS_LOCK_SIGNAL);
        int posted = take_message(process->pid, &message, &seen);
        darwin_ptrace_kick(process);
        if (atomic_exchange_explicit(&alarm_pending, 0, memory_order_acquire)) {
            enum { LINUX_SIGALRM = 14, LINUX_SI_KERNEL = 0x80 };
            const LinuxSignalfdSiginfo alarm = {.ssi_signo = LINUX_SIGALRM, .ssi_code = LINUX_SI_KERNEL};
            darwin_x86_post_local_signal(process, HOST_SIGNAL_PROCESS, process->pid, &alarm);
        }
        if (posted)
            darwin_x86_post_local_signal(process, message.tid ? HOST_SIGNAL_THREAD : HOST_SIGNAL_PROCESS,
                                         message.tid, &message.info);
        kernel_lock_release(&relay_task);
        if (!posted) __ulock_wait2(UL_COMPARE_AND_WAIT_SHARED, &mailbox->generation, seen, 0, 0);
    }
}

int darwin_signal_mailbox_start(KernelTask *leader, int32_t session, int32_t group) {
    // A host fork inherits the local flag but not the parent's interval timer.
    atomic_store_explicit(&alarm_pending, 0, memory_order_relaxed);
    darwin_signal_mailbox_remove(leader->process->pid, 0);
    int error = darwin_signal_mailbox_add(leader, session, group);
    if (error) return error;
    pthread_t thread;
    error = pthread_create(&thread, NULL, relay, leader->process);
    if (error) {
        darwin_signal_mailbox_remove(leader->process->pid, 0);
        return -linux_errno_from_posix(error);
    }
    pthread_detach(thread);
    return 0;
}
