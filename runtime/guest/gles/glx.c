// Bare-syscall X11 GLX 1.4 + desktop OpenGL compatibility shim on VMIA's host GPU (libGL.so.1).
// Bridges wxGLCanvas / GTK3 / X11 OpenGL apps to VMIA's host_gpu backend (WebGL2, WebGPU, Metal).

#include "gles_internal.h"
#include "sys_linux.h"

#include <stddef.h>
#include <stdint.h>

#define GLX_EXPORT __attribute__((visibility("default")))

typedef int Bool;
typedef unsigned long XID;
typedef XID Window;
typedef XID GLXDrawable;
typedef XID GLXPixmap;
typedef XID GLXWindow;
typedef XID GLXPbuffer;
typedef void *Display;
typedef void *GLXContext;
typedef void *GLXFBConfig;
typedef void (*__GLXextFuncPtr)(void);

typedef struct {
    void *visual;
    unsigned long visualid;
    int screen;
    int depth;
    int c_class;
    unsigned long red_mask;
    unsigned long green_mask;
    unsigned long blue_mask;
    int colormap_size;
    int bits_per_rgb;
} XVisualInfo;

// Resolved dynamically from guest libX11.so.6 / libc.so.6 so XFree() matches the allocator.
extern XVisualInfo *XGetVisualInfo(Display *dpy, long vinfo_mask, XVisualInfo *vinfo_template,
                                   int *nitems_return) __attribute__((weak));
extern void *malloc(size_t size) __attribute__((weak));

// GLES2 functions from libGLESv2.so.2 used for FBO presentation.
extern void glReadPixels(int32_t x, int32_t y, int32_t w, int32_t h, uint32_t fmt, uint32_t type, void *pixels);
extern void glViewport(int32_t x, int32_t y, int32_t w, int32_t h);

enum {
    X11_VIS_RGB24  = 0x21,
    X11_VIS_ARGB32 = 0x22,

    GL_FRAMEBUFFER_               = 0x8D40,
    GL_RENDERBUFFER_              = 0x8D41,
    GL_COLOR_ATTACHMENT0_         = 0x8CE0,
    GL_DEPTH_STENCIL_ATTACHMENT_  = 0x821A,
    GL_RGBA8_                     = 0x8058,
    GL_DEPTH24_STENCIL8_          = 0x88F0,
    GL_RGBA_                      = 0x1908,
    GL_UNSIGNED_BYTE_             = 0x1401,

    // GLX attribute constants
    GLX_USE_GL_          = 1,
    GLX_BUFFER_SIZE_     = 2,
    GLX_LEVEL_           = 3,
    GLX_RGBA_            = 4,
    GLX_DOUBLEBUFFER_    = 5,
    GLX_STEREO_          = 6,
    GLX_AUX_BUFFERS_     = 7,
    GLX_RED_SIZE_        = 8,
    GLX_GREEN_SIZE_      = 9,
    GLX_BLUE_SIZE_       = 10,
    GLX_ALPHA_SIZE_      = 11,
    GLX_DEPTH_SIZE_      = 12,
    GLX_STENCIL_SIZE_    = 13,
    GLX_CONFIG_CAVEAT_   = 0x20,
    GLX_X_VISUAL_TYPE_   = 0x22,
    GLX_TRANSPARENT_TYPE_= 0x23,
    GLX_VISUAL_ID_       = 0x800B,
    GLX_FBCONFIG_ID_     = 0x8013,
    GLX_DRAWABLE_TYPE_   = 0x8010,
    GLX_RENDER_TYPE_     = 0x8011,
    GLX_X_RENDERABLE_    = 0x8012,
    GLX_SAMPLE_BUFFERS_  = 100000,
    GLX_SAMPLES_         = 100001,
    GLX_TRUE_COLOR_      = 0x8002,
    GLX_NONE_            = 0x8000,
    GLX_WINDOW_BIT_      = 0x0001,
    GLX_PIXMAP_BIT_      = 0x0002,
    GLX_PBUFFER_BIT_     = 0x0004,
    GLX_RGBA_BIT_        = 0x0001,

    GLX_VENDOR_          = 1,
    GLX_VERSION_         = 2,
    GLX_EXTENSIONS_      = 3,

    GLX_WIDTH_           = 0x801D,
    GLX_HEIGHT_          = 0x801E,
};

static int glx_streq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == 0 && *b == 0;
}

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

// ── Raw AF_UNIX X11 Client (GetGeometry + BIG-REQUESTS PutImage) ─────────────

static int x11_fd = -1;
static uint32_t x11_root = 1;
static uint32_t x11_gc = 0;

