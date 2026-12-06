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

// Linux event numbers are also the bit positions in PTRACE_O_TRACE*.
typedef enum {
    KERNEL_PTRACE_EVENT_FORK = 1,
    KERNEL_PTRACE_EVENT_VFORK,
    KERNEL_PTRACE_EVENT_CLONE,
    KERNEL_PTRACE_EVENT_EXEC,
    KERNEL_PTRACE_EVENT_VFORK_DONE,
    KERNEL_PTRACE_EVENT_EXIT,
    KERNEL_PTRACE_EVENT_STOP = 128,
} KernelPtraceEvent;

enum { KERNEL_PTRACE_TRACESYSGOOD = 1 };

typedef enum {
    KERNEL_PTRACE_INTERRUPT,
    KERNEL_PTRACE_CHILD,
    KERNEL_PTRACE_INITIAL_SIGNAL,
    KERNEL_PTRACE_SYSCALL_ENTRY,
    KERNEL_PTRACE_SYSCALL_EXIT,
    KERNEL_PTRACE_EVENT,
} KernelPtracePoint;

// Linux PTRACE_GET_SYSCALL_INFO wire layout. Its reported length ends at the
// last member for the active operation, before any trailing padding.
typedef struct {
    uint8_t op, pad[3];
    uint32_t arch;
    uint64_t ip, sp;
    union {
        struct { uint64_t number, args[6]; } entry;
        struct { int64_t result; uint8_t is_error; } exit;
    };
} KernelPtraceSyscallInfo;

// One tracee thread. The owner is a generation-qualified identity from the
// instance's task registry. Zero means there is no tracer.
typedef struct {
    uint64_t owner;
    KernelPtracePhase phase;
    int32_t status;
    int report;
    uint32_t options;
    int seized, syscall, newborn;
    KernelPtracePoint point;
    uint64_t event_message;
} KernelPtraceStop;

typedef struct {
    int (*traceme)(struct KernelTask *task);
    int (*seize)(struct KernelTask *task, int32_t tid, uint32_t options);
    int (*options)(struct KernelTask *task, int32_t tid, uint32_t options);
    int (*interrupt)(struct KernelTask *task, int32_t tid);
    int (*resume)(struct KernelTask *task, int32_t tid, int detach, int syscall);
    int (*registers)(struct KernelTask *task, int32_t tid, void *out);
    int (*peek)(struct KernelTask *task, int32_t tid, uint64_t address, uint64_t *word);
    int (*event_message)(struct KernelTask *task, int32_t tid, uint64_t *message);
    int (*syscall_info)(struct KernelTask *task, int32_t tid, KernelPtraceSyscallInfo *info);
    size_t register_bytes;
} KernelPtraceOps;

KernelPtraceCredentials kernel_ptrace_credentials(const KernelCredentials *creds);
int kernel_ptrace_may_attach(const KernelCredentials *tracer, const KernelPtraceCredentials *target, int dumpable);
int kernel_ptrace_traces_event(const KernelPtraceStop *stop, KernelPtraceEvent event);
int kernel_ptrace_publish(KernelPtraceStop *stop, KernelPtracePoint point, KernelPtraceEvent event, uint64_t message);
size_t kernel_ptrace_syscall_info_size(const KernelPtraceSyscallInfo *info);
void kernel_ptrace_exit_stop(KernelPtraceStop *stop, int status);
int64_t kernel_ptrace(struct KernelTask *task, const KernelPtraceOps *ops, const uint64_t args[6]);

#endif
