// Standard EGL 1.5 + Wayland (wl_egl_window + zwp_linux_dmabuf_v1) bridge backed by
// upstream Mesa 24.3.4 st_mesa + Zink over VMIA Vulkan 1.1 (HOST_GPU_CAPSET_VULKAN = 26).
//
// Zero upstream Mesa patches: links alongside libmesa.a, libglapi_static.a, libglsl.a,
// libzink.a, and runtime/guest/vulkan/vk_icd.c so unmodified OpenGL 3.x / GLES 3.x
// applications (via GLAD/GLEW/epoxy or direct gl* calls) run on WebGPU / native Vulkan
// with zero-copy Wayland dma-buf presentation.

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "GL/gl.h"
#include "pipe/p_screen.h"
#include "pipe/p_context.h"
#include "pipe/p_state.h"
#include "pipe/p_defines.h"
#include "frontend/api.h"
#include "mesa/state_tracker/st_context.h"
#include "mesa/state_tracker/st_manager.h"
#include "glapi/glapi.h"

extern struct pipe_screen *zink_create_screen(void *winsys, const void *config);
extern void *vk_icdGetInstanceProcAddr(void *instance, const char *pName);
extern int vmia_vk_export_last_image_dmabuf(int32_t w, int32_t h);
extern void _mesa_Finish(void);

#define EGL_EXPORT __attribute__((visibility("default")))

EGL_EXPORT void *vkGetInstanceProcAddr(void *instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}

EGL_EXPORT void *vkGetDeviceProcAddr(void *device, const char *pName) {
    return vk_icdGetInstanceProcAddr(device, pName);
}

/* ---- Minimal EGL 1.5 types & constants ---- */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef void *EGLNativeDisplayType;
typedef uintptr_t EGLNativeWindowType;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

#define EGL_FALSE 0
#define EGL_TRUE  1
#define EGL_NONE  0x3038
#define EGL_SUCCESS 0x3000
#define EGL_BAD_ACCESS 0x3002
#define EGL_BAD_ALLOC 0x3003
#define EGL_BAD_ATTRIBUTE 0x3004
#define EGL_BAD_CONFIG 0x3005
#define EGL_BAD_CONTEXT 0x3006
#define EGL_BAD_DISPLAY 0x3008
#define EGL_BAD_PARAMETER 0x300C
#define EGL_BAD_SURFACE 0x300D
#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)

#define EGL_OPENGL_ES_API 0x30A0
#define EGL_OPENGL_API    0x30A2
#define EGL_WIDTH         0x3057
#define EGL_HEIGHT        0x3056
#define EGL_VENDOR        0x3053
#define EGL_VERSION       0x3054
#define EGL_EXTENSIONS    0x3055
#define EGL_CLIENT_APIS   0x308D
#define EGL_CONTEXT_MAJOR_VERSION 0x3098
#define EGL_CONTEXT_MINOR_VERSION 0x30FB
#define EGL_CONTEXT_OPENGL_PROFILE_MASK 0x30FD
#define EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT 0x00000002

#define EGL_BUFFER_SIZE     0x3020
#define EGL_ALPHA_SIZE      0x3021
#define EGL_BLUE_SIZE       0x3022
#define EGL_GREEN_SIZE      0x3023
#define EGL_RED_SIZE        0x3024
#define EGL_DEPTH_SIZE      0x3025
#define EGL_STENCIL_SIZE    0x3026
#define EGL_CONFIG_ID       0x3028
#define EGL_SURFACE_TYPE    0x3033
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_PBUFFER_BIT     0x0001
#define EGL_WINDOW_BIT      0x0004
#define EGL_OPENGL_ES2_BIT  0x0004
#define EGL_OPENGL_BIT      0x0008
#define EGL_OPENGL_ES3_BIT  0x0040

/* ---- Weak Wayland client ABI for zero-copy wl_egl_window + zwp_linux_dmabuf_v1 ---- */
struct wl_display;
struct wl_proxy;
struct wl_message { const char *name; const char *signature; const struct wl_interface **types; };
struct wl_interface { const char *name; int version; int method_count; const struct wl_message *methods; int event_count; const struct wl_message *events; };
union wl_argument { int32_t i; uint32_t u; int32_t f; const char *s; void *o; uint32_t n; void *a; int32_t h; };

