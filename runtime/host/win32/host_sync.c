// core/host_sync.h for Windows.

#include "host/win32/errno_map.h"
#include "../../core/host_sync.h"

#include <bcrypt.h>

enum { HOST_SYNC_NSEC_PER_SEC = 1000000000 };

// SRW locks have no fair mode.
void kernel_mutex_init_fair(KernelMutex *m) { InitializeSRWLock(m); }

void kernel_cond_init(KernelCond *c) { InitializeConditionVariable(c); }
void kernel_cond_destroy(KernelCond *c) { (void)c; }

int kernel_cond_wait(KernelCond *c, KernelMutex *m) {
    return SleepConditionVariableSRW(c, m, INFINITE, 0) ? 0 : -linux_errno_from_win32(GetLastError());
}

int kernel_cond_wait_ns(KernelCond *c, KernelMutex *m, int64_t timeout_ns) {
    if (timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    int64_t deadline = host_clock_monotonic_ns() + timeout_ns;
    // Milliseconds, rounded up so a short timeout still sleeps, capped below INFINITE.
    uint64_t ms = (uint64_t)((timeout_ns + 999999LL) / 1000000LL);
    DWORD slice = ms > 0x7fffffffULL ? 0x7fffffffu : (DWORD)ms;
    if (SleepConditionVariableSRW(c, m, slice, 0)) return 0;
    DWORD err = GetLastError();
    if (err != ERROR_TIMEOUT) return -linux_errno_from_win32(err);
    // The slice may have been capped or the wait may end slightly early; only report a timeout
    // once the requested time has really passed, otherwise let the caller loop.
    return host_clock_monotonic_ns() >= deadline ? -LINUX_ETIMEDOUT : 0;
}

int kernel_cond_wait_guest(KernelCond *c, KernelMutex *m, struct KernelTask *task,
                           int64_t timeout_ns) {
    (void)task;
    return timeout_ns < 0 ? kernel_cond_wait(c, m) : kernel_cond_wait_ns(c, m, timeout_ns);
}

int64_t host_clock_monotonic_ns(void) {
    LARGE_INTEGER counter, freq;
    if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0)
        return 0;
    int64_t sec = counter.QuadPart / freq.QuadPart;
    int64_t rem = counter.QuadPart % freq.QuadPart;
    return sec * HOST_SYNC_NSEC_PER_SEC + (int64_t)(((__int128)rem * HOST_SYNC_NSEC_PER_SEC) / freq.QuadPart);
}

int64_t host_clock_coarse_ns(void) { return (int64_t)GetTickCount64() * 1000000; }

int64_t host_thread_cpu_ns(void) {
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
    uint64_t total = (((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime) +
                     (((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime);
    return (int64_t)(total * 100); // 100-nanosecond units
}

// Windows counts page faults per process, not per thread: perf's fault counters see the guest's
// own only.
void host_thread_faults(uint64_t *minor, uint64_t *major) { (void)minor, (void)major; }

// Four, as the guest has always been told on Windows; the processor count is not asked for yet.
int host_online_cpus(void) {
    DWORD_PTR allowed, system;
    if (GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system) && allowed)
        return __builtin_popcountll(allowed);
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    return (int)info.dwNumberOfProcessors;
}

int64_t host_clock_realtime_ns(void) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t ticks = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - UINT64_C(116444736000000000);
    return (int64_t)(ticks * 100ULL);
}

static uint64_t filetime_ticks(FILETIME time) { return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime; }

// Linux's clocks as Windows has them: CLOCK_REALTIME is the precise system time, the monotonic
// ones and CLOCK_BOOTTIME the performance counter (host_clock_monotonic_ns), the CPU clocks the
// process's and the thread's times, the coarse ones the precise ones cut to a millisecond.
int host_clock_sample(uint32_t clock, int resolution, int64_t value[2]) {
    if (clock > 7) return -LINUX_EINVAL;
    int coarse = clock == 5 || clock == 6;
    if (resolution) {
        value[0] = 0;
        value[1] = coarse ? 1000000 : 100;
        return 0;
    }
    uint64_t ns;
    if (clock == 0 || clock == 5) {
        ns = (uint64_t)host_clock_realtime_ns();
    } else if (clock == 2 || clock == 3) {
        FILETIME start, end, kernel, user;
        BOOL ok = clock == 2 ? GetProcessTimes(GetCurrentProcess(), &start, &end, &kernel, &user)
                             : GetThreadTimes(GetCurrentThread(), &start, &end, &kernel, &user);
        if (!ok) return -LINUX_EIO;
        ns = (filetime_ticks(kernel) + filetime_ticks(user)) * 100;
    } else {
        ns = (uint64_t)host_clock_monotonic_ns();
    }
    if (coarse) ns -= ns % 1000000;
    value[0] = (int64_t)(ns / HOST_SYNC_NSEC_PER_SEC);
    value[1] = (int64_t)(ns % HOST_SYNC_NSEC_PER_SEC);
    return 0;
}

int host_random_bytes(void *buffer, size_t size) {
    for (size_t done = 0; done < size;) {
        ULONG part = size - done > 0x40000000u ? 0x40000000u : (ULONG)(size - done);
        if (BCryptGenRandom(NULL, (unsigned char *)buffer + done, part, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            return -LINUX_EIO;
        done += part;
    }
    return 0;
}

void host_thread_yield(void) { SwitchToThread(); }
