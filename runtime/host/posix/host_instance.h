#ifndef ELF_RUNTIME_HOST_POSIX_HOST_INSTANCE_H
#define ELF_RUNTIME_HOST_POSIX_HOST_INSTANCE_H

// The instance (core/instance.h) of a host whose processes are the guest's processes, with the
// guest's pids, and whose kernel is Linux: the Linux worker, where fork is the host's fork and
// getpid the host's. Process groups and sessions are the host's own; the host numbers the
// processes and carries the socket names, so pid_alloc and local_bind are NULL.

#include "../../core/instance.h"

extern Instance host_instance;

#endif
