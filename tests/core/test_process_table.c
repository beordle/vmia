// The process table (core/instance/process_table.h): id allocation, fork, exit and wait, reparenting,
// process groups, sessions and terminals, signal routing, the host's part (notices, waits, a lock
// whose holder died), and the table as bytes: copied away and back, and shared by real processes.

#include "check.h"
#include "linux_errno.h"
#include "core/personality.h"
#include "core/instance/process_table.h"
#include "core/instance/darwin_ptable.h"

#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

enum { SIGCHLD_ = 17, EXITED_0 = 0, EXITED_3 = 3 << 8, KILLED_9 = 9, CLD_EXITED_ = 1, CLD_STOPPED_ = 5 };

// The host's part, recorded: what it was told, and which host processes are gone.
static struct {
    KernelPidNotice notices[32];
    unsigned count;
    int64_t dead;
} seen;

static void record_notice(void *context, const KernelPidNotice *notice) {
    (void)context;
    if (seen.count < 32) seen.notices[seen.count++] = *notice;
}

static int host_alive(void *context, int64_t host) { return (void)context, host != seen.dead; }

static const KernelProcessTableHost recording = {.alive = host_alive, .notify = record_notice};

static KernelPidTable *new_table(KernelProcessTable *table, const KernelProcessTableHost *host) {
    struct { KernelPidTable table; KernelDarwinProcessArea darwin; } *memory = calloc(1, sizeof(*memory));
    KernelPidTable *records = &memory->table;
    kernel_ptable_format(records);
    kernel_ptable_darwin_format(records, &memory->darwin);
    kernel_ptable_attach(table, records, host, NULL);
    kernel_ptable_darwin_attach(table);
    seen.count = 0;
    return records;
}

static int32_t fork_of(KernelProcessTable *table, int32_t parent) {
    return kernel_ptable_add_process(table, 0, parent, SIGCHLD_, 1000 + parent, 0, NULL);
}

static void check_allocation(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    // The first process is 1 and leads a session; the next ids follow.
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "/bin/init"), 1);
    CHECK_EQ(fork_of(&table, 1), 2);
    CHECK_EQ(kernel_ptable_add_thread(&table, 2, 0, 77), 3);
    CHECK_EQ(kernel_ptable_add_thread(&table, 99, 0, 77), -LINUX_ESRCH);
    CHECK_EQ(fork_of(&table, 99), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_add_process(&table, 2, 1, SIGCHLD_, 0, 0, NULL), -LINUX_EEXIST);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&table, 1, &record), 0);
    CHECK_EQ(record.pgid, 1);
    CHECK_EQ(record.sid, 1);
    CHECK_EQ(record.parent, 0);
    CHECK(!strcmp(record.comm, "init"));
    CHECK_EQ(kernel_ptable_get(&table, 2, &record), 0);
    CHECK(!strcmp(record.comm, "init")); // a fork child runs its parent's program
    CHECK_EQ(record.parent, 1);
    // Ids wrap around to 300, and skip one still used as a process group's.
    records->last = KERNEL_PID_MAX - 1;
    CHECK_EQ(fork_of(&table, 1), 300);
    int32_t value;
    CHECK_EQ(kernel_ptable_job(&table, 300, JOB_SET_GROUP, 0, 0, 0, &value), 0);
    kernel_ptable_exit(&table, 300, EXITED_0);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, 300, KERNEL_WEXITED, &got, NULL), 300);
    records->last = KERNEL_PID_MAX - 1;
    CHECK_EQ(fork_of(&table, 1), 300); // nothing uses 300 now
    // The table fills up: then EAGAIN.
    int32_t last = 0;
    while ((last = kernel_ptable_add_thread(&table, 1, 0, 0)) > 0) {}
    CHECK_EQ(last, -LINUX_EAGAIN);
    CHECK_EQ(fork_of(&table, 1), -LINUX_EAGAIN);
    // The ids in order, for /proc: processes only, or threads too.
    int32_t ids[4];
    CHECK_EQ(kernel_ptable_list(&table, 0, 0, ids, 4), 3);
    CHECK_EQ(ids[0], 1);
    CHECK_EQ(ids[1], 2);
    CHECK_EQ(ids[2], 300);
    CHECK_EQ(kernel_ptable_list(&table, 2, 1, ids, 2), 2);
    CHECK_EQ(ids[0], 3);
    free(records);
}

static void check_exit_and_wait(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    int32_t child = fork_of(&table, 1), other = fork_of(&table, 1);
    KernelWaitResult got;
    uint32_t events;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED, &got, &events), 0);
    CHECK_EQ(kernel_ptable_wait_once(&table, child, -1, KERNEL_WEXITED, &got, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, 42, KERNEL_WEXITED, &got, NULL), -LINUX_ECHILD);
    int32_t exiting_thread = kernel_ptable_add_thread(&table, child, 0, 600);
    CHECK(exiting_thread > 0);
    kernel_ptable_begin_exit(&table, child);
    KernelSignalTarget target;
    CHECK_EQ(kernel_ptable_thread_target(&table, child, exiting_thread, &target), 0);
    CHECK(target.zombie);
    CHECK_EQ(kernel_ptable_kill_targets(&table, 1, child, &target, 1), 1);
    CHECK(target.zombie);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED | KERNEL_WNOHANG, &got, NULL), 0);
    kernel_ptable_exit(&table, child, EXITED_3);
    // The parent is told: its counter moved, and it gets SIGCHLD with the child's pid; then, once
    // that notice is out and the zombie waitable, a wake-only notice (no signal).
    CHECK_EQ(seen.count, 2);
    CHECK_EQ(seen.notices[1].pid, 1);
    CHECK_EQ(seen.notices[1].signal, 0);
    CHECK_EQ(seen.notices[0].pid, 1);
    CHECK_EQ(seen.notices[0].host, 500);
    CHECK(atomic_load(seen.notices[0].events) != events);
    CHECK_EQ(seen.notices[0].signal, SIGCHLD_);
    CHECK_EQ(seen.notices[0].info.ssi_pid, child);
    CHECK_EQ(seen.notices[0].info.ssi_code, CLD_EXITED_);
    CHECK_EQ(seen.notices[0].info.ssi_status, 3);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WUNTRACED, &got, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WCONTINUED | KERNEL_WNOHANG, &got, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WUNTRACED | KERNEL_WNOHANG, &got, NULL), 0);
    // WNOWAIT leaves the zombie; the next wait reaps it.
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WNOWAIT, &got, NULL), child);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, EXITED_3);
    CHECK_EQ(got.code, CLD_EXITED_);
    CHECK_EQ(got.value, 3);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), -LINUX_ECHILD);
    // A host process that dies without exiting through the table: the owner of the host child
    // marks it, with the host's status and times.
    CHECK_EQ(kernel_ptable_set_host(&table, other, 4242, 4242), 0);
    // The parent's word, after the child's own, keeps the child's host thread.
    CHECK_EQ(kernel_ptable_set_host(&table, other, 4242, 0), 0);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&table, other, &record), 0);
    CHECK_EQ(record.host_thread, 4242);
    CHECK_EQ(kernel_ptable_pid_of_host(&table, 4242), other);
    CHECK_EQ(kernel_ptable_pid_of_host(&table, 999999), 0);
    kernel_ptable_begin_exit(&table, other);
    kernel_ptable_exit_usage(&table, other, 3000000000, 500);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, other, KERNEL_WEXITED | KERNEL_WNOHANG, &got, NULL), 0);
    CHECK_EQ(kernel_ptable_host_exited(&table, 4242, KILLED_9, 2000000000, 1000, NULL, NULL, NULL), other);
    CHECK_EQ(kernel_ptable_host_exited(&table, 4242, KILLED_9, 0, 0, NULL, NULL, NULL), 0); // once
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, 0, KERNEL_WEXITED, &got, NULL), other);
    CHECK_EQ(got.status, KILLED_9);
    CHECK_EQ(got.code, 2); // CLD_KILLED
    CHECK_EQ(got.user_ns, 3000000000);
    CHECK_EQ(got.system_ns, 1000);
    // A process that exited through the table is only given its times when the host reaps it.
    int32_t third = fork_of(&table, 1);
    kernel_ptable_set_host(&table, third, 4343, 4343);
    kernel_ptable_exit(&table, third, EXITED_0);
    CHECK_EQ(kernel_ptable_host_exited(&table, 4343, KILLED_9, 5, 6, NULL, NULL, NULL), third);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, third, KERNEL_WEXITED, &got, NULL), third);
    CHECK_EQ(got.status, EXITED_0);
    CHECK_EQ(got.system_ns, 6);
    // A reaper killed between reaping its host child and reporting it (kernel_ptable_reap_begin):
    // the report of its own end hands out the child's, which then ends; and what the child was
    // reaping in turn. One that reported in time hands out nothing.
    {
        int32_t reaper = fork_of(&table, 1), child = fork_of(&table, reaper), grandchild = fork_of(&table, child);
        kernel_ptable_set_host(&table, reaper, 5001, 5001);
        kernel_ptable_set_host(&table, child, 5002, 5002);
        kernel_ptable_set_host(&table, grandchild, 5003, 5003);
        kernel_ptable_reap_begin(&table, 5002, 5003, KILLED_9);
        kernel_ptable_reap_begin(&table, 5001, 5002, KILLED_9);
        KernelPidReaping unfinished;
        CHECK_EQ(kernel_ptable_host_exited(&table, 5001, KILLED_9, 0, 0, NULL, NULL, &unfinished), reaper);
        CHECK_EQ(unfinished.pid, child);
        CHECK_EQ(unfinished.host, 5002);
        KernelPidReaping next;
        CHECK_EQ(kernel_ptable_reaped_exited(&table, &unfinished, NULL, NULL, &next), child);
        CHECK_EQ(next.pid, grandchild);
        CHECK_EQ(kernel_ptable_reaped_exited(&table, &unfinished, NULL, NULL, &next), 0); // once
        CHECK_EQ(next.pid, 0);
        CHECK_EQ(kernel_ptable_host_exited(&table, 5002, KILLED_9, 0, 0, NULL, NULL, &next), 0); // taken in
        CHECK_EQ(kernel_ptable_ending(&table, child), KERNEL_PID_SETTLED);
        CHECK_EQ(kernel_ptable_ending(&table, grandchild), KERNEL_PID_LIVE);
        kernel_ptable_reap_begin(&table, 5003, 5004, EXITED_0); // a host child no guest's: nothing
        kernel_ptable_reap_end(&table, 5003);
        CHECK_EQ(kernel_ptable_host_exited(&table, 5003, KILLED_9, 0, 0, NULL, NULL, &next), grandchild);
        CHECK_EQ(next.pid, 0);
        CHECK_EQ(kernel_ptable_ending(&table, grandchild), KERNEL_PID_SETTLED);
        CHECK_EQ(kernel_ptable_wait_once(&table, 1, reaper, KERNEL_WEXITED, &got, NULL), reaper);
        CHECK_EQ(got.status, KILLED_9);
        CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child); // reparented
        CHECK_EQ(got.status, KILLED_9);
        CHECK_EQ(kernel_ptable_wait_once(&table, 1, grandchild, KERNEL_WEXITED, &got, NULL), grandchild);
    }
    // A "clone" child (another exit signal) is seen only by __WCLONE or __WALL waits.
    int32_t clone = kernel_ptable_add_process(&table, 0, 1, 0, 0, 0, NULL);
    kernel_ptable_exit(&table, clone, EXITED_0);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED, &got, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WCLONE, &got, NULL), clone);
    // A parent that ignores SIGCHLD leaves no zombie.
    CHECK_EQ(kernel_ptable_flag(&table, 1, KERNEL_PID_NOCLDWAIT, 1), 0);
    int32_t silent = kernel_ptable_add_process(&table, 0, 1, 0, 0, 0, NULL);
    kernel_ptable_exit(&table, silent, EXITED_0);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, silent, KERNEL_WEXITED | KERNEL_WCLONE, &got, NULL), silent);
    int32_t execed = kernel_ptable_add_process(&table, 0, 1, 0, 0, 0, NULL);
    CHECK_EQ(kernel_ptable_exec(&table, execed, execed, "/bin/exec"), execed);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, execed, KERNEL_WEXITED | KERNEL_WCLONE, &got, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, execed, KERNEL_WEXITED, &got, NULL), 0);
    kernel_ptable_exit(&table, execed, EXITED_0);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, execed, KERNEL_WEXITED | KERNEL_WALL, &got, NULL), -LINUX_ECHILD);
    int32_t ignored = fork_of(&table, 1);
    kernel_ptable_exit(&table, ignored, EXITED_0);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WNOHANG, &got, NULL), -LINUX_ECHILD);
    free(records);
}

