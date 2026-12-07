#ifndef ELF_RUNTIME_WINDOWS_CONTROL_H
#define ELF_RUNTIME_WINDOWS_CONTROL_H

// The Windows transport of an instance's control channel (core/instance/control.h): a named pipe
// that only this user's processes on this machine can connect to, and a record file
// STATE_DIR\run\NAME that says the name is taken and by which process. The pipe's own name is made
// of the state directory and the instance's name, so that two state directories keep their
// instances apart.
//
// The launcher takes the name (`vmia run --name NAME`) and hands the pipe's server end to the
// instance's first worker, which answers one client at a time on a thread of its own: the worker
// is what can stop the guest for a snapshot. The record is the launcher's, and goes with it.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "core/instance/control.h"
#include "core/instance/launch.h"

#include <stddef.h>

// A name an instance holds.
typedef struct {
    HANDLE pipe;   // the pipe's server end, inheritable; INVALID_HANDLE_VALUE: the instance has no name
    HANDLE record; // the record file, which Windows deletes when this closes
} WindowsControlName;

// In the launcher: takes the name. Returns 0, or -1 with a line in `message`: another running
// instance has the name, or the state directory cannot be used.
int windows_control_listen(const char *state_dir, const char *name, WindowsControlName *taken, char *message,
                           size_t capacity);
// Gives the name back.
void windows_control_release(WindowsControlName *taken);

// In the worker: answers the commands that come on `pipe` (kernel_control_serve), on a thread of
// its own, which takes the pipe. 0, or -1 when the thread cannot start.
int windows_control_start(HANDLE pipe, const ControlHost *host);
// In the worker, before it ends because a command said so: waits until the client has read what
// was answered, which is lost with the process otherwise.
void windows_control_flush(HANDLE pipe);

// instance_list and instance_request (core/instance/launch.h).
int windows_control_list(const char *state_dir, void (*each)(void *context, const InstanceListed *listed),
                         void *context);
int windows_control_request(const char *state_dir, const char *name, const char *command, const char *file,
                            char *message, size_t capacity);

#endif
