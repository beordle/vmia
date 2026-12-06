#ifndef VMIA_DARWIN_PERF_H
#define VMIA_DARWIN_PERF_H

#include "core/guest.h"
#include "core/task/task.h"
#include <stddef.h>

enum { DARWIN_PERF_EVENTS = 32 };

typedef struct {
    uint64_t inherited[DARWIN_PERF_EVENTS];
} DarwinPerfTask;

int darwin_perf_init(void);
void darwin_perf_after_fork(void);
void darwin_perf_inherit(DarwinPerfTask *child, const DarwinPerfTask *parent, int32_t tid);
int64_t darwin_perf_open(KernelTask *task, GuestFdTable *files, const uint64_t args[6]);
int darwin_perf_mmap(const GuestFdResource *resource, uint64_t args[6], int *fd);
void darwin_perf_syscall(const DarwinPerfTask *perf, const KernelTask *task, const GuestSyscall *call,
                         int entering, int64_t result);
void darwin_perf_exec(int32_t tid);
void darwin_perf_exit(int32_t pid, int32_t tid);

#endif