static void check_clone_signal_policy(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL), 1);
    kernel_ptable_caught_signal(&table, 1, SIGCHLD_, 1);
    unsigned policy = KERNEL_SIGCHLD_AUTOREAP | KERNEL_SIGCHLD_NOSTOP;
    kernel_ptable_sigchld(&table, 1, policy);

    KernelPidRecord record;
    int32_t ordinary = kernel_ptable_add_child(&table, 0, 1, SIGCHLD_, 0, 0);
    CHECK_EQ(kernel_ptable_get(&table, ordinary, &record), 0);
    CHECK_EQ(record.sigchld_policy, policy);
    CHECK(record.flags & KERNEL_PID_NOCLDWAIT);
    CHECK_EQ(record.caught_signals, UINT64_C(1) << (SIGCHLD_ - 1));

    int32_t cleared = kernel_ptable_add_child(&table, 0, 1, SIGCHLD_, 0, KERNEL_CHILD_CLEAR_SIGHAND);
    CHECK_EQ(kernel_ptable_get(&table, cleared, &record), 0);
    CHECK_EQ(record.sigchld_policy, 0);
    CHECK(!(record.flags & KERNEL_PID_NOCLDWAIT));
    CHECK_EQ(record.caught_signals, 0);

    kernel_ptable_caught_signal(&table, 1, SIGCHLD_, 0);
    kernel_ptable_sigchld(&table, 1, policy | KERNEL_SIGCHLD_IGNORE);
    int32_t ignored = kernel_ptable_add_child(&table, 0, 1, SIGCHLD_, 0, KERNEL_CHILD_CLEAR_SIGHAND);
    CHECK_EQ(kernel_ptable_get(&table, ignored, &record), 0);
    CHECK_EQ(record.sigchld_policy, KERNEL_SIGCHLD_IGNORE);
    CHECK(record.flags & KERNEL_PID_NOCLDWAIT);
    free(records);
}

static void check_clone_parent(void) {
    enum { SIGUSR1_ = 10 };
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "init"), 1);
    CHECK_EQ(kernel_ptable_add_child(&table, 0, 1, 0, 0, KERNEL_CHILD_INHERIT_PARENT), -LINUX_EINVAL);
    int32_t owner = kernel_ptable_add_thread(&table, 1, 0, 0);
    int32_t creator = kernel_ptable_add_process(&table, 0, owner, SIGUSR1_, 501, 0, "creator");
    int32_t group;
    CHECK_EQ(kernel_ptable_job(&table, creator, JOB_SET_SESSION, 0, 0, 0, &group), 0);
    CHECK_EQ(group, creator);
    KernelCredentials cred = kernel_cred_make(4000, 4000);
    CHECK_EQ(kernel_ptable_set_cred(&table, creator, &cred), 0);

    int32_t child = kernel_ptable_add_child(&table, 0, creator, SIGCHLD_, 502, KERNEL_CHILD_INHERIT_PARENT);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&table, child, &record), 0);
    CHECK_EQ(record.parent, 1);
    CHECK_EQ(record.parent_tid, owner);
    CHECK_EQ(record.exit_signal, SIGUSR1_);
    CHECK_EQ(record.pgid, creator);
    CHECK_EQ(record.sid, creator);
    CHECK_EQ(record.cred.uid, 4000);
    CHECK(!strcmp(record.comm, "creator"));
    CHECK_EQ(kernel_ptable_wait_once(&table, creator, child, KERNEL_WALL | KERNEL_WEXITED | KERNEL_WNOHANG,
                                     NULL, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WCLONE | KERNEL_WEXITED | KERNEL_WNOHANG |
                                     KERNEL_WNOTHREAD, NULL, NULL), -LINUX_ECHILD);
    kernel_ptable_exit(&table, creator, EXITED_0);
    CHECK_EQ(kernel_ptable_parent(&table, child), 1);
    kernel_ptable_exit(&table, child, EXITED_3);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&table, owner, child, KERNEL_WEXITED, &got, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, owner, child, KERNEL_WCLONE | KERNEL_WEXITED | KERNEL_WNOTHREAD,
                                     &got, NULL), child);
    CHECK_EQ(got.status, EXITED_3);

    int32_t init = fork_of(&table, 1);
    cred = kernel_cred_make(0, 0);
    CHECK_EQ(kernel_ptable_set_cred(&table, init, &cred), 0);
    CHECK_EQ(kernel_ptable_new_pid_namespace(&table, init, 1), 0);
    CHECK_EQ(kernel_ptable_add_child(&table, 0, init, 0, 0, KERNEL_CHILD_INHERIT_PARENT), -LINUX_EINVAL);
    free(records);
}

static void check_parentless_init_session(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    int32_t init = 501;
    KernelCredentials root = kernel_cred_make(0, 0);
    CHECK_EQ(kernel_ptable_add_process(&table, init, 0, SIGCHLD_, init, init, "/sbin/launchd"), init);
    CHECK_EQ(kernel_ptable_set_cred(&table, init, &root), 0);
    CHECK_EQ(kernel_ptable_new_pid_namespace(&table, init, 0), 0);
    CHECK_EQ(kernel_ptable_pid_visible(&table, init, init), 1);
    CHECK_EQ(kernel_ptable_group_visible(&table, init, init, 1), 0);
    int32_t session;
    CHECK_EQ(kernel_ptable_job(&table, init, JOB_SET_SESSION, 0, 0, 0, &session), 0);
    CHECK_EQ(session, init);
    CHECK_EQ(kernel_ptable_group_visible(&table, init, init, 1), 1);
    CHECK_EQ(kernel_ptable_job(&table, init, JOB_SET_SESSION, 0, 0, 0, &session), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_new_pid_namespace(&table, init, 0), -LINUX_EINVAL);
    free(records);
}

static void check_child_exit_identity(void) {
    KernelProcessTable table;
    KernelProcessTableHost mailbox = recording;
    mailbox.child_signal_mailbox = 1;
    KernelPidTable *records = new_table(&table, &mailbox);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL), 1);
    int32_t child = fork_of(&table, 1);

    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&table, child, &record), 0);
    record.cred.uid = 1234;
    CHECK_EQ(kernel_ptable_set_cred(&table, child, &record.cred), 0);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_AUTOREAP);
    kernel_ptable_exit(&table, child, EXITED_3);
    CHECK_EQ(kernel_ptable_get(&table, child, &record), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, NULL, NULL), -LINUX_ECHILD);
    LinuxSignalfdSiginfo info = {0};
    CHECK_EQ(kernel_ptable_take_child_signal(&table, child, &info, NULL), 0);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 1);
    CHECK_EQ(info.ssi_pid, (uint32_t)child);
    CHECK_EQ(info.ssi_uid, 1234);
    CHECK_EQ(info.ssi_status, 3);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);

    child = fork_of(&table, 1);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_IGNORE);
    kernel_ptable_exit(&table, child, EXITED_0);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_AUTOREAP);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);

    child = fork_of(&table, 1);
    kernel_ptable_exit(&table, child, EXITED_3);
    CHECK(kernel_ptable_needs_child_receiver(&table, 1));
    kernel_ptable_exit(&table, 1, EXITED_0);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);
    CHECK_EQ(records->child_signals[0].info.ssi_signo, 0);
    free(records);
}

static void check_exit_watch_identity(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL), 1);
    int32_t child = fork_of(&table, 1);
    int watch = kernel_ptable_watch(&table, 1, child, KERNEL_PROC_EXIT, NULL, 0);
    CHECK(watch > 0);
    KernelProcessLifecycle event = {0};
    CHECK_EQ(kernel_ptable_process_events(&table, child, watch, &event), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &event), 0);
    CHECK_EQ(event.events, 0);

    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_AUTOREAP);
    kernel_ptable_exit(&table, child, EXITED_3);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&table, child, &record), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, NULL, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &event), 0);
    CHECK_EQ(event.events, KERNEL_PROC_EXIT);
    CHECK(event.ended && event.revision);
    CHECK_EQ(event.status, EXITED_3);
    kernel_ptable_ack_process_events(&table, 1, watch, event.revision - 1);
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &event), 0);
    CHECK_EQ(event.events, KERNEL_PROC_EXIT);
    kernel_ptable_ack_process_events(&table, 1, watch, event.revision);
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &event), 0);
    CHECK_EQ(event.events, 0);
    kernel_ptable_unwatch(&table, 1, watch);
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &event), -LINUX_ESRCH);

    // Ignoring SIGCHLD does not cancel an independent lifecycle watch.
    child = fork_of(&table, 1);
    watch = kernel_ptable_watch(&table, 1, child, KERNEL_PROC_EXIT, NULL, 0);
    CHECK(watch > 0);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_IGNORE);
    kernel_ptable_exit(&table, child, EXITED_0);
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &event), 0);
    CHECK_EQ(event.events, KERNEL_PROC_EXIT);
    CHECK_EQ(event.status, EXITED_0);
    kernel_ptable_exit(&table, 1, EXITED_0);
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &event), -LINUX_ESRCH);
    if (watch > 0) CHECK_EQ(records->process_watches[watch - 1].observer, 0);
    free(records);
}

static void check_child_signal_mailbox(void) {
    const KernelProcessTableHost mailbox_host = {
        .child_signal_mailbox = 1, .alive = host_alive, .notify = record_notice,
    };
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &mailbox_host);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 500, NULL), 1);
    CHECK_EQ(kernel_ptable_child_receiver(&table, 1, 500, 501), 0);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_AUTOREAP);
    int32_t first = fork_of(&table, 1), second = fork_of(&table, 1);
    kernel_ptable_exit(&table, first, EXITED_3);
    kernel_ptable_exit(&table, second, EXITED_0);
    CHECK_EQ(seen.notices[0].child_receiver, 501);
    KernelWaitResult result;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, first, KERNEL_WEXITED, &result, NULL), -LINUX_ECHILD);
    LinuxSignalfdSiginfo info;
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 1);
    CHECK_EQ(info.ssi_pid, (uint32_t)first);
    CHECK_EQ(info.ssi_code, CLD_EXITED_);
    CHECK_EQ(info.ssi_status, 3);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);

    int32_t ignored = fork_of(&table, 1);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_IGNORE);
    kernel_ptable_exit(&table, ignored, EXITED_3);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, ignored, KERNEL_WEXITED, &result, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);

    int32_t stopped = fork_of(&table, 1);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_NOSTOP);
    kernel_ptable_stopped(&table, stopped, 19);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, stopped, KERNEL_WUNTRACED, &result, NULL), stopped);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);
    kernel_ptable_exit(&table, stopped, EXITED_3);
    CHECK_EQ(kernel_ptable_set_host(&table, 1, 510, 0), 0);
    CHECK_EQ(kernel_ptable_needs_child_receiver(&table, 1), 1);
    CHECK_EQ(kernel_ptable_child_receiver(&table, 1, 510, 511), 1);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 1);
    CHECK_EQ(info.ssi_pid, (uint32_t)stopped);
    free(records);
}

static void check_observed_child_job(void) {
    const KernelProcessTableHost host = {
        .child_signal_mailbox = 1, .alive = host_alive, .notify = record_notice,
    };
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &host);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 0, NULL), 1);
    int32_t creator = fork_of(&table, 1);
    int32_t child = kernel_ptable_add_child(&table, 0, creator, 0, 1002, KERNEL_CHILD_INHERIT_PARENT);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&table, child, &record), 0);
    KernelWaitSelector selection = {KERNEL_WAIT_PID, child};
    KernelWaitResult got;
    LinuxSignalfdSiginfo info;
    kernel_ptable_observe_child_job(&table, child, record.identity + 1, 19);
    CHECK_EQ(kernel_ptable_wait(&table, NULL, 1, selection, KERNEL_WUNTRACED | KERNEL_WNOHANG, &got), 0);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);

    kernel_ptable_observe_child_job(&table, child, record.identity, 19);
    CHECK_EQ(kernel_ptable_wait(&table, NULL, creator, selection, KERNEL_WUNTRACED | KERNEL_WNOHANG, &got), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait(&table, NULL, 1, selection, KERNEL_WUNTRACED | KERNEL_WNOWAIT | KERNEL_WNOHANG, &got), child);
    CHECK_EQ(got.status, (19 << 8) | 0x7f);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, creator, &info, NULL), 0);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 1);
    CHECK_EQ(info.ssi_pid, (uint32_t)child);
    CHECK_EQ(info.ssi_code, CLD_STOPPED_);
    CHECK_EQ(seen.notices[0].mailbox, 1);
    CHECK_EQ(kernel_ptable_wait(&table, NULL, 1, selection, KERNEL_WUNTRACED | KERNEL_WNOHANG, &got), child);

    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_NOSTOP);
    kernel_ptable_observe_child_job(&table, child, record.identity, 0);
    CHECK_EQ(kernel_ptable_wait(&table, NULL, 1, selection, KERNEL_WCONTINUED | KERNEL_WNOHANG, &got), child);
    CHECK_EQ(got.status, 0xffff);
    CHECK_EQ(kernel_ptable_take_child_signal(&table, 1, &info, NULL), 0);
    free(records);
}

