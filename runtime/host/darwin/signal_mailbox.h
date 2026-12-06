#ifndef VMIA_DARWIN_SIGNAL_MAILBOX_H
#define VMIA_DARWIN_SIGNAL_MAILBOX_H

#include "core/task/task.h"
#include "perf.h"

// The first process creates the mailbox, and forked workers inherit it. Call membership and
// signal operations under the process's SIGNAL lock, or before any guest threads have started.
int darwin_signal_mailbox_init(void);
int darwin_signal_mailbox_start(KernelTask *leader, int32_t session, int32_t group);
int32_t darwin_signal_mailbox_tid(void);
int darwin_signal_mailbox_add(KernelTask *task, int32_t session, int32_t group);
void darwin_signal_mailbox_remove(int32_t pid, int32_t tid);
void darwin_signal_mailbox_exit(int32_t pid, int32_t tid, int status);
void darwin_signal_mailbox_wake_waiters(void);
void darwin_signal_mailbox_update(KernelTask *task);
// perf events (host/darwin/perf.h): their gate, on the mailbox's first page, and their records
// and doorbells, which every worker of the family maps with the mailbox.
void darwin_signal_mailbox_perf(KernelPerfGate **gate, DarwinPerfArea **area);
void darwin_signal_mailbox_session(int32_t pid, int32_t session);
int darwin_signal_mailbox_post(KernelTask *sender, int32_t session, HostSignalTarget kind, int32_t target,
                               int32_t group, const LinuxSignalfdSiginfo *info);

// The worker posts to its local signal queues and interrupts the chosen guest thread.
int darwin_x86_post_local_signal(KernelProcess *process, HostSignalTarget kind, int32_t tid,
                                 const LinuxSignalfdSiginfo *info);

#endif
