#ifndef VMIA_DARWIN_WORKQUEUE_H
#define VMIA_DARWIN_WORKQUEUE_H

#include "personality/darwin/syscall.h"

struct KernelProcess;

int64_t kernel_darwin_workqueue(struct KernelTask *task, const DarwinHost *darwin,
                                int64_t number, const uint64_t args[8], DarwinThreadStart *continuation);
void kernel_darwin_memory_pressure(struct KernelTask *task, const DarwinHost *darwin,
                                   uint32_t notes);
void kernel_darwin_workqueue_mach_mark_pending(DarwinAbiState *state, uint32_t name);
void kernel_darwin_workqueue_mach_ready(struct KernelTask *task, const DarwinHost *darwin,
                                       uint32_t name);
void kernel_darwin_workqueue_mach_removed(DarwinAbiState *state, uint32_t name);

// Both ordinary kqueues and workqueues watch the process identity, not a reusable pid.
int kernel_darwin_proc_watch(struct KernelTask *task, uint64_t pid, uint32_t notes, unsigned previous);
void kernel_darwin_proc_event(const KernelProcessLifecycle *event, DarwinKevent *ready);
void kernel_darwin_workqueue_proc_ready(struct KernelTask *task, const DarwinHost *darwin);
void kernel_darwin_workqueue_proc_reset(struct KernelProcess *process);
void kernel_darwin_workqueue_signal(struct KernelProcess *process, int linux_signal);
void kernel_darwin_workqueue_flush_signals(struct KernelProcess *process);
void kernel_darwin_workqueue_thread_exit(struct KernelTask *task, const DarwinHost *darwin);

#endif