__attribute__((weak)) extern struct wl_proxy *wl_proxy_marshal_array_flags(
    struct wl_proxy *proxy, uint32_t opcode, const struct wl_interface *interface,
    uint32_t version, uint32_t flags, union wl_argument *args);
__attribute__((weak)) extern int wl_proxy_add_listener(struct wl_proxy *proxy, void (**impl)(void), void *data);
__attribute__((weak)) extern int wl_display_roundtrip(struct wl_display *display);
__attribute__((weak)) extern int wl_display_flush(struct wl_display *display);
__attribute__((weak)) extern const struct wl_interface wl_registry_interface;
__attribute__((weak)) extern const struct wl_interface wl_buffer_interface;

struct wl_egl_window {
    struct wl_proxy *surface;
    int width, height;
    int dx, dy;
    int attached_width, attached_height;
};

static const struct wl_interface *dmabuf_null_types[] = { NULL, NULL, NULL, NULL, NULL, NULL };
static const struct wl_interface vmia_dmabuf_params_iface;
static const struct wl_interface *dmabuf_create_params_types[] = { &vmia_dmabuf_params_iface };
static const struct wl_interface *dmabuf_create_immed_types[] = { &wl_buffer_interface, NULL, NULL, NULL, NULL };

static const struct wl_message dmabuf_params_requests[] = {
    { "destroy", "", dmabuf_null_types },
    { "add", "huuuuu", dmabuf_null_types },
    { "create", "iiuu", dmabuf_null_types },
    { "create_immed", "niiuu", dmabuf_create_immed_types },
};
static const struct wl_message dmabuf_params_events[] = {
    { "created", "n", dmabuf_null_types },
    { "failed", "", dmabuf_null_types },
};
static const struct wl_interface vmia_dmabuf_params_iface = {
    "zwp_linux_buffer_params_v1", 3, 4, dmabuf_params_requests, 2, dmabuf_params_events,
};

static const struct wl_message dmabuf_requests[] = {
    { "destroy", "", dmabuf_null_types },
    { "create_params", "n", dmabuf_create_params_types },
};
static const struct wl_message dmabuf_events[] = {
    { "format", "u", dmabuf_null_types },
    { "modifier", "uuu", dmabuf_null_types },
};
static const struct wl_interface vmia_dmabuf_iface = {
    "zwp_linux_dmabuf_v1", 3, 2, dmabuf_requests, 2, dmabuf_events,
};

static struct wl_display *g_wl_display = NULL;
static struct wl_proxy *g_wl_dmabuf = NULL;
static uint32_t g_wl_dmabuf_name = 0;
static uint32_t g_wl_dmabuf_ver = 0;

static void reg_global(void *data, struct wl_proxy *reg, uint32_t name, const char *iface, uint32_t ver) {
    (void)data; (void)reg;
    if (iface && strcmp(iface, "zwp_linux_dmabuf_v1") == 0) {
        g_wl_dmabuf_name = name;
        g_wl_dmabuf_ver = ver < 3 ? ver : 3;
    }
}
static void reg_global_remove(void *data, struct wl_proxy *reg, uint32_t name) { (void)data; (void)reg; (void)name; }
static void (*const reg_listener[])(void) = { (void (*)(void))reg_global, (void (*)(void))reg_global_remove };

static struct wl_proxy *ensure_wl_dmabuf(void) {
    if (g_wl_dmabuf) return g_wl_dmabuf;
    if (!g_wl_display || !wl_proxy_marshal_array_flags || !wl_proxy_add_listener || !wl_display_roundtrip)
        return NULL;
    union wl_argument args[1];
    args[0].n = 0;
    struct wl_proxy *reg = wl_proxy_marshal_array_flags(
        (struct wl_proxy *)g_wl_display, 1 /* get_registry */, &wl_registry_interface, 1, 0, args);
    if (!reg) return NULL;
    wl_proxy_add_listener(reg, (void (**)(void))reg_listener, NULL);
    wl_display_roundtrip(g_wl_display);
    if (g_wl_dmabuf_name) {
        union wl_argument bargs[4];
        bargs[0].u = g_wl_dmabuf_name;
        bargs[1].s = "zwp_linux_dmabuf_v1";
        bargs[2].u = g_wl_dmabuf_ver ? g_wl_dmabuf_ver : 3;
        bargs[3].n = 0;
        g_wl_dmabuf = wl_proxy_marshal_array_flags(
            reg, 0 /* bind */, &vmia_dmabuf_iface, bargs[2].u, 0, bargs);
        wl_display_roundtrip(g_wl_display);
    }
    return g_wl_dmabuf;
}

