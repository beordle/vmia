#ifndef ELF_RUNTIME_HOST_DARWIN_GLES_EAGL_H
#define ELF_RUNTIME_HOST_DARWIN_GLES_EAGL_H

#include "core/host_gpu.h"
#include "host/gles/host_gles.h"

#include <stddef.h>

typedef struct DarwinIosGles DarwinIosGles;

// Starts an iOS EAGL OpenGL ES 3.0 (fallback 2.0) HostGles backend loaded via dlopen
// ("OpenGLES.framework") and the Objective-C runtime (zero Objective-C source files required).
// Returns NULL on failure and writes a human-readable reason to `why`.
DarwinIosGles *darwin_ios_gles_start(char *why, size_t why_cap);
void darwin_ios_gles_stop(DarwinIosGles *g);
const HostGpu *darwin_ios_gles_gpu(DarwinIosGles *g);

#endif
