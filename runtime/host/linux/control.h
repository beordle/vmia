#ifndef ELF_RUNTIME_LINUX_CONTROL_H
#define ELF_RUNTIME_LINUX_CONTROL_H

// The Linux transport of an instance's control channel (core/instance/control.h): a Unix stream
// socket STATE_DIR/run/NAME, in a directory only this user can enter. A socket's path is at most
// 107 bytes, which a state directory easily exceeds, so both ends name the socket through a
// descriptor of the directory (/proc/self/fd/N/NAME).

#include "core/instance/control.h"

// In the instance: takes the name. Returns a listening descriptor, or -1 with a line in `message`:
// another running instance has the name, or the directory cannot be made. A socket that a dead
// instance left is replaced.
int linux_control_listen(const char *state_dir, const char *name, char *message, size_t capacity);

// A stream over the connected descriptor *`fd`, for kernel_control_serve and
// kernel_control_request.
ControlStream linux_control_stream(int *fd);

// In a client: instance_request (core/instance/launch.h).
int linux_control_request(const char *state_dir, const char *name, const char *command, const char *file,
                          char *message, size_t capacity);

#endif
