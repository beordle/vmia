#ifndef ELF_RUNTIME_WINDOWS_FD_EVENTS_H
#define ELF_RUNTIME_WINDOWS_FD_EVENTS_H

#include "worker.h"
#include "../core/guest.h"
#include "../core/waiter.h"

extern const GuestFdEventOps windows_fd_events;
// epoll, eventfd and poll over `files`. A wait releases what the waiting thread holds: `fd_lock`
// exclusive and `memory_lock` shared, either of which may be NULL.
void windows_events_init(GuestFdTable *files, SRWLOCK *fd_lock, SRWLOCK *memory_lock);
int windows_events_is_virtual(GuestFdResource resource);
void windows_events_notify(void);

#endif
