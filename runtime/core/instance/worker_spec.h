#ifndef ELF_RUNTIME_CORE_INSTANCE_WORKER_SPEC_H
#define ELF_RUNTIME_CORE_INSTANCE_WORKER_SPEC_H

// What a worker that is a program of its own is started with (refactor/31-cli.md, section 4):
// macOS's, which a supervisor spawns from the instance's RunSpec, and which reads no environment
// and no command line. It is the part of the RunSpec one guest process needs, with the first
// program's environment as the command line made it (run_spec_environment), written as bytes by
// the launcher and read by the worker from a descriptor.
//
// The bytes are a run of strings, each ended by a NUL: "KEY=VALUE", or "KEY" for a switch. The
// keys, in any order but `arg`'s, `env`'s and `debug`'s among themselves:
//   user=UID[:GID]   allow-setuid   trace=CATEGORIES   cpu=BASELINE   insn-policy=POLICY
//   egress=SETTING   dns=RULES      debug=KEY[=VALUE]  env=NAME=VALUE arg=WORD   restore
//   remap=/GUEST (a restore's only)
// A value is everything after the first "="; it may hold more of them. Nothing but the launcher
// writes these bytes, but a worker refuses what it does not know rather than guess.

#include "core/instance/run_spec.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    const char *user; // UID[:GID], or NULL
    bool allow_setuid;
    const char *trace; // the trace's categories as run_spec_trace gives them, or NULL
    const char *cpu, *insn_policy, *egress, *dns;
    RunStrings debug; // KEY or KEY=VALUE (core/util/debug_options.h)
    RunStrings env;   // NAME=VALUE: the first program's whole environment
    RunStrings argv;  // the first program and its arguments; empty for a restore
    bool restore;     // the process goes on from the snapshot the worker is handed
    RunStrings remap; // a restore's: the mounts it takes whatever the snapshot recorded (RunSpec.remap)
} WorkerSpec;

// The worker's part of `spec`, with the first program's environment made from `caller` (the
// caller's environment, ended by NULL) as run_spec_environment makes it. The strings are the
// specification's and the caller's; the arrays are `out`'s own (worker_spec_free). Returns 0, or
// -1 when memory runs out.
int worker_spec_from_run(const RunSpec *spec, char *const *caller, WorkerSpec *out);

// `spec` as bytes, in *out (which the caller frees) and *size. Returns 0, or -1 when memory runs
// out or a string holds no "=" where its key needs one (env).
int worker_spec_encode(const WorkerSpec *spec, char **out, size_t *size);

// Reads `size` bytes of `data`, which the specification's strings then point into: `data` must
// outlive it. Returns 0, or -1 with one line in `message` saying what is wrong.
int worker_spec_decode(char *data, size_t size, WorkerSpec *out, char *message, size_t capacity);

// Releases the specification's arrays, and leaves it empty.
void worker_spec_free(WorkerSpec *spec);

#endif
