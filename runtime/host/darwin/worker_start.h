#ifndef ELF_RUNTIME_HOST_DARWIN_WORKER_START_H
#define ELF_RUNTIME_HOST_DARWIN_WORKER_START_H

// What a macOS worker does first (refactor/31-cli.md, section 4). Its supervisor spawns it with
// no command line and no environment; what it runs comes on WORKER_SPEC_FD (process.h) as the
// bytes of a WorkerSpec (core/instance/worker_spec.h) its launcher made from the RunSpec.

#include "core/instance/worker_spec.h"
#include "core/util/debug_options.h"

// Reads the specification into `spec`, whose strings stay valid for the process's life, and
// applies what every macOS worker applies alike, before any guest thread runs: the debugging
// switches, which `tables` must all know; the identity (--user, --allow-setuid); the trace's
// categories; the egress setting and DNS rules, and the guest's standard streams, 0, 1 and 2, for
// darwin_guest_init (darwin_guest_set_settings). Returns NULL, or why the worker cannot start.
const char *darwin_worker_start(WorkerSpec *spec, DebugOptionTables tables);

// Wipes the egress setting once darwin_guest_init took it: a proxy's credentials are the
// supervisor's alone, which makes every proxied connection.
void darwin_worker_forget_egress(WorkerSpec *spec);

#endif
