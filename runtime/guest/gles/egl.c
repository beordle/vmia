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

/* ---- Weak Wayland client ABI for zero-copy wl_egl_window + zwp_linux_dmabuf_v1 ---- */
struct wl_proxy;
struct wl_display;
struct wl_interface;
struct wl_message {
    const char *name;
    const char *signature;
    const struct wl_interface **types;
};
struct wl_interface {
    const char *name;
    int version;
    int method_count;
    const struct wl_message *methods;
    int event_count;
    const struct wl_message *events;
};
union wl_argument {
    int32_t i;
    uint32_t u;
    int32_t f;
    const char *s;
    void *o;
    uint32_t n;
    void *a;
    int32_t h;
};
struct vmia_wl_egl_window {
    intptr_t version;
    int width, height, dx, dy;
    int attached_width, attached_height;
    void *driver_private;
    void (*resize_callback)(struct vmia_wl_egl_window *, void *);
    void (*destroy_window_callback)(void *);
    struct wl_proxy *surface;
};

__attribute__((weak)) extern struct wl_proxy *wl_proxy_marshal_array_flags(
    struct wl_proxy *proxy, uint32_t opcode, const struct wl_interface *interface,
    uint32_t version, uint32_t flags, union wl_argument *args);
__attribute__((weak)) extern void wl_proxy_destroy(struct wl_proxy *proxy);
__attribute__((weak)) extern int wl_display_flush(struct wl_display *display);
__attribute__((weak)) extern const struct wl_interface wl_registry_interface;
__attribute__((weak)) extern const struct wl_interface wl_buffer_interface;
__attribute__((weak)) extern void *dlopen(const char *filename, int flags);
__attribute__((weak)) extern void *dlsym(void *handle, const char *symbol);

typedef struct wl_proxy *(*fn_wl_marshal)(struct wl_proxy *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, union wl_argument *);
typedef void (*fn_wl_destroy)(struct wl_proxy *);
typedef int (*fn_wl_flush)(struct wl_display *);

static fn_wl_marshal p_wl_marshal = NULL;
static fn_wl_destroy p_wl_destroy = NULL;
static fn_wl_flush p_wl_flush = NULL;
static const struct wl_interface *p_wl_registry_iface = NULL;
static const struct wl_interface *p_wl_buffer_iface = NULL;
static int wl_syms_resolved = 0;

static const struct wl_interface vmia_dmabuf_params_iface;
static const struct wl_interface *dmabuf_create_params_types[] = {&vmia_dmabuf_params_iface};
static const struct wl_interface *dmabuf_null_types[] = {NULL, NULL, NULL, NULL, NULL, NULL};
static const struct wl_interface *dmabuf_create_immed_types[] = {NULL, NULL, NULL, NULL, NULL};

static int resolve_wl_client(void) {
    if (wl_syms_resolved) return p_wl_marshal != NULL;
    wl_syms_resolved = 1;
    p_wl_marshal = wl_proxy_marshal_array_flags;
    p_wl_destroy = wl_proxy_destroy;
    p_wl_flush = wl_display_flush;
    p_wl_registry_iface = &wl_registry_interface;
    p_wl_buffer_iface = &wl_buffer_interface;
    if (!p_wl_marshal && dlopen && dlsym) {
        void *h = dlopen("libwayland-client.so.0", 0x00001 /* RTLD_LAZY */ | 0x00004 /* RTLD_NOLOAD */);
        if (!h) h = dlopen("libwayland-client.so.0", 0x00001 /* RTLD_LAZY */);
        if (h) {
            p_wl_marshal = (fn_wl_marshal)dlsym(h, "wl_proxy_marshal_array_flags");
            p_wl_destroy = (fn_wl_destroy)dlsym(h, "wl_proxy_destroy");
            p_wl_flush = (fn_wl_flush)dlsym(h, "wl_display_flush");
            p_wl_registry_iface = (const struct wl_interface *)dlsym(h, "wl_registry_interface");
            p_wl_buffer_iface = (const struct wl_interface *)dlsym(h, "wl_buffer_interface");
        }
    }
    if (p_wl_buffer_iface) dmabuf_create_immed_types[0] = p_wl_buffer_iface;
    return p_wl_marshal != NULL;
}
static const struct wl_message dmabuf_requests[] = {
    {"destroy", "", dmabuf_null_types},
    {"create_params", "n", dmabuf_create_params_types},
};
static const struct wl_message dmabuf_events[] = {
    {"format", "u", dmabuf_null_types},
    {"modifier", "3uuu", dmabuf_null_types},
};
static const struct wl_interface vmia_dmabuf_iface = {
    "zwp_linux_dmabuf_v1", 3, 2, dmabuf_requests, 2, dmabuf_events,
};
static const struct wl_message dmabuf_params_requests[] = {
    {"destroy", "", dmabuf_null_types},
    {"add", "huuuuu", dmabuf_null_types},
    {"create", "iiuu", dmabuf_null_types},
    {"create_immed", "2niiuu", dmabuf_create_immed_types},
};
static const struct wl_message dmabuf_params_events[] = {
    {"created", "n", dmabuf_create_immed_types},
    {"failed", "", dmabuf_null_types},
};
static const struct wl_interface vmia_dmabuf_params_iface = {
    "zwp_linux_buffer_params_v1", 3, 4, dmabuf_params_requests, 2, dmabuf_params_events,
};