static void check_stop_and_continue(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    int32_t child = fork_of(&table, 1);
    KernelWaitResult got;
    kernel_ptable_stopped(&table, child, 19);
    CHECK_EQ(seen.notices[0].info.ssi_code, CLD_STOPPED_);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED, &got, NULL), 0); // not WUNTRACED
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WUNTRACED, &got, NULL), child);
    CHECK_EQ(got.status, (19 << 8) | 0x7f);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WUNTRACED, &got, NULL), 0); // once
    kernel_ptable_stopped(&table, child, 0);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WCONTINUED, &got, NULL), child);
    CHECK_EQ(got.status, 0xffff);
    CHECK_EQ(got.value, 18);
    free(records);
}

static void check_wait_owner(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL), 1);
    int32_t creator = kernel_ptable_add_thread(&table, 1, 0, 501);
    int32_t survivor = kernel_ptable_add_thread(&table, 1, 0, 502);
    int32_t child = fork_of(&table, creator);
    CHECK_EQ(kernel_ptable_parent(&table, child), 1);
    kernel_ptable_exit(&table, child, EXITED_3);
    KernelWaitResult got;
    int owned = KERNEL_WEXITED | KERNEL_WNOTHREAD | KERNEL_WNOWAIT;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, owned, &got, NULL), -LINUX_ECHILD);
    CHECK_EQ(kernel_ptable_wait_once(&table, creator, child, owned, &got, NULL), child);
    CHECK_EQ(kernel_ptable_wait_once(&table, survivor, child, owned & ~KERNEL_WNOTHREAD, &got, NULL), child);
    kernel_ptable_remove_thread(&table, creator);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, owned, &got, NULL), child);
    kernel_ptable_remove_thread(&table, 1);
    CHECK_EQ(kernel_ptable_wait_once(&table, survivor, child, owned, &got, NULL), child);
    CHECK_EQ(kernel_ptable_exec(&table, 1, survivor, "/bin/exec"), 1);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, owned, &got, NULL), child);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED | KERNEL_WNOTHREAD, &got, NULL), child);
    CHECK_EQ(got.status, EXITED_3);
    free(records);
}

static void check_reparenting(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    int32_t shell = fork_of(&table, 1), job = fork_of(&table, shell);
    int32_t orphan = kernel_ptable_add_process(&table, 0, job, 0, 0, 0, NULL);
    int32_t zombie = kernel_ptable_add_process(&table, 0, job, 0, 0, 0, NULL);
    kernel_ptable_exit(&table, zombie, EXITED_3);
    seen.count = 0;
    // Without a subreaper, orphans go to the first process, which hears of the zombie among them.
    kernel_ptable_exit(&table, job, EXITED_0);
    CHECK_EQ(kernel_ptable_parent(&table, orphan), 1);
    KernelPidRecord adopted;
    CHECK_EQ(kernel_ptable_get(&table, orphan, &adopted), 0);
    CHECK_EQ(adopted.exit_signal, SIGCHLD_);
    CHECK_EQ(seen.count, 4); // two SIGCHLDs, then a wake-only notice for each
    CHECK_EQ(seen.notices[0].pid, 1);
    CHECK_EQ(seen.notices[0].info.ssi_pid, zombie);
    CHECK_EQ(seen.notices[1].pid, shell);
    CHECK_EQ(seen.notices[2].signal, 0);
    CHECK_EQ(seen.notices[3].signal, 0);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, zombie, KERNEL_WEXITED, &got, NULL), zombie);
    CHECK_EQ(got.status, EXITED_3);
    // A subreaper takes the orphans below it.
    CHECK_EQ(kernel_ptable_flag(&table, shell, KERNEL_PID_SUBREAPER, 1), 0);
    CHECK_EQ(kernel_ptable_flag(&table, shell, KERNEL_PID_SUBREAPER, -1), 1);
    int32_t middle = fork_of(&table, shell), below = fork_of(&table, middle);
    kernel_ptable_exit(&table, middle, EXITED_0);
    CHECK_EQ(kernel_ptable_parent(&table, below), shell);
    CHECK_EQ(kernel_ptable_parent(&table, 1), 0);
    free(records);
}

// The job control of Linux, as core/job_control.c's tests had it, on the table.
static int64_t job(KernelProcessTable *table, int32_t caller, enum GuestJobOperation operation, int32_t pid,
                   int32_t pgid) {
    int32_t value;
    int error = kernel_ptable_job(table, caller, operation, pid, 0, pgid, &value);
    return error ? error : value;
}

static void check_job_control(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 0, 0, NULL);
    int32_t shell = fork_of(&table, 1);
    CHECK_EQ(job(&table, shell, JOB_SET_SESSION, 0, 0), shell);
    int32_t child = fork_of(&table, shell);
    CHECK_EQ(job(&table, child, JOB_GET_GROUP, 0, 0), shell);
    CHECK_EQ(job(&table, child, JOB_GET_SESSION, 0, 0), shell);
    CHECK_EQ(job(&table, child, JOB_GET_GROUP, 999, 0), -LINUX_ESRCH);
    // A group of its own, then again (no change).
    CHECK_EQ(job(&table, child, JOB_SET_GROUP, 0, 0), 0);
    CHECK_EQ(job(&table, child, JOB_GET_GROUP, 0, 0), child);
    CHECK_EQ(job(&table, child, JOB_SET_GROUP, child, child), 0);
    CHECK_EQ(job(&table, child, JOB_SET_GROUP, 0, -1), -LINUX_EINVAL);
    CHECK_EQ(job(&table, child, JOB_SET_GROUP, -1, 0), -LINUX_ESRCH);
    // Back into the shell's group, in the same session; a group that does not exist is EPERM.
    CHECK_EQ(job(&table, child, JOB_SET_GROUP, 0, shell), 0);
    CHECK_EQ(job(&table, child, JOB_SET_GROUP, 0, 555), -LINUX_EPERM);
    // Not its child: ESRCH. Its child: the shell may move it, until it calls execve.
    CHECK_EQ(job(&table, child, JOB_SET_GROUP, shell, 0), -LINUX_ESRCH);
    CHECK_EQ(job(&table, shell, JOB_SET_GROUP, child, child), 0);
    CHECK_EQ(job(&table, child, JOB_GET_GROUP, 0, 0), child);
    CHECK_EQ(job(&table, child, JOB_EXEC, 0, 0), 0);
    CHECK_EQ(job(&table, shell, JOB_SET_GROUP, child, shell), -LINUX_EACCES);
    // A group leader cannot start a session; a process that leads none can, once.
    CHECK_EQ(job(&table, child, JOB_SET_SESSION, 0, 0), -LINUX_EPERM);
    int32_t second = fork_of(&table, shell);
    CHECK_EQ(job(&table, second, JOB_SET_SESSION, 0, 0), second);
    CHECK_EQ(job(&table, second, JOB_GET_SESSION, 0, 0), second);
    CHECK_EQ(job(&table, second, JOB_SET_SESSION, 0, 0), -LINUX_EPERM);
    CHECK_EQ(job(&table, second, JOB_SET_GROUP, 0, 0), -LINUX_EPERM); // a session leader
    // A group in another session: EPERM.
    CHECK_EQ(job(&table, shell, JOB_SET_GROUP, 0, second), -LINUX_EPERM);
    CHECK_EQ(job(&table, 4000, JOB_GET_GROUP, 0, 0), -LINUX_ESRCH);
    // The shell's id stays taken while its group lives on after it.
    kernel_ptable_exit(&table, shell, EXITED_0);
    KernelWaitResult got;
    kernel_ptable_wait_once(&table, 1, shell, KERNEL_WEXITED, &got, NULL);
    records->last = shell - 1;
    CHECK(fork_of(&table, 1) != shell);
    free(records);
}

static void check_terminals(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 0, 0, NULL);
    int32_t leader = fork_of(&table, 1), value;
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_TTY_ATTACH, 0, 7, 0, &value), -LINUX_EPERM); // not a leader
    job(&table, leader, JOB_SET_SESSION, 0, 0);
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_TTY_CURRENT, 0, 0, 0, &value), -LINUX_ENXIO);
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_TTY_ATTACH, 0, 7, 0, &value), 0);
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_TTY_CURRENT, 0, 0, 0, &value), 0);
    CHECK_EQ(value, 7);
    int32_t member = fork_of(&table, leader);
    CHECK_EQ(kernel_ptable_job(&table, member, JOB_TTY_GET_SESSION, 0, 7, 0, &value), 0);
    CHECK_EQ(value, leader);
    job(&table, member, JOB_SET_GROUP, 0, 0);
    CHECK_EQ(kernel_ptable_job(&table, member, JOB_TTY_SET_GROUP, 0, 7, member, &value), 0);
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_TTY_GET_GROUP, 0, 7, 0, &value), 0);
    CHECK_EQ(value, member);
    CHECK_EQ(kernel_ptable_job(&table, member, JOB_TTY_SET_GROUP, 0, 7, 1, &value), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_job(&table, member, JOB_TTY_SET_GROUP, 0, 7, 4000, &value), -LINUX_ESRCH);
    // Another session cannot take it; from outside, its session is seen through the master.
    CHECK_EQ(kernel_ptable_job(&table, 1, JOB_TTY_ATTACH, 0, 7, 0, &value), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_job(&table, 1, JOB_TTY_GET_SESSION, 0, 7, 0, &value), -LINUX_ENOTTY);
    CHECK_EQ(kernel_ptable_job(&table, 1, JOB_TTY_GET_SESSION, 1, 7, 0, &value), 0);
    CHECK_EQ(value, leader);
    // The session leader ends: the terminal hangs up for every member.
    kernel_ptable_exit(&table, leader, EXITED_0);
    CHECK_EQ(kernel_ptable_job(&table, member, JOB_TTY_CURRENT, 0, 0, 0, &value), -LINUX_ENXIO);
    CHECK_EQ(kernel_ptable_job(&table, 1, JOB_TTY_GET_SESSION, 1, 7, 0, &value), -LINUX_ENOTTY);
    free(records);
}

// What the table's own signals went to, in order: each is queued for its receiver
// (kernel_ptable_queue_signal), whose host process's doorbell rings (KernelProcessTable.ring);
// the ring takes what was queued.
static struct {
    int64_t hosts[16];
    int32_t pids[16];
    int signals[16];
    unsigned count;
} sent;

static void record_signal(KernelProcessTable *table, int64_t host) {
    for (int32_t pid = 1; pid < 2048; ++pid) {
        int32_t tid;
        LinuxSignalfdSiginfo info;
        while (kernel_ptable_take_signal(table, pid, &tid, &info)) {
            CHECK_EQ(tid, 0);
            if (info.ssi_code != 0x80) continue; // a child's SIGCHLD; the table's own are SI_KERNEL
            if (sent.count < 16)
                sent.hosts[sent.count] = host, sent.pids[sent.count] = pid, sent.signals[sent.count++] = (int)info.ssi_signo;
        }
    }
}

static const KernelProcessTableHost signalling = {.alive = host_alive, .notify = record_notice};

// A session leader on terminal `terminal` (host 100 * terminal + 1) with a job in a group of its
// own (host 100 * terminal + 2) in the foreground. Returns the leader; the job in *job.
static int32_t session_with_job(KernelProcessTable *table, uint32_t terminal, int32_t *job_out) {
    int32_t value, leader = fork_of(table, 1);
    job(table, leader, JOB_SET_SESSION, 0, 0);
    kernel_ptable_job(table, leader, JOB_TTY_ATTACH, 0, terminal, 0, &value);
    int32_t foreground = fork_of(table, leader);
    job(table, foreground, JOB_SET_GROUP, 0, 0);
    kernel_ptable_job(table, leader, JOB_TTY_SET_GROUP, 0, terminal, foreground, &value);
    kernel_ptable_set_host(table, leader, 100 * terminal + 1, 0);
    kernel_ptable_set_host(table, foreground, 100 * terminal + 2, 0);
    *job_out = foreground;
    return leader;
}

