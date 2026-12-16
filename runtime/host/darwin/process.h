#ifndef ELF_RUNTIME_DARWIN_PROCESS_H
#define ELF_RUNTIME_DARWIN_PROCESS_H

#include <sys/types.h>

enum {
    // Descriptors the worker starts with; the first one after them is free.
    WORKER_BROKER_FD = 3, WORKER_LIFETIME_FD = 4,
    // A first process that can be snapshotted: the stream its images go through
    // (checkpoint_channel.h) and the gate it is asked on (CHECKPOINT_*). Absent for the others.
    WORKER_CHECKPOINT_FD = 5, WORKER_CHECKPOINT_CONTROL_FD = 6,
    WORKER_START_FD = 7, // what it runs, and how (worker_start.h)
    WORKER_READY_FD = 8, // where it says its program is about to run, when its start record says so
    WORKER_RESTORE_FD = 9, // a restore: the snapshot it continues, a file
    WORKER_CACHE_READ_FD = 10, WORKER_CACHE_WRITE_FD = 11,
    WORKER_FIRST_FREE_FD = 12,
    WORKER_TRACE = 1, WORKER_SYSCALL_STATS = 2, WORKER_NO_WRITE_WATCH = 32,
    WORKER_DARWIN_INIT = 64, // trusted launcher only
    WORKER_OPTIONS = WORKER_TRACE | WORKER_SYSCALL_STATS | WORKER_NO_WRITE_WATCH,
};

// The one argument a worker is started with: its role (host/darwin/launch.c, instance_role).
#define WORKER_ROLE "--vmia-worker"

// Starts `worker`, the program `vmia` is, as a worker of an instance: with its descriptors `broker`
// and `lifetime` (instance.c), its start record `start` (worker_start.h), the snapshot it restores,
// the stream and gate of its snapshots, the descriptor it says it is ready on (each -1 when it has
// none), and the standard streams. Its environment is empty.
int worker_spawn(pid_t *pid, const char *worker, int broker, int lifetime, int start, int restore, int checkpoint,
                 int checkpoint_control, int ready, const int streams[3]);

// Configures an optional persistent IR-JIT cache file path for the instance's first worker
// (opened outside the App Sandbox on WORKER_CACHE_READ_FD / WORKER_CACHE_WRITE_FD and atomically
// renamed into place by `worker_commit_pending_cache()` once the worker exits).
void worker_set_ir_jit_cache(const char *cache_path);
void worker_commit_pending_cache(void);

// The gate. CHECKPOINT_SAVE_SAME_CPU asks for a snapshot of a guest that sees the host's own CPU
// (--cpu host), which only a machine with the same CPU restores (vmia snapshot --same-cpu).
enum { CHECKPOINT_SAVE = 'S', CHECKPOINT_SAVE_SAME_CPU = 's', CHECKPOINT_READY = 'R', CHECKPOINT_COMMIT = 'C',
       CHECKPOINT_ABORT = 'A' };

typedef struct WorkerCheckpointPublisher {
    int (*publish)(void *context); // nonzero keeps the guest alive
    void *context;
} WorkerCheckpointPublisher;

// Reply to a worker that has finished writing its image and is still frozen.
// Returns a host errno on a broken channel.
int worker_checkpoint_answer(int channel, const WorkerCheckpointPublisher *publisher);

#endif
