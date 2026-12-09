/*
 * Alpine Wayland + GLES 3.0 zero-copy dmabuf window demo.
 *
 * Uses raw Wayland wire protocol over $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY
 * (zero libwayland-client dependency) and renders a 3D triangle with
 * standard EGL + GLES 3.0, exporting the renderbuffer as a dma-buf fd
 * through zwp_linux_dmabuf_v1 so the browser WebGPU compositor samples
 * the GPUTexture directly with zero CPU readback.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface, *EGLNativeDisplayType;
typedef int32_t EGLint;
typedef unsigned EGLBoolean, EGLenum;
typedef unsigned GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef unsigned char GLubyte, GLboolean;
typedef char GLchar;

#define EGL_DEFAULT_DISPLAY       ((EGLNativeDisplayType)0)
#define EGL_NO_DISPLAY            ((EGLDisplay)0)
#define EGL_NO_CONTEXT            ((EGLContext)0)
#define EGL_OPENGL_ES_API         0x30A0u
#define EGL_SURFACE_TYPE          0x3033
#define EGL_PBUFFER_BIT           0x0001
#define EGL_RENDERABLE_TYPE       0x3040
#define EGL_OPENGL_ES3_BIT        0x0040
#define EGL_RED_SIZE              0x3024
#define EGL_GREEN_SIZE            0x3023
#define EGL_BLUE_SIZE             0x3022
#define EGL_ALPHA_SIZE            0x3021
#define EGL_WIDTH                 0x3057
#define EGL_HEIGHT                0x3056
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_NONE                  0x3038

#define GL_FALSE                  0
#define GL_FLOAT                  0x1406u
#define GL_TRIANGLES              0x0004u
#define GL_COLOR_BUFFER_BIT       0x00004000u
#define GL_ARRAY_BUFFER           0x8892u
#define GL_STATIC_DRAW            0x88E4u
#define GL_FRAGMENT_SHADER        0x8B30u
#define GL_VERTEX_SHADER          0x8B31u
#define GL_COMPILE_STATUS         0x8B81u
#define GL_RENDERER               0x1F01u
#define GL_VERSION                0x1F02u
#define GL_RGBA8                  0x8058u
#define GL_RENDERBUFFER           0x8D41u
#define GL_FRAMEBUFFER            0x8D40u
#define GL_COLOR_ATTACHMENT0      0x8CE0u
#define GL_FRAMEBUFFER_COMPLETE   0x8CD5u

EGLDisplay eglGetDisplay(EGLNativeDisplayType native_display);
EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor);
EGLBoolean eglBindAPI(EGLenum api);
EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list, EGLConfig *configs, EGLint config_size, EGLint *num_config);
EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share, const EGLint *attrib_list);
EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list);
EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx);

const GLubyte *glGetString(GLenum name);
void glGenRenderbuffers(GLsizei n, GLuint *rbs);
void glBindRenderbuffer(GLenum target, GLuint rb);
void glRenderbufferStorage(GLenum target, GLenum format, GLsizei w, GLsizei h);
void glGenFramebuffers(GLsizei n, GLuint *fbs);
void glBindFramebuffer(GLenum target, GLuint fb);
void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint rb);
GLenum glCheckFramebufferStatus(GLenum target);
GLuint glCreateShader(GLenum type);
void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length);
void glCompileShader(GLuint shader);
void glGetShaderiv(GLuint shader, GLenum pname, GLint *params);
void glGetShaderInfoLog(GLuint shader, GLsizei maxLen, GLsizei *length, GLchar *log);
GLuint glCreateProgram(void);
void glAttachShader(GLuint prog, GLuint shader);
void glLinkProgram(GLuint prog);
void glUseProgram(GLuint prog);
void glGenVertexArrays(GLsizei n, GLuint *vaos);
void glBindVertexArray(GLuint vao);
void glGenBuffers(GLsizei n, GLuint *bufs);
void glBindBuffer(GLenum target, GLuint buf);
void glBufferData(GLenum target, ptrdiff_t size, const void *data, GLenum usage);
void glEnableVertexAttribArray(GLuint idx);
void glVertexAttribPointer(GLuint idx, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr);
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h);
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glClear(GLbitfield mask);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glFinish(void);

/* Exported by vmia's libGLESv2.so.2: exports a renderbuffer as a virtio-gpu prime dma-buf fd. */
extern int vmia_gles_export_rb_dmabuf(uint32_t rb_id, int32_t width, int32_t height);

