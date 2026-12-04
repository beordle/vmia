#ifndef ELF_RUNTIME_HOST_POSIX_HOST_EVENTS_H
#define ELF_RUNTIME_HOST_POSIX_HOST_EVENTS_H

// poll, select, epoll and eventfd (GuestFdEventOps) for a POSIX host whose open files are host
// files (host_file.h), guest sockets (core/socket.h) and the kernel's own objects: core/event/epoll.h
// does the work, and this file tells it how to look at host files and sockets and how to sleep on
// them together with kernel objects. A wait sleeps in the host's poll(2) on the host descriptors
// and on a wake-up pipe of the waiting thread, which a kernel object's wake-up or a signal for the
// thread writes to.
//
// One process per host process: the event state is the process's (a fork child has a copy).
// Kernel objects (eventfd, epoll) are not shared with a forked process; each side has its own.

#include "../../core/event/epoll.h"
#include "../../core/fd/fd_events.h"

// The operations for GuestHost.events, once host_events_init has run.
extern const GuestFdEventOps host_events;

// Sets up the events of the process whose descriptors are `files`, with the process locks that
// waits drop (`block`).
void host_events_init(GuestFdTable *files, const KernelBlockHooks *block);

// The process's epoll instances, for a restore to make them again (KernelSnapshotRestore.epolls).
KernelEpollRegistry *host_events_registry(void);

#endif
