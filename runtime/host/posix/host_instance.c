// The host's instance (host_instance.h): job control is the host's; the loopback network's table
// is in shared memory.

#include "host_instance.h"
#include "../../core/errno_map.h"

#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>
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

typedef struct {
    pthread_mutex_t lock;
    KernelLoopbackTable table;
} SharedLoopback;

static SharedLoopback *shared;

static int64_t host_loopback(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                             KernelLoopbackName *other) {
    (void)instance;
    // Each operation leaves the table consistent: one that a dead process left half done changed
    // nothing that matters, or one name.
    if (pthread_mutex_lock(&shared->lock) == EOWNERDEAD) pthread_mutex_consistent(&shared->lock);
    int64_t result = kernel_loopback_apply(&shared->table, operation, name, other);
    pthread_mutex_unlock(&shared->lock);
    return result;
}

Instance host_instance = {.job_control = host_job_control};

int host_instance_init(void) {
    void *memory = mmap(NULL, sizeof(SharedLoopback), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED) return -linux_errno_from_posix(errno);
    shared = memory;
    pthread_mutexattr_t attributes;
    int error = pthread_mutexattr_init(&attributes);
    if (!error) error = pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED);
    if (!error) error = pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
    if (!error) error = pthread_mutex_init(&shared->lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
    if (error) {
        munmap(memory, sizeof(SharedLoopback));
        shared = NULL;
        return -linux_errno_from_posix(error);
    }
    kernel_loopback_init(&shared->table);
    host_instance.loopback = host_loopback;
    return 0;
}
