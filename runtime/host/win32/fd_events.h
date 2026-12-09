#ifndef ELF_RUNTIME_WINDOWS_FD_EVENTS_H
#define ELF_RUNTIME_WINDOWS_FD_EVENTS_H

#include "worker.h"
#include "../../core/guest.h"
#include "core/event/waiter.h"

extern const GuestFdEventOps windows_fd_events;
// Sets up epoll, poll and select over `files`; their waits sleep through `hooks` (the worker's
// are kernel_block_hooks, which let go of the locks the system call took).
void windows_events_init(GuestFdTable *files, KernelBlockHooks hooks);
// The process's epoll instances, for a restore to make them again (KernelSnapshotRestore.epolls).
struct KernelEpollRegistry *windows_events_registry(void);
uint32_t windows_events_poll_ready(uintptr_t handle, unsigned kind);
void windows_events_notify(void);

#endif
