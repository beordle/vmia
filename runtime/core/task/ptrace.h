#ifndef VMIA_CORE_PTRACE_H
#define VMIA_CORE_PTRACE_H

#include "core/task/cred.h"

struct KernelTask;

typedef struct {
    uint32_t uid, euid, suid, fsuid, gid, egid, sgid, fsgid;
    KernelUserNamespaceId user_namespace;
    uint64_t permitted, effective;
} KernelPtraceCredentials;

typedef enum {
    KERNEL_PTRACE_RUNNING,
    KERNEL_PTRACE_STOP_REQUESTED,
    KERNEL_PTRACE_STOPPED,
    KERNEL_PTRACE_EXITED,
} KernelPtracePhase;

// One tracee thread. The owner is a generation-qualified identity from the
// instance's task registry. Zero means there is no tracer.
typedef struct {
    uint64_t owner;
    KernelPtracePhase phase;
    int32_t status;
    int report;
} KernelPtraceStop;

typedef struct {
    int (*seize)(struct KernelTask *task, int32_t tid);
    int (*interrupt)(struct KernelTask *task, int32_t tid);
    int (*resume)(struct KernelTask *task, int32_t tid, int detach);
    int (*registers)(struct KernelTask *task, int32_t tid, void *out);
    int (*peek)(struct KernelTask *task, int32_t tid, uint64_t address, uint64_t *word);
    size_t register_bytes;
} KernelPtraceOps;

KernelPtraceCredentials kernel_ptrace_credentials(const KernelCredentials *creds);
int kernel_ptrace_may_attach(const KernelCredentials *tracer, const KernelPtraceCredentials *target, int dumpable);
void kernel_ptrace_interrupt_stop(KernelPtraceStop *stop);
void kernel_ptrace_exit_stop(KernelPtraceStop *stop, int status);
int64_t kernel_ptrace(struct KernelTask *task, const KernelPtraceOps *ops, const uint64_t args[6]);

#endif