static void check_terminal_signals(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &signalling);
    table.ring = record_signal;
    sent.count = 0;
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 0, 0, NULL);
    int32_t foreground, value, leader = session_with_job(&table, 7, &foreground);
    // A typed character signals the foreground group, which alone is in the foreground.
    CHECK(kernel_ptable_in_foreground(&table, foreground, 7));
    CHECK(!kernel_ptable_in_foreground(&table, leader, 7));
    CHECK(!kernel_ptable_in_foreground(&table, foreground, 8));
    kernel_ptable_signal_foreground(&table, 7, 2);
    kernel_ptable_signal_foreground(&table, 8, 2); // no session's
    CHECK_EQ(sent.count, 1u);
    CHECK_EQ(sent.hosts[0], 702);
    CHECK_EQ(sent.pids[0], foreground);
    CHECK_EQ(sent.signals[0], 2);
    // A vfork child of the job runs on a thread of the job's host process, which is its host too:
    // the signal for each is queued for it, and that host process's doorbell rings for both.
    int32_t vforked = fork_of(&table, foreground);
    kernel_ptable_set_host(&table, vforked, 702, 7021);
    sent.count = 0;
    kernel_ptable_signal_foreground(&table, 7, 3);
    CHECK_EQ(sent.count, 2u);
    CHECK_EQ(sent.hosts[0], 702);
    CHECK_EQ(sent.hosts[1], 702);
    CHECK_EQ(sent.pids[0] + sent.pids[1], foreground + vforked);
    CHECK_EQ(sent.signals[0] + sent.signals[1], 6);
    kernel_ptable_discard(&table, vforked);
    // The background: the leader's group is orphaned (its parent is in another session); a job
    // whose parent is the leader is not.
    int32_t background = fork_of(&table, leader);
    job(&table, background, JOB_SET_GROUP, 0, 0);
    CHECK_EQ(kernel_ptable_terminal_background(&table, foreground, 7), 0);
    CHECK_EQ(kernel_ptable_terminal_background(&table, background, 7), 1);
    CHECK_EQ(kernel_ptable_terminal_background(&table, leader, 7), 2);
    CHECK_EQ(kernel_ptable_terminal_background(&table, 1, 7), 0); // not its terminal
    // TIOCNOTTY from the leader: SIGHUP and SIGCONT to the foreground group, and the session
    // loses the terminal.
    sent.count = 0;
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_TTY_DETACH, 0, 7, 0, &value), 0);
    CHECK_EQ(sent.count, 2u);
    CHECK_EQ(sent.hosts[0], 702);
    CHECK_EQ(sent.signals[0], 1);
    CHECK_EQ(sent.signals[1], 18);
    CHECK_EQ(kernel_ptable_job(&table, foreground, JOB_TTY_CURRENT, 0, 0, 0, &value), -LINUX_ENXIO);
    // The leader of a session with a terminal ends: SIGHUP alone, as for a pseudo-terminal.
    leader = session_with_job(&table, 9, &foreground);
    sent.count = 0;
    kernel_ptable_exit(&table, leader, EXITED_0);
    CHECK_EQ(sent.count, 1u);
    CHECK_EQ(sent.hosts[0], 902);
    CHECK_EQ(sent.signals[0], 1);
    CHECK_EQ(kernel_ptable_job(&table, foreground, JOB_TTY_CURRENT, 0, 0, 0, &value), -LINUX_ENXIO);
    // A parent that ends orphans its child's group, in which a process is stopped: SIGHUP and
    // SIGCONT. One that is not stopped gets nothing.
    int32_t session = fork_of(&table, 1);
    job(&table, session, JOB_SET_SESSION, 0, 0);
    for (int stop = 1; stop >= 0; --stop) {
        int32_t middle = fork_of(&table, session), child = fork_of(&table, middle);
        CHECK_EQ(job(&table, middle, JOB_SET_GROUP, child, 0), 0);
        kernel_ptable_set_host(&table, child, 5000 + stop, 0);
        if (stop) kernel_ptable_stopped(&table, child, 20);
        sent.count = 0;
        kernel_ptable_exit(&table, middle, EXITED_0);
        CHECK_EQ(sent.count, stop ? 2u : 0u);
        if (stop) {
            CHECK_EQ(sent.hosts[0], 5001);
            CHECK_EQ(sent.signals[0], 1);
            CHECK_EQ(sent.signals[1], 18);
        }
    }
    free(records);
}

// Signals queued for a process (kernel_ptable_queue_signal): a standard one once, a real-time one
// each time, in the order they were sent. A SIGCONT cancels the stops still on their way, as Linux
// decides when it is sent; a stop keeps the SIGCONT before it, which continues the process as it
// arrives (the receiver drops its delivery: core/task/sys_signal.c, stale_continue).
static void check_queued_signals(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    int32_t child = fork_of(&table, 1);
    const LinuxSignalfdSiginfo stop = {.ssi_signo = 19}, cont = {.ssi_signo = 18}, tstp = {.ssi_signo = 20},
                               usr1 = {.ssi_signo = 10}, rt = {.ssi_signo = 40};
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &stop), 0);
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &usr1), 0);
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &cont), 0);  // the stop goes
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &stop), 0);  // after the SIGCONT
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &usr1), 0);  // queued already
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &tstp), 0);
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &rt), 0);
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &rt), 0);
    CHECK_EQ(kernel_ptable_queue_signal(&table, 4000, 0, &usr1), -LINUX_ESRCH);
    const uint32_t expected[] = {10, 18, 19, 20, 40, 40};
    int32_t tid;
    LinuxSignalfdSiginfo info;
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        CHECK(kernel_ptable_take_signal(&table, child, &tid, &info));
        CHECK_EQ(info.ssi_signo, expected[i]);
    }
    CHECK(!kernel_ptable_take_signal(&table, child, &tid, &info));
    // Taken, a stop is no longer on its way: the next SIGCONT is queued, and the list is whole again.
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &cont), 0);
    CHECK_EQ(kernel_ptable_queue_signal(&table, child, 0, &usr1), 0);
    CHECK(kernel_ptable_take_signal(&table, child, &tid, &info));
    CHECK_EQ(info.ssi_signo, 18);
    CHECK(kernel_ptable_take_signal(&table, child, &tid, &info));
    CHECK_EQ(info.ssi_signo, 10);
    free(records);
}

static void check_signal_targets(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    int32_t shell = fork_of(&table, 1);
    job(&table, shell, JOB_SET_SESSION, 0, 0);
    int32_t a = fork_of(&table, shell), b = fork_of(&table, shell), c = fork_of(&table, shell);
    job(&table, a, JOB_SET_GROUP, 0, 0);
    job(&table, b, JOB_SET_GROUP, 0, a);
    kernel_ptable_set_host(&table, a, 2001, 2001);
    kernel_ptable_set_host(&table, b, 2002, 2002);
    int32_t thread = kernel_ptable_add_thread(&table, b, 0, 3002);
    KernelSignalTarget targets[KERNEL_PID_SLOTS];
    CHECK_EQ(kernel_ptable_kill_targets(&table, c, a, targets, KERNEL_PID_SLOTS), 1);
    CHECK_EQ(targets[0].host, 2001);
    // A thread's id names its process.
    CHECK_EQ(kernel_ptable_kill_targets(&table, c, thread, targets, KERNEL_PID_SLOTS), 1);
    CHECK_EQ(targets[0].id, b);
    CHECK_EQ(kernel_ptable_kill_targets(&table, c, -a, targets, KERNEL_PID_SLOTS), 2);
    CHECK_EQ(kernel_ptable_group_targets(&table, 1, targets, KERNEL_PID_SLOTS), 1);
    CHECK_EQ(targets[0].id, 1);
    CHECK_EQ(kernel_ptable_kill_targets(&table, a, 0, targets, KERNEL_PID_SLOTS), 2);
    CHECK_EQ(kernel_ptable_kill_targets(&table, c, -4000, targets, KERNEL_PID_SLOTS), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_kill_targets(&table, c, 4000, targets, KERNEL_PID_SLOTS), -LINUX_ESRCH);
    // -1: everyone but the first process and the caller.
    CHECK_EQ(kernel_ptable_kill_targets(&table, c, -1, targets, KERNEL_PID_SLOTS), 3);
    // Threads: by tid, in its process or not.
    KernelSignalTarget target;
    CHECK_EQ(kernel_ptable_thread_target(&table, b, thread, &target), 0);
    CHECK_EQ(target.host, 2002);
    CHECK_EQ(target.host_thread, 3002);
    CHECK_EQ(kernel_ptable_thread_target(&table, a, thread, &target), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_thread_target(&table, 0, b, &target), 0);
    CHECK_EQ(target.host_thread, 2002);
    // A zombie is there to be signalled, with nothing happening.
    kernel_ptable_exit(&table, a, EXITED_0);
    CHECK_EQ(kernel_ptable_kill_targets(&table, c, a, targets, KERNEL_PID_SLOTS), 1);
    CHECK(targets[0].zombie);
    free(records);
}

// execve from a thread that is not the first: the thread becomes the first, with the pid as tid.
static void check_exec(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "sh");
    int32_t one = kernel_ptable_add_thread(&table, 1, 0, 501), two = kernel_ptable_add_thread(&table, 1, 0, 502);
    CHECK_EQ(kernel_ptable_exec(&table, 1, two, "/usr/bin/env"), 1);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&table, 1, &record), 0);
    CHECK_EQ(record.host_thread, 502);
    CHECK(!strcmp(record.comm, "env"));
    CHECK(record.flags & KERNEL_PID_EXECED);
    CHECK_EQ(kernel_ptable_get(&table, one, &record), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_get(&table, two, &record), -LINUX_ESRCH);
    free(records);
}

// What /proc/PID shows of other processes: the program each published, its threads, its state.
static void check_programs(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    char *argv[] = {"/bin/sh", "-c", "sleep 1", NULL};
    CHECK_EQ(kernel_ptable_set_program(&table, 1, "/bin/sh", "/bin/busybox", 3, argv, NULL), 0);
    CHECK_EQ(kernel_ptable_set_program(&table, 99, "x", "/x", 0, NULL, NULL), -LINUX_ESRCH);
    // A fork child runs its parent's program until it calls execve.
    int32_t child = fork_of(&table, 1);
    int32_t thread = kernel_ptable_add_thread(&table, child, 0, 7), other = kernel_ptable_add_thread(&table, child, 0, 8);
    KernelPidView view;
    CHECK_EQ(kernel_ptable_view(&table, child, &view), 0);
    CHECK(!strcmp(view.task.comm, "sh") && !strcmp(view.program.exe, "/bin/busybox"));
    CHECK_EQ(view.program.cmdline_length, 19u);
    CHECK(!memcmp(view.program.cmdline, "/bin/sh\0-c\0sleep 1\0", 19));
    CHECK_EQ(view.threads, 3);
    CHECK_EQ(view.foreground, -1);
    CHECK_EQ(view.process.parent, 1);
    // A thread's view: its own record and name, its process's program.
    CHECK_EQ(kernel_ptable_set_comm(&table, thread, "worker-with-a-long-name"), 0);
    CHECK_EQ(kernel_ptable_view(&table, thread, &view), 0);
    CHECK(view.task.id == thread && view.process.id == child && !strcmp(view.task.comm, "worker-with-a-l"));
    int32_t ids[4];
    CHECK_EQ(kernel_ptable_threads(&table, child, ids, 4), 3);
    CHECK(ids[0] == child && ids[1] == thread && ids[2] == other);
    CHECK_EQ(kernel_ptable_threads(&table, child, ids, 2), 2);
    CHECK_EQ(kernel_ptable_threads(&table, thread, ids, 4), -LINUX_ESRCH);
    // Arguments are kept as far as they fit, the last cut short and still ended.
    char long_argument[400];
    memset(long_argument, 'a', sizeof(long_argument) - 1);
    long_argument[sizeof(long_argument) - 1] = 0;
    char *long_argv[] = {"prog", long_argument, NULL};
    char long_exe[KERNEL_PID_EXE + 10];
    memset(long_exe, 'e', sizeof(long_exe) - 1);
    long_exe[0] = '/';
    long_exe[sizeof(long_exe) - 1] = 0;
    CHECK_EQ(kernel_ptable_set_program(&table, child, "prog", long_exe, 2, long_argv, NULL), 0);
    CHECK_EQ(kernel_ptable_view(&table, child, &view), 0);
    CHECK_EQ(view.program.cmdline_length, (uint32_t)KERNEL_PID_CMDLINE);
    CHECK(!memcmp(view.program.cmdline, "prog\0aaa", 8) && !view.program.cmdline[KERNEL_PID_CMDLINE - 1]);
    CHECK_EQ(view.program.exe[0], 0); // too long to show
    // A zombie keeps its record until it is waited for; then its slot is clean for the next one.
    kernel_ptable_exit(&table, child, EXITED_3);
    CHECK_EQ(kernel_ptable_view(&table, child, &view), 0);
    CHECK_EQ(view.process.state, KERNEL_PID_ZOMBIE);
    CHECK_EQ(view.threads, 1);
    CHECK_EQ(kernel_ptable_view(&table, thread, &view), -LINUX_ESRCH);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    for (unsigned slot = 0; slot < KERNEL_PID_SLOTS; ++slot)
        if (!records->records[slot].id) CHECK_EQ(records->programs[slot].cmdline_length, 0u);
    free(records);
}

