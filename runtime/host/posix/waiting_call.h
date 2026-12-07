// A host system call that may sleep for long: a read of an empty pipe, a lock that waits, the
// open of a FIFO that waits for its other end, a poll. A guest signal must end it as Linux's
// signals end the guest's own call: with EINTR, wherever the signal comes, before the call has
// begun to sleep too. The worker's HostThread.host_call makes such calls (core/host.h); a thread
// that runs no guest task, and a host that has no such call, make the call as it is.

#ifndef RUNTIME_POSIX_WAITING_CALL_H
#define RUNTIME_POSIX_WAITING_CALL_H

#include <stdint.h>

// The host's call `number` (sys/syscall.h) with `args`, for the task of this thread
// (kernel_current). Returns as the C library's call would: the result, or -1 with errno.
// Without HostThread.host_call off Linux, the call goes through the C library: there it is one
// of read, write, flock, fcntl and, where the host's headers number it, openat.
long host_posix_waiting_call(long number, const uint64_t args[6]);

#endif
