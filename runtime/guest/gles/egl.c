// Bare-syscall libEGL.so.1 guest driver (refactor/42-gles.md, section 4.5).
// Supports EGL 1.5 surfaceless (EGL_MESA_platform_surfaceless) + pbuffer + EGL_KHR_no_config_context.

#include "gles_internal.h"
#include "sys_linux.h"

#include <stddef.h>
#include <stdint.h>

#define EGL_EXPORT __attribute__((visibility("default")))

typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

enum {
    EGL_FALSE = 0,
    EGL_TRUE = 1,
    EGL_SUCCESS = 0x3000,
    EGL_NOT_INITIALIZED = 0x3001,
    EGL_BAD_ATTRIBUTE = 0x3004,
    EGL_BAD_CONTEXT = 0x3006,
    EGL_CONTEXT_LOST = 0x300E,
    EGL_BAD_DISPLAY = 0x3008,
    EGL_BAD_PARAMETER = 0x300c,
    EGL_VENDOR = 0x3053,
    EGL_VERSION = 0x3054,
    EGL_EXTENSIONS = 0x3055,
    EGL_CLIENT_APIS = 0x308d,
    EGL_OPENGL_ES_API = 0x30a0,
    EGL_PLATFORM_SURFACELESS_MESA = 0x31dd,
};

static int default_display_sentinel = 1;
static int default_config_sentinel = 1;
static int default_pbuffer_sentinel = 1;
static int display_initialized = 0;
static EGLint last_error = EGL_SUCCESS;

EGL_EXPORT EGLint eglGetError(void) {
    EGLint e = last_error;
    last_error = EGL_SUCCESS;
    return e;
}

EGL_EXPORT EGLDisplay eglGetDisplay(void *native_display) {
    (void)native_display;
    last_error = EGL_SUCCESS;
    return &default_display_sentinel;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const intptr_t *attribs) {
    (void)native_display, (void)attribs;
    if (platform != EGL_PLATFORM_SURFACELESS_MESA && platform != 0x31D8 /* EGL_PLATFORM_WAYLAND_KHR */) {
        last_error = EGL_BAD_PARAMETER;
        return NULL;
    }
    last_error = EGL_SUCCESS;
    return &default_display_sentinel;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attribs) {
    (void)native_display, (void)attribs;
    if (platform != EGL_PLATFORM_SURFACELESS_MESA && platform != 0x31D8 /* EGL_PLATFORM_WAYLAND_KHR */) {
        last_error = EGL_BAD_PARAMETER;
        return NULL;
    }
    last_error = EGL_SUCCESS;
    return &default_display_sentinel;
}

