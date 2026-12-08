#ifndef ELF_RUNTIME_CORE_INSTANCE_LAUNCH_H
#define ELF_RUNTIME_CORE_INSTANCE_LAUNCH_H

// What a host does for the command line (cli/, refactor/31-cli.md section 4): each program that
// is `vmia` links one host's implementation of this. The command line knows no host, and a host
// parses no command line.

#include "core/instance/control.h"
#include "core/instance/run_spec.h"
#include "core/util/debug_options.h"

#include <stddef.h>
#include <stdint.h>

// Starts the instance `spec` describes, which run_spec_check passed, and stays with it: returns the status its first process
// ended with, as a shell reports one (128 plus the signal for a death by signal), or does not
// return and ends with that status. INSTANCE_FAILED when the instance could not start, with why
// on stderr.
enum { INSTANCE_FAILED = 125 };
int instance_run(const RunSpec *spec);

// The same for a host whose embedder runs the instance from an event loop of its own, which may
// not block (a WebAssembly module in a page, or in Node: refactor/34-wasm.md section 6):
// instance_start starts what instance_run would and returns at once, 0 or INSTANCE_FAILED with why
// on stderr; the embedder then calls instance_step until it says the instance ended. Each call runs
// the instance for about `budget_ns` (more when one slice of a guest thread takes longer) and
// returns when the embedder is to call it next: 0, soon (it has more to do); a time of the
// monotonic clock (core/host_sync.h), in nanoseconds, by which at the latest (a guest's sleep);
// INSTANCE_STEP_WAIT, once the embedder hands it something (standard input); or
// INSTANCE_STEP_DONE, with the status its first process ended with in *status, as instance_run
// returns it. Either way it may be called earlier, as when the embedder handed it something.
enum { INSTANCE_STEP_WAIT = -1, INSTANCE_STEP_DONE = -2 };
int instance_start(const RunSpec *spec);
int64_t instance_step(int64_t budget_ns, int *status);
// Sends `command` to the instance `name` of `state_dir` over its control channel
// (core/instance/control.h); a snapshot command's snapshot goes to `file`, whole or not at all.
// Returns core/instance/control.h's CONTROL_OK, CONTROL_REJECTED or CONTROL_BROKEN, the last two
// with why in `message`.
int instance_request(const char *state_dir, const char *name, const char *command, const char *file, char *message,
                     size_t capacity);

// Starts spec->argv in the running instance `name` of `state_dir` (vmia exec), and waits for the
// process to end. Of `spec` it takes the program and its arguments, -w, -e, --env-host, --user
// and -i: the process has the caller's standard output and error, and its standard input with -i
// (else an empty one). Its environment is the caller's to make, as for instance_run
// (run_spec_environment), and goes in the request (ControlExec). Returns the process's status as a
// shell reports it, or INSTANCE_FAILED with why on stderr when it did not start or the instance
// went away first. Only where instance_host.exec, which the command line checks, without -t.
int instance_exec(const char *state_dir, const char *name, const RunSpec *spec);

// One running instance that has a name.
typedef struct {
    const char *name;
    long pid; // the host process that answers for it
} InstanceListed;
// Calls `each` for every running instance of `state_dir` that has a name. Returns CONTROL_OK, or
// CONTROL_BROKEN when the state directory cannot be read.
int instance_list(const char *state_dir, void (*each)(void *context, const InstanceListed *listed), void *context);

// Prints the host's devices that an instance can be told to use (vmia device list), such as its
// audio endpoints. Returns 0, or INSTANCE_FAILED with why on stderr; a host with none to choose
// from says so.
int instance_list_devices(void);

// Where this user's instances keep their state when VMIA_HOME does not say, into `buffer`. Returns
// `buffer`, or NULL when the host has no place for it.
const char *instance_default_state_dir(char *buffer, size_t size);

// The state directory's files (refactor/31-cli.md, section 6.1): what the command line needs of
// the host to keep the default environment of `vmia shell` under $VMIA_HOME. Each but the first returns 0, or
// INSTANCE_FAILED with why on stderr.
//
// Whether there is a file or a directory at `path` (1) or not (0).
int instance_path_exists(const char *path);
// Makes the directory `path` and the ones above it that are missing, private to this user.
int instance_make_directory(const char *path);
// Fetches `url` into the file `file`, which appears whole or not at all, with the host's own means
// (and so the host's network settings, not the guest's --egress). The caller checks what came.
int instance_fetch(const char *url, const char *file);
// Unpacks the tar archive `archive`, compressed with gzip or not, into the directory `directory`,
// which must not be there yet: it appears whole or not at all. When another caller made it
// meanwhile, that one is kept and this one's work is dropped.
int instance_unpack(const char *archive, const char *directory);

// What this host's instances can be started with (core/instance/run_spec.h). The command line
// refuses what it rules out (run_spec_check) before instance_run is called.
extern const RunHost instance_host;

// The debugging switches of this host's instances (core/util/debug_options.h). The command line
// sets the ones the specification names before instance_run is called, in this process.
extern const DebugOptionInfo *const instance_debug_options[];

#endif
