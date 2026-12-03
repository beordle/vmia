#ifndef ELF_RUNTIME_WINDOWS_WIN_HAL_H
#define ELF_RUNTIME_WINDOWS_WIN_HAL_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../core/guest.h"
#include "../core/host_hal.h"
#include "../core/waiter.h"

extern const HostHal windows_host_hal;

int windows_sample_clock(uint32_t clock_id, int resolution, int64_t value[2]);
int windows_get_random(void *buf, size_t len);
// nanosleep(req, rem): a signal the thread can take ends it with EINTR, the time left in *rem.
int64_t windows_nanosleep_guest(const GuestMemory *memory, uint64_t req_addr, uint64_t rem_addr,
                                const KernelBlockHooks *hooks);
// clock_nanosleep(clock, flags, req, rem) on CLOCK_REALTIME or one of the guest's monotonic clocks,
// relative or until an absolute time (TIMER_ABSTIME).
int64_t windows_clock_nanosleep_guest(const GuestMemory *memory, const uint64_t args[4],
                                      const KernelBlockHooks *hooks);

// Shared timerfd syscall helpers (used by both x86-64 and ARM64 Windows workers).

// Shared GUEST_FILE_KERNEL I/O helpers (KernelPipe, KernelSocketPair, KernelEventfd, KernelTimerfd).
int64_t windows_kernel_fd_rw(const GuestMemory *memory, GuestFdResource resource,
                             GuestAddress start, size_t size, int writing,
                             const KernelBlockHooks *hooks);
int64_t windows_kernel_fd_iov(const GuestMemory *memory, GuestFdResource resource,
                              const GuestIOVec *vectors, size_t count, int writing,
                              const KernelBlockHooks *hooks);
int64_t windows_kernel_fd_fcntl(GuestFdResource resource, unsigned command, uint64_t value);
int64_t windows_kernel_fd_ioctl(const GuestMemory *memory, GuestFdResource resource,
                                uint32_t req, uint64_t arg_addr);

#endif