EGL_EXPORT struct wl_egl_window *wl_egl_window_create(struct wl_proxy *surface, int width, int height) {
    struct wl_egl_window *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->surface = surface;
    w->width = width > 0 ? width : 1;
    w->height = height > 0 ? height : 1;
    return w;
}
EGL_EXPORT void wl_egl_window_destroy(struct wl_egl_window *w) { free(w); }
EGL_EXPORT void wl_egl_window_resize(struct wl_egl_window *w, int width, int height, int dx, int dy) {
    if (!w) return;
    if (width > 0) w->width = width;
    if (height > 0) w->height = height;
    w->dx = dx;
    w->dy = dy;
}
EGL_EXPORT void wl_egl_window_get_attached_size(struct wl_egl_window *w, int *width, int *height) {
    if (!w) return;
    if (width) *width = w->attached_width;
    if (height) *height = w->attached_height;
}

/* ---- Mesa st_mesa + Zink screen & drawable management ---- */
static struct pipe_frontend_screen g_fscreen;
static int g_fscreen_inited = 0;
static EGLint g_last_error = EGL_SUCCESS;
static EGLenum g_bound_api = EGL_OPENGL_API;
static int g_dummy_display = 1;
static int g_dummy_config = 1;

static int fscreen_get_param(struct pipe_frontend_screen *fs, enum st_manager_param p) {
    (void)fs; (void)p;
    return 0;
}

static int ensure_zink_screen(void) {
    if (g_fscreen_inited) return g_fscreen.screen != NULL;
    g_fscreen_inited = 1;
    memset(&g_fscreen, 0, sizeof(g_fscreen));
    g_fscreen.screen = zink_create_screen(NULL, NULL);
    g_fscreen.get_param = fscreen_get_param;
    return g_fscreen.screen != NULL;
}

typedef struct {
    struct pipe_frontend_drawable base;
    struct st_visual visual;
    uint32_t magic;
    int width, height;
    struct pipe_resource *color_tex;
    struct pipe_resource *depth_tex;
    struct wl_egl_window *wl_win;
    struct wl_proxy *wl_buf;
    int buf_w, buf_h;
} VmiaZinkSurface;

#define VMIA_ZINK_SURF_MAGIC 0x5A494E4Bu /* "ZINK" */

static bool zink_drawable_flush_front(struct st_context *st, struct pipe_frontend_drawable *d,
                                      enum st_attachment_type statt) {
    (void)st; (void)d; (void)statt;
    return true;
}

