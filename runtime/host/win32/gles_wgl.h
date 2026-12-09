#ifndef ELF_RUNTIME_HOST_WIN32_GLES_WGL_H
#define ELF_RUNTIME_HOST_WIN32_GLES_WGL_H

#include "core/host_gpu.h"
#include "host/gles/host_gles.h"

#include <stddef.h>

typedef struct Win32Gles Win32Gles;

// Starts a Windows WGL OpenGL 3.3 Core Profile backend (loaded dynamically from opengl32.dll).
Win32Gles *win32_gles_start(char *why, size_t why_cap);
void win32_gles_stop(Win32Gles *g);
const HostGpu *win32_gles_gpu(Win32Gles *g);

#endif
