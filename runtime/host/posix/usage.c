// A POSIX host's resource usage (usage.h).

#include "host/posix/usage.h"
#include "host/posix/errno_map.h"

#include <errno.h>

void host_rusage_to_kernel(const struct rusage *usage, KernelRusage *out) {
#ifdef __APPLE__
    long maxrss = usage->ru_maxrss / 1024;
#else
    long maxrss = usage->ru_maxrss;
#endif
    *out = (KernelRusage){
        .utime = {usage->ru_utime.tv_sec, usage->ru_utime.tv_usec},
        .stime = {usage->ru_stime.tv_sec, usage->ru_stime.tv_usec},
        .counters = {maxrss, usage->ru_ixrss, usage->ru_idrss, usage->ru_isrss, usage->ru_minflt, usage->ru_majflt,
                     usage->ru_nswap, usage->ru_inblock, usage->ru_oublock, usage->ru_msgsnd, usage->ru_msgrcv,
                     usage->ru_nsignals, usage->ru_nvcsw, usage->ru_nivcsw},
    };
}

int host_process_usage(int who, KernelRusage *out) {
    int host;
    switch (who) {
    case KERNEL_RUSAGE_SELF: host = RUSAGE_SELF; break;
    case KERNEL_RUSAGE_CHILDREN: host = RUSAGE_CHILDREN; break;
#ifdef RUSAGE_THREAD
    case KERNEL_RUSAGE_THREAD: host = RUSAGE_THREAD; break;
#endif
    default: return -LINUX_ENOSYS;
    }
    struct rusage usage;
    if (getrusage(host, &usage)) return -linux_errno_from_posix(errno);
    host_rusage_to_kernel(&usage, out);
    return 0;
}