// The table is its bytes: a copy taken (a snapshot) and attached elsewhere answers the same.
static void check_serialization(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "init");
    int32_t child = fork_of(&table, 1);
    job(&table, child, JOB_SET_GROUP, 0, 0);
    kernel_ptable_exit(&table, child, EXITED_3);
    KernelPidTable *snapshot = malloc(sizeof(*snapshot));
    memcpy(snapshot, records, sizeof(*records));
    memset(records, 0xa5, sizeof(*records)); // the original is gone
    KernelPidTable *restored = malloc(sizeof(*restored));
    memcpy(restored, snapshot, sizeof(*restored));
    restored->personality_area = 0; // the table alone was copied
    CHECK_EQ(kernel_ptable_check(restored), 0);
    KernelProcessTable again;
    kernel_ptable_attach(&again, restored, NULL, NULL);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&again, 1, -child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, EXITED_3);
    CHECK_EQ(fork_of(&again, 1), child + 1);
    restored->version = 99;
    CHECK_EQ(kernel_ptable_check(restored), -LINUX_EINVAL);
    free(snapshot);
    free(restored);
    free(records);
}

// The listing is in order of id wherever the records are, and in parts it gives each id once.
static void check_list_order(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 500, NULL), 1);
    // Ids far apart whose slots are in another order.
    const int32_t made[] = {70000, 9, 40000, 3, 8193, 20000, 2, 5000};
    const int32_t expected[] = {1, 2, 3, 9, 5000, 8193, 20000, 40000, 70000};
    enum { COUNT = sizeof(expected) / sizeof(expected[0]) };
    for (unsigned i = 0; i < sizeof(made) / sizeof(made[0]); ++i)
        CHECK_EQ(kernel_ptable_add_process(&table, made[i], 1, SIGCHLD_, 600 + (int)i, 0, NULL), made[i]);
    int32_t ids[COUNT + 1];
    for (int part = 1; part <= COUNT + 1; ++part) {
        int total = 0, count;
        for (int32_t after = 0; (count = kernel_ptable_list(&table, after, 0, ids, part)) > 0; after = ids[count - 1])
            for (int i = 0; i < count && total < COUNT; ++i) CHECK_EQ(ids[i], expected[total++]);
        CHECK_EQ(total, COUNT);
    }
    CHECK_EQ(kernel_ptable_list(&table, 0, 0, ids, 0), 0);
    CHECK_EQ(kernel_ptable_list(&table, 70000, 0, ids, COUNT), 0);
    free(records);
}

// A holder that died with the lock taken does not wedge the table.
static void check_dead_holder(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 500, NULL), 1);
    const int32_t owners[] = {2, KERNEL_PID_MAX, 90000};
    // An old build spins indefinitely on a lock owned by a high guest PID.
    alarm(5);
    for (unsigned i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i) {
        int32_t owner = owners[i];
        CHECK_EQ(kernel_ptable_add_process(&table, owner, 1, SIGCHLD_, 666, 666, NULL), owner);
        table.self = owner;
        kernel_ptable_lock_word(&table, &records->lock);
        // It ended in the middle of a change of the index of live records, which is made again.
        memset(records->id_heads, 0xff, sizeof(records->id_heads));
        memset(records->live_bitmap, 0, sizeof(records->live_bitmap));
        seen.dead = 666;
        table.self = 1;
        CHECK_EQ(kernel_ptable_parent(&table, owner), 1);
        CHECK_EQ(atomic_load(&records->lock), 0);
        KernelPidRecord missing;
        CHECK_EQ(kernel_ptable_get(&table, owner + 1, &missing), -LINUX_ESRCH);
        int32_t ids[8];
        CHECK_EQ(kernel_ptable_list(&table, 0, 0, ids, 8), (int)i + 2);
        seen.dead = 0;
    }

    // The supervisor knows this host before its worker's guest record is published.
    KernelProcessTable starting;
    kernel_ptable_attach(&starting, records, &recording, NULL);
    kernel_ptable_darwin_attach(&starting);
    starting.lock_host = 91000;
    kernel_ptable_lock_word(&starting, &records->lock);
    seen.dead = starting.lock_host;
    CHECK_EQ(kernel_ptable_parent(&table, 1), 0);
    CHECK_EQ(atomic_load(&records->lock), 0);
    seen.dead = 0;

    // A death after taking an object lock can auto-reap the guest before
    // another worker tries to recover the lock.
    KernelProcessTable child;
    kernel_ptable_attach(&child, records, &recording, NULL);
    kernel_ptable_darwin_attach(&child);
    child.lock_host = 91900;
    child.self = kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, child.lock_host, 0, NULL);
    CHECK(child.self > 1);
    kernel_ptable_sigchld(&table, 1, KERNEL_SIGCHLD_AUTOREAP);
    _Atomic uint32_t object_lock = 0;
    kernel_ptable_lock_word(&child, &object_lock);
    seen.dead = child.lock_host;
    CHECK_EQ(kernel_ptable_host_exited(&table, child.lock_host, KILLED_9, 0, 0, NULL, NULL, NULL), child.self);
    KernelPidRecord gone;
    CHECK_EQ(kernel_ptable_get(&table, child.self, &gone), -LINUX_ESRCH);
    CHECK(!kernel_ptable_try_lock_word(&table, &object_lock));
    table.lock_host = 500;
    kernel_ptable_lock_word(&table, &object_lock);
    kernel_ptable_unlock_word(&object_lock);
    CHECK(kernel_ptable_try_lock_word(&table, &object_lock));
    kernel_ptable_unlock_word(&object_lock);
    seen.dead = 0;
    alarm(0);
    kernel_ptable_after_fork(); // synthetic dead-holder locks above intentionally omitted unlock
    free(records);
}

// ---- Several real processes over shared memory --------------------------------------------------

static int futex_wait(void *context, struct KernelTask *task, _Atomic uint32_t *events, uint32_t seen_value) {
    (void)context, (void)task;
    syscall(SYS_futex, (uint32_t *)events, FUTEX_WAIT, seen_value, NULL, NULL, 0);
    return 0;
}

static void futex_wake(void *context, const KernelPidNotice *notice) {
    (void)context;
    syscall(SYS_futex, (uint32_t *)notice->events, FUTEX_WAKE, 1 << 30, NULL, NULL, 0);
}

static void yield_host(void) { sched_yield(); }

static const KernelProcessTableHost shared_host = {.yield = yield_host, .wait = futex_wait, .notify = futex_wake};

static void check_shared_processes(void) {
    KernelPidTable *records =
        mmap(NULL, sizeof(*records), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(records != MAP_FAILED);
    if (records == MAP_FAILED) return;
    kernel_ptable_format(records);
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, &shared_host, NULL);
    table.self = kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, getpid(), getpid(), "parent");
    enum { CHILDREN = 8, ROUNDS = 200 };
    int32_t guest[CHILDREN];
    pid_t host[CHILDREN];
    for (int index = 0; index < CHILDREN; ++index) {
        guest[index] = kernel_ptable_add_process(&table, 0, 1, SIGCHLD_, 0, 0, NULL);
        host[index] = fork();
        if (host[index] == 0) {
            // Each child takes the lock again and again, then ends through the table.
            table.self = guest[index];
            kernel_ptable_set_host(&table, guest[index], getpid(), getpid());
            for (int round = 0; round < ROUNDS; ++round) {
                int32_t value;
                kernel_ptable_job(&table, guest[index], JOB_GET_GROUP, 0, 0, 0, &value);
            }
            kernel_ptable_exit(&table, guest[index], (index + 1) << 8);
            _exit(0);
        }
    }
    // The parent sleeps in the table's wait until each child has ended, in whatever order.
    int total = 0;
    for (int index = 0; index < CHILDREN; ++index) {
        KernelWaitResult got;
        int32_t pid = kernel_ptable_wait(&table, NULL, 1, kernel_wait4_selector(-1), KERNEL_WEXITED, &got);
        CHECK(pid > 1);
        total += got.status >> 8;
    }
    CHECK_EQ(total, CHILDREN * (CHILDREN + 1) / 2);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait(&table, NULL, 1, kernel_wait4_selector(-1), KERNEL_WEXITED, &got), -LINUX_ECHILD);
    for (int index = 0; index < CHILDREN; ++index) waitpid(host[index], NULL, 0);
    munmap(records, sizeof(*records));
}

// A zombie whose SIGCHLD is still on its way is not waitable: the parent cannot reap a child before
// it is sent the child's signal (KERNEL_PID_NOTICE_PENDING).
static struct {
    KernelProcessTable *table;
    int32_t parent, found;
    unsigned received;
} pending;

static void notice_then_look(void *context, const KernelPidNotice *notice) {
    record_notice(context, notice);
    KernelWaitResult got;
    if (notice->signal && notice->pid == pending.parent)
        pending.found = kernel_ptable_wait_once(pending.table, pending.parent, -1, KERNEL_WEXITED | KERNEL_WNOHANG,
                                                &got, NULL);
}

static void count_receive(void *context) { (void)context, ++pending.received; }

static const KernelProcessTableHost looking = {.alive = host_alive, .notify = notice_then_look,
                                               .receive = count_receive};

static KernelPidRecord *record_of(KernelPidTable *records, int32_t id) {
    for (unsigned index = 0; index < KERNEL_PID_SLOTS; ++index)
        if (records->records[index].id == id && records->records[index].state != KERNEL_PID_FREE)
            return &records->records[index];
    return NULL;
}

static void check_notice_pending(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &looking);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    pending.table = &table;
    pending.parent = 1;
    pending.found = -1;
    int32_t child = fork_of(&table, 1);
    kernel_ptable_exit(&table, child, EXITED_3);
    CHECK_EQ(pending.found, 0); // hidden while its SIGCHLD went out
    CHECK_EQ(seen.count, 2);
    CHECK_EQ(seen.notices[1].signal, 0); // then the wake that makes it waitable
    // A wait that finds it first hands this process what the host holds for it.
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait(&table, NULL, 1, kernel_wait4_selector(-1), KERNEL_WEXITED, &got), child);
    CHECK_EQ(pending.received, 1);
    CHECK_EQ(kernel_ptable_wait(&table, NULL, 1, kernel_wait4_selector(-1), KERNEL_WEXITED | KERNEL_WNOHANG, &got), -LINUX_ECHILD);
    CHECK_EQ(pending.received, 1);
    // A process that ended itself and whose host process died before the notice was out (the flag
    // still set): the host's end sends the notice, and the zombie becomes waitable.
    pending.found = -1;
    int32_t stuck = fork_of(&table, 1);
    kernel_ptable_set_host(&table, stuck, 4444, 4444);
    kernel_ptable_exit(&table, stuck, EXITED_0);
    record_of(records, stuck)->flags |= KERNEL_PID_NOTICE_PENDING;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WNOHANG, &got, NULL), 0);
    seen.count = 0;
    CHECK_EQ(kernel_ptable_host_exited(&table, 4444, KILLED_9, 0, 0, NULL, NULL, NULL), stuck);
    CHECK_EQ(seen.count, 2);
    CHECK_EQ(seen.notices[0].signal, SIGCHLD_);
    CHECK_EQ(seen.notices[0].info.ssi_status, 0);
    CHECK_EQ(pending.found, 0);
    CHECK(!(record_of(records, stuck)->flags & KERNEL_PID_NOTICE_PENDING));
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, -1, KERNEL_WEXITED | KERNEL_WNOHANG, &got, NULL), stuck);
    CHECK_EQ(got.status, EXITED_0);
    free(records);
}

// Robust list heads are taken once, by process or by host process.
static struct {
    int32_t tids[8];
    uint64_t heads[8];
    unsigned count;
} taken;

static void take_one(void *context, int32_t tid, uint64_t head) {
    (void)context;
    if (taken.count < 8) taken.tids[taken.count] = tid, taken.heads[taken.count++] = head;
}

static void check_robust_lists(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    int32_t a = fork_of(&table, 1), b = fork_of(&table, 1);
    kernel_ptable_set_host(&table, a, 600, 600);
    kernel_ptable_set_host(&table, b, 700, 700);
    int32_t a2 = kernel_ptable_add_thread(&table, a, 0, 601);
    CHECK_EQ(kernel_ptable_set_robust_list(&table, a, 0x1000), 0);
    CHECK_EQ(kernel_ptable_set_robust_list(&table, a2, 0x2000), 0);
    CHECK_EQ(kernel_ptable_set_robust_list(&table, b, 0x3000), 0);
    CHECK_EQ(kernel_ptable_set_robust_list(&table, 999, 0x4000), -LINUX_ESRCH);
    CHECK(kernel_ptable_host_has_robust_lists(&table, 600));
    CHECK(!kernel_ptable_host_has_robust_lists(&table, 500));
    // By host process: both threads of `a`, and not `b`.
    kernel_ptable_take_robust_lists(&table, 0, 600, take_one, NULL);
    CHECK_EQ(taken.count, 2);
    CHECK_EQ(taken.tids[0] + taken.tids[1], a + a2);
    CHECK_EQ(taken.heads[0] + taken.heads[1], 0x3000);
    CHECK(!kernel_ptable_host_has_robust_lists(&table, 600));
    // Once: a second walker finds nothing.
    kernel_ptable_take_robust_lists(&table, a, 0, take_one, NULL);
    CHECK_EQ(taken.count, 2);
    // By process id.
    kernel_ptable_take_robust_lists(&table, b, 0, take_one, NULL);
    CHECK_EQ(taken.count, 3);
    CHECK_EQ(taken.tids[2], b);
    CHECK_EQ(taken.heads[2], 0x3000);
    CHECK(!kernel_ptable_host_has_robust_lists(&table, 700));
    free(records);
}

