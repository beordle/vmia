#ifndef ELF_RUNTIME_HOST_LINUX_INSTANCE_CONTROL_H
#define ELF_RUNTIME_HOST_LINUX_INSTANCE_CONTROL_H

// The instance's end of its control channel (core/instance/control.h) in the one process that answers at
// the name: who is connected and has not said what they want yet, and who waits for the end. The process
// that becomes the broker has it from the moment the name is taken (refactor/31-cli.md, section 5.4): a thread
// answers while the cloudfs volumes are being opened, which can take as long as their stores are away, and the
// broker's loop from then on. Clients that came to the one are still there for the other.

#include "host/posix/control.h"

#include <poll.h>
#include <pthread.h>
#include <stddef.h>

enum { LINUX_CONTROL_WAITING = 8, LINUX_CONTROL_POLLS = 1 + POSIX_CONTROL_PENDING };

typedef struct {
    PosixControlName name; // its listener is -1 in an instance without one
    PosixControlClients clients;
    int waiting[LINUX_CONTROL_WAITING]; // who asked with `wait`
    size_t waiting_count;
    // The thread that answers during the opening, and the pipe whose closed end tells it to stop.
    pthread_t opening;
    int opened[2];
} LinuxInstanceControl;

// Without a name.
void linux_instance_control_init(LinuxInstanceControl *control);
// What to poll for, into `polls` (LINUX_CONTROL_POLLS of them; -1 for those that nobody is at).
void linux_instance_control_polls(const LinuxInstanceControl *control, struct pollfd *polls);
// After that poll: calls `each` with every command that is whole now, and its client, which is then `each`'s to
// close. `wait` is seen to here.
void linux_instance_control_serve(LinuxInstanceControl *control, const struct pollfd *polls,
                                  void (*each)(void *context, int client, const char *line), void *context);
// The instance has ended: tells who waited, and lets them go.
void linux_instance_control_tell(LinuxInstanceControl *control, const ControlEnd *end);
// In a process that does not answer at the name: closes its copies.
void linux_instance_control_forget(LinuxInstanceControl *control);

// Before the instance has a broker: answers on a thread of its own what can be answered now, which is `wait`, `stop`
// (the process ends) and what is about volumes, until linux_instance_control_opened, after which the thread is
// gone. Both do nothing in an instance without a name. -1 when there can be no thread.
int linux_instance_control_opening(LinuxInstanceControl *control);
void linux_instance_control_opened(LinuxInstanceControl *control);

#endif
