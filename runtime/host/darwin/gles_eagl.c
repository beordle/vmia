// iOS EAGL OpenGL ES 3.0 (fallback 2.0) backend for HostGlesApi.
// Loads OpenGLES.framework via dlopen and drives EAGLContext through the C Objective-C runtime
// so the worker stays pure C11 and degrades gracefully where OpenGLES is absent.
#include "host/darwin/gles_eagl.h"
#include "host/gles/gles_loader.h"

#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    EAGL_API_OPENGLES2 = 2,
    EAGL_API_OPENGLES3 = 3,
};

struct DarwinIosGles {
    void *gl_lib;
    Class eagl_class;
    SEL sel_alloc;
    SEL sel_init_with_api;
    SEL sel_set_current;
    SEL sel_release;
    GlesNativeLoader *loader;
    HostGles *host_gles;
};

static uintptr_t eagl_context_create(void *ctx, int major, int minor, int shared) {
    (void)major;
    (void)minor;
    (void)shared;
    DarwinIosGles *d = ctx;
    id (*alloc_fn)(Class, SEL) = (id (*)(Class, SEL))objc_msgSend;
    id (*init_fn)(id, SEL, unsigned long) = (id (*)(id, SEL, unsigned long))objc_msgSend;
    id obj = alloc_fn(d->eagl_class, d->sel_alloc);
    if (!obj) return 0;
    id gl_ctx = init_fn(obj, d->sel_init_with_api, EAGL_API_OPENGLES3);
    if (!gl_ctx) {
        obj = alloc_fn(d->eagl_class, d->sel_alloc);
        if (obj) gl_ctx = init_fn(obj, d->sel_init_with_api, EAGL_API_OPENGLES2);
    }
    return (uintptr_t)gl_ctx;
}

static void eagl_context_destroy(void *ctx, uintptr_t handle) {
    DarwinIosGles *d = ctx;
    if (!handle) return;
    void (*release_fn)(id, SEL) = (void (*)(id, SEL))objc_msgSend;
    release_fn((id)handle, d->sel_release);
}

static int eagl_make_current(void *ctx, uintptr_t handle) {
    DarwinIosGles *d = ctx;
    BOOL (*set_fn)(Class, SEL, id) = (BOOL (*)(Class, SEL, id))objc_msgSend;
    return set_fn(d->eagl_class, d->sel_set_current, (id)handle) ? 0 : -1;
}

static void *eagl_get_proc(void *ctx, const char *name) {
    DarwinIosGles *d = ctx;
    void *p = dlsym(d->gl_lib, name);
    return p ? p : dlsym(RTLD_DEFAULT, name);
}

DarwinIosGles *darwin_ios_gles_start(char *why, size_t why_cap) {
    void *lib = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_LAZY | RTLD_GLOBAL);
    if (!lib) {
        if (why && why_cap) snprintf(why, why_cap, "OpenGLES.framework unavailable on this host");
        return NULL;
    }
    Class eagl_class = objc_getClass("EAGLContext");
    if (!eagl_class) {
        if (why && why_cap) snprintf(why, why_cap, "EAGLContext class unavailable");
        dlclose(lib);
        return NULL;
    }
    DarwinIosGles *d = calloc(1, sizeof(*d));
    if (!d) {
        dlclose(lib);
        return NULL;
    }
    d->gl_lib = lib;
    d->eagl_class = eagl_class;
    d->sel_alloc = sel_registerName("alloc");
    d->sel_init_with_api = sel_registerName("initWithAPI:");
    d->sel_set_current = sel_registerName("setCurrentContext:");
    d->sel_release = sel_registerName("release");

    // Probe context creation up front so callers get an immediate error if EAGL is unsupported.
    uintptr_t probe = eagl_context_create(d, 3, 0, 0);
    if (!probe) {
        if (why && why_cap) snprintf(why, why_cap, "EAGLContext creation failed");
        darwin_ios_gles_stop(d);
        return NULL;
    }
    eagl_context_destroy(d, probe);

    GlesNativeBackend backend = {
        .backend_ctx = d,
        .backend_name = "iOS EAGL",
        .glsl_desktop_version = 0, // native OpenGL ES 3.0
        .context_create = eagl_context_create,
        .context_destroy = eagl_context_destroy,
        .make_current = eagl_make_current,
        .get_proc = eagl_get_proc,
        .get_proc_ctx = d,
    };
    HostGlesApi api;
    d->loader = gles_native_loader_new(&backend, &api);
    if (!d->loader) {
        darwin_ios_gles_stop(d);
        return NULL;
    }
    d->host_gles = host_gles_new(&api, NULL);
    if (!d->host_gles) {
        darwin_ios_gles_stop(d);
        return NULL;
    }
    return d;
}

void darwin_ios_gles_stop(DarwinIosGles *d) {
    if (!d) return;
    if (d->host_gles) host_gles_free(d->host_gles);
    if (d->loader) gles_native_loader_free(d->loader);
    if (d->gl_lib) dlclose(d->gl_lib);
    free(d);
}

const HostGpu *darwin_ios_gles_gpu(DarwinIosGles *d) {
    return d && d->host_gles ? host_gles_gpu(d->host_gles) : NULL;
}