// The core dump bit of a status a signal ends: the table's, from the process's RLIMIT_CORE and
// dumpability, whatever the host reported; a fork child inherits both, execve makes it dumpable.
static void check_core_dumps(void) {
    enum { SIGQUIT_ = 3, SIGTERM_ = 15, CORE = 0x80, PAGE = 4096 };
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    uint64_t limit[2], old[2];
    CHECK_EQ(kernel_ptable_core_limit(&table, 1, NULL, old, 0), 0);
    CHECK_EQ(old[0], 0); // Linux's init: no core dumps, any soft limit allowed
    CHECK_EQ(old[1], UINT64_MAX);
    CHECK_EQ(kernel_ptable_dumpable(&table, 1, -1), 1);
    KernelWaitResult got;
    // No limit: no core, even where the host says it dumped one.
    int32_t child = fork_of(&table, 1);
    kernel_ptable_exit(&table, child, SIGQUIT_ | CORE);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, SIGQUIT_);
    CHECK_EQ(got.code, 2); // CLD_KILLED
    // A page or more: a core for SIGQUIT, from a host death too, and none for SIGTERM.
    limit[0] = limit[1] = PAGE;
    CHECK_EQ(kernel_ptable_core_limit(&table, 1, (uint64_t[2]){PAGE + 1, PAGE}, NULL, 0), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_core_limit(&table, 1, limit, old, 0), 0);
    CHECK_EQ(kernel_ptable_core_limit(&table, 1, (uint64_t[2]){PAGE, PAGE + 1}, NULL, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_core_limit(&table, 1, (uint64_t[2]){PAGE - 1, PAGE}, NULL, 0), 0);
    child = fork_of(&table, 1);
    kernel_ptable_exit(&table, child, SIGQUIT_);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, SIGQUIT_); // below a page
    CHECK_EQ(kernel_ptable_core_limit(&table, 1, limit, NULL, 0), 0);
    child = fork_of(&table, 1);
    kernel_ptable_set_host(&table, child, 4242, 4242);
    CHECK_EQ(kernel_ptable_host_exited(&table, 4242, SIGQUIT_, 0, 0, NULL, NULL, NULL), child);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, SIGQUIT_ | CORE);
    CHECK_EQ(got.code, 3); // CLD_DUMPED
    child = fork_of(&table, 1);
    kernel_ptable_exit(&table, child, SIGTERM_ | CORE);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, SIGTERM_);
    // Not dumpable: no core, in a fork child too; a new program is dumpable again.
    CHECK_EQ(kernel_ptable_dumpable(&table, 1, 0), 0);
    child = fork_of(&table, 1);
    CHECK_EQ(kernel_ptable_dumpable(&table, child, -1), 0);
    CHECK_EQ(kernel_ptable_core_limit(&table, child, NULL, old, 0), 0);
    CHECK_EQ(old[0], PAGE);
    int32_t runs_program = fork_of(&table, 1);
    kernel_ptable_exec(&table, runs_program, runs_program, "app");
    CHECK_EQ(kernel_ptable_dumpable(&table, runs_program, -1), 1);
    kernel_ptable_exit(&table, child, SIGQUIT_);
    kernel_ptable_exit(&table, runs_program, SIGQUIT_);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, SIGQUIT_);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, runs_program, KERNEL_WEXITED, &got, NULL), runs_program);
    CHECK_EQ(got.status, SIGQUIT_ | CORE);
    free(records);
}

// A signal's default action ends a process (kernel_ptable_dying), and its host process exits
// instead of dying of it (a caged Linux worker that cannot signal itself, on a kernel without
// PIDFD_SELF_THREAD): its parent's wait still sees the signal, with the core bit the table decides.
static void check_kernel_verdict(void) {
    enum { SIGABRT_ = 6, CORE = 0x80, PAGE = 4096 };
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    CHECK_EQ(kernel_ptable_core_limit(&table, 1, (uint64_t[2]){PAGE, PAGE}, NULL, 0), 0);
    KernelWaitResult got;
    int32_t child = fork_of(&table, 1);
    kernel_ptable_set_host(&table, child, 4545, 4545);
    kernel_ptable_dying(&table, child, SIGABRT_);
    CHECK_EQ(kernel_ptable_host_exited(&table, 4545, (128 + SIGABRT_) << 8, 0, 0, NULL, NULL, NULL), child);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, SIGABRT_ | CORE);
    CHECK_EQ(got.code, 3); // CLD_DUMPED
    // Without a verdict the host's word stands: an exit is an exit.
    child = fork_of(&table, 1);
    kernel_ptable_set_host(&table, child, 4646, 4646);
    CHECK_EQ(kernel_ptable_host_exited(&table, 4646, (128 + SIGABRT_) << 8, 0, 0, NULL, NULL, NULL), child);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    CHECK_EQ(got.status, (128 + SIGABRT_) << 8);
    free(records);
}

static void check_darwin_first_program(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 500, "client"), 1);
    table.self = 1;
    KernelPidRecord before, after;
    CHECK_EQ(kernel_ptable_get(&table, 1, &before), 0);
    CHECK_EQ(kernel_ptable_darwin_start_client(&table), 500);
    CHECK_EQ(table.self, 500);
    CHECK_EQ(kernel_ptable_pid_of_host(&table, 500), 500);
    CHECK_EQ(kernel_ptable_get(&table, 1, &after), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_get(&table, 500, &after), 0);
    CHECK_EQ(after.identity, before.identity);
    CHECK_EQ(after.tgid, 500);
    CHECK_EQ(after.pgid, 500);
    CHECK_EQ(after.sid, 500);
    CHECK_EQ(kernel_ptable_add_thread(&table, 500, 0, 501), 2);
    CHECK_EQ(kernel_ptable_darwin_start_client(&table), -LINUX_EINVAL);
    free(records);

    records = new_table(&table, NULL);
    records->flags |= KERNEL_PID_TABLE_DARWIN_BOOT;
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 600, 600, "launchd"), 1);
    table.self = 1;
    CHECK_EQ(kernel_ptable_darwin_start_client(&table), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_pid_of_host(&table, 600), 1);
    free(records);
}

// The first program decides whose programs an instance runs.
static void check_admit(void) {
    enum { OTHER = KERNEL_PERSONALITY_LINUX + 1 };
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    CHECK_EQ(kernel_ptable_admit(&table, KERNEL_PERSONALITY_LINUX), 0);
    CHECK_EQ(kernel_ptable_admit(&table, OTHER), -LINUX_ENOEXEC);
    CHECK_EQ(kernel_ptable_admit(&table, KERNEL_PERSONALITY_LINUX), 0);
    free(records);
    records = new_table(&table, NULL);
    CHECK_EQ(kernel_ptable_admit(&table, OTHER), 0);
    CHECK_EQ(kernel_ptable_admit(&table, KERNEL_PERSONALITY_LINUX), -LINUX_ENOEXEC);
    free(records);
}

// Processes that no Darwin program has to do with never touch Darwin's area; one that has a state
// hands it to its children, and it goes with the record.
static void check_darwin_area(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    const KernelDarwinProcessArea *area = kernel_ptable_darwin_area(records);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "init"), 1);
    for (int i = 0; i < 40; ++i) {
        int32_t child = fork_of(&table, 1);
        CHECK(child > 0 && kernel_ptable_add_thread(&table, child, 0, 77) > 0);
        CHECK_EQ(kernel_ptable_set_program(&table, child, "sh", "/bin/sh", 0, NULL, NULL), 0);
        KernelPidRecord record;
        KernelDarwinRecord state;
        CHECK_EQ(kernel_ptable_darwin_get(&table, child, &record, &state), 0);
        CHECK_EQ(state.identity, 0);
        CHECK_EQ(kernel_ptable_darwin_sandbox_fork(&table, child), 0);
        if (i % 2) kernel_ptable_discard(&table, child);
    }
    const unsigned char *bytes = (const unsigned char *)area;
    size_t touched = 0;
    for (size_t i = 0; i < offsetof(KernelDarwinProcessArea, entitlements); ++i) touched += bytes[i] != 0;
    for (size_t i = offsetof(KernelDarwinProcessArea, records); i < sizeof(*area); ++i) touched += bytes[i] != 0;
    CHECK_EQ(touched, 0);

    int32_t parent = fork_of(&table, 1);
    const uint8_t uuid[16] = {1, 2, 3};
    CHECK_EQ(kernel_ptable_set_program(&table, parent, "app", "/bin/app", 0, NULL, uuid), 0);
    const uint8_t digest[20] = {1};
    kernel_ptable_finish_darwin_exec(&table, parent, 0, NULL, 0, NULL, 0, digest, "org.example.test", NULL, 1, 7);
    int32_t child = fork_of(&table, parent);
    KernelPidRecord record;
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&table, child, &record, &state), 0);
    CHECK_EQ(state.build_platform, 7);
    CHECK(!memcmp(state.executable_uuid, uuid, sizeof(uuid)));
    KernelDarwinEntitlements signature = {0};
    CHECK_EQ(kernel_ptable_darwin_signature(&table, child, child, 0, NULL, &signature, KERNEL_DARWIN_SIGNING_METADATA), 0);
    CHECK(!strcmp(signature.identity, "org.example.test"));
    KernelPidRecord *slot = NULL;
    for (size_t i = 0; i < KERNEL_PID_SLOTS; ++i)
        if (records->records[i].state != KERNEL_PID_FREE && records->records[i].id == child) slot = &records->records[i];
    CHECK(slot && kernel_ptable_darwin_peek(records, slot)->identity == slot->identity);
    kernel_ptable_discard(&table, child);
    CHECK_EQ(area->records[slot - records->records].identity, 0);
    free(records);
}

static void check_darwin_coalitions(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, "launchd"), 1);
    uint64_t resource, jetsam;
    CHECK_EQ(kernel_ptable_create_coalition(&table, 1, 0x400, &resource), 0);
    CHECK_EQ(kernel_ptable_create_coalition(&table, 1, 0x410, &jetsam), 0);
    CHECK(resource && jetsam && resource != jetsam);
    CHECK_EQ(kernel_ptable_name_coalition(&table, 1, jetsam, "service"), 0);
    CHECK_EQ(kernel_ptable_name_coalition(&table, 1, resource, "service"), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_set_coalition_write_limit(&table, 1, jetsam, 1), -LINUX_EINVAL);
    CHECK_EQ(kernel_ptable_set_coalition_write_limit(&table, 1, resource, 1), 0);
    CHECK_EQ(kernel_ptable_charge_coalition_write(&table, resource, 1024), 0);
    CHECK_EQ(kernel_ptable_charge_coalition_write(&table, resource, (1u << 20) - 1024), 1u << 20);
    CHECK_EQ(kernel_ptable_charge_coalition_write(&table, resource, 1), 0);
    int32_t child = fork_of(&table, 1);
    KernelDarwinCoalitionMembership membership = {.id = {resource, jetsam}, .role = {1, 1}};
    CHECK_EQ(kernel_ptable_join_spawn_coalitions(&table, child, &membership), 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, child, resource, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 0), 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 1), -LINUX_EBUSY);
    int32_t grandchild = fork_of(&table, child);
    KernelPidRecord record;
    KernelDarwinRecord state;
    CHECK_EQ(kernel_ptable_darwin_get(&table, grandchild, &record, &state), 0);
    CHECK_EQ(state.coalitions.id[0], resource);
    CHECK_EQ(state.coalitions.role[0], 0);
    CHECK_EQ(kernel_ptable_join_spawn_coalitions(&table, fork_of(&table, 1), &membership), -LINUX_ESRCH);
    kernel_ptable_exit(&table, child, 0);
    kernel_ptable_exit(&table, grandchild, 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 1), 0);
    CHECK_EQ(kernel_ptable_end_coalition(&table, 1, resource, 1), -LINUX_ESRCH);
    free(records);
}

