#ifndef ELF_RUNTIME_WINDOWS_WIN_HAL_H
#define ELF_RUNTIME_WINDOWS_WIN_HAL_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../../core/guest.h"
#include "core/event/waiter.h"

struct KernelProcess;
void windows_record_exit_usage(struct KernelProcess *process);

// Reads or writes a GUEST_FILE_KERNEL file (KernelPipe, KernelSocketPair, KernelEventfd, KernelTimerfd).
int64_t windows_kernel_fd_rw(const GuestMemory *memory, GuestFdResource resource,
                             GuestAddress start, size_t size, int writing,
                             const KernelBlockHooks *hooks);

#endif
