#ifndef ELF_RUNTIME_CORE_EPOLL_H
#define ELF_RUNTIME_CORE_EPOLL_H

#include "fd_events.h"
#include "fd_table.h"
#include "waiter.h"

#ifdef _WIN32
#ifndef _WINSOCKAPI_
#include <winsock2.h>
#endif
#endif

typedef struct KernelEpoll KernelEpoll;

// Host-specific poller adapter for non-kernel FDs (e.g. Winsock SOCKET or inherited Win32 pipes).
typedef struct {
    // Returns 1 if `resource` is a native host socket and writes its native handle to `*out_sock`.
    int (*is_host_socket)(GuestFdResource resource, uintptr_t *out_sock);
    // Returns 1 if `resource` is a pollable non-socket host resource (e.g. inherited pipe/console)
    // and returns its immediate readiness mask in `*out_mask`.
    int (*poll_other)(GuestFdResource resource, uint32_t requested, uint32_t *out_mask);
    // Non-blocking poll for a host socket (fallback / immediate check).
    uint32_t (*poll_socket_now)(GuestFdResource resource, uint32_t requested);
    // Host poll events and a deadline for a pending transport handshake.
    short (*socket_connect_wait)(GuestFdResource resource, int *timeout_ms);
    // Returns 1 if resource can be added to epoll (0 = EPERM).
    int (*can_epoll)(GuestFdResource resource);
} KernelHostPollOps;

typedef struct {
    GuestFdTable *files;
    KernelBlockHooks hooks;
    KernelHostPollOps host_poll;
    KernelEpoll *epolls;
#ifdef _WIN32
    SOCKET self_wake_sock;
    struct sockaddr_in self_wake_addr;
    int self_wake_ready;
#endif
} KernelEpollRegistry;

void kernel_epoll_registry_init(KernelEpollRegistry *reg, GuestFdTable *files,
                                KernelBlockHooks hooks, KernelHostPollOps host_poll);
void kernel_epoll_on_file_destroy(KernelEpollRegistry *reg, const GuestFileDescription *file);

// Pure core eventfd2 & timerfd (zero host pipes, zero background threads).
int64_t kernel_eventfd_create(GuestFdTable *table, uint32_t initial, unsigned flags);
int64_t kernel_timerfd_create(GuestFdTable *table, int clockid, unsigned flags);
int64_t kernel_timerfd_settime(GuestFdTable *table, int fd, int flags,
                               const KernelTimespec new_val[2], KernelTimespec old_val[2]);
int64_t kernel_timerfd_gettime(GuestFdTable *table, int fd, KernelTimespec cur_val[2]);

// Unified epoll (EPOLLET + EPOLLONESHOT + Windows dual-path CV vs WSAPoll+self-wake).
int64_t kernel_epoll_create(KernelEpollRegistry *reg, unsigned flags);
int64_t kernel_epoll_ctl(KernelEpollRegistry *reg, int epfd, int op, int fd, GuestFdEvent event);
int64_t kernel_epoll_wait(KernelEpollRegistry *reg, int epfd, GuestFdEvent *events,
                          size_t capacity, int timeout_ms);

// Unified poll / ppoll / pselect6 backend.
int64_t kernel_poll_fds(KernelEpollRegistry *reg, GuestPollFd *fds, size_t count, int64_t *remaining_ns);

#endif