static struct wl_display *wl_native_display = NULL;
static struct wl_proxy *wl_dmabuf_proxy = NULL;

enum { MAX_EGL_SURFACES = 16 };
typedef struct {
    int in_use;
    struct vmia_wl_egl_window *wl_win;
    uint32_t fbo;
    uint32_t rb_color;
    int32_t w;
    int32_t h;
    struct wl_proxy *wl_buf;
} VmiaEglSurface;

static VmiaEglSurface egl_surfaces[MAX_EGL_SURFACES];
static EGLSurface current_draw_surface = NULL;

static VmiaEglSurface *as_win_surface(EGLSurface s) {
    if (!s || s == &default_pbuffer_sentinel) return NULL;
    uintptr_t p = (uintptr_t)s;
    uintptr_t lo = (uintptr_t)&egl_surfaces[0];
    uintptr_t hi = (uintptr_t)&egl_surfaces[MAX_EGL_SURFACES];
    if (p < lo || p >= hi) return NULL;
    VmiaEglSurface *ws = (VmiaEglSurface *)s;
    return ws->in_use ? ws : NULL;
}

static void destroy_surface_wl_buf(VmiaEglSurface *ws) {
    if (ws->wl_buf && resolve_wl_client()) {
        union wl_argument args[1];
        p_wl_marshal(ws->wl_buf, 0 /* wl_buffer.destroy */, NULL, 1, 1 /* WL_MARSHAL_FLAG_DESTROY */, args);
        ws->wl_buf = NULL;
    }
}

static void ensure_surface_fbo(VmiaEglSurface *ws) {
    if (!ws || !ws->wl_win) return;
    int32_t w = ws->wl_win->width > 0 ? ws->wl_win->width : 1;
    int32_t h = ws->wl_win->height > 0 ? ws->wl_win->height : 1;
    if (ws->fbo && ws->rb_color && ws->w == w && ws->h == h) return;
    destroy_surface_wl_buf(ws);
    if (!ws->fbo) glGenFramebuffers(1, &ws->fbo);
    if (!ws->rb_color) glGenRenderbuffers(1, &ws->rb_color);
    glBindRenderbuffer(0x8D41 /* GL_RENDERBUFFER */, ws->rb_color);
    glRenderbufferStorage(0x8D41, 0x8058 /* GL_RGBA8 */, w, h);
    vmia_gles_set_default_fbo(ws->fbo);
    glFramebufferRenderbuffer(0x8D40 /* GL_FRAMEBUFFER */, 0x8CE0 /* GL_COLOR_ATTACHMENT0 */, 0x8D41, ws->rb_color);
    ws->w = w;
    ws->h = h;
}

static struct wl_proxy *ensure_wl_dmabuf(void) {
    if (wl_dmabuf_proxy) return wl_dmabuf_proxy;
    if (!wl_native_display || !resolve_wl_client() || !p_wl_registry_iface) return NULL;
    union wl_argument reg_args[1];
    reg_args[0].n = 0;
    struct wl_proxy *reg = p_wl_marshal(
        (struct wl_proxy *)wl_native_display, 1 /* wl_display.get_registry */,
        p_wl_registry_iface, 1, 0, reg_args);
    if (!reg) return NULL;
    union wl_argument bind_args[4];
    bind_args[0].u = 13u; /* VMIA fixed GLOBAL_DMABUF = 13 */
    bind_args[1].s = vmia_dmabuf_iface.name;
    bind_args[2].u = 3u;
    bind_args[3].n = 0;
    wl_dmabuf_proxy = p_wl_marshal(
        reg, 0 /* wl_registry.bind */, &vmia_dmabuf_iface, 3, 0, bind_args);
    if (p_wl_destroy) p_wl_destroy(reg);
    return wl_dmabuf_proxy;
}

