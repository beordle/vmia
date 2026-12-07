#ifndef ELF_RUNTIME_CORE_EPOLL_H
#define ELF_RUNTIME_CORE_EPOLL_H

#include "core/fd/fd_events.h"
#include "core/guest.h"
#include "core/fd/fd_table.h"
#include "core/event/waiter.h"

#ifdef _WIN32
#ifndef _WINSOCKAPI_
#include <winsock2.h>
#endif
#endif

typedef struct KernelEpoll KernelEpoll;
struct Instance;

// A host resource that a wait sleeps on, and the events (GUEST_EVENT_*) it waits for.
typedef struct {
    GuestFdResource resource;
    const GuestFileDescription *file;
    uint32_t events;
    uint32_t ready; // UINT32_MAX until the host supplies a reusable readiness result
} KernelHostWait;

typedef struct {
    GuestFdResource resource;
    uint32_t events;
    uint32_t ready; // UINT32_MAX when the resource still needs an individual probe
} KernelHostPollSample;

// Host-specific poller adapter for non-kernel FDs (e.g. Winsock SOCKET or inherited Win32 pipes).
typedef struct {
    // Returns 1 if `resource` is a native host socket and writes its native handle to `*out_sock`.
    int (*is_host_socket)(GuestFdResource resource, uintptr_t *out_sock);
    // Returns 1 if `resource` is a pollable non-socket host resource (e.g. inherited pipe/console)
    // and returns its immediate readiness mask in `*out_mask`.
    int (*poll_other)(GuestFdResource resource, uint32_t requested, uint32_t *out_mask);
    // Optional. Samples immediate readiness for the native resources the host can poll together.
    void (*poll_batch)(KernelHostPollSample *samples, size_t count);
    // Non-blocking poll for a host socket (fallback / immediate check).
    uint32_t (*poll_socket_now)(GuestFdResource resource, uint32_t requested);
    // Returns 1 if resource can be added to epoll (0 = EPERM).
    int (*can_epoll)(GuestFdResource resource);
    // Optional. Sleeps until one of the `count` host resources (neither kernel objects nor host
    // sockets) is ready for its events, `blocker` is signaled, the calling thread can take a
    // signal (as kernel_blocker_wait_interruptible), or monotonic `deadline_ns` (-1: none) passes.
    // With no host resources it waits just for the blocker, signal or deadline.
    // The process locks are dropped and each resource is held open meanwhile. Without it, epoll
    // and poll look at such resources again every 5 ms while they sleep.
    void (*wait_native)(KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker,
                        int64_t deadline_ns);
} KernelHostPollOps;

typedef struct KernelEpollRegistry {
    GuestFdTable *files;
    KernelBlockHooks hooks;
    KernelHostPollOps host_poll;
    KernelEpoll *epolls;
    // The list of epolls and their watches change under the process's KernelLocks.files held for
    // writing, except where an open file goes away (kernel_epoll_on_file_destroy, an epoll's own
    // close): its last reference may go in a KSYS_LOCK_PATH call, beside others of that class
    // (an open whose descriptor did not fit, a getdents that waited while its file was closed).
    // Those take this spin lock as well. A fork holds the files lock for writing, so no one holds it then.
    uint32_t destroying;
    // The references the process's epoll_wait and poll calls hold while they work without its
    // locks (epoll.c, SleepHolds), which its fork copies. Under the process's locks.
    struct SleepHolds *sleeping;
#ifdef _WIN32
    SOCKET self_wake_sock;
    struct sockaddr_in self_wake_addr;
    int self_wake_ready;
#endif
} KernelEpollRegistry;

void kernel_epoll_registry_init(KernelEpollRegistry *reg, GuestFdTable *files,
                                KernelBlockHooks hooks, KernelHostPollOps host_poll);
// The descriptor table the calls of the calling thread use (KernelTask.syscall_host: its process's,
// or a vfork child's own), which epoll_create, epoll_ctl, epoll_wait, poll and eventfd look
// descriptors up in; `reg`'s own (its `files`) for a thread in no system call. A host process that
// runs several guest processes (refactor/22-single-process.md, section 15) has one registry for all.
GuestFdTable *kernel_epoll_files(const KernelEpollRegistry *reg);
void kernel_epoll_on_file_destroy(KernelEpollRegistry *reg, const GuestFileDescription *file);
// In the child of a POSIX fork, reset epoll control queues and release references held by the
// parent's sleeping epoll_wait and poll threads.
void kernel_epoll_forked(KernelEpollRegistry *reg);

// Pure core eventfd2 & timerfd (zero host pipes, zero background threads).
int64_t kernel_eventfd_create(GuestFdTable *table, uint32_t initial, unsigned flags);
int64_t kernel_timerfd_create(GuestFdTable *table, int clockid, unsigned flags);
int kernel_event_file_id(const GuestFdResource *resource, KernelObjectId *id);
int kernel_event_file_adopt(struct Instance *instance, KernelEpollRegistry *reg, KernelObjectId id,
                            GuestFdResource *out);
// timerfd_settime and timerfd_gettime with the guest's arguments, in the guest's memory.
int64_t kernel_timerfd_settime_guest(GuestFdTable *files, const GuestMemory *memory, const uint64_t args[6]);
int64_t kernel_timerfd_gettime_guest(GuestFdTable *files, const GuestMemory *memory, const uint64_t args[6]);
int64_t kernel_timerfd_settime(GuestFdTable *table, int fd, int flags,
                               const KernelTimespec new_val[2], KernelTimespec old_val[2]);
int64_t kernel_timerfd_gettime(GuestFdTable *table, int fd, KernelTimespec cur_val[2]);

// Unified epoll (EPOLLET + EPOLLONESHOT + Windows dual-path CV vs WSAPoll+self-wake).
int64_t kernel_epoll_create(KernelEpollRegistry *reg, unsigned flags);
int64_t kernel_epoll_ctl(KernelEpollRegistry *reg, int epfd, int op, int fd, GuestFdEvent event);
int64_t kernel_epoll_wait(KernelEpollRegistry *reg, int epfd, GuestFdEvent *events,
                          size_t capacity, int64_t deadline_ns);

// How a restore makes eventfds, timerfds and epoll instances again (core/snapshot/snapshot.h). Epoll
// instances need KernelSnapshotRestore.epolls.
struct KernelSnapshotFileKind;
extern const struct KernelSnapshotFileKind kernel_eventfd_snapshot_kind, kernel_timerfd_snapshot_kind,
    kernel_epoll_snapshot_kind;
// Unified poll / ppoll / pselect6 backend.
int64_t kernel_poll_fds(KernelEpollRegistry *reg, GuestPollFd *fds, size_t count, int64_t *remaining_ns);

#endif