enum {
    WIN_W = 480,
    WIN_H = 360,
    DRM_FORMAT_ABGR8888 = 0x34324241u,
};

/* Wayland wire message builder */
typedef struct {
    uint8_t data[1024];
    size_t len;
} WlBuf;

static void wl_begin(WlBuf *b, uint32_t obj, uint16_t op) {
    b->len = 8;
    memcpy(b->data, &obj, 4);
    uint32_t w1 = op;
    memcpy(b->data + 4, &w1, 4);
}

static void wl_u32(WlBuf *b, uint32_t v) {
    memcpy(b->data + b->len, &v, 4);
    b->len += 4;
}

static void wl_i32(WlBuf *b, int32_t v) {
    memcpy(b->data + b->len, &v, 4);
    b->len += 4;
}

static void wl_str(WlBuf *b, const char *s) {
    uint32_t slen = (uint32_t)strlen(s) + 1;
    uint32_t padded = (slen + 3u) & ~3u;
    wl_u32(b, slen);
    memset(b->data + b->len, 0, padded);
    memcpy(b->data + b->len, s, slen);
    b->len += padded;
}

static int wl_send(int fd, WlBuf *b, int attach_fd) {
    uint32_t w1;
    memcpy(&w1, b->data + 4, 4);
    w1 = (w1 & 0xffffu) | ((uint32_t)b->len << 16);
    memcpy(b->data + 4, &w1, 4);

    struct iovec iov = {.iov_base = b->data, .iov_len = b->len};
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    if (attach_fd >= 0) {
        memset(cbuf, 0, sizeof(cbuf));
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &attach_fd, sizeof(int));
    }
    return sendmsg(fd, &msg, 0) == (ssize_t)b->len ? 0 : -1;
}

static int connect_wayland(void) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    const char *disp = getenv("WAYLAND_DISPLAY");
    if (!dir) dir = "/tmp";
    if (!disp) disp = "wayland-0";

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (disp[0] == '/')
        snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", disp);
    else
        snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s", dir, disp);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[256];
        glGetShaderInfoLog(s, sizeof(log), NULL, log);
        fprintf(stderr, "shader compile failed: %s\n", log);
        exit(1);
    }
    return s;
}

static int render_gles_dmabuf(int w, int h) {
    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor)) {
        fprintf(stderr, "eglInitialize failed\n");
        return -1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!eglChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg) || ncfg < 1) {
        fprintf(stderr, "eglChooseConfig failed\n");
        return -1;
    }
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    const EGLint pb_attr[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface surf = eglCreatePbufferSurface(dpy, cfg, pb_attr);
    if (!ctx || !surf || !eglMakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "eglMakeCurrent failed\n");
        return -1;
    }

    fprintf(stderr, "gl_wayland_demo: %s, %s\n",
            (const char *)glGetString(GL_RENDERER),
            (const char *)glGetString(GL_VERSION));

    GLuint rb = 0, fb = 0;
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);

    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "framebuffer incomplete\n");
        return -1;
    }

    static const char *vs_src =
        "#version 300 es\n"
        "layout(location=0) in vec2 pos;\n"
        "layout(location=1) in vec3 col;\n"
        "out vec3 v_col;\n"
        "void main() {\n"
        "  v_col = col;\n"
        "  gl_Position = vec4(pos, 0.0, 1.0);\n"
        "}\n";
    static const char *fs_src =
        "#version 300 es\n"
        "precision mediump float;\n"
        "in vec3 v_col;\n"
        "out vec4 fragColor;\n"
        "void main() {\n"
        "  fragColor = vec4(v_col, 1.0);\n"
        "}\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glUseProgram(prog);

    /* A vibrant RGB triangle centered in the window */
    static const float verts[] = {
         0.0f,  0.72f,   1.0f, 0.15f, 0.25f,
        -0.75f, -0.65f,  0.15f, 0.95f, 0.35f,
         0.75f, -0.65f,  0.20f, 0.55f, 1.0f,
    };
    GLuint vao = 0, vbo = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)(2 * sizeof(float)));

    glViewport(0, 0, w, h);
    glClearColor(0.08f, 0.14f, 0.28f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    int dmabuf_fd = vmia_gles_export_rb_dmabuf(rb, w, h);
    fprintf(stderr, "gl_wayland_demo: exported rb=%u as dmabuf fd=%d\n", rb, dmabuf_fd);
    return dmabuf_fd;
}

