#ifndef VMIA_POSIX_INTERVAL_TIMER_H
#define VMIA_POSIX_INTERVAL_TIMER_H

#include "core/task/clock.h"

int host_real_itimer(const KernelItimerval *replacement, KernelItimerval *previous);

#endif