// A process a pidfd names keeps its wait status past its reaping (PIDFD_INFO_EXIT), by the identity
// of its allocation; one no pidfd names does not, and the table keeps the last KERNEL_PID_EXITS.
static void check_reaped_status(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    int32_t named = fork_of(&table, 1), unnamed = fork_of(&table, 1);
    KernelPidRecord record, other;
    CHECK_EQ(kernel_ptable_get(&table, named, &record), 0);
    CHECK_EQ(kernel_ptable_get(&table, unnamed, &other), 0);
    kernel_ptable_pidfd_made(&table, named, record.identity + 1); // not that allocation: nothing
    CHECK_EQ(kernel_ptable_get(&table, named, &record), 0);
    CHECK_EQ(record.pidfd, 0);
    kernel_ptable_pidfd_made(&table, named, record.identity);
    CHECK_EQ(kernel_ptable_get(&table, named, &record), 0);
    CHECK_EQ(record.pidfd, 1);
    kernel_ptable_exit(&table, named, 7 << 8);
    kernel_ptable_exit(&table, unnamed, 9);
    int32_t status = 0;
    CHECK_EQ(kernel_ptable_reaped_status(&table, 1, record.identity, &status), -LINUX_ESRCH); // a zombie yet
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, named, KERNEL_WEXITED, &got, NULL), named);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, unnamed, KERNEL_WEXITED, &got, NULL), unnamed);
    CHECK_EQ(kernel_ptable_reaped_status(&table, 1, record.identity, &status), 0);
    CHECK_EQ(status, 7 << 8);
    CHECK_EQ(kernel_ptable_reaped_status(&table, 1, other.identity, &status), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_reaped_status(&table, 1, 0, &status), -LINUX_ESRCH);
    // KERNEL_PID_EXITS more go round the ring past it.
    for (int i = 0; i < KERNEL_PID_EXITS; ++i) {
        int32_t child = fork_of(&table, 1);
        CHECK_EQ(kernel_ptable_get(&table, child, &other), 0);
        kernel_ptable_pidfd_made(&table, child, other.identity);
        kernel_ptable_exit(&table, child, i << 8);
        CHECK_EQ(kernel_ptable_wait_once(&table, 1, child, KERNEL_WEXITED, &got, NULL), child);
    }
    CHECK_EQ(kernel_ptable_reaped_status(&table, 1, record.identity, &status), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_reaped_status(&table, 1, other.identity, &status), 0);
    CHECK_EQ(status, (KERNEL_PID_EXITS - 1) << 8);
    // The first process of a pid namespace of its own: its parent's namespace has its status, a
    // process in another namespace does not (EREMOTE, Linux's pid_in_current_pidns).
    int32_t isolated = fork_of(&table, 1), elsewhere = fork_of(&table, 1);
    KernelCredentials root = kernel_cred_make(0, 0);
    CHECK_EQ(kernel_ptable_set_cred(&table, isolated, &root), 0);
    CHECK_EQ(kernel_ptable_set_cred(&table, elsewhere, &root), 0);
    CHECK_EQ(kernel_ptable_new_pid_namespace(&table, isolated, 1), 0);
    CHECK_EQ(kernel_ptable_new_pid_namespace(&table, elsewhere, 1), 0);
    CHECK_EQ(kernel_ptable_get(&table, isolated, &other), 0);
    kernel_ptable_pidfd_made(&table, isolated, other.identity);
    kernel_ptable_exit(&table, isolated, 100 << 8);
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, isolated, KERNEL_WEXITED, &got, NULL), isolated);
    CHECK_EQ(kernel_ptable_reaped_status(&table, 1, other.identity, &status), 0);
    CHECK_EQ(status, 100 << 8);
    CHECK_EQ(kernel_ptable_reaped_status(&table, elsewhere, other.identity, &status), -LINUX_EREMOTE);
    free(records);
}

// An empty watch can skip the table lock. A stale acknowledgment must never
// suppress an event delivered between the read and the acknowledgment.
static void check_watch_ready(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 0, NULL), 1);
    int32_t child = fork_of(&table, 1);
    int watch = kernel_ptable_watch(&table, 1, child, KERNEL_PROC_FORK | KERNEL_PROC_EXEC, NULL, 0);
    CHECK(watch > 0);
    CHECK(!kernel_ptable_watch_ready(&table, watch));
    CHECK(fork_of(&table, child) > 0);
    CHECK(kernel_ptable_watch_ready(&table, watch));
    KernelProcessLifecycle pending = {0};
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &pending), 0);
    CHECK_EQ(pending.events, KERNEL_PROC_FORK);
    CHECK_EQ(kernel_ptable_set_program(&table, child, "new", NULL, 0, NULL, NULL), 0);
    kernel_ptable_ack_process_events(&table, 1, watch, pending.revision);
    CHECK(kernel_ptable_watch_ready(&table, watch));
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &pending), 0);
    CHECK_EQ(pending.events, KERNEL_PROC_FORK | KERNEL_PROC_EXEC);
    kernel_ptable_ack_process_events(&table, 1, watch, pending.revision);
    CHECK(!kernel_ptable_watch_ready(&table, watch));
    kernel_ptable_exit(&table, child, EXITED_3);
    CHECK(kernel_ptable_watch_ready(&table, watch));
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &pending), 0);
    CHECK(pending.ended && !pending.events);
    kernel_ptable_unwatch(&table, 1, watch);
    CHECK(!kernel_ptable_watch_ready(&table, watch));
    CHECK_EQ(kernel_ptable_watch(&table, 1, child, KERNEL_PROC_EXIT, NULL, 0), watch);
    CHECK(kernel_ptable_watch_ready(&table, watch));
    CHECK_EQ(kernel_ptable_process_events(&table, 1, watch, &pending), 0);
    CHECK(pending.ended && pending.events == KERNEL_PROC_EXIT && pending.status == EXITED_3);
    free(records);
}

typedef struct {
    KernelProcessTable *table;
    _Atomic uint32_t *lock1;
    _Atomic uint32_t *lock2;
    _Atomic int entered;
    _Atomic int release;
    _Atomic int done;
} ExitDrainCtx;

static void *exit_drain_holder(void *arg) {
    ExitDrainCtx *ctx = arg;
    kernel_ptable_lock_word(ctx->table, ctx->lock1);
    atomic_store(&ctx->entered, 1);
    while (!atomic_load(&ctx->release)) sched_yield();
    // Nested shared lock while local_exiting is already 1 must still succeed so this thread can
    // complete its critical section and release both locks cleanly.
    kernel_ptable_lock_word(ctx->table, ctx->lock2);
    kernel_ptable_unlock_word(ctx->lock2);
    kernel_ptable_unlock_word(ctx->lock1);
    atomic_store(&ctx->done, 1);
    return NULL;
}

static void *exit_drain_waiter(void *arg) {
    ExitDrainCtx *ctx = arg;
    kernel_ptable_exit_begin(ctx->table);
    atomic_store(&ctx->done, 1);
    return NULL;
}

static void *exit_drain_trylock_probe(void *arg) {
    ExitDrainCtx *ctx = arg;
    int got = kernel_ptable_try_lock_word(ctx->table, ctx->lock2);
    atomic_store(&ctx->done, got ? 2 : 1);
    if (got) kernel_ptable_unlock_word(ctx->lock2);
    return NULL;
}

static void check_exit_drain(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &shared_host);
    table.lock_host = getpid();
    _Atomic uint32_t lock1 = 0, lock2 = 0;
    ExitDrainCtx holder = {.table = &table, .lock1 = &lock1, .lock2 = &lock2};
    ExitDrainCtx drainer = {.table = &table};
    ExitDrainCtx probe = {.table = &table, .lock2 = &lock2};

    pthread_t th_holder, th_drainer, th_probe;
    CHECK_EQ(pthread_create(&th_holder, NULL, exit_drain_holder, &holder), 0);
    while (!atomic_load(&holder.entered)) sched_yield();

    // Start exit drain: must NOT finish while holder is still inside lock1. Wait for the gate
    // itself, not a number of yields: the probe below must run once it is closed.
    CHECK_EQ(pthread_create(&th_drainer, NULL, exit_drain_waiter, &drainer), 0);
    while (!kernel_ptable_exit_begun()) sched_yield();
    CHECK_EQ(atomic_load(&drainer.done), 0);

    // While exiting, another thread must not acquire a brand-new outermost shared lock via try_lock.
    CHECK_EQ(pthread_create(&th_probe, NULL, exit_drain_trylock_probe, &probe), 0);
    CHECK_EQ(pthread_join(th_probe, NULL), 0);
    CHECK_EQ(atomic_load(&probe.done), 1);

    // Let holder finish (including nested lock2) and release lock1: drainer now returns cleanly,
    // and both shared lock words are guaranteed unlocked (0).
    atomic_store(&holder.release, 1);
    CHECK_EQ(pthread_join(th_holder, NULL), 0);
    CHECK_EQ(pthread_join(th_drainer, NULL), 0);
    CHECK_EQ(atomic_load(&holder.done), 1);
    CHECK_EQ(atomic_load(&drainer.done), 1);
    CHECK_EQ(atomic_load(&lock1), 0u);
    CHECK_EQ(atomic_load(&lock2), 0u);

    // Reset process-local exit flag for subsequent tests in this process.
    kernel_ptable_after_fork();
    free(records);
}

