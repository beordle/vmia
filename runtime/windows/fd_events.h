#ifndef ELF_RUNTIME_WINDOWS_FD_EVENTS_H
#define ELF_RUNTIME_WINDOWS_FD_EVENTS_H

#include "worker.h"
#include "../core/guest.h"
#include "../core/waiter.h"

extern const GuestFdEventOps windows_fd_events;
void windows_events_init(GuestFdTable *files, SRWLOCK *fd_lock, SRWLOCK *memory_lock);
void windows_events_init_hooks(GuestFdTable *files, KernelBlockHooks hooks);
int windows_events_is_virtual(GuestFdResource resource);
int64_t windows_events_io(GuestFdResource resource, GuestAddress address, size_t size,
                          int writing, const GuestMemory *memory);
int64_t windows_events_fcntl(GuestFdResource resource, unsigned command, uint64_t value);
void windows_events_notify(void);

#endif
