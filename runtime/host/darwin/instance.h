#ifndef ELF_RUNTIME_DARWIN_INSTANCE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_H

#include "serial.h"

int instance_serve(const char *worker, const char *rootfs, const char *home, const char *control,
                   const DarwinSerialConfig *serial);
int instance_run(const char *control, char *const arguments[]);
int instance_stop(const char *control);

#endif
