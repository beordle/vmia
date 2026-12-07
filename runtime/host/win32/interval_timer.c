// The real interval timer on Windows (interval_timer.h).

#include "interval_timer.h"
#include "signals.h"
#include "core/abi_wire.h"
#include "core/errno_map.h"

#include <windows.h>

enum { SIGALRM_ = 14, SI_KERNEL_ = 0x80, US_PER_S = 1000000 };

// The timer's state. `deadline_us` is its next expiry on the performance counter's clock (0:
// disarmed), which the callback moves on by the interval: what getitimer reads back.
static struct {
    SRWLOCK lock;
    HANDLE timer;
    volatile LONG64 deadline_us;
    int64_t interval_us;
} real = {.lock = SRWLOCK_INIT};

static int64_t now_us(void) {
    static LARGE_INTEGER frequency;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    LARGE_INTEGER counter;
    QueryPerformanceCounter(&counter);
    return (int64_t)(counter.QuadPart / frequency.QuadPart * US_PER_S +
                     counter.QuadPart % frequency.QuadPart * US_PER_S / frequency.QuadPart);
}

static int64_t microseconds(KernelTimeval time) { return time.sec * US_PER_S + time.usec; }

static KernelTimeval timeval_of(int64_t us) { return (KernelTimeval){us / US_PER_S, us % US_PER_S}; }

// A timer queue's milliseconds for `us` microseconds: rounded up, so that the timer never expires
// early, as Linux's never does.
static DWORD milliseconds(int64_t us) {
    int64_t ms = (us + 999) / 1000;
    return ms > (int64_t)MAXDWORD - 1 ? MAXDWORD - 1 : (DWORD)ms;
}

static VOID CALLBACK expired(PVOID context, BOOLEAN fired) {
    (void)context, (void)fired;
    int64_t interval = real.interval_us;
    InterlockedExchange64(&real.deadline_us, interval ? InterlockedCompareExchange64(&real.deadline_us, 0, 0) + interval : 0);
    LinuxSignalfdSiginfo info = {.ssi_signo = SIGALRM_, .ssi_code = SI_KERNEL_};
    windows_signal_post(&info);
}

int windows_real_itimer(const KernelItimerval *replacement, KernelItimerval *previous) {
    AcquireSRWLockExclusive(&real.lock);
    if (previous) {
        int64_t deadline = InterlockedCompareExchange64(&real.deadline_us, 0, 0), left = 0;
        if (deadline) {
            left = deadline - now_us();
            if (left < 1) left = 1; // due: Linux reports what is left, never 0 while it is set
        }
        *previous = (KernelItimerval){.interval = timeval_of(real.interval_us), .value = timeval_of(left)};
    }
    int error = 0;
    if (replacement) {
        // The old timer first, and its callbacks with it: none posts SIGALRM after this returns.
        if (real.timer) DeleteTimerQueueTimer(NULL, real.timer, INVALID_HANDLE_VALUE);
        real.timer = NULL;
        InterlockedExchange64(&real.deadline_us, 0);
        int64_t value = microseconds(replacement->value), interval = microseconds(replacement->interval);
        real.interval_us = value ? interval : 0;
        if (value) {
            InterlockedExchange64(&real.deadline_us, now_us() + value);
            if (!CreateTimerQueueTimer(&real.timer, NULL, expired, NULL, milliseconds(value),
                                       interval ? milliseconds(interval) : 0, WT_EXECUTEDEFAULT)) {
                error = -linux_errno_from_win32(GetLastError());
                real.timer = NULL;
                InterlockedExchange64(&real.deadline_us, 0);
                real.interval_us = 0;
            }
        }
    }
    ReleaseSRWLockExclusive(&real.lock);
    return error;
}