static bool zink_drawable_validate(struct st_context *st, struct pipe_frontend_drawable *d,
                                   const enum st_attachment_type *statts, unsigned count,
                                   struct pipe_resource **out, struct pipe_resource **resolve) {
    (void)st; (void)resolve;
    VmiaZinkSurface *s = (VmiaZinkSurface *)d;
    if (s->wl_win) {
        if (s->wl_win->width > 0 && s->wl_win->width != s->width) {
            s->width = s->wl_win->width;
            pipe_resource_reference(&s->color_tex, NULL);
            pipe_resource_reference(&s->depth_tex, NULL);
        }
        if (s->wl_win->height > 0 && s->wl_win->height != s->height) {
            s->height = s->wl_win->height;
            pipe_resource_reference(&s->color_tex, NULL);
            pipe_resource_reference(&s->depth_tex, NULL);
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (statts[i] == ST_ATTACHMENT_FRONT_LEFT || statts[i] == ST_ATTACHMENT_BACK_LEFT) {
            if (!s->color_tex) {
                struct pipe_resource t;
                memset(&t, 0, sizeof(t));
                t.target = PIPE_TEXTURE_2D;
                t.format = PIPE_FORMAT_R8G8B8A8_UNORM;
                t.width0 = (unsigned)(s->width > 0 ? s->width : 1);
                t.height0 = (unsigned)(s->height > 0 ? s->height : 1);
                t.depth0 = 1;
                t.array_size = 1;
                t.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
                s->color_tex = g_fscreen.screen->resource_create(g_fscreen.screen, &t);
            }
            out[i] = NULL;
            pipe_resource_reference(&out[i], s->color_tex);
        } else if (statts[i] == ST_ATTACHMENT_DEPTH_STENCIL) {
            if (!s->depth_tex) {
                struct pipe_resource t;
                memset(&t, 0, sizeof(t));
                t.target = PIPE_TEXTURE_2D;
                t.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
                t.width0 = (unsigned)(s->width > 0 ? s->width : 1);
                t.height0 = (unsigned)(s->height > 0 ? s->height : 1);
                t.depth0 = 1;
                t.array_size = 1;
                t.bind = PIPE_BIND_DEPTH_STENCIL;
                s->depth_tex = g_fscreen.screen->resource_create(g_fscreen.screen, &t);
            }
            out[i] = NULL;
            pipe_resource_reference(&out[i], s->depth_tex);
        } else {
            out[i] = NULL;
        }
    }
    return true;
}

typedef struct {
    struct st_context *st;
} VmiaZinkContext;

static VmiaZinkContext *g_cur_ctx = NULL;
static VmiaZinkSurface *g_cur_draw = NULL;
static VmiaZinkSurface *g_cur_read = NULL;

/* ---- Standard EGL 1.5 exports ---- */

EGL_EXPORT EGLint eglGetError(void) {
    EGLint e = g_last_error;
    g_last_error = EGL_SUCCESS;
    return e;
}

EGL_EXPORT EGLDisplay eglGetDisplay(EGLNativeDisplayType native_display) {
    if (native_display) g_wl_display = (struct wl_display *)native_display;
    g_last_error = EGL_SUCCESS;
    return &g_dummy_display;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const intptr_t *attrib_list) {
    (void)platform; (void)attrib_list;
    if (native_display) g_wl_display = (struct wl_display *)native_display;
    g_last_error = EGL_SUCCESS;
    return &g_dummy_display;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list) {
    (void)platform; (void)attrib_list;
    if (native_display) g_wl_display = (struct wl_display *)native_display;
    g_last_error = EGL_SUCCESS;
    return &g_dummy_display;
}

EGL_EXPORT EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    (void)dpy;
    if (!ensure_zink_screen()) {
        g_last_error = EGL_BAD_DISPLAY;
        return EGL_FALSE;
    }
    if (major) *major = 1;
    if (minor) *minor = 5;
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglTerminate(EGLDisplay dpy) {
    (void)dpy;
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT const char *eglQueryString(EGLDisplay dpy, EGLint name) {
    (void)dpy;
    g_last_error = EGL_SUCCESS;
    switch (name) {
    case EGL_VENDOR: return "VMIA Mesa Zink";
    case EGL_VERSION: return "1.5";
    case EGL_CLIENT_APIS: return "OpenGL OpenGL_ES";
    case EGL_EXTENSIONS: return "EGL_KHR_create_context EGL_KHR_surfaceless_context EGL_EXT_platform_base EGL_EXT_platform_wayland EGL_KHR_platform_wayland";
    default: return "";
    }
}

EGL_EXPORT EGLBoolean eglBindAPI(EGLenum api) {
    g_bound_api = api;
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLenum eglQueryAPI(void) { return g_bound_api; }

EGL_EXPORT EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config) {
    (void)dpy;
    if (configs && config_size > 0) configs[0] = &g_dummy_config;
    if (num_config) *num_config = 1;
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs,
                                      EGLint config_size, EGLint *num_config) {
    (void)attrib_list;
    return eglGetConfigs(dpy, configs, config_size, num_config);
}

EGL_EXPORT EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value) {
    (void)dpy; (void)config;
    if (!value) { g_last_error = EGL_BAD_PARAMETER; return EGL_FALSE; }
    switch (attribute) {
    case EGL_RED_SIZE: case EGL_GREEN_SIZE: case EGL_BLUE_SIZE: case EGL_ALPHA_SIZE: *value = 8; break;
    case EGL_BUFFER_SIZE: *value = 32; break;
    case EGL_DEPTH_SIZE: *value = 24; break;
    case EGL_STENCIL_SIZE: *value = 8; break;
    case EGL_CONFIG_ID: *value = 1; break;
    case EGL_SURFACE_TYPE: *value = EGL_WINDOW_BIT | EGL_PBUFFER_BIT; break;
    case EGL_RENDERABLE_TYPE: *value = EGL_OPENGL_BIT | EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT; break;
    default: *value = 0; break;
    }
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share, const EGLint *attrib_list) {
    (void)dpy; (void)config;
    if (!ensure_zink_screen()) { g_last_error = EGL_BAD_ALLOC; return EGL_NO_CONTEXT; }
    int major = 3, minor = 0, profile_mask = 0;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_CONTEXT_MAJOR_VERSION) major = attrib_list[i + 1];
            else if (attrib_list[i] == EGL_CONTEXT_MINOR_VERSION) minor = attrib_list[i + 1];
            else if (attrib_list[i] == EGL_CONTEXT_OPENGL_PROFILE_MASK) profile_mask = attrib_list[i + 1];
        }
    }
    struct st_context_attribs attribs;
    memset(&attribs, 0, sizeof(attribs));
    if (g_bound_api == EGL_OPENGL_ES_API) {
        attribs.profile = API_OPENGLES2;
        attribs.major = major;
        attribs.minor = minor;
    } else {
        attribs.profile = (profile_mask & EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT)
            ? API_OPENGL_COMPAT : API_OPENGL_CORE;
        attribs.major = major > 3 ? 3 : major;
        attribs.minor = (attribs.major == 3 && minor > 1) ? 0 : minor;
    }
    attribs.visual.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK | ST_ATTACHMENT_DEPTH_STENCIL_MASK;
    attribs.visual.color_format = PIPE_FORMAT_R8G8B8A8_UNORM;
    attribs.visual.depth_stencil_format = PIPE_FORMAT_Z24_UNORM_S8_UINT;

    VmiaZinkContext *shared = (VmiaZinkContext *)share;
    enum st_context_error err = 0;
    struct st_context *st = st_api_create_context(&g_fscreen, &attribs, &err, shared ? shared->st : NULL);
    if (!st && attribs.profile == API_OPENGL_CORE) {
        // Fallback to compat if requested core version exceeds driver version
        attribs.profile = API_OPENGL_COMPAT;
        attribs.major = 1;
        attribs.minor = 0;
        st = st_api_create_context(&g_fscreen, &attribs, &err, shared ? shared->st : NULL);
    }
    if (!st) { g_last_error = EGL_BAD_ALLOC; return EGL_NO_CONTEXT; }
    VmiaZinkContext *ctx = calloc(1, sizeof(*ctx));
    if (!ctx) { st_destroy_context(st); g_last_error = EGL_BAD_ALLOC; return EGL_NO_CONTEXT; }
    ctx->st = st;
    g_last_error = EGL_SUCCESS;
    return ctx;
}

