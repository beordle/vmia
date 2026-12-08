#ifndef ELF_RUNTIME_DARWIN_WORKER_START_H
#define ELF_RUNTIME_DARWIN_WORKER_START_H

// What a macOS worker is started with: the record of core/instance/worker_start.h, which `vmia`
// (host/darwin/launch.c) writes into a file and the instance's supervisor hands the worker as
// WORKER_START_FD (process.h). A worker reads nothing else: no environment variable, no argument
// but its role. Its `ready` says the worker has WORKER_READY_FD, where it says its program is about
// to run (worker_start_ready): `vmia run -d` waits for that (host/posix/detach.h).
#include "core/instance/worker_start.h"

// The record in the regular file `fd`, read whole into *bytes (malloc'd; the caller frees it, after
// worker_start_free): *start points into it. 0, or EINVAL for a file that is not one, or a host errno.
int worker_start_read(int fd, char **bytes, WorkerStart *start);

// Once the first program is about to run, or a restore to resume: one byte on WORKER_READY_FD,
// which is then closed, when the record has `ready`; nothing otherwise. Once.
void worker_start_ready(const WorkerStart *start);

// The worker's own part of the program (worker/darwin_*.c): it runs the record's program, or
// restores the snapshot at WORKER_CHECKPOINT_FD, and returns the status the process ends with.
// host/darwin/launch.c calls it when the program is started as a worker (instance_role).
int darwin_worker_main(const WorkerStart *start);

#endif
