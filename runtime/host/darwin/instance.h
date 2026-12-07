#ifndef ELF_RUNTIME_DARWIN_INSTANCE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_H

#include "serial.h"

int instance_serve(const char *worker, const char *rootfs, const char *home, const char *control,
                   const DarwinSerialConfig *serial, int external_darwin_root);
int instance_boot_darwin(const char *worker, const char *rootfs, const char *control);
int instance_run(const char *control, char *const arguments[]);
struct WorkerCheckpointPublisher;
int instance_run_checkpoint(const char *control, char *const arguments[], int image,
                            const struct WorkerCheckpointPublisher *publisher);
int instance_stop(const char *control);
int instance_camera(const char *control, int present);
int instance_restored(const char *control);
int instance_capture_rejected(const char *control);

#endif
