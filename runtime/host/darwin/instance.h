#ifndef ELF_RUNTIME_DARWIN_INSTANCE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_H

// A macOS instance: a supervisor process that holds the instance's service (instance_service.h)
// and starts its members, each a worker process (process.h), as its launcher asks over a datagram
// socket only this user can reach. The launcher (launch.c) makes both from a RunSpec.

#include "rootfs.h"
#include "serial.h"

#include <stddef.h>
#include <sys/types.h>

// What the supervisor is started with: the guest's host directories, the serial ports the guest
// may open, and the egress setting (core/net/egress.h; NULL: direct), whose proxy it dials.
typedef struct {
    RootfsConfig rootfs;
    DarwinSerialConfig serial;
    const char *egress;
} InstanceConfig;

// Serves the instance at the control socket `control` until it is asked to stop or is
// interrupted. Returns 0, or 125 with why on stderr.
int instance_serve(const char *worker, const InstanceConfig *config, const char *control);

// Starts a member of the instance at `control`: a worker with the specification `spec`, `size`
// bytes of a WorkerSpec (core/instance/worker_spec.h), and this process's standard streams, from
// the snapshot `image` when it is not -1. Waits for it, and returns its status as a shell reports
// it, or 125 with why on stderr.
int instance_member(const char *control, const void *spec, size_t size, int input, int image);

// An instance of a single run's own: a supervisor in a child process, whose control socket is in a
// private directory, ready for its first member once this returns. 0, or a host errno.
typedef struct {
    pid_t supervisor;
    char directory[64];
    char control[96];
} PrivateInstance;
int instance_private_start(PrivateInstance *instance, const char *worker, const InstanceConfig *config);
// Stops it, once its members have ended, and removes its directory.
void instance_private_stop(PrivateInstance *instance);

#endif
