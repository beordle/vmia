#ifndef ELF_RUNTIME_WINDOWS_FD_EVENTS_H
#define ELF_RUNTIME_WINDOWS_FD_EVENTS_H

#include "worker.h"
#include "../../core/guest.h"
#include "core/event/waiter.h"

extern const GuestFdEventOps windows_fd_events;
// Sets up epoll, poll and select over `files`; their waits sleep through `hooks` (the x64
// worker's are kernel_block_hooks, which let go of the locks the system call took).
void windows_events_init_hooks(GuestFdTable *files, KernelBlockHooks hooks);
// The same, for a worker that locks for itself (the ARM64 worker, until it adopts KernelLocks): a
// wait releases `fd_lock` exclusive and `memory_lock` shared, either of which may be NULL.
void windows_events_init(GuestFdTable *files, SRWLOCK *fd_lock, SRWLOCK *memory_lock);
// The process's epoll instances, for a restore to make them again (KernelSnapshotRestore.epolls).
struct KernelEpollRegistry *windows_events_registry(void);
uint32_t windows_events_poll_ready(uintptr_t handle, unsigned kind);
void windows_events_notify(void);

#endif