EGL_EXPORT EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx_raw) {
    (void)dpy;
    VmiaZinkContext *ctx = (VmiaZinkContext *)ctx_raw;
    if (ctx) {
        if (g_cur_ctx == ctx) { st_api_make_current(NULL, NULL, NULL); g_cur_ctx = NULL; }
        st_destroy_context(ctx->st);
        free(ctx);
    }
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

static VmiaZinkSurface *create_surface_common(int w, int h, struct wl_egl_window *wl_win) {
    VmiaZinkSurface *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->magic = VMIA_ZINK_SURF_MAGIC;
    s->width = w > 0 ? w : 640;
    s->height = h > 0 ? h : 480;
    s->wl_win = wl_win;
    s->visual.buffer_mask = ST_ATTACHMENT_FRONT_LEFT_MASK | ST_ATTACHMENT_DEPTH_STENCIL_MASK;
    s->visual.color_format = PIPE_FORMAT_R8G8B8A8_UNORM;
    s->visual.depth_stencil_format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    s->base.visual = &s->visual;
    s->base.flush_front = zink_drawable_flush_front;
    s->base.validate = zink_drawable_validate;
    s->base.fscreen = &g_fscreen;
    return s;
}

EGL_EXPORT EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win, const EGLint *attrib_list) {
    (void)dpy; (void)config; (void)attrib_list;
    struct wl_egl_window *wl_win = (struct wl_egl_window *)(uintptr_t)win;
    int w = (wl_win && wl_win->width > 0) ? wl_win->width : 640;
    int h = (wl_win && wl_win->height > 0) ? wl_win->height : 480;
    VmiaZinkSurface *s = create_surface_common(w, h, wl_win);
    g_last_error = s ? EGL_SUCCESS : EGL_BAD_ALLOC;
    return s ? (EGLSurface)s : EGL_NO_SURFACE;
}

