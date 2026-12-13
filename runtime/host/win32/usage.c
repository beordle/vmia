// The resource usage of the process on Windows (usage.h).

#include "usage.h"
#include "host/win32/errno_map.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <windows.h>
#include <psapi.h>

static uint64_t time_ns(FILETIME time) {
    return ((uint64_t)time.dwHighDateTime << 32 | time.dwLowDateTime) * 100;
}

int windows_sample_worker(KernelProcessTable *table, void *process, uint32_t host, uint64_t *committed) {
    PROCESS_MEMORY_COUNTERS_EX counters = {.cb = sizeof(counters)};
    if (!GetProcessMemoryInfo(process, (PROCESS_MEMORY_COUNTERS *)&counters, sizeof(counters))) return 0;
    if (committed) *committed += counters.PrivateUsage;
    FILETIME created, exited, kernel, user;
    if (GetProcessTimes(process, &created, &exited, &kernel, &user))
        kernel_ptable_sample_worker(table, host, time_ns(user), time_ns(kernel), counters.WorkingSetSize);
    return 1;
}

// A FILETIME span (100 ns units) as a timeval.
static KernelTimeval timeval_of(FILETIME time) {
    uint64_t ticks = (uint64_t)time.dwHighDateTime << 32 | time.dwLowDateTime;
    return (KernelTimeval){(int64_t)(ticks / 10000000), (int64_t)(ticks % 10000000 / 10)};
}

int windows_usage(KernelTask *task, int who, KernelRusage *out) {
    *out = (KernelRusage){0};
    if (who == KERNEL_RUSAGE_CHILDREN) {
        int64_t times[4];
        kernel_children_usage(task->process, times);
        out->utime = (KernelTimeval){times[0], times[1]};
        out->stime = (KernelTimeval){times[2], times[3]};
        return 0;
    }
    FILETIME creation, exit, kernel, user;
    BOOL ok = who == KERNEL_RUSAGE_THREAD ? GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user)
                                          : GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user);
    if (!ok) return -linux_errno_from_win32(GetLastError());
    out->utime = timeval_of(user);
    out->stime = timeval_of(kernel);
    return 0;
}
