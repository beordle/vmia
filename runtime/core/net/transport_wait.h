#ifndef ELF_RUNTIME_CORE_NET_TRANSPORT_WAIT_H
#define ELF_RUNTIME_CORE_NET_TRANSPORT_WAIT_H

// How a socket call on the instance's transport waits (refactor/38-loopback.md): every call that may
// wait tries, and on -EAGAIN subscribes to the wake point the try named, arms it and tries again
// before it sleeps with the process's locks released (or, where the task may, parks:
// core/event/park.h). AF_UNIX (core/net/unix_socket.c) and the loopback's TCP
// (core/net/inet_local_socket.c) wait alike.

#include "core/net/transport.h"

// One try of an operation: its result, or -EAGAIN with *wait the reference whose wake point tells
// when to try again (the caller's own endpoint, a full receiver's, a listener's, or the pool's).
typedef int64_t (*KernelTransportAttempt)(void *context, uint32_t *wait);
// Whether the call may park now, with what it has done so far: if so, it has recorded that for its
// run again. NULL: it has done nothing a run again would not redo.
typedef int (*KernelTransportParkable)(void *context);

// Who waits: on the caller's own endpoint `ref`, through the caller's watch of it.
typedef struct {
    KernelTransport *view;
    uint32_t ref;
    KernelWakeWatch *watch;
} KernelTransportWaiter;

// Tries until completion, an error, a signal (-EINTR), or the deadline the timeout sets (none when
// `nonblock`: one try). -EAGAIN when the time ran out; KERNEL_PARK when the call parked.
// `timeout` NULL: the waiter's endpoint's own (SO_SNDTIMEO when `interest` is GUEST_EVENT_OUT, else
// SO_RCVTIMEO), read only once the first try found it must wait, so that a call that need not wait
// takes the transport's lock once.
int64_t kernel_transport_wait(const KernelTransportWaiter *waiter, int nonblock, const KernelTimeval *timeout,
                              uint32_t interest, KernelTransportAttempt attempt, void *context,
                              KernelTransportParkable parkable);

#endif
