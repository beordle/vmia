// The instance in this process (core/instance.h): job control over a GuestJobs table
// (core/job_control.h), a table of Unix domain socket names, the loopback network's table
// (core/net/loopback.h) and a pid counter, behind one lock.

#include "instance.h"
#include "errno_map.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct KernelLocalName {
    KernelLocalName *next;
    uintptr_t socket;
    char name[];
};

static KernelLocalInstance *local_of(Instance *instance) { return (KernelLocalInstance *)instance; }

// core/job_control.c answers with the C library's errno values; these are the ones it uses.
static int64_t linux_error(int error) {
    switch (error) {
    case 0: return 0;
    case EPERM: return -LINUX_EPERM;
    case ESRCH: return -LINUX_ESRCH;
    case ENXIO: return -LINUX_ENXIO;
    case ENOMEM: return -LINUX_ENOMEM;
    case EACCES: return -LINUX_EACCES;
    case EEXIST: return -LINUX_EEXIST;
    case ENOTTY: return -LINUX_ENOTTY;
    default: return -LINUX_EINVAL;
    }
}

static int64_t local_pid_alloc(Instance *instance) {
    KernelLocalInstance *local = local_of(instance);
    kernel_mutex_lock(&local->lock);
    int64_t pid = local->next_pid++;
    kernel_mutex_unlock(&local->lock);
    return pid;
}

static int64_t local_job_control(Instance *instance, int32_t caller, KernelJobOperation operation, int64_t pid,
                                 int64_t pgid) {
    // Linux takes both as pid_t: the low 32 bits.
    int32_t target = (int32_t)pid, group = (int32_t)pgid;
    enum GuestJobOperation job;
    switch (operation) {
    case KERNEL_JOB_SETPGID: job = JOB_SET_GROUP; break;
    case KERNEL_JOB_GETPGID: job = JOB_GET_GROUP; break;
    case KERNEL_JOB_GETSID: job = JOB_GET_SESSION; break;
    case KERNEL_JOB_SETSID: job = JOB_SET_SESSION; target = 0; break;
    default: return -LINUX_EINVAL;
    }
    KernelLocalInstance *local = local_of(instance);
    kernel_mutex_lock(&local->lock);
    int32_t value = 0;
    int error = guest_jobs_apply(&local->jobs, caller, job, target, 0, group, &value);
    kernel_mutex_unlock(&local->lock);
    return error ? linux_error(error) : value;
}

static KernelLocalName **find_name(KernelLocalInstance *local, const char *name) {
    KernelLocalName **entry = &local->names;
    while (*entry && strcmp((*entry)->name, name)) entry = &(*entry)->next;
    return entry;
}

static int64_t local_bind(Instance *instance, KernelLocalOperation operation, const char *name, uintptr_t *socket) {
    if (!name || !*name) return -LINUX_EINVAL;
    KernelLocalInstance *local = local_of(instance);
    int64_t result = 0;
    kernel_mutex_lock(&local->lock);
    KernelLocalName **entry = find_name(local, name);
    switch (operation) {
    case KERNEL_LOCAL_BIND: {
        size_t length = strlen(name) + 1;
        KernelLocalName *bound = *entry ? NULL : malloc(sizeof(*bound) + length);
        if (*entry) result = -LINUX_EADDRINUSE;
        else if (!bound) result = -LINUX_ENOMEM;
        else {
            bound->next = NULL;
            bound->socket = *socket;
            memcpy(bound->name, name, length);
            *entry = bound;
        }
        break;
    }
    case KERNEL_LOCAL_CONNECT:
        if (*entry) *socket = (*entry)->socket;
        else result = -LINUX_ECONNREFUSED;
        break;
    case KERNEL_LOCAL_UNBIND:
        if (*entry && (*entry)->socket == *socket) {
            KernelLocalName *gone = *entry;
            *entry = gone->next;
            free(gone);
        }
        break;
    default:
        result = -LINUX_EINVAL;
    }
    kernel_mutex_unlock(&local->lock);
    return result;
}

static int64_t local_loopback(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                              KernelLoopbackName *other) {
    KernelLocalInstance *local = local_of(instance);
    kernel_mutex_lock(&local->lock);
    int64_t result = kernel_loopback_apply(local->loopback, operation, name, other);
    kernel_mutex_unlock(&local->lock);
    return result;
}

int kernel_local_instance_init(KernelLocalInstance *local, int32_t pid, int32_t parent) {
    *local = (KernelLocalInstance){
        .instance = {.pid_alloc = local_pid_alloc, .job_control = local_job_control, .local_bind = local_bind,
                     .loopback = local_loopback},
        .loopback = malloc(sizeof(KernelLoopbackTable)),
        .next_pid = (int64_t)pid + 1,
    };
    kernel_mutex_init(&local->lock);
    if (!local->loopback) {
        kernel_mutex_destroy(&local->lock);
        return -LINUX_ENOMEM;
    }
    kernel_loopback_init(local->loopback);
    // The parent leads the group and session the first process joins; the instance knows it
    // only as that.
    int error = parent > 1 ? guest_jobs_start(&local->jobs, parent, 0) : 0;
    if (!error) error = guest_jobs_start(&local->jobs, pid, parent > 1 ? parent : 0);
    if (error) kernel_local_instance_destroy(local);
    return (int)linux_error(error);
}

void kernel_local_instance_destroy(KernelLocalInstance *local) {
    guest_jobs_destroy(&local->jobs);
    free(local->loopback);
    while (local->names) {
        KernelLocalName *name = local->names;
        local->names = name->next;
        free(name);
    }
    kernel_mutex_destroy(&local->lock);
}
