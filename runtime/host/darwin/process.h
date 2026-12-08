#ifndef ELF_RUNTIME_DARWIN_PROCESS_H
#define ELF_RUNTIME_DARWIN_PROCESS_H

#include <sys/types.h>

enum {
    // Descriptors the worker starts with; the first one after them is free. The specification is
    // a file of at most WORKER_SPEC_BYTES (worker_start.h).
    WORKER_BROKER_FD = 3, WORKER_LIFETIME_FD = 4,
    WORKER_CHECKPOINT_FD = 5, WORKER_CHECKPOINT_CONTROL_FD = 6, WORKER_SPEC_FD = 7, WORKER_FIRST_FREE_FD = 8,
    WORKER_SPEC_BYTES = 1 << 20,
};

// Starts a worker of an instance with its descriptors `broker` and `lifetime` (instance.c), its
// specification `spec`, the checkpoint image and channel (-1 when it has none), and the standard
// streams. The worker has no arguments but its name and an empty environment: all it is told is
// the specification.
int worker_spawn(pid_t *pid, const char *worker, int broker, int lifetime, int spec, int checkpoint,
                 int checkpoint_control, const int streams[3]);
int worker_exit_status(int status);

// The checkpoint channel's bytes (WORKER_CHECKPOINT_CONTROL_FD): the launcher asks for a snapshot
// (SAVE); the worker writes its image, stays frozen and says READY; COMMIT ends it, ABORT lets it go
// on. No launcher asks yet: `vmia snapshot` reaches an instance by its name, which macOS's do not
// have yet (refactor/31-cli.md, section 7, step 4).
enum { CHECKPOINT_SAVE = 'S', CHECKPOINT_READY = 'R', CHECKPOINT_COMMIT = 'C', CHECKPOINT_ABORT = 'A' };

#endif