EGL_EXPORT EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config, void *native_window, const intptr_t *attrib_list) {
    (void)attrib_list;
    return eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)(uintptr_t)native_window, NULL);
}

EGL_EXPORT EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config, void *native_window, const EGLint *attrib_list) {
    return eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)(uintptr_t)native_window, attrib_list);
}

EGL_EXPORT EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list) {
    (void)dpy; (void)config;
    int w = 256, h = 256;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_WIDTH) w = attrib_list[i + 1];
            else if (attrib_list[i] == EGL_HEIGHT) h = attrib_list[i + 1];
        }
    }
    VmiaZinkSurface *s = create_surface_common(w, h, NULL);
    g_last_error = s ? EGL_SUCCESS : EGL_BAD_ALLOC;
    return s ? (EGLSurface)s : EGL_NO_SURFACE;
}

EGL_EXPORT EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surf_raw) {
    (void)dpy;
    VmiaZinkSurface *s = (VmiaZinkSurface *)surf_raw;
    if (s && s->magic == VMIA_ZINK_SURF_MAGIC) {
        if (g_cur_draw == s) g_cur_draw = NULL;
        if (g_cur_read == s) g_cur_read = NULL;
        pipe_resource_reference(&s->color_tex, NULL);
        pipe_resource_reference(&s->depth_tex, NULL);
        s->magic = 0;
        free(s);
    }
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surf_raw, EGLint attribute, EGLint *value) {
    (void)dpy;
    VmiaZinkSurface *s = (VmiaZinkSurface *)surf_raw;
    if (!s || s->magic != VMIA_ZINK_SURF_MAGIC || !value) {
        g_last_error = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    if (attribute == EGL_WIDTH) *value = s->wl_win ? s->wl_win->width : s->width;
    else if (attribute == EGL_HEIGHT) *value = s->wl_win ? s->wl_win->height : s->height;
    else *value = 0;
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw_raw, EGLSurface read_raw, EGLContext ctx_raw) {
    (void)dpy;
    VmiaZinkContext *ctx = (VmiaZinkContext *)ctx_raw;
    VmiaZinkSurface *draw = (VmiaZinkSurface *)draw_raw;
    VmiaZinkSurface *read = (VmiaZinkSurface *)read_raw;
    if (!ctx) {
        st_api_make_current(NULL, NULL, NULL);
        g_cur_ctx = NULL; g_cur_draw = NULL; g_cur_read = NULL;
    } else {
        st_api_make_current(ctx->st,
                            (draw && draw->magic == VMIA_ZINK_SURF_MAGIC) ? &draw->base : NULL,
                            (read && read->magic == VMIA_ZINK_SURF_MAGIC) ? &read->base : NULL);
        g_cur_ctx = ctx; g_cur_draw = draw; g_cur_read = read;
    }
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surf_raw) {
    (void)dpy;
    VmiaZinkSurface *s = (VmiaZinkSurface *)surf_raw;
    if (!s || s->magic != VMIA_ZINK_SURF_MAGIC) {
        g_last_error = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }
    _mesa_Finish();
    if (s->wl_win && s->wl_win->surface && wl_proxy_marshal_array_flags) {
        int w = s->wl_win->width > 0 ? s->wl_win->width : s->width;
        int h = s->wl_win->height > 0 ? s->wl_win->height : s->height;
        if (!s->wl_buf || s->buf_w != w || s->buf_h != h) {
            struct wl_proxy *dmabuf = ensure_wl_dmabuf();
            int dmabuf_fd = dmabuf ? vmia_vk_export_last_image_dmabuf(w, h) : -1;
            if (dmabuf_fd >= 0) {
                union wl_argument cp_args[1];
                cp_args[0].n = 0;
                struct wl_proxy *params = wl_proxy_marshal_array_flags(
                    dmabuf, 1 /* create_params */, &vmia_dmabuf_params_iface, 3, 0, cp_args);
                if (params) {
                    union wl_argument add_args[6];
                    add_args[0].h = dmabuf_fd;
                    add_args[1].u = 0;
                    add_args[2].u = 0;
                    add_args[3].u = (uint32_t)(w * 4);
                    add_args[4].u = 0;
                    add_args[5].u = 0;
                    wl_proxy_marshal_array_flags(params, 1 /* add */, NULL, 3, 0, add_args);

                    union wl_argument ci_args[5];
                    ci_args[0].n = 0;
                    ci_args[1].i = w;
                    ci_args[2].i = h;
                    ci_args[3].u = 0x34324241u; /* DRM_FORMAT_ABGR8888 */
                    ci_args[4].u = 0;
                    s->wl_buf = wl_proxy_marshal_array_flags(
                        params, 3 /* create_immed */, &wl_buffer_interface, 3, 0, ci_args);
                    s->buf_w = w;
                    s->buf_h = h;

                    union wl_argument d_args[1];
                    wl_proxy_marshal_array_flags(params, 0 /* destroy */, NULL, 3, 1 /* DESTROY */, d_args);
                }
                close(dmabuf_fd);
            }
        }
        if (s->wl_buf) {
            union wl_argument att_args[3];
            att_args[0].o = s->wl_buf;
            att_args[1].i = s->wl_win->dx;
            att_args[2].i = s->wl_win->dy;
            wl_proxy_marshal_array_flags(s->wl_win->surface, 1 /* attach */, NULL, 1, 0, att_args);

            union wl_argument dmg_args[4];
            dmg_args[0].i = 0; dmg_args[1].i = 0; dmg_args[2].i = w; dmg_args[3].i = h;
            wl_proxy_marshal_array_flags(s->wl_win->surface, 2 /* damage */, NULL, 1, 0, dmg_args);

            union wl_argument cmt_args[1];
            wl_proxy_marshal_array_flags(s->wl_win->surface, 6 /* commit */, NULL, 1, 0, cmt_args);

            s->wl_win->dx = 0; s->wl_win->dy = 0;
            s->wl_win->attached_width = w;
            s->wl_win->attached_height = h;
            if (wl_display_flush && g_wl_display) wl_display_flush(g_wl_display);
        }
    }
    g_last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval) { (void)dpy; (void)interval; return EGL_TRUE; }
EGL_EXPORT EGLBoolean eglWaitClient(void) { _mesa_Finish(); return EGL_TRUE; }
EGL_EXPORT EGLBoolean eglWaitGL(void) { _mesa_Finish(); return EGL_TRUE; }
EGL_EXPORT EGLBoolean eglWaitNative(EGLint engine) { (void)engine; return EGL_TRUE; }
EGL_EXPORT EGLBoolean eglReleaseThread(void) { return EGL_TRUE; }
EGL_EXPORT EGLContext eglGetCurrentContext(void) { return g_cur_ctx; }
EGL_EXPORT EGLDisplay eglGetCurrentDisplay(void) { return g_cur_ctx ? &g_dummy_display : EGL_NO_DISPLAY; }
EGL_EXPORT EGLSurface eglGetCurrentSurface(EGLint readdraw) { return readdraw == 0x305A ? g_cur_read : g_cur_draw; }
EGL_EXPORT EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint attr, EGLint *val) {
    (void)dpy; (void)ctx; (void)attr; if (val) *val = 0; return EGL_TRUE;
}

EGL_EXPORT void *eglGetProcAddress(const char *name) {
    if (!name) return NULL;
    if (strcmp(name, "eglGetPlatformDisplay") == 0) return (void *)eglGetPlatformDisplay;
    if (strcmp(name, "eglGetPlatformDisplayEXT") == 0) return (void *)eglGetPlatformDisplayEXT;
    if (strcmp(name, "eglCreatePlatformWindowSurface") == 0) return (void *)eglCreatePlatformWindowSurface;
    if (strcmp(name, "eglCreatePlatformWindowSurfaceEXT") == 0) return (void *)eglCreatePlatformWindowSurfaceEXT;
    return (void *)_glapi_get_proc_address(name);
}

EGL_EXPORT void *glXGetProcAddress(const char *name) { return eglGetProcAddress(name); }
EGL_EXPORT void *glXGetProcAddressARB(const char *name) { return eglGetProcAddress(name); }
