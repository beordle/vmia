#ifndef ELF_RUNTIME_HOST_POSIX_DETACH_H
#define ELF_RUNTIME_HOST_POSIX_DETACH_H

// -d on a POSIX host (core/instance/launch.h's instance_run, refactor/31-cli.md section 5.2): the
// instance goes on in a child of this process, in a session of its own, while the caller's process
// waits only until the instance says it runs.
//
// posix_detach forks. The child's standard input is /dev/null and its standard output and error
// are spec->log, so that what vmia and the guest write goes there; it returns 0 in the child,
// which goes on to start the instance and calls posix_detach_ready once its first process is
// about to run (or a restore to resume), after its name answers. The caller's process returns 1,
// with *status: 0 once the child is ready, having printed the instance's name; else what the child
// wrote to the log goes to the caller's standard error, and *status is the child's exit status.
// Returns -1 when it could not start the child, with why on stderr.

#include "core/instance/run_spec.h"

int posix_detach(const RunSpec *spec, int *status);
// In the child: the instance runs. Once; nothing before posix_detach, or in a process that did
// not detach.
void posix_detach_ready(void);
// In the child: the descriptor posix_detach_ready writes to, for a host whose ready point is in a
// process it starts (macOS: the worker, WORKER_READY_FD), which writes the one byte itself; -1 in
// a process that did not detach. The child keeps it: lent, not given.
int posix_detach_end(void);

#endif
