#ifndef ELF_RUNTIME_HOST_GLES_GLES_LOADER_H
#define ELF_RUNTIME_HOST_GLES_GLES_LOADER_H

// Host-independent OpenGL / OpenGL ES 3.0 function-pointer bridge for HostGlesApi.
// Native hosts (macOS CGL, Linux EGL, Windows WGL) create their native GL context,
// supply a get_proc(ctx, "gl...") resolver, and this bridge populates a full HostGlesApi.

#include "host/gles/host_gles.h"

#include <stddef.h>
#include <stdint.h>

typedef void *(*GlesGetProcFn)(void *ctx, const char *name);

typedef struct {
    void *backend_ctx;
    const char *backend_name;   // e.g. "macOS CGL", "Linux EGL", "Windows WGL"
    int glsl_desktop_version;   // 0 for native GLES 3.0; 410 for macOS Core; 330 for Win32 Core
    uintptr_t (*context_create)(void *ctx, int major, int minor, int shared);
    void (*context_destroy)(void *ctx, uintptr_t handle);
    int (*make_current)(void *ctx, uintptr_t handle);
    GlesGetProcFn get_proc;
    void *get_proc_ctx;
} GlesNativeBackend;

typedef struct GlesNativeLoader GlesNativeLoader;

// Creates a loader wrapping `backend` and fills `*out_api`. Returns NULL on OOM.
GlesNativeLoader *gles_native_loader_new(const GlesNativeBackend *backend, HostGlesApi *out_api);
void gles_native_loader_free(GlesNativeLoader *loader);

#endif
