#ifndef ELF_RUNTIME_CORE_TASK_MEMBARRIER_H
#define ELF_RUNTIME_CORE_TASK_MEMBARRIER_H

#include "core/task/task.h"

// membarrier(2): a thread makes the other threads that run execute a full memory barrier, so that
// they need none of their own on their fast paths (refactor/36-scheduler.md, "membarrier"). musl uses
// it to publish the TLS of a library dlopen loaded, .NET and the JVM for their collectors. Where it
// fails, programs send a signal to each thread instead, which is slower and which a thread with
// Syscall User Dispatch armed does not survive (the handler's own system calls are blocked).
//
// A process registers for the private expedited command first; a fork child is registered as its
// parent is, a new program for nothing. What the host can reach (HostThread.barriers) decides which
// commands there are, and MEMBARRIER_CMD_QUERY says so, as it does on Linux of what the kernel was
// built with: the SYNC_CORE and RSEQ commands are none of them.
int64_t kernel_sys_membarrier(KernelTask *task, int32_t command, uint32_t flags);

// The process runs a new program (kernel_process_exec).
static inline void kernel_membarrier_on_exec(KernelProcess *process) { atomic_store(&process->membarriers, 0); }

#endif
