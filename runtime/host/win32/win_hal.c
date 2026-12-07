#include "win_hal.h"
#include "threads.h"
#include "core/event/epoll.h"
#include "../../core/errno_map.h"
#include "core/event/pipe.h"
#include "core/task/sys_process.h"

#include <bcrypt.h>
#include <string.h>

static uint64_t filetime_ticks(FILETIME time) {
    return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
}

void windows_record_exit_usage(KernelProcess *process) {
    KernelProcessTable *table = kernel_process_table(process);
    FILETIME start, end, kernel, user;
    if (table && GetProcessTimes(GetCurrentProcess(), &start, &end, &kernel, &user))
        kernel_ptable_exit_usage(table, process->pid, filetime_ticks(user) * 100, filetime_ticks(kernel) * 100);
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
        // (core/task/clock.h).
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

int64_t windows_kernel_fd_rw(const GuestMemory *memory, GuestFdResource resource,
                             GuestAddress start, size_t size, int writing,
                             const KernelBlockHooks *hooks) {
    void *buf = guest_memory_data(memory, start.value);
    return writing ? kernel_file_write(resource, buf, size, hooks)
                   : kernel_file_read(resource, buf, size, hooks);
}
