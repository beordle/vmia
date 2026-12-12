#ifndef ELF_RUNTIME_CORE_NET_INET_LOCAL_SOCKET_H
#define ELF_RUNTIME_CORE_NET_INET_LOCAL_SOCKET_H

// TCP on the instance's loopback as the guest sees it (refactor/38-loopback.md, section 4): the
// calls of a socket whose connection is the instance's own (core/net/inet_local.h), with their
// guest memory, their waits (core/net/transport_wait.h) and SIGPIPE. core/net/socket.c keeps the
// socket (its names, its descriptions, its options) and sends the calls that move bytes or wait
// here.

#include "core/net/inet_local.h"
#include "core/net/accounting.h"
#include "core/guest.h"

struct GuestSockets;

// What a process has of an endpoint: its reference and the watch its waiters sleep on.
typedef struct {
    KernelTransport *view;
    struct Instance *instance;
    const KernelSocketAccount *account;
    uint32_t ref;
    KernelWakeWatch watch;
} KernelInetLocalFile;

void kernel_inet_local_file_init(KernelInetLocalFile *file, KernelTransport *view, uint32_t ref);
void kernel_inet_local_file_destroy(KernelInetLocalFile *file);

// How a call waits: not (O_NONBLOCK, MSG_DONTWAIT), or until the timeout (SO_SNDTIMEO,
// SO_RCVTIMEO; zero: none); a receive until SO_RCVLOWAT bytes are there.
typedef struct {
    int nonblock;
    KernelTimeval timeout;
    int32_t low_water;
} KernelInetLocalWait;

// What a send or receive moves: guest vectors (`memory`), or one host buffer.
typedef struct {
    const GuestMemory *memory;
    const GuestIOVec *vectors;
    size_t count;
    void *buffer;
    size_t total;
    KernelInetReading *metadata; // optional recvmsg result
} KernelInetLocalData;

// send and receive with Linux's MSG_* flags.
int64_t kernel_inet_local_file_send(KernelInetLocalFile *file, const KernelInetLocalData *data, unsigned flags,
                                    const KernelInetLocalWait *how);
int64_t kernel_inet_local_file_receive(KernelInetLocalFile *file, const KernelInetLocalData *data, unsigned flags,
                                       const KernelInetLocalWait *how);
// Local TCP recvmsg can report a receive timestamp and TCP_CM_INQ.
int64_t kernel_inet_local_file_sendmsg(KernelInetLocalFile *file, const struct GuestSockets *sockets, uint64_t address,
                                       unsigned flags, const KernelInetLocalWait *how, int *short_send);
int64_t kernel_inet_local_file_recvmsg(KernelInetLocalFile *file, const struct GuestSockets *sockets, uint64_t address,
                                       unsigned flags, const KernelInetLocalWait *how, int inq, unsigned timestamp);
// connect(2) to `listener`: kernel_inet_local_connect, then for a blocking one its wait (its
// timeout ends it with EINPROGRESS).
int kernel_inet_local_file_connect(KernelInetLocalFile *file, uint32_t listener, const KernelNetSockaddr *local,
                                   const KernelNetSockaddr *peer, const KernelInetLocalWait *how);
int kernel_inet_local_file_accept(KernelInetLocalFile *file, const KernelInetLocalWait *how, uint32_t *accepted,
                                  KernelNetSockaddr *local, KernelNetSockaddr *peer);
// Readiness (GUEST_EVENT_*), with the watch armed for a poll that sleeps next; its queue.
uint32_t kernel_inet_local_file_poll(KernelInetLocalFile *file);
KernelWaiterQueue *kernel_inet_local_file_queue(KernelInetLocalFile *file);

#endif
