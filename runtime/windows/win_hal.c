#include "win_hal.h"
#include "threads.h"
#include "../core/epoll.h"
#include "../core/errno_map.h"
#include "../core/pipe.h"

#include <bcrypt.h>
#include <string.h>

static uint64_t filetime_ticks(FILETIME time) {
    return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
}

int windows_sample_clock(uint32_t clock, int resolution, int64_t value[2]) {
    if (clock > 7) return -LINUX_EINVAL;
    if (resolution) {
        value[0] = 0;
        value[1] = (clock == 5 || clock == 6) ? 1000000 : 100;
        return 0;
    }
    if (clock == 0 || clock == 5) {
        FILETIME now;
        GetSystemTimePreciseAsFileTime(&now);
        uint64_t ticks = filetime_ticks(now) - UINT64_C(116444736000000000);
        value[0] = (int64_t)(ticks / 10000000ULL);
        value[1] = (int64_t)((ticks % 10000000ULL) * 100ULL);
    } else if (clock == 2 || clock == 3) {
        FILETIME start, end, kernel, user;
        BOOL ok = (clock == 2)
                      ? GetProcessTimes(GetCurrentProcess(), &start, &end, &kernel, &user)
                      : GetThreadTimes(GetCurrentThread(), &start, &end, &kernel, &user);
        if (!ok) return -LINUX_EIO;
        uint64_t ticks = filetime_ticks(kernel) + filetime_ticks(user);
        value[0] = (int64_t)(ticks / 10000000ULL);
        value[1] = (int64_t)((ticks % 10000000ULL) * 100ULL);
    } else {
        // The host's clock: linux_clock_operation and guest_vdso_set_clock add the guest's offset
        // (core/clock.h).
        int64_t mono_ns = host_clock_monotonic_ns();
        value[0] = mono_ns / 1000000000LL;
        value[1] = mono_ns % 1000000000LL;
    }
    if (clock == 5 || clock == 6) value[1] -= value[1] % 1000000;
    return 0;
}

int windows_get_random(void *buf, size_t len) {
    if (!len) return 0;
    return BCryptGenRandom(NULL, buf, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0
               ? -LINUX_EIO : 0;
}

// Sleeps for `duration_ns`, or until a signal the calling thread can take: 0, or -LINUX_EINTR with
// the time not slept in *left.
static int sleep_ns(int64_t duration_ns, const KernelBlockHooks *hooks, int64_t *left) {
    *left = 0;
    if (duration_ns <= 0) return 0;
    int64_t ticks_100ns = (duration_ns + 99) / 100;
    LARGE_INTEGER due = {.QuadPart = -ticks_100ns};
    HANDLE timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (!timer) return -LINUX_ENOMEM;
    int result = -LINUX_EIO;
    if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
        int64_t end = kernel_clock_monotonic_ns() + duration_ns;
        if (hooks && hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);
        result = windows_wait_interruptible(&timer, 1, INFINITE);
        if (hooks && hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
        if (result == -LINUX_EINTR) {
            *left = end - kernel_clock_monotonic_ns();
            if (*left < 0) *left = 0;
        } else if (result) {
            result = -LINUX_EIO;
        }
    }
    CloseHandle(timer);
    return result;
}

static int windows_nanosleep_ns(int64_t duration_ns, const KernelBlockHooks *hooks) {
    int64_t left;
    return sleep_ns(duration_ns, hooks, &left);
}

static void windows_yield(void) {
    SwitchToThread();
}

static int64_t windows_pid(void) {
    return (int64_t)GetCurrentProcessId();
}

const HostHal windows_host_hal = {
    .sample_clock = windows_sample_clock,
    .get_random   = windows_get_random,
    .nanosleep_ns = windows_nanosleep_ns,
    .yield_thread = windows_yield,
    .host_pid     = windows_pid,
};

// The guest timespec at `address` in nanoseconds: 0, or a negative Linux errno.
static int read_timespec(const GuestMemory *memory, uint64_t address, int64_t *ns) {
    int64_t ts[2];
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(ts), GUEST_READ) != sizeof(ts))
        return -LINUX_EFAULT;
    memcpy(ts, guest_memory_data(memory, address), sizeof(ts));
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000LL) return -LINUX_EINVAL;
    if (ts[0] > (INT64_MAX - ts[1]) / 1000000000LL) return -LINUX_EINVAL;
    *ns = ts[0] * 1000000000LL + ts[1];
    return 0;
}

