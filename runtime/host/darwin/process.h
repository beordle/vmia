#ifndef ELF_RUNTIME_DARWIN_PROCESS_H
#define ELF_RUNTIME_DARWIN_PROCESS_H

#include <sys/types.h>

enum {
    // Descriptors the worker starts with; the first one after them is free. The specification is
    // a file of at most WORKER_SPEC_BYTES (worker_start.h).
    WORKER_BROKER_FD = 3, WORKER_LIFETIME_FD = 4,
    WORKER_RESTORE_FD = 5, WORKER_CONTROL_FD = 6, WORKER_SPEC_FD = 7, WORKER_FIRST_FREE_FD = 8,
    WORKER_SPEC_BYTES = 1 << 20,
};

// Starts a worker of an instance with its descriptors `broker` and `lifetime` (instance.c), its
// specification `spec`, the snapshot it restores (`restore`, -1 when it starts a program), the
// end of the instance's control channel the supervisor hands its commands over (`control`, -1 when
// the instance has no name: host/posix/control.h, posix_control_hand), and the standard streams.
// The worker has no arguments but its name and an empty environment: all it is told is the
// specification.
int worker_spawn(pid_t *pid, const char *worker, int broker, int lifetime, int spec, int restore, int control,
                 const int streams[3]);
int worker_exit_status(int status);

#endif
