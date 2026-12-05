#include "host/posix/interval_timer.h"
#include "core/errno_map.h"

#include <errno.h>
#include <stddef.h>
#include <sys/time.h>

int host_real_itimer(const KernelItimerval *replacement, KernelItimerval *previous) {
    struct itimerval old;
    int result;
    if (replacement) {
        struct itimerval next = {
            .it_interval = {.tv_sec = (time_t)replacement->interval.sec, .tv_usec = (suseconds_t)replacement->interval.usec},
            .it_value = {.tv_sec = (time_t)replacement->value.sec, .tv_usec = (suseconds_t)replacement->value.usec},
        };
        result = setitimer(ITIMER_REAL, &next, previous ? &old : NULL);
    } else {
        result = getitimer(ITIMER_REAL, &old);
    }
    if (result < 0) return -linux_errno_from_posix(errno);
    if (previous) {
        *previous = (KernelItimerval){.interval = {old.it_interval.tv_sec, old.it_interval.tv_usec},
                                     .value = {old.it_value.tv_sec, old.it_value.tv_usec}};
    }
    return 0;
}
