// Linux host EGL + GLES 3.0 backend for HostGlesApi, loaded dynamically via dlopen
// so static musl builds and systems without libEGL compile and run cleanly.
#include "host/linux/gles_egl.h"
#include "host/gles/gles_loader.h"
#include "host/vulkan/host_vk_native.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

enum {
    EGL_NONE_VAL = 0x3038,
    EGL_RED_SIZE_VAL = 0x3024,
    EGL_GREEN_SIZE_VAL = 0x3023,
    EGL_BLUE_SIZE_VAL = 0x3022,
    EGL_ALPHA_SIZE_VAL = 0x3021,
    EGL_SURFACE_TYPE_VAL = 0x3033,
    EGL_PBUFFER_BIT_VAL = 0x0001,
    EGL_RENDERABLE_TYPE_VAL = 0x3040,
    EGL_OPENGL_ES3_BIT_VAL = 0x0040,
    EGL_WIDTH_VAL = 0x3057,
    EGL_HEIGHT_VAL = 0x3056,
    EGL_CONTEXT_CLIENT_VERSION_VAL = 0x3098,
    EGL_OPENGL_ES_API_VAL = 0x30A0,
    EGL_PLATFORM_SURFACELESS_MESA_VAL = 0x31DD,
};

typedef EGLDisplay (*EglGetDisplayFn)(void *);
typedef EGLDisplay (*EglGetPlatformDisplayFn)(EGLenum, void *, const intptr_t *);
typedef EGLDisplay (*EglGetPlatformDisplayExtFn)(EGLenum, void *, const EGLint *);
typedef EGLBoolean (*EglInitializeFn)(EGLDisplay, EGLint *, EGLint *);
typedef EGLBoolean (*EglTerminateFn)(EGLDisplay);
typedef EGLBoolean (*EglBindAPIFn)(EGLenum);
typedef EGLBoolean (*EglChooseConfigFn)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
typedef EGLContext (*EglCreateContextFn)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
typedef EGLBoolean (*EglDestroyContextFn)(EGLDisplay, EGLContext);
typedef EGLSurface (*EglCreatePbufferSurfaceFn)(EGLDisplay, EGLConfig, const EGLint *);
typedef EGLBoolean (*EglDestroySurfaceFn)(EGLDisplay, EGLSurface);
typedef EGLBoolean (*EglMakeCurrentFn)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
typedef void *(*EglGetProcAddressFn)(const char *);

struct LinuxGles {
    void *egl_lib;
    void *gles_lib;
    EGLDisplay dpy;
    EGLConfig cfg;
    EGLSurface pbuf;
    EglGetDisplayFn get_display;
    EglInitializeFn initialize;
    EglTerminateFn terminate;
    EglBindAPIFn bind_api;
    EglChooseConfigFn choose_config;
    EglCreateContextFn create_ctx;
    EglDestroyContextFn destroy_ctx;
    EglCreatePbufferSurfaceFn create_pbuf;
    EglDestroySurfaceFn destroy_surf;
    EglMakeCurrentFn make_current;
    EglGetProcAddressFn get_proc;
    GlesNativeLoader *loader;
    HostGles *host_gles;
    HostVkNative *host_vk;
};

static uintptr_t egl_ctx_create(void *ctx, int major, int minor, int shared) {
    (void)minor; (void)shared;
    LinuxGles *l = ctx;
    EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION_VAL, major >= 3 ? 3 : 2, EGL_NONE_VAL};
    EGLContext c = l->create_ctx(l->dpy, l->cfg, NULL, attrs);
    return (uintptr_t)c;
}

static void egl_ctx_destroy(void *ctx, uintptr_t handle) {
    LinuxGles *l = ctx;
    if (handle) l->destroy_ctx(l->dpy, (EGLContext)handle);
}

static int egl_ctx_make_current(void *ctx, uintptr_t handle) {
    LinuxGles *l = ctx;
    EGLSurface s = handle ? l->pbuf : NULL;
    return l->make_current(l->dpy, s, s, (EGLContext)handle) ? 0 : -1;
}

static void *egl_resolve(void *ctx, const char *name) {
    LinuxGles *l = ctx;
    void *p = l->gles_lib ? dlsym(l->gles_lib, name) : NULL;
    if (!p && l->get_proc) p = l->get_proc(name);
    return p;
}

LinuxGles *linux_gles_start(char *why, size_t why_cap) {
    void *egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_LOCAL);
    void *gles = dlopen("libGLESv2.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!egl || !gles) {
        if (egl) dlclose(egl);
        if (gles) dlclose(gles);
        if (why && why_cap) snprintf(why, why_cap, "host libEGL.so.1 / libGLESv2.so.2 not available (static or headless)");
        return NULL;
    }
    LinuxGles *l = calloc(1, sizeof(*l));
    if (!l) { dlclose(egl); dlclose(gles); return NULL; }
    l->egl_lib = egl;
    l->gles_lib = gles;
#define SYM(field, name) do { void *_p = dlsym(egl, name); memcpy(&l->field, &_p, sizeof(_p)); } while (0)
    SYM(get_display, "eglGetDisplay"); SYM(initialize, "eglInitialize"); SYM(terminate, "eglTerminate");
    SYM(bind_api, "eglBindAPI"); SYM(choose_config, "eglChooseConfig");
    SYM(create_ctx, "eglCreateContext"); SYM(destroy_ctx, "eglDestroyContext");
    SYM(create_pbuf, "eglCreatePbufferSurface"); SYM(destroy_surf, "eglDestroySurface");
    SYM(make_current, "eglMakeCurrent"); SYM(get_proc, "eglGetProcAddress");
