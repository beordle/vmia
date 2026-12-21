#ifndef ELF_RUNTIME_HOST_POSIX_HOST_EVENTS_H
#define ELF_RUNTIME_HOST_POSIX_HOST_EVENTS_H

// poll, select, epoll and eventfd (GuestFdEventOps) for a POSIX host whose open files are host
// files (host_file.h), guest sockets (core/net/socket.h) and the kernel's own objects: core/event/epoll.h
// does the work, and this file tells it how to look at host files and sockets and how to sleep on
// them together with kernel objects. A wait sleeps in the host's poll(2) on the host descriptors
// and on a wake-up pipe of the waiting thread, which a kernel object's wake-up or a signal for the
// thread writes to.
//
// The host poller only reads readiness. Core owns the instance watches and their notifications.

#include "core/event/epoll.h"
#include "core/fd/fd_events.h"
#include <poll.h>

// Shared by the blocking POSIX wait and the HV scheduler poller.
struct pollfd host_events_wait_entry(const KernelHostWait *wait);

// The operations for Host.events (core/host.h), once host_events_init has run.
extern const GuestFdEventOps host_events;

// Sets up the events of this host process, whose first guest process's descriptors are `files`,
// with the locks that waits drop (`block`, the calling task's). Every descriptor table of the host
// process names the same registry (a fork's copy, a vfork child's own): each operation works on its
// caller's table, the one it is given.
void host_events_init(GuestFdTable *files, const KernelBlockHooks *block);
// As above, for a worker that wraps POSIX descriptors in host-specific file objects.
void host_events_init_with_fd(GuestFdTable *files, const KernelBlockHooks *block,
                              int (*file_fd)(const GuestFdResource *));

// The process's epoll instances, for a restore to make them again (KernelSnapshotRestore.epolls).
KernelEpollRegistry *host_events_registry(void);
uint32_t host_events_poll_ready(uintptr_t handle, unsigned kind);
// The same for `count` handles with one poll (KernelHostReadyPollMany).
void host_events_poll_ready_many(const uintptr_t *handles, const unsigned *kinds, uint32_t *masks, size_t count);

#endif
