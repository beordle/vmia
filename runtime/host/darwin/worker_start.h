#ifndef ELF_RUNTIME_DARWIN_WORKER_START_H
#define ELF_RUNTIME_DARWIN_WORKER_START_H

// What a macOS worker is started with (refactor/31-cli.md, section 4): the part of the RunSpec that
// is the process's, which `vmia` (host/darwin/launch.c) writes into a file and the instance's
// supervisor hands the worker as WORKER_START_FD (process.h). A worker reads nothing else: no
// environment variable, no argument but its role.
//
// The record is the bytes "VMIAWS1" and a NUL, then pairs of NUL-ended strings, a key and its
// value: `arg`, `env` and `debug` once per item, in order; `user`, `trace`, `cpu`, `insn-policy`,
// `egress` and `dns` at most once; `allow-setuid` and `restore` with the value "1".

#include "core/instance/run_spec.h"

#include <stdbool.h>
#include <stddef.h>

enum { WORKER_START_BYTES = 1 << 20 };

typedef struct {
    RunStrings argv; // empty for a restore
    RunStrings env;  // NAME=VALUE, as run_spec_environment made them
    RunStrings debug; // KEY or KEY=VALUE, which the worker sets (debug_options_set)
    const char *user, *trace, *cpu, *insn_policy, *egress, *dns; // NULL when not given
    bool allow_setuid, restore;
} WorkerStart;

// The record of `start` into *data (malloc'd; the caller frees it) and *size. 0, E2BIG past
// WORKER_START_BYTES, or ENOMEM.
int worker_start_encode(const WorkerStart *start, char **data, size_t *size);

// The record in the regular file `fd`, read whole into *bytes (malloc'd; the caller frees it, after
// worker_start_free): *start points into it. 0, or EINVAL for a file that is not one, or a host errno.
int worker_start_read(int fd, char **bytes, WorkerStart *start);
void worker_start_free(WorkerStart *start);

// The worker's own part of the program (worker/darwin_*.c): it runs the record's program, or
// restores the snapshot at WORKER_CHECKPOINT_FD, and returns the status the process ends with.
// host/darwin/launch.c calls it when the program is started as a worker (instance_role).
int darwin_worker_main(const WorkerStart *start);

#endif