int64_t windows_nanosleep_guest(const GuestMemory *memory, uint64_t req_addr, uint64_t rem_addr,
                                const KernelBlockHooks *hooks) {
    int64_t duration, left;
    int result = read_timespec(memory, req_addr, &duration);
    if (result) return result;
    result = sleep_ns(duration, hooks, &left);
    if (result == -LINUX_EINTR && rem_addr) {
        int64_t rem[2] = {left / 1000000000LL, left % 1000000000LL};
        if (guest_memory_prefix(memory, (GuestAddress){rem_addr}, sizeof(rem), GUEST_WRITE) != sizeof(rem))
            return -LINUX_EFAULT;
        memcpy(guest_memory_data(memory, rem_addr), rem, sizeof(rem));
    }
    return result;
}

int64_t windows_clock_nanosleep_guest(const GuestMemory *memory, const uint64_t args[4],
                                      const KernelBlockHooks *hooks) {
    enum { TIMER_ABSTIME = 1 };
    uint32_t clock = (uint32_t)args[0];
    if (clock != KERNEL_CLOCK_REALTIME && !kernel_clock_is_monotonic(clock)) return -LINUX_EINVAL;
    if (args[1] & ~(uint64_t)TIMER_ABSTIME) return -LINUX_EINVAL;
    if (!(args[1] & TIMER_ABSTIME)) return windows_nanosleep_guest(memory, args[2], args[3], hooks);
    // Until a time of the guest's clock (core/clock.h): what is left of it now, again after a wake
    // that came early. A signal ends it with EINTR and nothing in rem, as on Linux.
    int64_t until, left;
    int result = read_timespec(memory, args[2], &until);
    while (!result) {
        int64_t now = clock == KERNEL_CLOCK_REALTIME ? kernel_clock_realtime_ns() : kernel_clock_monotonic_ns();
        if (now >= until) break;
        result = sleep_ns(until - now, hooks, &left);
    }
    return result;
}

int64_t windows_kernel_fd_rw(const GuestMemory *memory, GuestFdResource resource,
                             GuestAddress start, size_t size, int writing,
                             const KernelBlockHooks *hooks) {
    void *buf = guest_memory_data(memory, start.value);
    return writing ? kernel_file_write(resource, buf, size, hooks)
                   : kernel_file_read(resource, buf, size, hooks);
}

int64_t windows_kernel_fd_iov(const GuestMemory *memory, GuestFdResource resource,
                              const GuestIOVec *vectors, size_t count, int writing,
                              const KernelBlockHooks *hooks) {
    int64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!vectors[i].length) continue;
        // Only block on the first chunk; subsequent chunks return partial progress if EAGAIN.
        int64_t n = windows_kernel_fd_rw(memory, resource, vectors[i].base,
                                         (size_t)vectors[i].length, writing, total == 0 ? hooks : NULL);
        if (n < 0) return total ? total : n;
        total += n;
        if ((uint64_t)n < vectors[i].length) break;
    }
    return total;
}

int64_t windows_kernel_fd_fcntl(GuestFdResource resource, unsigned command, uint64_t value) {
    if (resource.kind != GUEST_FILE_KERNEL || !resource.ops) return -LINUX_EINVAL;
    if (command == 3) return resource.ops->get_flags ? resource.ops->get_flags(resource.metadata) : 0;
    if (command == 4) return resource.ops->set_flags ? resource.ops->set_flags(resource.metadata, (unsigned)value) : -LINUX_EINVAL;
    return -LINUX_EINVAL;
}

int64_t windows_kernel_fd_ioctl(const GuestMemory *memory, GuestFdResource resource,
                                uint32_t req, uint64_t arg_addr) {
    if (resource.kind != GUEST_FILE_KERNEL || !resource.ops) return -LINUX_ENOTTY;
    if (req == KERNEL_FIONBIO) {
        int setting = 0;
        if (guest_memory_prefix(memory, (GuestAddress){arg_addr}, sizeof(setting), GUEST_READ) != sizeof(setting))
            return -LINUX_EFAULT;
        memcpy(&setting, guest_memory_data(memory, arg_addr), sizeof(setting));
        return windows_kernel_fd_fcntl(resource, 4, setting ? KOPEN_NONBLOCK : 0);
    }
    if (req == KERNEL_FIONREAD && resource.ops->ioctl) {
        int32_t avail = 0;
        if (guest_memory_prefix(memory, (GuestAddress){arg_addr}, sizeof(avail), GUEST_WRITE) != sizeof(avail))
            return -LINUX_EFAULT;
        int64_t rc = resource.ops->ioctl(resource.metadata, req, &avail);
        if (rc == 0) memcpy(guest_memory_data(memory, arg_addr), &avail, sizeof(avail));
        return rc;
    }
    return -LINUX_ENOTTY;
}