#undef SYM
    if (!l->get_display || !l->initialize || !l->bind_api || !l->choose_config ||
        !l->create_ctx || !l->destroy_ctx || !l->make_current) {
        if (why && why_cap) snprintf(why, why_cap, "host libEGL missing required symbols");
        linux_gles_stop(l);
        return NULL;
    }
    l->dpy = l->get_display(NULL);
    EGLint maj = 0, min = 0;
    if (!l->dpy || !l->initialize(l->dpy, &maj, &min)) {
        // Headless fallback: try EGL_PLATFORM_SURFACELESS_MESA (Mesa llvmpipe / software / headless DRM).
        l->dpy = NULL;
        EglGetPlatformDisplayFn get_plat = NULL;
        void *gp = dlsym(egl, "eglGetPlatformDisplay");
        if (gp) memcpy(&get_plat, &gp, sizeof(gp));
        if (get_plat) l->dpy = get_plat(EGL_PLATFORM_SURFACELESS_MESA_VAL, NULL, NULL);
        if (!l->dpy && l->get_proc) {
            EglGetPlatformDisplayExtFn get_plat_ext = NULL;
            void *gpe = l->get_proc("eglGetPlatformDisplayEXT");
            if (gpe) memcpy(&get_plat_ext, &gpe, sizeof(gpe));
            if (get_plat_ext) l->dpy = get_plat_ext(EGL_PLATFORM_SURFACELESS_MESA_VAL, NULL, NULL);
        }
        if (!l->dpy || !l->initialize(l->dpy, &maj, &min)) {
            if (why && why_cap) snprintf(why, why_cap, "eglInitialize failed on host display");
            linux_gles_stop(l);
            return NULL;
        }
    }
    l->bind_api(EGL_OPENGL_ES_API_VAL);
    EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE_VAL, EGL_PBUFFER_BIT_VAL,
        EGL_RENDERABLE_TYPE_VAL, EGL_OPENGL_ES3_BIT_VAL,
        EGL_RED_SIZE_VAL, 8, EGL_GREEN_SIZE_VAL, 8, EGL_BLUE_SIZE_VAL, 8, EGL_ALPHA_SIZE_VAL, 8,
        EGL_NONE_VAL,
    };
    EGLint ncfg = 0;
    int has_pbuf = 1;
    if (!l->choose_config(l->dpy, cfg_attrs, &l->cfg, 1, &ncfg) || ncfg < 1) {
        // Surfaceless contexts (EGL_KHR_surfaceless_context) do not require PBUFFER_BIT.
        EGLint sl_attrs[] = {
            EGL_RENDERABLE_TYPE_VAL, EGL_OPENGL_ES3_BIT_VAL,
            EGL_RED_SIZE_VAL, 8, EGL_GREEN_SIZE_VAL, 8, EGL_BLUE_SIZE_VAL, 8, EGL_ALPHA_SIZE_VAL, 8,
            EGL_NONE_VAL,
        };
        has_pbuf = 0;
        if (!l->choose_config(l->dpy, sl_attrs, &l->cfg, 1, &ncfg) || ncfg < 1) {
            if (why && why_cap) snprintf(why, why_cap, "eglChooseConfig failed");
            linux_gles_stop(l);
            return NULL;
        }
    }
    if (has_pbuf && l->create_pbuf) {
        EGLint pb_attrs[] = {EGL_WIDTH_VAL, 1, EGL_HEIGHT_VAL, 1, EGL_NONE_VAL};
        l->pbuf = l->create_pbuf(l->dpy, l->cfg, pb_attrs);
    }

    GlesNativeBackend backend = {
        .backend_ctx = l,
        .backend_name = "Linux EGL",
        .glsl_desktop_version = 0,
        .context_create = egl_ctx_create,
        .context_destroy = egl_ctx_destroy,
        .make_current = egl_ctx_make_current,
        .get_proc = egl_resolve,
        .get_proc_ctx = l,
    };
    HostGlesApi api;
    l->loader = gles_native_loader_new(&backend, &api);
    if (!l->loader) { linux_gles_stop(l); return NULL; }
    l->host_gles = host_gles_new(&api, NULL);
    if (!l->host_gles) { linux_gles_stop(l); return NULL; }
    l->host_vk = host_vk_native_new(host_gles_gpu(l->host_gles));
    return l;
}

void linux_gles_stop(LinuxGles *l) {
    if (!l) return;
    if (l->host_vk) host_vk_native_free(l->host_vk);
    if (l->host_gles) host_gles_free(l->host_gles);
    if (l->loader) gles_native_loader_free(l->loader);
    if (l->dpy && l->pbuf && l->destroy_surf) l->destroy_surf(l->dpy, l->pbuf);
    if (l->dpy && l->terminate) l->terminate(l->dpy);
    if (l->gles_lib) dlclose(l->gles_lib);
    if (l->egl_lib) dlclose(l->egl_lib);
    free(l);
}

const HostGpu *linux_gles_gpu(LinuxGles *l) {
    if (!l) return NULL;
    if (l->host_vk) return host_vk_native_gpu(l->host_vk);
    return l->host_gles ? host_gles_gpu(l->host_gles) : NULL;
}
