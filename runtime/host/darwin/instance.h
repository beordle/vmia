#ifndef ELF_RUNTIME_DARWIN_INSTANCE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_H

#include "rootfs.h"
#include "serial.h"

#include <sys/types.h>

int instance_serve(const char *worker, const RootfsConfig *rootfs, const char *control,
                   const DarwinSerialConfig *serial);
int instance_boot_darwin(const char *worker, const char *rootfs, const char *control);
int instance_run(const char *control, char *const arguments[]);
struct WorkerCheckpointPublisher;
int instance_run_checkpoint(const char *control, char *const arguments[], int image,
                            const struct WorkerCheckpointPublisher *publisher);
int instance_stop(const char *control);

// An instance of a single run's own (elfrun run --rootfs, checkpoint and restore --rootfs): a
// supervisor over `rootfs` (instance_serve) in a child process, whose control socket is in a
// private directory, ready for its first member once this returns. 0, or a host errno.
typedef struct {
    pid_t supervisor;
    char directory[64];
    char control[96];
} PrivateInstance;
int instance_private_start(PrivateInstance *instance, const char *worker, const RootfsConfig *rootfs);
// Stops it, once its members have ended, and removes its directory.
void instance_private_stop(PrivateInstance *instance);
int instance_camera(const char *control, int present);
int instance_restored(const char *control);
int instance_capture_rejected(const char *control);

#endif
