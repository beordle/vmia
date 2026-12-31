#ifndef ELF_RUNTIME_CORE_INSTANCE_LAUNCH_H
#define ELF_RUNTIME_CORE_INSTANCE_LAUNCH_H

// What a host does for the command line (cli/, refactor/31-cli.md section 4): each program that
// is `vmia` links one host's implementation of this. The command line knows no host, and a host
// parses no command line.

#include "core/instance/control.h"
#include "core/instance/run_spec.h"
#include "core/util/debug_options.h"
#include "core/util/tar.h"

#include <stddef.h>
#include <stdint.h>

// What the program does when it is not the command line: a host whose workers are this same
// executable, started anew (macOS: host/darwin/process.h), takes them here, before any word of the
// command line is read. Returns the status a worker ended with, or -1 for the command line.
int instance_role(int argc, char **argv);

// Starts the instance `spec` describes, which run_spec_check passed, and stays with it: returns the status its first process
// ended with, as a shell reports one (128 plus the signal for a death by signal), or does not
// return and ends with that status. INSTANCE_FAILED when the instance could not start, with why
// on stderr.
//
// With spec->detach (-d, refactor/31-cli.md section 5.2) the instance goes on without the caller:
// in a session of its own, its standard input empty and its output and vmia's own in spec->log.
// instance_run returns once the first process is about to run its program (or a restore its
// snapshot) and the name answers, having printed the name on standard output, with 0; or, when
// the instance could not start, what it wrote to the log on stderr, and its status.
enum { INSTANCE_FAILED = 125 };
int instance_run(const RunSpec *spec);

// The name of the instance this process runs for -d, where the host started this process anew from
// the command line (Windows: host/win32/launcher.c, start_detached), which the command line takes
// over choosing one; NULL elsewhere.
const char *instance_detached_name(void);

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
// Text that another command answers goes to standard output.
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

// Whether the caller's standard input is a terminal: `vmia shell` gives its login shell one only
// then (cli/environment.h).
bool instance_input_terminal(void);

// The state directory's files (refactor/31-cli.md, section 6.1): what the command line needs of
// the host to keep the default environment of `vmia shell` under $VMIA_HOME. Each but the first returns 0, or
// INSTANCE_FAILED with why on stderr.
//
// What is at `path`, a symbolic link followed: nothing, a directory, or something else (a file). The
// command line tells a root that is a rootfs pack from one that is a directory by it (RUN_ROOT_PACK).
typedef enum { INSTANCE_PATH_NONE, INSTANCE_PATH_FILE, INSTANCE_PATH_DIRECTORY } InstancePathKind;
InstancePathKind instance_path_kind(const char *path);
// Makes the directory `path` and the ones above it that are missing, private to this user.
int instance_make_directory(const char *path);
// The same for a directory that is a guest's `/` (the default environment's upper layer, whose
// attributes overlayfs shows as the root's): readable and searchable by every guest user, 0755
// where the host keeps modes, while the state directory above it stays private to this user. One
// that an earlier vmia made 0700 becomes 0755: no one chose that mode for `/`.
int instance_make_guest_root(const char *path);
// Calls `each` with each entry name (excluding "." and "..") in `directory`. Returns 0 when
// `directory` does not exist; INSTANCE_FAILED with why on stderr on read error.
int instance_list_dir(const char *directory, void (*each)(const char *name, void *context), void *context);
// Recursively removes a file, symbolic link, or directory tree without following symbolic links.
// Returns 0 or INSTANCE_FAILED with why on stderr.
int instance_remove_tree(const char *path);

// A file written whole or not at all (a download: refactor/34-fetch.md): its bytes go to a name
// beside `path` that is this process's own, which instance_file_commit renames to `path`, replacing
// what was there; instance_file_abort removes it. begin returns NULL, and the others
// INSTANCE_FAILED, with why on stderr; commit and abort free the file either way.
typedef struct InstanceFile InstanceFile;
InstanceFile *instance_file_begin(const char *path);
int instance_file_write(InstanceFile *file, const void *data, size_t size);
int instance_file_commit(InstanceFile *file);
void instance_file_abort(InstanceFile *file);

// An image's files written into a directory (refactor/31-cli.md, section 2.1): the command line
// reads the archive (core/util/archive.h) and gives its entries, one after the other, to the host,
// which only makes them. The directory, `directory`, must not be there yet: the files go to a
// directory beside it, and it appears whole, at instance_tree_commit, or not at all. A host never
// follows a symbolic link while it writes, the archive's own included, so nothing an archive holds
// is written outside the directory. Owners are not kept (the files are the caller's), nor are the
// set-user-ID and set-group-ID bits, nor devices, which an instance makes for itself (/dev).
typedef struct InstanceTree InstanceTree;
// NULL, with why on stderr, when the directory beside it cannot be made.
InstanceTree *instance_tree_begin(const char *directory);
// The next entry. A file's contents follow through instance_tree_write, then
// instance_tree_end_file. An entry that names what an earlier one made replaces it, as tar does.
// Each returns 0, or INSTANCE_FAILED with why on stderr.
int instance_tree_add(InstanceTree *tree, const TarEntry *entry);
int instance_tree_write(InstanceTree *tree, const void *data, size_t size);
int instance_tree_end_file(InstanceTree *tree);
// Puts the directory in place and frees the tree, whatever it returns. When another caller made
// the directory meanwhile, that one is kept and this one's work dropped: 0 all the same.
int instance_tree_commit(InstanceTree *tree);
// Drops what was written, and frees the tree.
void instance_tree_abort(InstanceTree *tree);

// What this host's instances can be started with (core/instance/run_spec.h). The command line
// refuses what it rules out (run_spec_check) before instance_run is called.
extern const RunHost instance_host;

// The debugging switches of this host's instances (core/util/debug_options.h). The command line
// sets the ones the specification names before instance_run is called, in this process.
extern const DebugOptionInfo *const instance_debug_options[];

// Serves a captured snapshot file over Post-copy live migration (VMIAPC01) on `address` (e.g.
// "tcp://127.0.0.1:19421") until the target finishes or disconnects. Returns 0 or negative errno.
int instance_postcopy_serve(const char *address, const char *snapshot_file, char *message, size_t capacity);

// Direct control-socket operations (when a command targets an explicit socket path containing '/',
// such as a booted Darwin instance's --control socket), plus `vmia inspect` and `vmia trace-darwin`.
int instance_control_request(const char *socket_path, const char *command, const char *file,
                             char *message, size_t capacity);
int instance_control_exec(const char *socket_path, const RunSpec *spec);
int instance_inspect(const RunStrings *args);
int instance_trace_darwin(const RunStrings *args);

#endif
