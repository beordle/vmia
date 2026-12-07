// A host system call that a guest signal ends (waiting_call.h).

#include "waiting_call.h"

#include "core/host.h"
#include "core/task/task.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <unistd.h>

long host_posix_waiting_call(long number, const uint64_t args[6]) {
    KernelTask *task = kernel_current;
    const Host *host = task && task->process ? task->process->host : NULL;
    if (host && host->thread && host->thread->host_call) {
        long result = host->thread->host_call(task, number, args);
        if (result >= 0) return result;
        errno = (int)-result;
        return -1;
    }
#ifdef __linux__
    return syscall(number, args[0], args[1], args[2], args[3], args[4], args[5]);
#else
    switch (number) {
    case SYS_read: return read((int)args[0], (void *)(uintptr_t)args[1], (size_t)args[2]);
    case SYS_write: return write((int)args[0], (const void *)(uintptr_t)args[1], (size_t)args[2]);
    case SYS_flock: return flock((int)args[0], (int)args[1]);
    case SYS_fcntl: return fcntl((int)args[0], (int)args[1], (void *)(uintptr_t)args[2]);
#ifdef SYS_openat
    case SYS_openat:
        return openat((int)args[0], (const char *)(uintptr_t)args[1], (int)args[2], (mode_t)args[3]);
#endif
    default: errno = ENOSYS; return -1;
    }
#endif
}
