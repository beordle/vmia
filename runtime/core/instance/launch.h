#ifndef ELF_RUNTIME_CORE_INSTANCE_LAUNCH_H
#define ELF_RUNTIME_CORE_INSTANCE_LAUNCH_H

// What a host does for the command line (cli/, refactor/31-cli.md section 4): each program that
// is `vmia` links one host's implementation of this. The command line knows no host, and a host
// parses no command line.

#include "core/instance/run_spec.h"
#include "core/util/debug_options.h"

#include <stddef.h>

// Starts the instance `spec` describes and stays with it: returns the status its first process
// ended with, as a shell reports one (128 plus the signal for a death by signal), or does not
// return and ends with that status. INSTANCE_FAILED when the instance could not start, with why
// on stderr.
enum { INSTANCE_FAILED = 125 };
int instance_run(const RunSpec *spec);

// Sends `command` to the instance `name` of `state_dir` over its control channel
// (core/instance/control.h); a snapshot command's snapshot goes to `file`, whole or not at all.
// Returns core/instance/control.h's CONTROL_OK, CONTROL_REJECTED or CONTROL_BROKEN, the last two
// with why in `message`.
int instance_request(const char *state_dir, const char *name, const char *command, const char *file, char *message,
                     size_t capacity);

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

// The debugging switches of this host's instances (core/util/debug_options.h).
extern const DebugOptionInfo *const instance_debug_options[];

#endif
