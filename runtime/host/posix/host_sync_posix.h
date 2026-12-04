#ifndef ELF_RUNTIME_HOST_POSIX_SYNC_POSIX_H
#define ELF_RUNTIME_HOST_POSIX_SYNC_POSIX_H

// Pieces shared by the Darwin and Linux implementations of core/host_sync.h.

#include "../../core/errno_map.h"
#include "../../core/host_sync.h"

#include <errno.h>
#include <time.h>

enum { HOST_SYNC_NSEC_PER_SEC = 1000000000 };

static inline int64_t host_sync_timespec_ns(const struct timespec *ts) {
    return (int64_t)ts->tv_sec * HOST_SYNC_NSEC_PER_SEC + (int64_t)ts->tv_nsec;
}

static inline struct timespec host_sync_ns_timespec(int64_t ns) {
    return (struct timespec){.tv_sec = (time_t)(ns / HOST_SYNC_NSEC_PER_SEC),
                             .tv_nsec = (long)(ns % HOST_SYNC_NSEC_PER_SEC)};
}

// Reads `clock`. On failure *out is 0 and the result is a negative Linux errno.
static inline int host_sync_clock_ns(clockid_t clock, int64_t *out) {
    struct timespec ts;
    *out = 0;
    if (clock_gettime(clock, &ts) != 0) return -linux_errno_from_posix(errno);
    *out = host_sync_timespec_ns(&ts);
    return 0;
}

static inline int host_sync_cond_wait(KernelCond *c, KernelMutex *m) {
    int rc = pthread_cond_wait(c, m);
    return rc ? -linux_errno_from_posix(rc) : 0;
}

#endif
