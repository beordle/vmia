#ifndef ELF_RUNTIME_WINDOWS_CONTROL_H
#define ELF_RUNTIME_WINDOWS_CONTROL_H

// The Windows transport of an instance's control channel (core/instance/control.h): a named pipe
// that only this user's processes on this machine can connect to, and a record file
// STATE_DIR\run\NAME that says the name is taken and by which process. The pipe's own name is made
// of the state directory and the instance's name, so that two state directories keep their
// instances apart.
//
// The name and the endpoint are the launcher's, which is the instance's broker
// (refactor/31-cli.md, section 5), as they are the broker's on Linux: it takes the name before
// the instance has a process (`vmia run --name NAME`), answers each client on a thread of its
// own, and ends the instance itself for `stop`, whatever the guest is doing. Every other command
// needs the guest stopped or the instance's devices, which the instance's first worker has: the
// launcher gives the worker its end of the client's connection (DuplicateHandle) and the command
// line, down a pipe the worker was started with, and the worker answers the client.
//
// exec's standard streams travel as the client's handles: after the line `exec` the client sends
// the values its three handles have in it (eight bytes each, little-endian; 0 for none), then the
// request's frame. The launcher, which reads the line, takes the values too and duplicates the
// handles from the client, whom the pipe names (GetNamedPipeClientProcessId), into the worker, as
// it duplicates the connection: that is the transport's SCM_RIGHTS.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "core/instance/control.h"
#include "core/instance/launch.h"
#include "core/instance/process_table.h"

#include <stddef.h>
#include <stdint.h>

// A name an instance holds.
typedef struct {
    HANDLE pipe;   // the pipe's server end that waits for the next client; INVALID_HANDLE_VALUE: no name
    HANDLE record; // the record file, which Windows deletes when this closes
    wchar_t path[1024]; // the pipe's name, for the server ends of further clients
} WindowsControlName;

// In the launcher: takes the name. Returns 0, or -1 with a line in `message`: another running
// instance has the name, or the state directory cannot be used.
int windows_control_listen(const char *state_dir, const char *name, WindowsControlName *taken, char *message,
                           size_t capacity);
// Gives the name back.
void windows_control_release(WindowsControlName *taken);

// In the launcher: the pipe commands are handed to the worker on. `take` is the worker's end,
// which it inherits; `give` stays. 0, or -1.
int windows_control_hand_pipe(HANDLE *take, HANDLE *give);
// In the launcher, once the instance's first worker runs: answers the clients of `taken`, which
// must stay. `stop` ends the instance; the rest goes to `worker`, a handle of that process, down
// `give`. 0, or -1 when the thread cannot start.
int windows_control_serve(WindowsControlName *taken, HANDLE worker, HANDLE give, void (*stop)(void));
// Stop the listener after the first worker exits, before releasing its pipe.
// Returns -1 if a synchronous accept did not stop within five seconds.
int windows_control_quiesce(WindowsControlName *taken);

// In the worker, for ControlHost.exec: what starts the worker of vmia exec's guest process `pid`,
// whose pid is reserved, from `request` (ControlExec's bytes), with `streams` (inheritable; NULL for
// none) as its standard input, output and error. 0 with the new process's handle in *process
// (SYNCHRONIZE and PROCESS_QUERY_LIMITED_INFORMATION at least), or a negative Linux errno.
typedef int (*WindowsControlSpawn)(int32_t pid, const void *request, size_t size, HANDLE streams[3], HANDLE *process);

// In the worker: ControlHost.exec on the stream of the command being answered, for the instance
// whose process table is `table`. Takes the request and the streams that came with it, reserves the
// process's pid (kernel_process_admit_outside) and has `spawn` start it. A thread of its own then
// waits for that process, whatever ends it, and answers the client with its wait status
// (kernel_control_exited, windows_wait_status). 0 once it runs; otherwise a negative Linux errno
// with why in `message`, and no process.
int windows_control_exec(const ControlStream *stream, KernelProcessTable *table, WindowsControlSpawn spawn,
                         char *message, size_t capacity);

// In the worker: answers the commands the launcher hands it on `take`
// (kernel_control_serve_command), on a thread of its own. 0, or -1 when the thread cannot start.
int windows_control_start(HANDLE take, const ControlHost *host);
// In the worker, on that thread, before the process ends because the command said so: waits until
// the client has read what was answered, which is lost with the process otherwise.
void windows_control_flush(void);

// instance_list and instance_request (core/instance/launch.h).
int windows_control_list(const char *state_dir, void (*each)(void *context, const InstanceListed *listed),
                         void *context);
int windows_control_request(const char *state_dir, const char *name, const char *command, const char *file,
                            char *message, size_t capacity);
// In a client: sends exec and `request` (ControlExec's bytes) with `streams`, this process's handles
// (NULL for none), to the instance `name` of `state_dir`, and waits for the process to end
// (kernel_control_exec_wait): CONTROL_OK with its wait status in *status, else CONTROL_REJECTED or
// CONTROL_BROKEN with why in `message`.
int windows_control_exec_request(const char *state_dir, const char *name, const void *request, size_t size,
                                 HANDLE streams[3], int32_t *status, char *message, size_t capacity);

#endif
