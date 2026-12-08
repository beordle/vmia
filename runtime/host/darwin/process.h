#ifndef ELF_RUNTIME_DARWIN_PROCESS_H
#define ELF_RUNTIME_DARWIN_PROCESS_H

#include <sys/types.h>

enum {
    // Descriptors the worker starts with; the first one after them is free.
    WORKER_BROKER_FD = 3, WORKER_LIFETIME_FD = 4,
    WORKER_CHECKPOINT_FD = 5, WORKER_CHECKPOINT_CONTROL_FD = 6,
    WORKER_START_FD = 7, // what it runs, and how (worker_start.h)
    WORKER_READY_FD = 8, // where it says its program is about to run, when its start record says so
    WORKER_FIRST_FREE_FD = 9,
};

// The one argument a worker is started with: its role (host/darwin/launch.c, instance_role).
#define WORKER_ROLE "--vmia-worker"

// Starts `worker`, the program `vmia` is, as a worker of an instance: with its descriptors `broker`
// and `lifetime` (instance.c), its start record `start` (worker_start.h), the checkpoint image and
// channel and the descriptor it says it is ready on (-1 when it has none), and the standard streams.
// Its environment is empty.
int worker_spawn(pid_t *pid, const char *worker, int broker, int lifetime, int start, int checkpoint,
                 int checkpoint_control, int ready, const int streams[3]);

enum { CHECKPOINT_SAVE = 'S', CHECKPOINT_READY = 'R', CHECKPOINT_COMMIT = 'C', CHECKPOINT_ABORT = 'A' };

typedef struct WorkerCheckpointPublisher {
    int (*publish)(void *context); // nonzero keeps the guest alive
    void *context;
} WorkerCheckpointPublisher;

// Reply to a worker that has finished writing its image and is still frozen.
// Returns a host errno on a broken channel.
int worker_checkpoint_answer(int channel, const WorkerCheckpointPublisher *publisher);

#endif
