// The host's instance (host_instance.h): job control is the host's.

#include "host_instance.h"
#include "../../core/errno_map.h"

#include <errno.h>
#include <unistd.h>

static int64_t result_of(int64_t value) { return value < 0 ? -(int64_t)linux_errno_from_posix(errno) : value; }

static int64_t host_job_control(Instance *instance, int32_t caller, KernelJobOperation operation, int64_t pid,
                                int64_t pgid) {
    (void)instance, (void)caller; // the host knows the caller
    switch (operation) {
    case KERNEL_JOB_SETPGID: return result_of(setpgid((pid_t)pid, (pid_t)pgid));
    case KERNEL_JOB_GETPGID: return result_of(getpgid((pid_t)pid));
    case KERNEL_JOB_GETSID: return result_of(getsid((pid_t)pid));
    case KERNEL_JOB_SETSID: return result_of(setsid());
    default: return -LINUX_EINVAL;
    }
}

Instance host_instance = {.job_control = host_job_control};