EGL_EXPORT EGLint eglGetError(void) {
    EGLint e = last_error;
    last_error = EGL_SUCCESS;
    return e;
}

EGL_EXPORT EGLDisplay eglGetDisplay(void *native_display) {
    if (native_display) wl_native_display = (struct wl_display *)native_display;
    last_error = EGL_SUCCESS;
    return &default_display_sentinel;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const intptr_t *attribs) {
    (void)attribs;
    if (platform != EGL_PLATFORM_SURFACELESS_MESA && platform != 0x31D8 /* EGL_PLATFORM_WAYLAND_KHR */) {
        last_error = EGL_BAD_PARAMETER;
        return NULL;
    }
    if (platform == 0x31D8 && native_display) wl_native_display = (struct wl_display *)native_display;
    last_error = EGL_SUCCESS;
    return &default_display_sentinel;
}

EGL_EXPORT EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attribs) {
    (void)attribs;
    if (platform != EGL_PLATFORM_SURFACELESS_MESA && platform != 0x31D8 /* EGL_PLATFORM_WAYLAND_KHR */) {
        last_error = EGL_BAD_PARAMETER;
        return NULL;
    }
    if (platform == 0x31D8 && native_display) wl_native_display = (struct wl_display *)native_display;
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
        return "EGL_KHR_no_config_context EGL_KHR_surfaceless_context EGL_MESA_platform_surfaceless EGL_KHR_platform_wayland EGL_EXT_platform_wayland EGL_EXT_platform_base EGL_EXT_client_extensions EGL_KHR_client_get_all_proc_addresses EGL_KHR_get_all_proc_addresses EGL_KHR_create_context";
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
    (void)config, (void)attribs;
    if (!dpy || !display_initialized) {
        last_error = EGL_NOT_INITIALIZED;
        return NULL;
    }
    if (win) {
        for (int i = 0; i < MAX_EGL_SURFACES; ++i) {
            if (!egl_surfaces[i].in_use) {
                egl_surfaces[i] = (VmiaEglSurface){
                    .in_use = 1,
                    .wl_win = (struct vmia_wl_egl_window *)win,
                };
                last_error = EGL_SUCCESS;
                return (EGLSurface)&egl_surfaces[i];
            }
        }
    }
    last_error = EGL_SUCCESS;
    return &default_pbuffer_sentinel;
}

EGL_EXPORT EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config, void *native_window, const intptr_t *attribs) {
    (void)attribs;
    return eglCreateWindowSurface(dpy, config, native_window, NULL);
}

