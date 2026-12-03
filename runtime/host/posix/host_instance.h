#ifndef ELF_RUNTIME_HOST_POSIX_HOST_INSTANCE_H
#define ELF_RUNTIME_HOST_POSIX_HOST_INSTANCE_H

// The instance (core/instance.h) of a host whose processes are the guest's processes, with the
// guest's pids, and whose kernel is Linux: the Linux worker, where fork is the host's fork and
// getpid the host's. Process groups and sessions are the host's own; the host numbers the
// processes and carries the Unix domain socket names, so pid_alloc and local_bind are NULL.
//
// The loopback network's table (core/net/loopback.h) is in memory every process of the instance
// shares: an anonymous shared mapping, which fork hands down, made by the instance's first process
// before the guest starts. Its lock is a robust process-shared mutex, so a process that dies
// holding it does not stop the others.

#include "../../core/instance.h"

extern Instance host_instance;

// Makes the instance's shared state: its first process calls it once, before the guest runs and
// so before any fork. Returns 0 or a negative Linux errno; until it succeeds, loopback is NULL.
int host_instance_init(void);

#endif
