#ifndef ELF_RUNTIME_WINDOWS_WIN_HAL_H
#define ELF_RUNTIME_WINDOWS_WIN_HAL_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../../core/guest.h"
#include "core/event/waiter.h"

int windows_sample_clock(uint32_t clock_id, int resolution, int64_t value[2]);
struct KernelProcess;
void windows_record_exit_usage(struct KernelProcess *process);
int windows_get_random(void *buf, size_t len);
// nanosleep(req, rem): a signal the thread can take ends it with EINTR, the time left in *rem.
int64_t windows_nanosleep_guest(const GuestMemory *memory, uint64_t req_addr, uint64_t rem_addr,
                                const KernelBlockHooks *hooks);
// clock_nanosleep(clock, flags, req, rem) on CLOCK_REALTIME or one of the guest's monotonic clocks,
// relative or until an absolute time (TIMER_ABSTIME).
int64_t windows_clock_nanosleep_guest(const GuestMemory *memory, const uint64_t args[4],
                                      const KernelBlockHooks *hooks);

// Reads or writes a GUEST_FILE_KERNEL file (KernelPipe, KernelSocketPair, KernelEventfd, KernelTimerfd).
int64_t windows_kernel_fd_rw(const GuestMemory *memory, GuestFdResource resource,
                             GuestAddress start, size_t size, int writing,
                             const KernelBlockHooks *hooks);

#endif
