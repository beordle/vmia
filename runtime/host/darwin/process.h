#ifndef ELF_RUNTIME_DARWIN_PROCESS_H
#define ELF_RUNTIME_DARWIN_PROCESS_H

#include <sys/types.h>

enum {
    // Descriptors the worker starts with; the first one after them is free.
    WORKER_BROKER_FD = 3, WORKER_LIFETIME_FD = 4,
    WORKER_CHECKPOINT_FD = 5, WORKER_CHECKPOINT_CONTROL_FD = 6,
    WORKER_CACHE_READ_FD = 7, WORKER_CACHE_WRITE_FD = 8,
    WORKER_FIRST_FREE_FD = 9,
    WORKER_TRACE = 1, WORKER_SYSCALL_STATS = 2, WORKER_NO_WRITE_WATCH = 32,
    WORKER_DARWIN_INIT = 64, // trusted launcher only
    WORKER_OPTIONS = WORKER_TRACE | WORKER_SYSCALL_STATS | WORKER_NO_WRITE_WATCH,
};

// Starts a worker of an instance with its descriptors `broker` and `lifetime` (instance.c), the
// checkpoint image and channel (-1 when it has none), and the standard streams.
int worker_spawn(pid_t *pid, const char *worker, char *const argv[], int broker, int lifetime,
                 int checkpoint, int checkpoint_control, const int streams[3], unsigned options);
unsigned worker_options(void);
int worker_exit_status(int status);

enum { CHECKPOINT_SAVE = 'S', CHECKPOINT_READY = 'R', CHECKPOINT_COMMIT = 'C', CHECKPOINT_ABORT = 'A' };

typedef struct WorkerCheckpointPublisher {
    int (*publish)(void *context); // nonzero keeps the guest alive
    void *context;
} WorkerCheckpointPublisher;

// Reply to a worker that has finished writing its image and is still frozen.
// Returns a host errno on a broken channel.
int worker_checkpoint_answer(int channel, const WorkerCheckpointPublisher *publisher);

#endif