EGL_EXPORT EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    if (!dpy) {
        last_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    // Verify /dev/dri/renderD128 is present.
    int fd = sys_open_rw("/dev/dri/renderD128");
    if (fd < 0) {
        last_error = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    sys_close(fd);
    display_initialized = 1;
    if (major) *major = 1;
    if (minor) *minor = 5;
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglTerminate(EGLDisplay dpy) {
    if (!dpy) {
        last_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    display_initialized = 0;
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT const char *eglQueryString(EGLDisplay dpy, EGLint name) {
    (void)dpy;
    last_error = EGL_SUCCESS;
    switch (name) {
    case EGL_VENDOR: return "vmia";
    case EGL_VERSION: return "1.5 vmia-gles";
    case EGL_CLIENT_APIS: return "OpenGL OpenGL_ES";
    case EGL_EXTENSIONS:
        return "EGL_KHR_no_config_context EGL_KHR_surfaceless_context EGL_MESA_platform_surfaceless EGL_KHR_platform_wayland EGL_EXT_platform_wayland EGL_EXT_platform_base";
    default:
        last_error = EGL_BAD_PARAMETER;
        return NULL;
    }
}

EGL_EXPORT EGLBoolean eglBindAPI(EGLenum api) {
    if (api != EGL_OPENGL_ES_API && api != 0x30A2 /* EGL_OPENGL_API */) {
        last_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attribs, EGLConfig *configs,
                                      EGLint config_size, EGLint *num_config) {
    (void)attribs;
    if (!dpy || !display_initialized) {
        last_error = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    if (configs && config_size >= 1) configs[0] = &default_config_sentinel;
    if (num_config) *num_config = 1;
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config) {
    return eglChooseConfig(dpy, NULL, configs, config_size, num_config);
}

EGL_EXPORT EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attribs) {
    (void)config, (void)attribs;
    if (!dpy || !display_initialized) {
        last_error = EGL_NOT_INITIALIZED;
        return NULL;
    }
    last_error = EGL_SUCCESS;
    return &default_pbuffer_sentinel;
}

EGL_EXPORT EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, void *win, const EGLint *attribs) {
    (void)win;
    return eglCreatePbufferSurface(dpy, config, attribs);
}

EGL_EXPORT EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value) {
    (void)config;
    if (!dpy || !display_initialized) {
        last_error = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    if (!value) {
        last_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    switch (attribute) {
    case 0x3024 /* EGL_RED_SIZE */:
    case 0x3023 /* EGL_GREEN_SIZE */:
    case 0x3022 /* EGL_BLUE_SIZE */:
    case 0x3021 /* EGL_ALPHA_SIZE */: *value = 8; break;
    case 0x3020 /* EGL_BUFFER_SIZE */: *value = 32; break;
    case 0x3025 /* EGL_DEPTH_SIZE */: *value = 24; break;
    case 0x3026 /* EGL_STENCIL_SIZE */: *value = 8; break;
    case 0x3027 /* EGL_CONFIG_CAVEAT */: *value = 0x3038 /* EGL_NONE */; break;
    case 0x3028 /* EGL_CONFIG_ID */: *value = 1; break;
    case 0x3033 /* EGL_SURFACE_TYPE */: *value = 0x0001 | 0x0004 /* PBUFFER|WINDOW */; break;
    case 0x3040 /* EGL_RENDERABLE_TYPE */: *value = 0x0004 | 0x0008 | 0x0040 /* ES2|OPENGL|ES3 */; break;
    default: *value = 0; break;
    }
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

static EGLContext current_egl_context = NULL;

EGL_EXPORT EGLContext eglGetCurrentContext(void) {
    return current_egl_context;
}

EGL_EXPORT EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    (void)dpy, (void)interval;
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    (void)dpy, (void)surface;
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share, const EGLint *attribs) {
    (void)config, (void)share, (void)attribs;
    if (!dpy || !display_initialized) {
        last_error = EGL_NOT_INITIALIZED;
        return NULL;
    }
    VmiaGlesCtx *ctx = vmia_gles_ctx_create();
    if (!ctx) {
        last_error = EGL_BAD_CONTEXT;
        return NULL;
    }
    last_error = EGL_SUCCESS;
    return (EGLContext)ctx;
}

EGL_EXPORT EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    (void)dpy;
    if (!ctx) {
        last_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    vmia_gles_ctx_destroy((VmiaGlesCtx *)ctx);
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    (void)dpy, (void)draw, (void)read;
    if (!vmia_gles_ctx_make_current((VmiaGlesCtx *)ctx)) {
        last_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    current_egl_context = ctx;
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    (void)dpy, (void)surface;
    if (vmia_gles_ctx_lost()) {
        last_error = EGL_CONTEXT_LOST;
        return EGL_FALSE;
    }
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT void *eglGetProcAddress(const char *name) {
    if (!name) return NULL;
    if (gles_streq(name, "eglGetPlatformDisplay")) return (void *)eglGetPlatformDisplay;
    if (gles_streq(name, "eglGetPlatformDisplayEXT")) return (void *)eglGetPlatformDisplayEXT;
    return vmia_gles_lookup_proc(name);
}
