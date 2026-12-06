#ifndef VMIA_DARWIN_PTRACE_H
#define VMIA_DARWIN_PTRACE_H

#include "abi/x86_64/ptrace.h"
#include "core/task/ptrace.h"
#include "core/task/task.h"

extern const KernelPtraceOps darwin_ptrace_ops;

// Called from the mailbox relay while it holds the local guest SIGNAL lock.
void darwin_ptrace_kick(KernelProcess *process);

// Park at a guest boundary until the tracer releases the thread.
int darwin_ptrace_active(void);
int darwin_ptrace_stop(KernelTask *task, const LinuxX86PtraceRegs *registers,
                      KernelPtracePoint point, KernelPtraceEvent event, uint64_t message);
void darwin_ptrace_inherit(int32_t parent, int32_t child, KernelPtraceEvent event);

// Expose ptrace events alongside native wait4 statuses.
int darwin_ptrace_wait(KernelTask *task, int32_t tid, int options, int *status, int *has_tracees, uint32_t *seen);
void darwin_ptrace_wait_change(KernelTask *task, uint32_t seen);

int darwin_ptrace_dumpable(KernelTask *task, int set);

struct DarwinMailboxMember;
void darwin_ptrace_disown(uint64_t identity);
void darwin_ptrace_release(struct DarwinMailboxMember *member);
int darwin_ptrace_member_exited(struct DarwinMailboxMember *member, int status);
void darwin_ptrace_credentials_changed(KernelTask *task, struct DarwinMailboxMember *member,
                                      const KernelPtraceCredentials *next);

#endif