static void check_priority_and_rlimit(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 100, 100, "parent"), 1);
    KernelCredentials user = {.uid = 1000, .euid = 1000, .suid = 1000, .fsuid = 1000,
                              .gid = 1000, .egid = 1000, .sgid = 1000, .fsgid = 1000};
    KernelCredentials other = {.uid = 2000, .euid = 2000, .suid = 2000, .fsuid = 2000,
                               .gid = 2000, .egid = 2000, .sgid = 2000, .fsgid = 2000};
    CHECK_EQ(kernel_ptable_set_cred(&table, 1, &user), 0);

    // Lower RLIMIT_NOFILE on parent, then fork: child must inherit it.
    uint64_t low[2] = {200, 512}, old[2] = {0, 0};
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, 0, 7, low, old, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(old[0], 1024u);
    CHECK_EQ(old[1], 1024u);
    // Raising hard limit without CAP_SYS_RESOURCE -> EPERM.
    uint64_t raise[2] = {200, 1024};
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, 0, 7, raise, NULL, 8 << 20, 1024, 1024), -LINUX_EPERM);

    int32_t child = fork_of(&table, 1);
    CHECK(child > 1);
    // Parent reads child's inherited RLIMIT_NOFILE (prlimit-other).
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, child, 7, NULL, old, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(old[0], 200u);
    CHECK_EQ(old[1], 512u);
    // Different unprivileged user cannot access child's rlimits -> EPERM.
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &other, child, 7, NULL, old, 8 << 20, 1024, 1024), -LINUX_EPERM);
    // Its own change leaves no mark; another process's marks the target once
    // (kernel_ptable_take_nofile_change), for its threads' next call.
    uint64_t taken[2] = {0, 0};
    CHECK_EQ(kernel_ptable_take_nofile_change(&table, 1, taken), 0);
    uint64_t lower[2] = {100, 512};
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, child, 7, lower, NULL, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(kernel_ptable_take_nofile_change(&table, child, taken), 1);
    CHECK_EQ(taken[0], 100u);
    CHECK_EQ(taken[1], 512u);
    CHECK_EQ(kernel_ptable_take_nofile_change(&table, child, taken), 0);
    CHECK_EQ(kernel_ptable_rlimit(&table, child, &user, 0, 7, low, NULL, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(kernel_ptable_take_nofile_change(&table, child, taken), 0);
    // prlimit names a process by any of its threads (Linux's find_task_by_vpid).
    int32_t member = kernel_ptable_add_thread(&table, child, 0, 0);
    CHECK(member > child);
    CHECK_EQ(kernel_ptable_thread_group(&table, member), child);
    CHECK_EQ(kernel_ptable_thread_group(&table, child), child);
    CHECK_EQ(kernel_ptable_thread_group(&table, 1), 1);
    CHECK_EQ(kernel_ptable_thread_group(&table, 999), -LINUX_ESRCH);
    // A zombie has its limits until it is waited for (Linux's do_prlimit on its signal_struct).
    int32_t ended = fork_of(&table, 1);
    CHECK(ended > 1);
    kernel_ptable_exit(&table, ended, EXITED_0);
    CHECK_EQ(kernel_ptable_thread_group(&table, ended), ended);
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, ended, 7, NULL, old, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(old[0], 200u);
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, ended, 7, lower, NULL, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, ended, 7, NULL, old, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(old[0], 100u);
    // And its nice value, but no I/O priority: ioprio_set succeeds and leaves none.
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, ended), 20);
    CHECK_EQ(kernel_ptable_setpriority(&table, 1, &other, 0, ended, 4), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_setpriority(&table, 1, &user, 0, ended, 4), 0);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, ended), 16);
    CHECK_EQ(kernel_ptable_ioprio(&table, 1, &user, 0, ended, 2 << 13 | 3), 0);
    CHECK_EQ(kernel_ptable_ioprio(&table, 1, &user, 0, ended, -1), 0);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&table, 1, ended, KERNEL_WEXITED, &got, NULL), ended);
    CHECK_EQ(kernel_ptable_thread_group(&table, ended), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, ended), -LINUX_ESRCH);
    CHECK_EQ(kernel_ptable_rlimit(&table, 1, &user, ended, 7, NULL, old, 8 << 20, 1024, 1024), -LINUX_ESRCH);

    // Cross-process setpriority / getpriority (priority-other).
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, child), 20); // nice 0 -> 20
    CHECK_EQ(kernel_ptable_setpriority(&table, 1, &user, 0, child, 5), 0);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, child), 15); // nice 5 -> 20 - 5 = 15
    // Unprivileged cannot lower nice value (raise priority) -> EACCES.
    CHECK_EQ(kernel_ptable_setpriority(&table, 1, &user, 0, child, 2), -LINUX_EACCES);
    // Different unprivileged user -> EPERM.
    CHECK_EQ(kernel_ptable_setpriority(&table, 1, &other, 0, child, 10), -LINUX_EPERM);
    // Non-existent pid -> ESRCH.
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, 9999), -LINUX_ESRCH);
    // The nice value is the thread's: a new thread starts with its creator's, PRIO_PROCESS names
    // one thread by its tid (0: the caller's), and PRIO_PGRP sees every thread of the group.
    int32_t thread = kernel_ptable_add_thread(&table, child, child, 0);
    CHECK(thread > 0);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, thread), 15);
    CHECK_EQ(kernel_ptable_setpriority(&table, thread, &user, 0, 0, 7), 0);
    CHECK_EQ(kernel_ptable_getpriority(&table, thread, 0, 0), 13);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, child), 15);
    CHECK_EQ(kernel_ptable_setpriority(&table, 1, &user, 0, child, 9), 0);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, thread), 13);
    CHECK_EQ(kernel_ptable_getpriority(&table, child, 1, 0), 20); // the group (process 1 is in it) has nice 0 at best
    CHECK_EQ(kernel_ptable_setpriority(&table, child, NULL, 1, 0, 3), 0);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, thread), 17); // every thread of the group
    // Without CAP_SYS_NICE, as low as RLIMIT_NICE lets it: 20 - nice at most the soft limit.
    uint64_t nice_limit[2] = {25, 25};
    CHECK_EQ(kernel_ptable_rlimit(&table, child, NULL, 0, 13, nice_limit, NULL, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(kernel_ptable_setpriority(&table, thread, &user, 0, 0, -5), 0);
    CHECK_EQ(kernel_ptable_setpriority(&table, thread, &user, 0, 0, -6), -LINUX_EACCES);
    // Back to nice 5 and no RLIMIT_NICE for what follows.
    nice_limit[0] = nice_limit[1] = 0;
    CHECK_EQ(kernel_ptable_rlimit(&table, child, NULL, 0, 13, nice_limit, NULL, 8 << 20, 1024, 1024), 0);
    CHECK_EQ(kernel_ptable_setpriority(&table, 1, NULL, 0, child, 5), 0);

    // Scheduling (KernelPidSched): per thread, the defaults at first, changed by the same user, a
    // thread made by another taking its creator's but for what SCHED_RESET_ON_FORK resets.
    KernelPidSched sched = {.cpus = 1};
    CHECK_EQ(kernel_ptable_get_sched(&table, 1, child, &sched), 0);
    CHECK_EQ(sched.cpus, 0u);
    CHECK_EQ(sched.nice, 5); // setpriority above
    KernelPidSched want = {.cpus = 6, .policy = KERNEL_SCHED_BATCH, .reset_on_fork = 1, .ioprio = 3 << 13};
    unsigned all = KERNEL_SCHED_SET_CPUS | KERNEL_SCHED_SET_POLICY | KERNEL_SCHED_SET_IOPRIO;
    CHECK_EQ(kernel_ptable_set_sched(&table, 1, &other, child, &want, all), -LINUX_EPERM);
    CHECK_EQ(kernel_ptable_set_sched(&table, 1, &user, child, &want, all), 0);
    CHECK_EQ(kernel_ptable_get_sched(&table, child, 0, &sched), 0);
    CHECK_EQ(sched.cpus, 6u);
    CHECK_EQ(sched.policy, KERNEL_SCHED_BATCH);
    CHECK_EQ(kernel_ptable_ioprio(&table, 1, &user, 0, child, -1), 3 << 13);
    CHECK_EQ(kernel_ptable_get_sched(&table, 1, 9999, &sched), -LINUX_ESRCH);
    // Unprivileged: no real-time policy, no lower nice value, no way back without the reset flag.
    want.policy = KERNEL_SCHED_FIFO;
    want.priority = 1;
    CHECK_EQ(kernel_ptable_set_sched(&table, 1, &user, child, &want, KERNEL_SCHED_SET_POLICY), -LINUX_EPERM);
    want = (KernelPidSched){.nice = 1};
    CHECK_EQ(kernel_ptable_set_sched(&table, 1, &user, child, &want, KERNEL_SCHED_SET_NICE), -LINUX_EPERM);
    want = (KernelPidSched){.policy = KERNEL_SCHED_OTHER};
    CHECK_EQ(kernel_ptable_set_sched(&table, 1, &user, child, &want, KERNEL_SCHED_SET_POLICY), -LINUX_EPERM);
    int32_t second = kernel_ptable_add_thread(&table, child, 0, 0);
    CHECK_EQ(kernel_ptable_get_sched(&table, 1, second, &sched), 0);
    CHECK_EQ(sched.cpus, 6u);
    CHECK_EQ(sched.reset_on_fork, 0); // the process's, reset
    want = (KernelPidSched){.cpus = 2, .policy = KERNEL_SCHED_IDLE, .reset_on_fork = 1, .nice = -3};
    CHECK_EQ(kernel_ptable_set_sched(&table, 1, NULL, child, &want, KERNEL_SCHED_SET_CPUS | KERNEL_SCHED_SET_POLICY |
                                                                   KERNEL_SCHED_SET_NICE), 0);
    CHECK_EQ(kernel_ptable_inherit_thread(&table, second, child), 0);
    CHECK_EQ(kernel_ptable_get_sched(&table, 1, second, &sched), 0);
    CHECK_EQ(sched.cpus, 2u);
    CHECK_EQ(sched.policy, KERNEL_SCHED_OTHER);
    CHECK_EQ(sched.nice, 0);
    CHECK_EQ(sched.reset_on_fork, 0);
    CHECK_EQ(kernel_ptable_inherit_thread(&table, second, 9999), -LINUX_ESRCH);
    // A nice value is a thread's: PRIO_PROCESS names a thread by its tid.
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, second), 20);
    CHECK_EQ(kernel_ptable_setpriority(&table, second, NULL, 0, 0, 7), 0);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, second), 13);
    CHECK_EQ(kernel_ptable_getpriority(&table, 1, 0, child), 23);

    free(records);
}

static void check_ptrace_step3_fixes(void) {
    KernelProcessTable table;
    KernelPidTable *records = new_table(&table, &recording);
    kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, 500, 500, NULL);
    KernelCredentials root = {0};

    // 1. PTRACE_O_EXITKILL: when tracer exits, tracee process receives SIGKILL (9).
    int32_t tracer = fork_of(&table, 1);
    int32_t victim = fork_of(&table, 1);
    CHECK_EQ(kernel_ptable_ptrace_attach(&table, tracer, victim, KERNEL_PTRACE_SEIZE, 1u << 20, &root), 0);
    kernel_ptable_exit(&table, tracer, EXITED_0);
    LinuxSignalfdSiginfo info;
    int32_t tid = 0;
    CHECK(kernel_ptable_take_signal(&table, victim, &tid, &info));
    CHECK_EQ(info.ssi_signo, 9u);
    CHECK(!kernel_ptable_take_signal(&table, victim, &tid, &info)); // SIGKILL once, nothing else

    // 2. Traced non-main thread exit reports its real exit(code) status to tracer.
    int32_t t_tracer = fork_of(&table, 1);
    int32_t proc = fork_of(&table, 1);
    int32_t sub = kernel_ptable_add_thread(&table, proc, 0, 501);
    CHECK(sub > 0);
    CHECK_EQ(kernel_ptable_ptrace_attach(&table, t_tracer, sub, KERNEL_PTRACE_SEIZE, 0, &root), 0);
    kernel_ptable_remove_thread_status(&table, sub, 42);
    KernelWaitResult got;
    CHECK_EQ(kernel_ptable_wait_once(&table, t_tracer, sub, KERNEL_WEXITED | KERNEL_WALL | KERNEL_WNOHANG, &got, NULL),
             sub);
    CHECK_EQ(got.status, 42 << 8);
    CHECK_EQ(got.code, 1); // CLD_EXITED

    // 3. Non-leader thread execve moves its ptrace record to the leader pid.
    int32_t sub2 = kernel_ptable_add_thread(&table, proc, 0, 502);
    CHECK(sub2 > 0);
    CHECK_EQ(kernel_ptable_ptrace_attach(&table, t_tracer, sub2, KERNEL_PTRACE_SEIZE, 1u << 4, &root), 0);
    CHECK_EQ(kernel_ptable_exec(&table, proc, sub2, "after_exec"), proc);
    KernelPtraceRecord *moved = NULL;
    CHECK_EQ(kernel_ptable_ptrace_get(&table, t_tracer, proc, 0, &moved), 0);
    CHECK_EQ(moved->tracer, t_tracer);
    CHECK_EQ(moved->options, 1u << 4);
    kernel_ptable_ptrace_done(&table);

    free(records);
}

// Who may ask the broker (process_table.h): a thread that holds none of the words the broker's
// process waits for. A member's word does not count against it, an ordinary one inside or outside
// a member's does, and the broker's process itself never waits for a member's word.
static void check_broker_words(void) {
    KernelPidTable *records = calloc(1, sizeof(*records));
    CHECK(records != NULL);
    kernel_ptable_format(records);
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, NULL, NULL);
    table.self = 1;
    _Atomic uint32_t ordinary = 0, member = 0;

    CHECK(kernel_ptable_may_ask_broker());
    kernel_ptable_lock_word(&table, &ordinary);
    CHECK(!kernel_ptable_may_ask_broker());
    kernel_ptable_lock_member_word(&table, &member); // a member's word inside does not excuse the outer one
    CHECK(!kernel_ptable_may_ask_broker());
    kernel_ptable_unlock_member_word(&member);
    kernel_ptable_unlock_word(&ordinary);
    CHECK(kernel_ptable_may_ask_broker());

    kernel_ptable_lock_member_word(&table, &member);
    CHECK(kernel_ptable_may_ask_broker());
    CHECK(!kernel_ptable_try_lock_member_word(&table, &member)); // held
    CHECK(kernel_ptable_may_ask_broker());
    kernel_ptable_lock_word(&table, &ordinary);
    CHECK(!kernel_ptable_may_ask_broker());
    kernel_ptable_unlock_word(&ordinary);
    CHECK(kernel_ptable_may_ask_broker());
    kernel_ptable_unlock_member_word(&member);
    CHECK_EQ(atomic_load(&member), 0);
    CHECK(kernel_ptable_try_lock_member_word(&table, &member));
    CHECK(kernel_ptable_may_ask_broker());
    kernel_ptable_unlock_member_word(&member);
    CHECK(kernel_ptable_may_ask_broker());

    // The broker's process: it may try a member's word and leave what it would do for the word's
    // next holder, and it stops rather than wait for one.
    fflush(NULL);
    pid_t broker = fork();
    CHECK(broker >= 0);
    if (!broker) {
        struct rlimit none = {0, 0};
        setrlimit(RLIMIT_CORE, &none);
        table.broker = 1;
        if (!kernel_ptable_try_lock_member_word(&table, &member)) _exit(1);
        kernel_ptable_unlock_member_word(&member);
        kernel_ptable_lock_word(&table, &ordinary);
        kernel_ptable_unlock_word(&ordinary);
        (void)!freopen("/dev/null", "w", stderr); // the assertion's message
        kernel_ptable_lock_member_word(&table, &member);
        _exit(2);
    }
    int status = 0;
    CHECK_EQ(waitpid(broker, &status, 0), broker);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    free(records);
}

int main(void) {
    check_broker_words();
    check_watch_ready();
    check_allocation();
    check_reaped_status();
    check_exit_and_wait();
    check_clone_signal_policy();
    check_clone_parent();
    check_parentless_init_session();
    check_child_exit_identity();
    check_exit_watch_identity();
    check_child_signal_mailbox();
    check_observed_child_job();
    check_stop_and_continue();
    check_wait_owner();
    check_reparenting();
    check_job_control();
    check_terminals();
    check_terminal_signals();
    check_queued_signals();
    check_signal_targets();
    check_exec();
    check_programs();
    check_serialization();
    check_list_order();
    check_dead_holder();
    check_shared_processes();
    check_notice_pending();
    check_robust_lists();
    check_core_dumps();
    check_kernel_verdict();
    check_darwin_first_program();
    check_admit();
    check_darwin_area();
    check_darwin_coalitions();
    check_exit_drain();
    check_priority_and_rlimit();
    check_ptrace_step3_fixes();
    return check_result();
}