static int x11_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    size_t done = 0;
    while (done < len) {
        long n = sys_write(fd, p + done, len - done);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int x11_read_all(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    size_t done = 0;
    while (done < len) {
        long n = sys_read(fd, p + done, len - done);
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int x11_ensure_conn(void) {
    if (x11_fd >= 0) return 0;
    int fd = sys_socket(1 /* AF_UNIX */, 1 /* SOCK_STREAM */ | 02000000 /* SOCK_CLOEXEC */, 0);
    if (fd < 0) return -1;
    struct {
        uint16_t family;
        char path[108];
    } sa;
    gles_memset(&sa, 0, sizeof(sa));
    sa.family = 1;
    const char *sock_path = "/tmp/.X11-unix/X0";
    gles_memcpy(sa.path, sock_path, gles_strlen(sock_path));
    if (sys_connect(fd, &sa, 2 + gles_strlen(sock_path) + 1) < 0) {
        sys_close(fd);
        return -1;
    }
    uint8_t setup[12] = {'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    if (x11_write_all(fd, setup, 12) < 0) { sys_close(fd); return -1; }
    uint8_t hdr[8];
    if (x11_read_all(fd, hdr, 8) < 0 || hdr[0] != 1) { sys_close(fd); return -1; }
    size_t body_len = (size_t)rd16(hdr + 6) * 4u;
    uint8_t body[512];
    if (body_len > sizeof(body)) body_len = sizeof(body);
    if (x11_read_all(fd, body, body_len) < 0) { sys_close(fd); return -1; }
    uint32_t id_base = rd32(body + 4);
    uint16_t vlen = rd16(body + 16);
    uint8_t nfmts = body[21];
    size_t screen_off = 32u + ((vlen + 3u) & ~3u) + (size_t)nfmts * 8u;
    if (screen_off + 4 <= body_len) x11_root = rd32(body + screen_off);
    x11_gc = id_base + 1u;

    // CreateGC(gc, root, mask=0)
    uint8_t cgc[16] = {0};
    cgc[0] = 55; // CreateGC
    wr16(cgc + 2, 4);
    wr32(cgc + 4, x11_gc);
    wr32(cgc + 8, x11_root);
    if (x11_write_all(fd, cgc, sizeof(cgc)) < 0) { sys_close(fd); return -1; }

    x11_fd = fd;
    return 0;
}

static int x11_get_geometry(uint32_t win, int32_t *out_w, int32_t *out_h) {
    if (x11_ensure_conn() < 0) return -1;
    uint8_t req[8] = {0};
    req[0] = 14; // GetGeometry
    wr16(req + 2, 2);
    wr32(req + 4, win);
    if (x11_write_all(x11_fd, req, 8) < 0) return -1;
    for (;;) {
        uint8_t rep[32];
        if (x11_read_all(x11_fd, rep, 32) < 0) return -1;
        if (rep[0] == 1) { // Reply
            *out_w = (int32_t)rd16(rep + 16);
            *out_h = (int32_t)rd16(rep + 18);
            return 0;
        }
        if (rep[0] == 0) return -1; // Error
    }
}

static int x11_present_gpu_reuse(uint32_t win, int32_t w, int32_t h) {
    if (x11_ensure_conn() < 0) return -1;
    uint8_t req[12] = {0};
    req[0] = 142; // EXT_VMIA_GPU
    req[1] = 1;   // PresentGpu (reuses cached gpu_res on server; 0 ioctls, 0 fd passing)
    wr16(req + 2, 3);
    wr32(req + 4, win);
    wr16(req + 8, (uint16_t)w);
    wr16(req + 10, (uint16_t)h);
    return x11_write_all(x11_fd, req, sizeof(req));
}

static int x11_present_gpu_dmabuf(uint32_t win, int32_t w, int32_t h, int dmabuf_fd) {
    if (dmabuf_fd < 0 || x11_ensure_conn() < 0) return -1;
    uint8_t req[12] = {0};
    req[0] = 142; // EXT_VMIA_GPU
    req[1] = 1;   // PresentGpu
    wr16(req + 2, 3);
    wr32(req + 4, win);
    wr16(req + 8, (uint16_t)w);
    wr16(req + 10, (uint16_t)h);

    struct { void *iov_base; size_t iov_len; } iov = {req, sizeof(req)};
    union {
        uint8_t buf[32];
        struct { size_t cmsg_len; int cmsg_level; int cmsg_type; int fd; } cmsg;
    } ctrl;
    gles_memset(&ctrl, 0, sizeof(ctrl));
    ctrl.cmsg.cmsg_len = 20; // sizeof(size_t) + 2*sizeof(int) + sizeof(int) on LP64
    ctrl.cmsg.cmsg_level = 1; // SOL_SOCKET
    ctrl.cmsg.cmsg_type = 1;  // SCM_RIGHTS
    ctrl.cmsg.fd = dmabuf_fd;

    struct {
        void *msg_name;
        uint32_t msg_namelen;
        uint32_t _pad0;
        void *msg_iov;
        size_t msg_iovlen;
        void *msg_control;
        size_t msg_controllen;
        int msg_flags;
        int _pad1;
    } hdr;
    gles_memset(&hdr, 0, sizeof(hdr));
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    hdr.msg_control = ctrl.buf;
    hdr.msg_controllen = 24; // CMSG_SPACE(sizeof(int)) on LP64
    long n = sys_sendmsg(x11_fd, &hdr, 0);
    return n == (long)sizeof(req) ? 0 : -1;
}

static void x11_put_image_bgra(uint32_t win, int32_t w, int32_t h, const uint32_t *bgra) {
    if (x11_ensure_conn() < 0 || w <= 0 || h <= 0) return;
    // BIG-REQUESTS PutImage (op=72): 28-byte header (4 bytes extra for 32-bit length) + w*h*4 pixels
    uint32_t pix_bytes = (uint32_t)w * (uint32_t)h * 4u;
    uint32_t total_words = (28u + pix_bytes) / 4u;
    uint8_t hdr[28];
    gles_memset(hdr, 0, sizeof(hdr));
    hdr[0] = 72; // PutImage
    hdr[1] = 2;  // ZPixmap
    wr16(hdr + 2, 0); // BIG-REQUESTS marker
    wr32(hdr + 4, total_words);
    wr32(hdr + 8, win);
    wr32(hdr + 12, x11_gc);
    wr16(hdr + 16, (uint16_t)w);
    wr16(hdr + 18, (uint16_t)h);
    wr16(hdr + 20, 0);
    wr16(hdr + 22, 0);
    hdr[24] = 0;  // left_pad
    hdr[25] = 24; // depth
    if (x11_write_all(x11_fd, hdr, sizeof(hdr)) < 0) return;
    (void)x11_write_all(x11_fd, bgra, pix_bytes);
}

// ── Per-Drawable FBO State ───────────────────────────────────────────────────

typedef struct {
    int used;
    uint32_t win;
    int32_t w, h;
    uint32_t fbo;
    uint32_t rb_color;
    uint32_t rb_depth;
    int gpu_exported;
    uint32_t swap_count;
} GlxSurface;

enum { GLX_MAX_SURFACES = 16 };
static GlxSurface glx_surfaces[GLX_MAX_SURFACES];

static Display *cur_dpy = NULL;
static GLXContext cur_ctx = NULL;
static GLXDrawable cur_draw = 0;
static GLXDrawable cur_read = 0;

static uint32_t *swap_buf = NULL;
static size_t swap_buf_bytes = 0;

static GlxSurface *get_surface(uint32_t win) {
    if (!win) return NULL;
    for (int i = 0; i < GLX_MAX_SURFACES; ++i)
        if (glx_surfaces[i].used && glx_surfaces[i].win == win) return &glx_surfaces[i];
    for (int i = 0; i < GLX_MAX_SURFACES; ++i) {
        if (!glx_surfaces[i].used) {
            gles_memset(&glx_surfaces[i], 0, sizeof(glx_surfaces[i]));
            glx_surfaces[i].used = 1;
            glx_surfaces[i].win = win;
            return &glx_surfaces[i];
        }
    }
    return NULL;
}

static int in_fbo_resize = 0;

static void resize_surface_fbo(GlxSurface *s, int32_t w, int32_t h) {
    if (!s || w <= 0 || h <= 0) return;
    if (s->fbo && s->w == w && s->h == h) return;
    in_fbo_resize = 1;
    if (!s->fbo) {
        glGenFramebuffers(1, &s->fbo);
        glGenRenderbuffers(1, &s->rb_color);
        glGenRenderbuffers(1, &s->rb_depth);
    }
    s->w = w;
    s->h = h;
    s->gpu_exported = 0;
    glBindRenderbuffer(GL_RENDERBUFFER_, s->rb_color);
    glRenderbufferStorage(GL_RENDERBUFFER_, GL_RGBA8_, w, h);
    glBindRenderbuffer(GL_RENDERBUFFER_, s->rb_depth);
    glRenderbufferStorage(GL_RENDERBUFFER_, GL_DEPTH24_STENCIL8_, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER_, s->fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER_, GL_COLOR_ATTACHMENT0_, GL_RENDERBUFFER_, s->rb_color);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER_, GL_DEPTH_STENCIL_ATTACHMENT_, GL_RENDERBUFFER_, s->rb_depth);
    in_fbo_resize = 0;
}

static void glx_on_viewport(int32_t w, int32_t h) {
    if (in_fbo_resize || !cur_ctx || !cur_draw || w <= 1 || h <= 1) return;
    GlxSurface *s = get_surface((uint32_t)cur_draw);
    if (s && s->fbo && (s->w != w || s->h != h)) resize_surface_fbo(s, w, h);
}

static void ensure_surface_fbo(GlxSurface *s, int check_geom) {
    int32_t w = s->w > 0 ? s->w : 640, h = s->h > 0 ? s->h : 480;
    if (check_geom || !s->fbo) {
        int32_t gw = 0, gh = 0;
        if (x11_get_geometry(s->win, &gw, &gh) == 0 && gw > 0 && gh > 0) {
            w = gw;
            h = gh;
        }
    }
    if (s->fbo && s->w == w && s->h == h) return;
    resize_surface_fbo(s, w, h);
    glViewport(0, 0, w, h);
}

static uint32_t *ensure_swap_buf(size_t bytes) {
    if (swap_buf && swap_buf_bytes >= bytes) return swap_buf;
    if (swap_buf) sys_munmap(swap_buf, swap_buf_bytes);
    size_t alloc = (bytes + 4095u) & ~(size_t)4095u;
    swap_buf = sys_mmap(NULL, alloc, GLES_PROT_READ | GLES_PROT_WRITE,
                        GLES_MAP_PRIVATE | GLES_MAP_ANONYMOUS, -1, 0);
    swap_buf_bytes = swap_buf ? alloc : 0;
    return swap_buf;
}

// ── GLX 1.4 Public API ───────────────────────────────────────────────────────

static const char kGlxExtensions[] =
    "GLX_ARB_create_context GLX_ARB_create_context_profile "
    "GLX_ARB_get_proc_address GLX_EXT_swap_control GLX_SGI_swap_control";

GLX_EXPORT Bool glXQueryExtension(Display *dpy, int *errorBase, int *eventBase) {
    (void)dpy;
    if (errorBase) *errorBase = 150;
    if (eventBase) *eventBase = 90;
    return 1;
}

GLX_EXPORT Bool glXQueryVersion(Display *dpy, int *major, int *minor) {
    (void)dpy;
    if (major) *major = 1;
    if (minor) *minor = 4;
    return 1;
}

GLX_EXPORT const char *glXQueryExtensionsString(Display *dpy, int screen) {
    (void)dpy; (void)screen;
    return kGlxExtensions;
}

GLX_EXPORT const char *glXGetClientString(Display *dpy, int name) {
    (void)dpy;
    if (name == GLX_VENDOR_) return "VMIA";
    if (name == GLX_VERSION_) return "1.4";
    if (name == GLX_EXTENSIONS_) return kGlxExtensions;
    return "";
}

GLX_EXPORT const char *glXQueryServerString(Display *dpy, int screen, int name) {
    (void)screen;
    return glXGetClientString(dpy, name);
}

static XVisualInfo *lookup_visual(Display *dpy, unsigned long vis_id) {
    if (XGetVisualInfo && dpy) {
        XVisualInfo tmpl;
        gles_memset(&tmpl, 0, sizeof(tmpl));
        tmpl.visualid = vis_id;
        int n = 0;
        XVisualInfo *vi = XGetVisualInfo(dpy, 1 /* VisualIDMask */, &tmpl, &n);
        if (vi && n > 0) return vi;
    }
    if (malloc) {
        XVisualInfo *vi = malloc(sizeof(XVisualInfo));
        if (vi) {
            gles_memset(vi, 0, sizeof(*vi));
            vi->visualid = vis_id;
            vi->depth = vis_id == X11_VIS_ARGB32 ? 32 : 24;
            vi->c_class = 4; // TrueColor
            vi->red_mask = 0x00ff0000ul;
            vi->green_mask = 0x0000ff00ul;
            vi->blue_mask = 0x000000fful;
            vi->colormap_size = 256;
            vi->bits_per_rgb = 8;
        }
        return vi;
    }
    return NULL;
}

GLX_EXPORT XVisualInfo *glXChooseVisual(Display *dpy, int screen, int *attribList) {
    (void)screen;
    int want_alpha = 0;
    if (attribList) {
        for (int i = 0; attribList[i] != 0; ++i) {
            if (attribList[i] == GLX_ALPHA_SIZE_ && attribList[i + 1] > 0) want_alpha = 1;
            if (attribList[i] == GLX_RED_SIZE_ || attribList[i] == GLX_GREEN_SIZE_ ||
                attribList[i] == GLX_BLUE_SIZE_ || attribList[i] == GLX_ALPHA_SIZE_ ||
                attribList[i] == GLX_DEPTH_SIZE_ || attribList[i] == GLX_STENCIL_SIZE_ ||
                attribList[i] == GLX_BUFFER_SIZE_ || attribList[i] == GLX_LEVEL_ ||
                attribList[i] == GLX_SAMPLE_BUFFERS_ || attribList[i] == GLX_SAMPLES_) {
                i++;
            }
        }
    }
    return lookup_visual(dpy, want_alpha ? X11_VIS_ARGB32 : X11_VIS_RGB24);
}

GLX_EXPORT GLXFBConfig *glXChooseFBConfig(Display *dpy, int screen, const int *attrib_list, int *nelements) {
    (void)dpy; (void)screen;
    int want_alpha = 0;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != 0; i += 2) {
            if (attrib_list[i] == GLX_ALPHA_SIZE_ && attrib_list[i + 1] > 0) want_alpha = 1;
        }
    }
    if (!malloc) {
        if (nelements) *nelements = 0;
        return NULL;
    }
    GLXFBConfig *cfgs = malloc(2 * sizeof(GLXFBConfig));
    if (!cfgs) {
        if (nelements) *nelements = 0;
        return NULL;
    }
    cfgs[0] = (GLXFBConfig)(uintptr_t)(want_alpha ? X11_VIS_ARGB32 : X11_VIS_RGB24);
    cfgs[1] = (GLXFBConfig)(uintptr_t)(want_alpha ? X11_VIS_RGB24 : X11_VIS_ARGB32);
    if (nelements) *nelements = 2;
    return cfgs;
}

GLX_EXPORT GLXFBConfig *glXGetFBConfigs(Display *dpy, int screen, int *nelements) {
    return glXChooseFBConfig(dpy, screen, NULL, nelements);
}

GLX_EXPORT XVisualInfo *glXGetVisualFromFBConfig(Display *dpy, GLXFBConfig config) {
    unsigned long vid = (unsigned long)(uintptr_t)config;
    if (vid != X11_VIS_RGB24 && vid != X11_VIS_ARGB32) vid = X11_VIS_RGB24;
    return lookup_visual(dpy, vid);
}

GLX_EXPORT int glXGetFBConfigAttrib(Display *dpy, GLXFBConfig config, int attribute, int *value) {
    (void)dpy;
    if (!value) return 1;
    unsigned long vid = (unsigned long)(uintptr_t)config;
    int is_argb = (vid == X11_VIS_ARGB32);
    switch (attribute) {
    case GLX_USE_GL_:
    case GLX_RGBA_:
    case GLX_DOUBLEBUFFER_:
    case GLX_X_RENDERABLE_:      *value = 1; break;
    case GLX_BUFFER_SIZE_:       *value = is_argb ? 32 : 24; break;
    case GLX_RED_SIZE_:
    case GLX_GREEN_SIZE_:
    case GLX_BLUE_SIZE_:         *value = 8; break;
    case GLX_ALPHA_SIZE_:        *value = is_argb ? 8 : 0; break;
    case GLX_DEPTH_SIZE_:        *value = 24; break;
    case GLX_STENCIL_SIZE_:      *value = 8; break;
    case GLX_VISUAL_ID_:         *value = is_argb ? X11_VIS_ARGB32 : X11_VIS_RGB24; break;
    case GLX_FBCONFIG_ID_:       *value = is_argb ? 2 : 1; break;
    case GLX_DRAWABLE_TYPE_:     *value = GLX_WINDOW_BIT_ | GLX_PIXMAP_BIT_ | GLX_PBUFFER_BIT_; break;
    case GLX_RENDER_TYPE_:       *value = GLX_RGBA_BIT_; break;
    case GLX_X_VISUAL_TYPE_:     *value = GLX_TRUE_COLOR_; break;
    case GLX_CONFIG_CAVEAT_:
    case GLX_TRANSPARENT_TYPE_:  *value = GLX_NONE_; break;
    default:                     *value = 0; break;
    }
    return 0;
}

GLX_EXPORT int glXGetConfig(Display *dpy, XVisualInfo *vis, int attrib, int *value) {
    GLXFBConfig cfg = (GLXFBConfig)(uintptr_t)(vis ? vis->visualid : X11_VIS_RGB24);
    return glXGetFBConfigAttrib(dpy, cfg, attrib, value);
}

GLX_EXPORT GLXContext glXCreateContext(Display *dpy, XVisualInfo *vis, GLXContext shareList, Bool direct) {
    (void)dpy; (void)vis; (void)shareList; (void)direct;
    return (GLXContext)vmia_gles_ctx_create();
}

GLX_EXPORT GLXContext glXCreateNewContext(Display *dpy, GLXFBConfig config, int render_type,
                                          GLXContext share_list, Bool direct) {
    (void)dpy; (void)config; (void)render_type; (void)share_list; (void)direct;
    return (GLXContext)vmia_gles_ctx_create();
}

GLX_EXPORT GLXContext glXCreateContextAttribsARB(Display *dpy, GLXFBConfig config, GLXContext share_context,
                                                 Bool direct, const int *attrib_list) {
    (void)dpy; (void)config; (void)share_context; (void)direct; (void)attrib_list;
    return (GLXContext)vmia_gles_ctx_create();
}

GLX_EXPORT void glXDestroyContext(Display *dpy, GLXContext ctx) {
    (void)dpy;
    if (ctx == cur_ctx) {
        vmia_gles_ctx_make_current(NULL);
        cur_ctx = NULL;
        cur_draw = 0;
        cur_read = 0;
    }
    vmia_gles_ctx_destroy((VmiaGlesCtx *)ctx);
}

GLX_EXPORT Bool glXMakeContextCurrent(Display *dpy, GLXDrawable draw, GLXDrawable read, GLXContext ctx) {
    if (!vmia_gles_ctx_make_current((VmiaGlesCtx *)ctx)) return 0;
    cur_dpy = dpy;
    cur_ctx = ctx;
    cur_draw = draw;
    cur_read = read;
    if (ctx && draw) {
        vmia_gles_set_viewport_hook(glx_on_viewport);
        GlxSurface *s = get_surface((uint32_t)draw);
        if (s) {
            ensure_surface_fbo(s, 1);
            vmia_gles_set_default_fbo(s->fbo);
        }
    } else if (ctx) {
        vmia_gles_set_default_fbo(0);
    }
    return 1;
}

GLX_EXPORT Bool glXMakeCurrent(Display *dpy, GLXDrawable drawable, GLXContext ctx) {
    return glXMakeContextCurrent(dpy, drawable, drawable, ctx);
}

GLX_EXPORT void glXSwapBuffers(Display *dpy, GLXDrawable drawable) {
    (void)dpy;
    if (!cur_ctx || !drawable) return;
    GlxSurface *s = get_surface((uint32_t)drawable);
    if (!s) return;
    if (!s->fbo) ensure_surface_fbo(s, 1);
    vmia_gles_set_default_fbo(s->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER_, s->fbo);
    glFinish();
    // Zero-copy GPU-to-GPU presentation path via VMIA dmabuf resource (WebGPU/WebGL2/Metal).
    // Export the dmabuf resource ONCE per FBO size to avoid per-frame virtgpu blob leaks.
    int presented = 0;
    if (s->gpu_exported) {
        if (x11_present_gpu_reuse(s->win, s->w, s->h) == 0) presented = 1;
        else s->gpu_exported = 0;
    } else {
        int dmabuf_fd = vmia_gles_export_rb_dmabuf(s->rb_color, s->w, s->h);
        if (dmabuf_fd >= 0) {
            int ok = x11_present_gpu_dmabuf(s->win, s->w, s->h, dmabuf_fd);
            sys_close(dmabuf_fd);
            if (ok == 0) {
                s->gpu_exported = 1;
                presented = 1;
            }
        }
    }
    if (presented) return;
    // Software fallback: glReadPixels + BGRA flip + X11 PutImage.
    size_t nbytes = (size_t)s->w * (size_t)s->h * 4u;
    uint32_t *buf = ensure_swap_buf(nbytes * 2u);
    if (!buf) return;
    uint32_t *src = buf;
    uint32_t *dst = buf + (size_t)s->w * (size_t)s->h;
    glReadPixels(0, 0, s->w, s->h, GL_RGBA_, GL_UNSIGNED_BYTE_, src);
    // Flip Y (OpenGL bottom-left -> X11 top-left) and convert RGBA -> BGRA (opaque 0xFF)
    for (int32_t y = 0; y < s->h; ++y) {
        const uint32_t *srow = src + (size_t)(s->h - 1 - y) * (size_t)s->w;
        uint32_t *drow = dst + (size_t)y * (size_t)s->w;
        for (int32_t x = 0; x < s->w; ++x) {
            uint32_t px = srow[x];
            uint32_t r = px & 0xffu;
            uint32_t g = (px >> 8) & 0xffu;
            uint32_t b = (px >> 16) & 0xffu;
            drow[x] = 0xff000000u | (r << 16) | (g << 8) | b;
        }
    }
    x11_put_image_bgra(s->win, s->w, s->h, dst);
}

GLX_EXPORT int glXQueryContext(Display *dpy, GLXContext ctx, int attribute, int *value) {
    (void)dpy; (void)ctx;
    if (!value) return 1;
    if (attribute == GLX_FBCONFIG_ID_) *value = 1;
    else if (attribute == GLX_RENDER_TYPE_) *value = GLX_RGBA_BIT_;
    else *value = 0;
    return 0;
}
GLX_EXPORT void glXCopyContext(Display *dpy, GLXContext src, GLXContext dst, unsigned long mask) {
    (void)dpy; (void)src; (void)dst; (void)mask;
}
GLX_EXPORT void glXUseXFont(XID font, int first, int count, int listBase) {
    (void)font; (void)first; (void)count; (void)listBase;
}
GLX_EXPORT void glXSelectEvent(Display *dpy, GLXDrawable draw, unsigned long mask) {
    (void)dpy; (void)draw; (void)mask;
}
GLX_EXPORT void glXGetSelectedEvent(Display *dpy, GLXDrawable draw, unsigned long *mask) {
    (void)dpy; (void)draw;
    if (mask) *mask = 0;
}
GLX_EXPORT GLXContext glXGetCurrentContext(void) { return cur_ctx; }
GLX_EXPORT GLXDrawable glXGetCurrentDrawable(void) { return cur_draw; }
GLX_EXPORT GLXDrawable glXGetCurrentReadDrawable(void) { return cur_read; }
GLX_EXPORT Display *glXGetCurrentDisplay(void) { return cur_dpy; }
GLX_EXPORT Bool glXIsDirect(Display *dpy, GLXContext ctx) { (void)dpy; (void)ctx; return 1; }
GLX_EXPORT void glXWaitGL(void) { glFinish(); }
GLX_EXPORT void glXWaitX(void) {}
GLX_EXPORT void glXSwapIntervalEXT(Display *dpy, GLXDrawable draw, int interval) { (void)dpy; (void)draw; (void)interval; }
GLX_EXPORT int glXSwapIntervalMESA(unsigned int interval) { (void)interval; return 0; }
GLX_EXPORT int glXSwapIntervalSGI(int interval) { (void)interval; return 0; }
GLX_EXPORT GLXWindow glXCreateWindow(Display *dpy, GLXFBConfig config, Window win, const int *attrib_list) {
    (void)dpy; (void)config; (void)attrib_list; return win;
}
GLX_EXPORT void glXDestroyWindow(Display *dpy, GLXWindow win) { (void)dpy; (void)win; }
GLX_EXPORT GLXPbuffer glXCreatePbuffer(Display *dpy, GLXFBConfig config, const int *attrib_list) {
    (void)dpy; (void)config; (void)attrib_list; return 0;
}
GLX_EXPORT void glXDestroyPbuffer(Display *dpy, GLXPbuffer pbuf) { (void)dpy; (void)pbuf; }
GLX_EXPORT GLXPixmap glXCreatePixmap(Display *dpy, GLXFBConfig config, XID pixmap, const int *attrib_list) {
    (void)dpy; (void)config; (void)attrib_list; return pixmap;
}
GLX_EXPORT void glXDestroyPixmap(Display *dpy, GLXPixmap pixmap) { (void)dpy; (void)pixmap; }
GLX_EXPORT void glXQueryDrawable(Display *dpy, GLXDrawable draw, int attribute, unsigned int *value) {
    (void)dpy;
    if (!value) return;
    int32_t w = 640, h = 480;
    (void)x11_get_geometry((uint32_t)draw, &w, &h);
    if (attribute == GLX_WIDTH_) *value = (unsigned int)w;
    else if (attribute == GLX_HEIGHT_) *value = (unsigned int)h;
    else *value = 0;
}

// ── Desktop OpenGL Compatibility Shims ───────────────────────────────────────

GLX_EXPORT void glDepthRange(double n, double f) { (void)n; (void)f; }
GLX_EXPORT void glPolygonMode(uint32_t face, uint32_t mode) { (void)face; (void)mode; }
GLX_EXPORT void glShadeModel(uint32_t mode) { (void)mode; }
GLX_EXPORT void glLightfv(uint32_t light, uint32_t pname, const float *params) { (void)light; (void)pname; (void)params; }
GLX_EXPORT void glColorMaterial(uint32_t face, uint32_t mode) { (void)face; (void)mode; }
GLX_EXPORT void glLineStipple(int32_t factor, uint16_t pattern) { (void)factor; (void)pattern; }
GLX_EXPORT void glPushAttrib(uint32_t mask) { (void)mask; }
GLX_EXPORT void glPopAttrib(void) {}
GLX_EXPORT void glIndexi(int32_t c) { (void)c; }
GLX_EXPORT void glTexEnvi(uint32_t target, uint32_t pname, int32_t param) { (void)target; (void)pname; (void)param; }
GLX_EXPORT void glMatrixMode(uint32_t mode) { (void)mode; }
GLX_EXPORT void glLoadIdentity(void) {}
GLX_EXPORT void glPushMatrix(void) {}
GLX_EXPORT void glPopMatrix(void) {}
GLX_EXPORT void glMultMatrixf(const float *m) { (void)m; }
GLX_EXPORT void glOrtho(double l, double r, double b, double t, double n, double f) {
    (void)l; (void)r; (void)b; (void)t; (void)n; (void)f;
}
GLX_EXPORT void glFrustum(double l, double r, double b, double t, double n, double f) {
    (void)l; (void)r; (void)b; (void)t; (void)n; (void)f;
}
GLX_EXPORT void glTranslatef(float x, float y, float z) { (void)x; (void)y; (void)z; }
GLX_EXPORT void glTranslated(double x, double y, double z) { (void)x; (void)y; (void)z; }
GLX_EXPORT void glRotatef(float a, float x, float y, float z) { (void)a; (void)x; (void)y; (void)z; }
GLX_EXPORT void glRotated(double a, double x, double y, double z) { (void)a; (void)x; (void)y; (void)z; }
GLX_EXPORT void glEnableClientState(uint32_t arr) { (void)arr; }
GLX_EXPORT void glDisableClientState(uint32_t arr) { (void)arr; }
GLX_EXPORT void glVertexPointer(int32_t size, uint32_t type, int32_t stride, const void *ptr) {
    (void)size; (void)type; (void)stride; (void)ptr;
}
GLX_EXPORT void glBegin(uint32_t mode) { (void)mode; }
GLX_EXPORT void glEnd(void) {}
GLX_EXPORT void glVertex2f(float x, float y) { (void)x; (void)y; }
GLX_EXPORT void glVertex3f(float x, float y, float z) { (void)x; (void)y; (void)z; }
GLX_EXPORT void glVertex3fv(const float *v) { (void)v; }
GLX_EXPORT void glColor3f(float r, float g, float b) { (void)r; (void)g; (void)b; }
GLX_EXPORT void glColor3fv(const float *v) { (void)v; }
GLX_EXPORT void glColor4f(float r, float g, float b, float a) { (void)r; (void)g; (void)b; (void)a; }
GLX_EXPORT void glColor4fv(const float *v) { (void)v; }
GLX_EXPORT void glNormal3f(float x, float y, float z) { (void)x; (void)y; (void)z; }
GLX_EXPORT void glTexCoord2f(float s, float t) { (void)s; (void)t; }
GLX_EXPORT void glGetTexImage(uint32_t target, int32_t level, uint32_t fmt, uint32_t type, void *pixels) {
    (void)target; (void)level; (void)fmt; (void)type; (void)pixels;
}

GLX_EXPORT __GLXextFuncPtr glXGetProcAddress(const uint8_t *procName) {
    const char *name = (const char *)procName;
    if (!name) return NULL;
    static const struct { const char *name; void *fn; } kGlxProcs[] = {
        {"glXQueryExtension", (void *)glXQueryExtension},
        {"glXQueryVersion", (void *)glXQueryVersion},
        {"glXQueryExtensionsString", (void *)glXQueryExtensionsString},
        {"glXGetClientString", (void *)glXGetClientString},
        {"glXQueryServerString", (void *)glXQueryServerString},
        {"glXChooseVisual", (void *)glXChooseVisual},
        {"glXChooseFBConfig", (void *)glXChooseFBConfig},
        {"glXGetFBConfigs", (void *)glXGetFBConfigs},
        {"glXGetVisualFromFBConfig", (void *)glXGetVisualFromFBConfig},
        {"glXGetFBConfigAttrib", (void *)glXGetFBConfigAttrib},
        {"glXGetConfig", (void *)glXGetConfig},
        {"glXCreateContext", (void *)glXCreateContext},
        {"glXCreateNewContext", (void *)glXCreateNewContext},
        {"glXCreateContextAttribsARB", (void *)glXCreateContextAttribsARB},
        {"glXDestroyContext", (void *)glXDestroyContext},
        {"glXMakeCurrent", (void *)glXMakeCurrent},
        {"glXMakeContextCurrent", (void *)glXMakeContextCurrent},
        {"glXSwapBuffers", (void *)glXSwapBuffers},
        {"glXGetCurrentContext", (void *)glXGetCurrentContext},
        {"glXGetCurrentDrawable", (void *)glXGetCurrentDrawable},
        {"glXGetCurrentReadDrawable", (void *)glXGetCurrentReadDrawable},
        {"glXGetCurrentDisplay", (void *)glXGetCurrentDisplay},
        {"glXIsDirect", (void *)glXIsDirect},
        {"glXWaitGL", (void *)glXWaitGL},
        {"glXWaitX", (void *)glXWaitX},
        {"glXSwapIntervalEXT", (void *)glXSwapIntervalEXT},
        {"glXSwapIntervalMESA", (void *)glXSwapIntervalMESA},
        {"glXSwapIntervalSGI", (void *)glXSwapIntervalSGI},
        {"glXCreateWindow", (void *)glXCreateWindow},
        {"glXDestroyWindow", (void *)glXDestroyWindow},
        {"glXCreatePbuffer", (void *)glXCreatePbuffer},
        {"glXDestroyPbuffer", (void *)glXDestroyPbuffer},
        {"glXCreatePixmap", (void *)glXCreatePixmap},
        {"glXDestroyPixmap", (void *)glXDestroyPixmap},
        {"glXQueryContext", (void *)glXQueryContext},
        {"glXQueryDrawable", (void *)glXQueryDrawable},
        {"glXGetProcAddress", (void *)glXGetProcAddress},
        {"glXGetProcAddressARB", (void *)glXGetProcAddress},
        {"glDepthRange", (void *)glDepthRange},
        {"glPolygonMode", (void *)glPolygonMode},
    };
    for (size_t i = 0; i < sizeof(kGlxProcs) / sizeof(kGlxProcs[0]); ++i) {
        if (glx_streq(name, kGlxProcs[i].name)) return (__GLXextFuncPtr)kGlxProcs[i].fn;
    }
    void *p = vmia_gles_lookup_proc(name);
    if (!p) {
        // Try stripping trailing ARB/EXT suffix so legacy GLEW extension entry points resolve to core GLES3.
        size_t nl = gles_strlen(name);
        if (nl > 3 && nl < 120 &&
            ((name[nl - 3] == 'A' && name[nl - 2] == 'R' && name[nl - 1] == 'B') ||
             (name[nl - 3] == 'E' && name[nl - 2] == 'X' && name[nl - 1] == 'T'))) {
            char tmp[128];
            gles_memcpy(tmp, name, nl - 3);
            tmp[nl - 3] = '\0';
            p = vmia_gles_lookup_proc(tmp);
        }
    }
    return (__GLXextFuncPtr)p;
}

GLX_EXPORT __GLXextFuncPtr glXGetProcAddressARB(const uint8_t *procName) {
    return glXGetProcAddress(procName);
}
