#ifndef ELF_RUNTIME_DARWIN_WORKER_START_H
#define ELF_RUNTIME_DARWIN_WORKER_START_H

// What a macOS worker is started with (refactor/31-cli.md, section 4): the part of the RunSpec that
// is the process's, which `vmia` (host/darwin/launch.c) writes into a file and the instance's
// supervisor hands the worker as WORKER_START_FD (process.h). A worker reads nothing else: no
// environment variable, no argument but its role.
//
// The record is the bytes "VMIAWS1" and a NUL, then pairs of NUL-ended strings, a key and its
// value: `arg`, `env`, `debug` and `publish` once per item, in order; `cwd`, `user`, `trace`, `cpu`,
// `insn-policy`, `egress` and `dns` at most once; `allow-setuid`, `restore` and `ready` with the
// value "1".

#include "core/instance/run_spec.h"

#include <stdbool.h>
#include <stddef.h>

enum { WORKER_START_BYTES = 1 << 20 };

typedef struct {
    RunStrings argv; // empty for a restore
    RunStrings env;  // NAME=VALUE, as run_spec_environment made them
    RunStrings debug; // KEY or KEY=VALUE, which the worker sets (debug_options_set)
    // The ports the instance publishes (-p, core/net/loopback.h), which its first process enters in
    // the instance's loopback table; empty for any other.
    RunStrings publish;
    const char *cwd; // the guest's working directory (-w); NULL: /
    const char *user, *trace, *cpu, *insn_policy, *egress, *dns; // NULL when not given
    bool allow_setuid, restore;
    // The worker has WORKER_READY_FD (process.h), where it says its program is about to run
    // (worker_start_ready): `vmia run -d` waits for that (host/posix/detach.h).
    bool ready;
} WorkerStart;

// The record of `start` into *data (malloc'd; the caller frees it) and *size. 0, E2BIG past
// WORKER_START_BYTES, or ENOMEM.
int worker_start_encode(const WorkerStart *start, char **data, size_t *size);

// The record in the regular file `fd`, read whole into *bytes (malloc'd; the caller frees it, after
// worker_start_free): *start points into it. 0, or EINVAL for a file that is not one, or a host errno.
int worker_start_read(int fd, char **bytes, WorkerStart *start);
void worker_start_free(WorkerStart *start);

// Once the first program is about to run, or a restore to resume: one byte on WORKER_READY_FD,
// which is then closed, when the record has `ready`; nothing otherwise. Once.
void worker_start_ready(const WorkerStart *start);

// The worker's own part of the program (worker/darwin_*.c): it runs the record's program, or
// restores the snapshot at WORKER_CHECKPOINT_FD, and returns the status the process ends with.
// host/darwin/launch.c calls it when the program is started as a worker (instance_role).
int darwin_worker_main(const WorkerStart *start);

#endif
