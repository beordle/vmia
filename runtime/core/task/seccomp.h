#ifndef ELF_RUNTIME_CORE_TASK_SECCOMP_H
#define ELF_RUNTIME_CORE_TASK_SECCOMP_H

#include "core/task/task.h"

struct KernelSeccompFilter *kernel_seccomp_retain(struct KernelSeccompFilter *filter);
void kernel_seccomp_release(struct KernelSeccompFilter *filter);
void kernel_seccomp_clear(KernelTask *task);
// Drop the copied references of threads that did not survive a native fork.
void kernel_seccomp_after_fork(KernelProcess *process, KernelTask *survivor);

int64_t kernel_seccomp(KernelTask *task, uint32_t operation, uint32_t flags, uint64_t address);
int kernel_seccomp_mode(const KernelTask *task);
// How many filters the thread runs under (/proc/PID/status's Seccomp_filters, Linux's filter_count).
unsigned kernel_seccomp_filters(const KernelTask *task);

// Called on entry before dispatch, including worker fast paths. On rejection the result
// takes the ordinary syscall exit path, so a synchronous SIGSYS can still enter its handler.
int kernel_seccomp_check(KernelTask *task, GuestMachine machine, const GuestSyscall *call, GuestSyscallResult *result);
void kernel_seccomp_sync_creds(KernelTask *task);

struct SnapshotWriter;
struct SnapshotReader;
void kernel_seccomp_snapshot_save(const KernelTask *task, struct SnapshotWriter *out);
int kernel_seccomp_snapshot_restore(KernelTask *task, struct SnapshotReader *in);

#endif