int main(void) {
    int wl = connect_wayland();
    if (wl < 0) {
        fprintf(stderr, "gl_wayland_demo: cannot connect to wayland (%s)\n", strerror(errno));
        return 1;
    }

    int dmabuf_fd = render_gles_dmabuf(WIN_W, WIN_H);
    if (dmabuf_fd < 0) {
        fprintf(stderr, "gl_wayland_demo: failed to render/export dmabuf\n");
        return 1;
    }

    /* Wayland object IDs */
    const uint32_t ID_DISPLAY    = 1;
    const uint32_t ID_REGISTRY   = 2;
    const uint32_t ID_COMPOSITOR = 3;
    const uint32_t ID_XDG_BASE   = 4;
    const uint32_t ID_DMABUF     = 5;
    const uint32_t ID_SURFACE    = 6;
    const uint32_t ID_XDG_SURF   = 7;
    const uint32_t ID_TOPLEVEL   = 8;
    const uint32_t ID_PARAMS     = 9;
    const uint32_t ID_BUFFER     = 10;

    WlBuf b;
    /* wl_display.get_registry (op 1) */
    wl_begin(&b, ID_DISPLAY, 1);
    wl_u32(&b, ID_REGISTRY);
    wl_send(wl, &b, -1);

    /* Bind globals directly by vmia compositor's fixed names:
     * 1 = wl_compositor (v4), 3 = xdg_wm_base (v2), 13 = zwp_linux_dmabuf_v1 (v3) */
    wl_begin(&b, ID_REGISTRY, 0); /* wl_registry.bind */
    wl_u32(&b, 1); wl_str(&b, "wl_compositor"); wl_u32(&b, 4); wl_u32(&b, ID_COMPOSITOR);
    wl_send(wl, &b, -1);

    wl_begin(&b, ID_REGISTRY, 0);
    wl_u32(&b, 3); wl_str(&b, "xdg_wm_base"); wl_u32(&b, 2); wl_u32(&b, ID_XDG_BASE);
    wl_send(wl, &b, -1);

    wl_begin(&b, ID_REGISTRY, 0);
    wl_u32(&b, 13); wl_str(&b, "zwp_linux_dmabuf_v1"); wl_u32(&b, 3); wl_u32(&b, ID_DMABUF);
    wl_send(wl, &b, -1);

    /* wl_compositor.create_surface (op 0) */
    wl_begin(&b, ID_COMPOSITOR, 0);
    wl_u32(&b, ID_SURFACE);
    wl_send(wl, &b, -1);

    /* xdg_wm_base.get_xdg_surface (op 2) */
    wl_begin(&b, ID_XDG_BASE, 2);
    wl_u32(&b, ID_XDG_SURF);
    wl_u32(&b, ID_SURFACE);
    wl_send(wl, &b, -1);

    /* xdg_surface.get_toplevel (op 1) */
    wl_begin(&b, ID_XDG_SURF, 1);
    wl_u32(&b, ID_TOPLEVEL);
    wl_send(wl, &b, -1);

    /* xdg_toplevel.set_title (op 2) */
    wl_begin(&b, ID_TOPLEVEL, 2);
    wl_str(&b, "VMIA WebGPU 3D");
    wl_send(wl, &b, -1);

    /* zwp_linux_dmabuf_v1.create_params (op 1) */
    wl_begin(&b, ID_DMABUF, 1);
    wl_u32(&b, ID_PARAMS);
    wl_send(wl, &b, -1);

    /* zwp_linux_buffer_params_v1.add (op 1): fd via SCM_RIGHTS, plane_idx, offset, stride, mod_hi, mod_lo */
    wl_begin(&b, ID_PARAMS, 1);
    wl_u32(&b, 0);
    wl_u32(&b, 0);
    wl_u32(&b, (uint32_t)(WIN_W * 4));
    wl_u32(&b, 0);
    wl_u32(&b, 0);
    wl_send(wl, &b, dmabuf_fd);

    /* zwp_linux_buffer_params_v1.create_immed (op 3): buffer_id, width, height, format, flags */
    wl_begin(&b, ID_PARAMS, 3);
    wl_u32(&b, ID_BUFFER);
    wl_i32(&b, WIN_W);
    wl_i32(&b, WIN_H);
    wl_u32(&b, DRM_FORMAT_ABGR8888);
    wl_u32(&b, 0);
    wl_send(wl, &b, -1);

    /* wl_surface.attach (op 1), damage (op 2), commit (op 6) */
    wl_begin(&b, ID_SURFACE, 1);
    wl_u32(&b, ID_BUFFER);
    wl_i32(&b, 0);
    wl_i32(&b, 0);
    wl_send(wl, &b, -1);

    wl_begin(&b, ID_SURFACE, 2);
    wl_i32(&b, 0); wl_i32(&b, 0); wl_i32(&b, WIN_W); wl_i32(&b, WIN_H);
    wl_send(wl, &b, -1);

    wl_begin(&b, ID_SURFACE, 6);
    wl_send(wl, &b, -1);

    fprintf(stderr, "gl_wayland_demo: committed zero-copy dmabuf frame (%dx%d)\n", WIN_W, WIN_H);

    /* Handle configure/ping events so the window stays open */
    uint8_t rbuf[4096];
    for (;;) {
        ssize_t n = recv(wl, rbuf, sizeof(rbuf), 0);
        if (n <= 0) break;
        size_t off = 0;
        while (off + 8 <= (size_t)n) {
            uint32_t obj, w1;
            memcpy(&obj, rbuf + off, 4);
            memcpy(&w1, rbuf + off + 4, 4);
            uint16_t op = (uint16_t)(w1 & 0xffffu);
            uint16_t sz = (uint16_t)(w1 >> 16);
            if (sz < 8 || off + sz > (size_t)n) break;
            if (obj == ID_XDG_BASE && op == 0 && sz >= 12) {
                /* xdg_wm_base.ping -> pong (op 3) */
                uint32_t serial;
                memcpy(&serial, rbuf + off + 8, 4);
                wl_begin(&b, ID_XDG_BASE, 3);
                wl_u32(&b, serial);
                wl_send(wl, &b, -1);
            } else if (obj == ID_XDG_SURF && op == 0 && sz >= 12) {
                /* xdg_surface.configure -> ack_configure (op 4) + recommit */
                uint32_t serial;
                memcpy(&serial, rbuf + off + 8, 4);
                wl_begin(&b, ID_XDG_SURF, 4);
                wl_u32(&b, serial);
                wl_send(wl, &b, -1);

                wl_begin(&b, ID_SURFACE, 1);
                wl_u32(&b, ID_BUFFER);
                wl_i32(&b, 0); wl_i32(&b, 0);
                wl_send(wl, &b, -1);

                wl_begin(&b, ID_SURFACE, 6);
                wl_send(wl, &b, -1);
            }
            off += sz;
        }
    }
    return 0;
}
