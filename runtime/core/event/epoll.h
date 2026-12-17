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
typedef struct KernelHostWait {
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

// The epoll instances of one host process and how it looks at host files. It is the host process's,
// not a guest process's: where several guest processes share the host process (an in-process fork,
// refactor/22-single-process.md, section 15; a vfork child with a table of its own), every
// descriptor table there names the same registry (GuestFdTable.epolls), an epoll instance is an open
// file description that a fork or SCM_RIGHTS shares between them, and when a description goes, every
// epoll instance of the host process lets go of it. Each call names its caller's descriptors
// (`files`); `files` here is the first process's, which a snapshot and a restore use (they are
// refused while the host process holds another guest process).
typedef struct KernelEpollRegistry {
    GuestFdTable *files;
    KernelBlockHooks hooks; // what a wait drops and takes again: the calling task's locks
    KernelHostPollOps host_poll;
    KernelEpoll *epolls;
    // The list of epolls changes under this spin lock (a new epoll, an epoll's close), and so do
    // their watches where an open file goes away (kernel_epoll_on_file_destroy): its last reference
    // may go in a KSYS_LOCK_PATH call, beside others of that class (an open whose descriptor did not
    // fit, a getdents that waited while its file was closed), or in another guest process of the
    // host process, which has locks of its own. A watch's other changes are under the caller's
    // KernelLocks.files held for writing. A host fork holds that, so no one holds the spin lock then.
    uint32_t destroying;
    // The references the host process's epoll_wait and poll calls hold while they work without
    // their locks (epoll.c, SleepHolds), which a host fork copies. Under the spin lock.
    struct SleepHolds *sleeping;
#ifdef _WIN32
    SOCKET self_wake_sock;
    struct sockaddr_in self_wake_addr;
    int self_wake_ready;
#endif
} KernelEpollRegistry;

void kernel_epoll_registry_init(KernelEpollRegistry *reg, GuestFdTable *files,
                                KernelBlockHooks hooks, KernelHostPollOps host_poll);
void kernel_epoll_on_file_destroy(KernelEpollRegistry *reg, const GuestFileDescription *file);
// In the child of a POSIX fork, reset epoll control queues and release references held by the
// parent's sleeping epoll_wait and poll threads.
void kernel_epoll_before_fork(KernelEpollRegistry *reg);
void kernel_epoll_after_fork_parent(KernelEpollRegistry *reg);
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
// Each works on the caller's descriptors, `files` (whose `epolls` is `reg`).
int64_t kernel_epoll_create(KernelEpollRegistry *reg, GuestFdTable *files, unsigned flags);
int64_t kernel_epoll_ctl(KernelEpollRegistry *reg, GuestFdTable *files, int epfd, int op, int fd, GuestFdEvent event);
int64_t kernel_epoll_wait(KernelEpollRegistry *reg, GuestFdTable *files, int epfd, GuestFdEvent *events,
                          size_t capacity, int64_t deadline_ns);
int64_t kernel_epoll_wait_gen(KernelEpollRegistry *reg, GuestFdTable *files, int epfd, GuestFdEvent *events,
                              size_t capacity, int64_t deadline_ns, const uint32_t *wake_gen, uint32_t seen_gen);
void kernel_epoll_wake(KernelEpollRegistry *reg, GuestFdTable *files, int epfd);

// How a restore makes eventfds, timerfds and epoll instances again (core/snapshot/snapshot.h). Epoll
// instances need KernelSnapshotRestore.epolls.
struct KernelSnapshotFileKind;
extern const struct KernelSnapshotFileKind kernel_eventfd_snapshot_kind, kernel_timerfd_snapshot_kind,
    kernel_epoll_snapshot_kind;
// Unified poll / ppoll / pselect6 backend.
int64_t kernel_poll_fds(KernelEpollRegistry *reg, GuestFdTable *files, GuestPollFd *fds, size_t count,
                        int64_t *remaining_ns);
int64_t kernel_poll_fds_with(KernelEpollRegistry *reg, GuestFdTable *files, GuestPollFd *fds, size_t count,
                             int64_t *remaining_ns, const GuestPollSource *source);
// Shared guest-memory poll/select marshalers (used by both Linux and Darwin syscall dispatchers).
int64_t kernel_guest_poll(const GuestMemory *memory, const GuestFdEventOps *events, GuestFdTable *files,
                          uint64_t fds_addr, uint32_t count, int64_t *remaining_ns,
                          const GuestPollSource *source);
int64_t kernel_guest_select(const GuestMemory *memory, const GuestFdEventOps *events, GuestFdTable *files,
                            int32_t nfds, uint64_t raddr, uint64_t waddr, uint64_t eaddr,
                            size_t set_bytes, int64_t *remaining_ns, const GuestPollSource *source);

#endif
