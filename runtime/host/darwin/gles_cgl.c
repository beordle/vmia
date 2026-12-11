// macOS CGL OpenGL 4.1 Core Profile backend for HostGlesApi (zero external dependencies).
// Loaded via dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL") so it builds
// without deprecation warnings and degrades gracefully where CGL is absent (e.g. iOS).
#include "host/darwin/gles_cgl.h"
#include "host/gles/gles_loader.h"
#include "host/vulkan/host_vk_native.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    CGL_PFA_ACCELERATED = 73,
    CGL_PFA_ALLOW_OFFLINE_RENDERERS = 96,
    CGL_PFA_OPENGL_PROFILE = 99,
    CGL_OGLP_VERSION_3_2_CORE = 0x3200,
    CGL_OGLP_VERSION_4_1_CORE = 0x4100,
};

typedef void *CGLPixelFormatObj;
typedef void *CGLContextObj;
typedef int32_t CGLError;

typedef CGLError (*CGLChoosePixelFormatFn)(const int32_t *attribs, CGLPixelFormatObj *pix, int32_t *npix);
typedef CGLError (*CGLDestroyPixelFormatFn)(CGLPixelFormatObj pix);
typedef CGLError (*CGLCreateContextFn)(CGLPixelFormatObj pix, CGLContextObj share, CGLContextObj *ctx);
typedef CGLError (*CGLDestroyContextFn)(CGLContextObj ctx);
typedef CGLError (*CGLSetCurrentContextFn)(CGLContextObj ctx);

struct DarwinGles {
    void *gl_lib;
    CGLChoosePixelFormatFn choose_pf;
    CGLDestroyPixelFormatFn destroy_pf;
    CGLCreateContextFn create_ctx;
    CGLDestroyContextFn destroy_ctx;
    CGLSetCurrentContextFn set_current;
    CGLPixelFormatObj pix;
    GlesNativeLoader *loader;
    HostGles *host_gles;
    HostVkNative *host_vk;
};

static uintptr_t cgl_context_create(void *ctx, int major, int minor, int shared) {
    (void)major; (void)minor; (void)shared;
    DarwinGles *d = ctx;
    CGLContextObj gl_ctx = NULL;
    if (d->create_ctx(d->pix, NULL, &gl_ctx) != 0 || !gl_ctx) return 0;
    return (uintptr_t)gl_ctx;
}

static void cgl_context_destroy(void *ctx, uintptr_t handle) {
    DarwinGles *d = ctx;
    if (handle) d->destroy_ctx((CGLContextObj)handle);
}

static int cgl_make_current(void *ctx, uintptr_t handle) {
    DarwinGles *d = ctx;
    return d->set_current((CGLContextObj)handle) == 0 ? 0 : -1;
}

static void *cgl_get_proc(void *ctx, const char *name) {
    DarwinGles *d = ctx;
    return dlsym(d->gl_lib, name);
}

DarwinGles *darwin_gles_start(char *why, size_t why_cap) {
    void *lib = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        if (why && why_cap) snprintf(why, why_cap, "OpenGL.framework unavailable on this host");
        return NULL;
    }
    DarwinGles *d = calloc(1, sizeof(*d));
    if (!d) { dlclose(lib); return NULL; }
    d->gl_lib = lib;
    void *p;
    p = dlsym(lib, "CGLChoosePixelFormat"); memcpy(&d->choose_pf, &p, sizeof(p));
    p = dlsym(lib, "CGLDestroyPixelFormat"); memcpy(&d->destroy_pf, &p, sizeof(p));
    p = dlsym(lib, "CGLCreateContext"); memcpy(&d->create_ctx, &p, sizeof(p));
    p = dlsym(lib, "CGLDestroyContext"); memcpy(&d->destroy_ctx, &p, sizeof(p));
    p = dlsym(lib, "CGLSetCurrentContext"); memcpy(&d->set_current, &p, sizeof(p));
    if (!d->choose_pf || !d->destroy_pf || !d->create_ctx || !d->destroy_ctx || !d->set_current) {
        if (why && why_cap) snprintf(why, why_cap, "CGL entry points missing");
        darwin_gles_stop(d);
        return NULL;
    }

    int32_t attribs_41[] = {CGL_PFA_OPENGL_PROFILE, CGL_OGLP_VERSION_4_1_CORE,
                            CGL_PFA_ACCELERATED, CGL_PFA_ALLOW_OFFLINE_RENDERERS, 0};
    int32_t attribs_32[] = {CGL_PFA_OPENGL_PROFILE, CGL_OGLP_VERSION_3_2_CORE,
                            CGL_PFA_ALLOW_OFFLINE_RENDERERS, 0};
    int32_t npix = 0;
    int glsl_ver = 410;
    if (d->choose_pf(attribs_41, &d->pix, &npix) != 0 || !d->pix) {
        glsl_ver = 330;
        if (d->choose_pf(attribs_32, &d->pix, &npix) != 0 || !d->pix) {
            if (why && why_cap) snprintf(why, why_cap, "CGLChoosePixelFormat failed");
            darwin_gles_stop(d);
            return NULL;
        }
    }

    GlesNativeBackend backend = {
        .backend_ctx = d,
        .backend_name = "macOS CGL",
        .glsl_desktop_version = glsl_ver,
        .context_create = cgl_context_create,
        .context_destroy = cgl_context_destroy,
        .make_current = cgl_make_current,
        .get_proc = cgl_get_proc,
        .get_proc_ctx = d,
    };
    HostGlesApi api;
    d->loader = gles_native_loader_new(&backend, &api);
    if (!d->loader) { darwin_gles_stop(d); return NULL; }
    d->host_gles = host_gles_new(&api, NULL);
    if (!d->host_gles) { darwin_gles_stop(d); return NULL; }
    d->host_vk = host_vk_native_new(host_gles_gpu(d->host_gles));
    return d;
}

void darwin_gles_stop(DarwinGles *d) {
    if (!d) return;
    if (d->host_vk) host_vk_native_free(d->host_vk);
    if (d->host_gles) host_gles_free(d->host_gles);
    if (d->loader) gles_native_loader_free(d->loader);
    if (d->pix && d->destroy_pf) d->destroy_pf(d->pix);
    if (d->gl_lib) dlclose(d->gl_lib);
    free(d);
}

const HostGpu *darwin_gles_gpu(DarwinGles *d) {
    if (!d) return NULL;
    if (d->host_vk) return host_vk_native_gpu(d->host_vk);
    return d->host_gles ? host_gles_gpu(d->host_gles) : NULL;
}