EGL_EXPORT EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config, void *native_window, const EGLint *attribs) {
    return eglCreateWindowSurface(dpy, config, native_window, attribs);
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
    case 0x3034 /* EGL_TRANSPARENT_TYPE */: *value = 0x3038 /* EGL_NONE */; break;
    case 0x303F /* EGL_COLOR_BUFFER_TYPE */: *value = 0x308E /* EGL_RGB_BUFFER */; break;
    case 0x302C /* EGL_MAX_PBUFFER_WIDTH */:
    case 0x302A /* EGL_MAX_PBUFFER_HEIGHT */: *value = 4096; break;
    case 0x302B /* EGL_MAX_PBUFFER_PIXELS */: *value = 4096 * 4096; break;
    case 0x302D /* EGL_NATIVE_RENDERABLE */: *value = 1; break;
    case 0x3039 /* EGL_BIND_TO_TEXTURE_RGB */:
    case 0x303A /* EGL_BIND_TO_TEXTURE_RGBA */: *value = 1; break;
    case 0x303B /* EGL_MIN_SWAP_INTERVAL */: *value = 0; break;
    case 0x303C /* EGL_MAX_SWAP_INTERVAL */: *value = 1; break;
    case 0x3042 /* EGL_CONFORMANT */: *value = 0x0004 | 0x0008 | 0x0040; break;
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
    (void)dpy;
    VmiaEglSurface *ws = as_win_surface(surface);
    if (ws) {
        destroy_surface_wl_buf(ws);
        if (ws->rb_color) glDeleteRenderbuffers(1, &ws->rb_color);
        if (ws->fbo) glDeleteFramebuffers(1, &ws->fbo);
        if (current_draw_surface == surface) current_draw_surface = NULL;
        *ws = (VmiaEglSurface){0};
    }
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

EGL_EXPORT EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint *value) {
    (void)dpy;
    if (!ctx) {
        last_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    if (!value) {
        last_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    switch (attribute) {
    case 0x3028: /* EGL_CONFIG_ID */
        *value = 1;
        break;
    case 0x3097: /* EGL_CONTEXT_CLIENT_TYPE */
        *value = EGL_OPENGL_ES_API;
        break;
    case 0x3098: /* EGL_CONTEXT_CLIENT_VERSION */
        *value = 3;
        break;
    case 0x3086: /* EGL_RENDER_BUFFER */
        *value = 0x3084; /* EGL_BACK_BUFFER */
        break;
    default:
        *value = 0;
        break;
    }
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value) {
    (void)dpy;
    if (!surface) {
        last_error = 0x300D; /* EGL_BAD_SURFACE */
        return EGL_FALSE;
    }
    if (!value) {
        last_error = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    VmiaEglSurface *ws = as_win_surface(surface);
    switch (attribute) {
    case 0x3057: /* EGL_WIDTH */
        *value = ws ? ws->w : 1;
        break;
    case 0x3056: /* EGL_HEIGHT */
        *value = ws ? ws->h : 1;
        break;
    case 0x3028: /* EGL_CONFIG_ID */
        *value = 1;
        break;
    case 0x3086: /* EGL_RENDER_BUFFER */
        *value = 0x3084; /* EGL_BACK_BUFFER */
        break;
    default:
        *value = 0;
        break;
    }
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLenum eglQueryAPI(void) {
    return EGL_OPENGL_ES_API;
}

EGL_EXPORT EGLDisplay eglGetCurrentDisplay(void) {
    return current_egl_context ? (EGLDisplay)(uintptr_t)1 : NULL;
}

EGL_EXPORT EGLSurface eglGetCurrentSurface(EGLint readdraw) {
    (void)readdraw;
    return current_draw_surface;
}

EGL_EXPORT EGLBoolean eglWaitClient(void) {
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglWaitGL(void) {
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglWaitNative(EGLint engine) {
    (void)engine;
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglReleaseThread(void) {
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    (void)dpy, (void)read;
    if (!vmia_gles_ctx_make_current((VmiaGlesCtx *)ctx)) {
        last_error = EGL_BAD_CONTEXT;
        return EGL_FALSE;
    }
    current_egl_context = ctx;
    current_draw_surface = draw;
    VmiaEglSurface *ws = ctx ? as_win_surface(draw) : NULL;
    if (ws) {
        ensure_surface_fbo(ws);
        vmia_gles_set_default_fbo(ws->fbo);
    } else if (ctx) {
        vmia_gles_set_default_fbo(0);
    }
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    (void)dpy;
    if (vmia_gles_ctx_lost()) {
        last_error = EGL_CONTEXT_LOST;
        return EGL_FALSE;
    }
    VmiaEglSurface *ws = as_win_surface(surface);
    if (ws && ws->wl_win && ws->wl_win->surface && resolve_wl_client() && p_wl_buffer_iface) {
        ensure_surface_fbo(ws);
        glFinish();
        if (!ws->wl_buf) {
            struct wl_proxy *dmabuf = ensure_wl_dmabuf();
            int dmabuf_fd = dmabuf ? vmia_gles_export_rb_dmabuf(ws->rb_color, ws->w, ws->h) : -1;
            if (dmabuf_fd >= 0) {
                union wl_argument cp_args[1];
                cp_args[0].n = 0;
                struct wl_proxy *params = p_wl_marshal(
                    dmabuf, 1 /* create_params */, &vmia_dmabuf_params_iface, 3, 0, cp_args);
                if (params) {
                    union wl_argument add_args[6];
                    add_args[0].h = dmabuf_fd;
                    add_args[1].u = 0;
                    add_args[2].u = 0;
                    add_args[3].u = (uint32_t)(ws->w * 4);
                    add_args[4].u = 0;
                    add_args[5].u = 0;
                    p_wl_marshal(params, 1 /* add */, NULL, 3, 0, add_args);

                    union wl_argument ci_args[5];
                    ci_args[0].n = 0;
                    ci_args[1].i = ws->w;
                    ci_args[2].i = ws->h;
                    ci_args[3].u = 0x34324241u; /* DRM_FORMAT_ABGR8888 */
                    ci_args[4].u = 0;
                    ws->wl_buf = p_wl_marshal(
                        params, 3 /* create_immed */, p_wl_buffer_iface, 3, 0, ci_args);

                    union wl_argument d_args[1];
                    p_wl_marshal(params, 0 /* destroy */, NULL, 3, 1 /* DESTROY */, d_args);
                }
                sys_close(dmabuf_fd);
            }
        }
        if (ws->wl_buf) {
            union wl_argument att_args[3];
            att_args[0].o = ws->wl_buf;
            att_args[1].i = ws->wl_win->dx;
            att_args[2].i = ws->wl_win->dy;
            p_wl_marshal(ws->wl_win->surface, 1 /* wl_surface.attach */, NULL, 1, 0, att_args);

            union wl_argument dmg_args[4];
            dmg_args[0].i = 0;
            dmg_args[1].i = 0;
            dmg_args[2].i = ws->w;
            dmg_args[3].i = ws->h;
            p_wl_marshal(ws->wl_win->surface, 2 /* wl_surface.damage */, NULL, 1, 0, dmg_args);

            union wl_argument cmt_args[1];
            p_wl_marshal(ws->wl_win->surface, 6 /* wl_surface.commit */, NULL, 1, 0, cmt_args);

            ws->wl_win->dx = 0;
            ws->wl_win->dy = 0;
            ws->wl_win->attached_width = ws->w;
            ws->wl_win->attached_height = ws->h;
            if (p_wl_flush && wl_native_display) p_wl_flush(wl_native_display);
        }
    }
    last_error = EGL_SUCCESS;
    return EGL_TRUE;
}

EGL_EXPORT void *eglGetProcAddress(const char *name) {
    if (!name) return NULL;
    if (gles_streq(name, "eglGetPlatformDisplay")) return (void *)eglGetPlatformDisplay;
    if (gles_streq(name, "eglGetPlatformDisplayEXT")) return (void *)eglGetPlatformDisplayEXT;
    if (gles_streq(name, "eglCreatePlatformWindowSurface")) return (void *)eglCreatePlatformWindowSurface;
    if (gles_streq(name, "eglCreatePlatformWindowSurfaceEXT")) return (void *)eglCreatePlatformWindowSurfaceEXT;
    static const struct { const char *n; void *fn; } egl_core[] = {
        {"eglGetError", (void *)eglGetError},
        {"eglGetDisplay", (void *)eglGetDisplay},
        {"eglInitialize", (void *)eglInitialize},
        {"eglTerminate", (void *)eglTerminate},
        {"eglQueryString", (void *)eglQueryString},
        {"eglBindAPI", (void *)eglBindAPI},
        {"eglChooseConfig", (void *)eglChooseConfig},
        {"eglGetConfigs", (void *)eglGetConfigs},
        {"eglGetConfigAttrib", (void *)eglGetConfigAttrib},
        {"eglCreateWindowSurface", (void *)eglCreateWindowSurface},
        {"eglCreatePbufferSurface", (void *)eglCreatePbufferSurface},
        {"eglDestroySurface", (void *)eglDestroySurface},
        {"eglCreateContext", (void *)eglCreateContext},
        {"eglDestroyContext", (void *)eglDestroyContext},
        {"eglMakeCurrent", (void *)eglMakeCurrent},
        {"eglGetCurrentContext", (void *)eglGetCurrentContext},
        {"eglSwapBuffers", (void *)eglSwapBuffers},
        {"eglSwapInterval", (void *)eglSwapInterval},
        {"eglGetProcAddress", (void *)eglGetProcAddress},
    };
    for (size_t i = 0; i < sizeof(egl_core) / sizeof(egl_core[0]); ++i)
        if (gles_streq(name, egl_core[i].n)) return egl_core[i].fn;
    return vmia_gles_lookup_proc(name);
}

EGL_EXPORT void *glXGetProcAddress(const char *name) { return eglGetProcAddress(name); }
EGL_EXPORT void *glXGetProcAddressARB(const char *name) { return eglGetProcAddress(name); }
