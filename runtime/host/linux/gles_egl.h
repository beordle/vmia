#ifndef ELF_RUNTIME_HOST_LINUX_GLES_EGL_H
#define ELF_RUNTIME_HOST_LINUX_GLES_EGL_H

#include "core/host_gpu.h"
#include "host/gles/host_gles.h"

#include <stddef.h>

typedef struct LinuxGles LinuxGles;

// Starts a Linux host EGL + GLES 3.0 backend loaded dynamically via dlopen (zero link deps).
LinuxGles *linux_gles_start(char *why, size_t why_cap);
void linux_gles_stop(LinuxGles *g);
const HostGpu *linux_gles_gpu(LinuxGles *g);

#endif
