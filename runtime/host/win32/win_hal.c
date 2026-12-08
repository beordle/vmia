#include "win_hal.h"
#include "threads.h"
#include "core/event/epoll.h"
#include "../../core/errno_map.h"
#include "core/event/pipe.h"
#include "core/task/sys_process.h"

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

int64_t windows_kernel_fd_rw(const GuestMemory *memory, GuestFdResource resource,
                             GuestAddress start, size_t size, int writing,
                             const KernelBlockHooks *hooks) {
    void *buf = guest_memory_data(memory, start.value);
    return writing ? kernel_file_write(resource, buf, size, hooks)
                   : kernel_file_read(resource, buf, size, hooks);
}
