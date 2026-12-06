#ifndef RUNTIME_POSIX_POLL_WAIT_H
#define RUNTIME_POSIX_POLL_WAIT_H

#include "core/event/waiter.h"

#include <poll.h>

// Slot zero is reserved for the thread's wake pipe. Returns true when native entries
// have results to inspect. When entries is NULL, briefly waits on the blocker alone.
int host_posix_poll_wait(struct pollfd *entries, nfds_t count, KernelThreadBlocker *blocker, int64_t deadline);

#endif
