#ifndef ELF_RUNTIME_WIN32_INTERVAL_TIMER_H
#define ELF_RUNTIME_WIN32_INTERVAL_TIMER_H

#include "core/task/clock.h"

// The process's real interval timer (KernelRealItimer, core/task/clock.h) on Windows: what Linux's
// ITIMER_REAL is, and what the POSIX hosts take from setitimer (host/posix/interval_timer.c). A
// timer of the process's default timer queue posts SIGALRM to the process on expiry
// (windows_signal_post), as Linux's sends it, and again each interval. A fork child starts with
// none, as on Linux.
int windows_real_itimer(const KernelItimerval *replacement, KernelItimerval *previous);

#endif
