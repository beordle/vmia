#ifndef ELF_RUNTIME_HOST_DARWIN_GLES_CGL_H
#define ELF_RUNTIME_HOST_DARWIN_GLES_CGL_H

#include "core/host_gpu.h"
#include "host/gles/host_gles.h"

#include <stddef.h>

typedef struct DarwinGles DarwinGles;

// Starts a macOS CGL OpenGL 4.1 Core Profile HostGles backend (zero external dependencies).
// Returns NULL on failure and writes a human-readable reason to `why`.
DarwinGles *darwin_gles_start(char *why, size_t why_cap);
// Defers dlopen(OpenGL.framework), CGL pixel-format selection, and MoltenVK device creation
// until the guest first invokes a virtio-gpu (/dev/dri/renderD128) HostGpu callback.
DarwinGles *darwin_gles_start_lazy(void);
void darwin_gles_stop(DarwinGles *g);
const HostGpu *darwin_gles_gpu(DarwinGles *g);

#endif
