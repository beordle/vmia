// Host-independent OpenGL / OpenGL ES 3.0 function-pointer bridge for HostGlesApi.
#include "host/gles/gles_loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(_WIN64)
#define GL_APIENTRY __stdcall
#else
#define GL_APIENTRY
#endif

typedef uint32_t GLenum;
typedef uint32_t GLuint;
typedef uint32_t GLbitfield;
typedef int32_t GLint;
typedef int32_t GLsizei;
typedef float GLfloat;
typedef unsigned char GLubyte;
typedef unsigned char GLboolean;
typedef char GLchar;

enum {
    GL_VENDOR_ENUM = 0x1F00,
    GL_RENDERER_ENUM = 0x1F01,
    GL_VERSION_ENUM = 0x1F02,
    GL_SHADING_LANGUAGE_VERSION_ENUM = 0x8B8C,
};

struct GlesNativeLoader {
    GlesNativeBackend backend;
    int procs_loaded;
    GLuint default_vao;
    char renderer_buf[256];
    char version_buf[256];

    const GLubyte *(GL_APIENTRY *glGetString)(GLenum);
    GLenum (GL_APIENTRY *glGetError)(void);
    void (GL_APIENTRY *glGetIntegerv)(GLenum, GLint *);
    void (GL_APIENTRY *glFlush)(void);
    void (GL_APIENTRY *glFinish)(void);
    void (GL_APIENTRY *glViewport)(GLint, GLint, GLsizei, GLsizei);
    void (GL_APIENTRY *glScissor)(GLint, GLint, GLsizei, GLsizei);
    void (GL_APIENTRY *glEnable)(GLenum);
    void (GL_APIENTRY *glDisable)(GLenum);
    void (GL_APIENTRY *glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
    void (GL_APIENTRY *glClearDepthf)(GLfloat);
    void (GL_APIENTRY *glClearDepth)(double);
    void (GL_APIENTRY *glClearStencil)(GLint);
    void (GL_APIENTRY *glClear)(GLbitfield);
    void (GL_APIENTRY *glBlendFunc)(GLenum, GLenum);
    void (GL_APIENTRY *glDepthFunc)(GLenum);
    void (GL_APIENTRY *glCullFace)(GLenum);

    void (GL_APIENTRY *glGenRenderbuffers)(GLsizei, GLuint *);
    void (GL_APIENTRY *glDeleteRenderbuffers)(GLsizei, const GLuint *);
    void (GL_APIENTRY *glBindRenderbuffer)(GLenum, GLuint);
    void (GL_APIENTRY *glRenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei);

    void (GL_APIENTRY *glGenFramebuffers)(GLsizei, GLuint *);
    void (GL_APIENTRY *glDeleteFramebuffers)(GLsizei, const GLuint *);
    void (GL_APIENTRY *glBindFramebuffer)(GLenum, GLuint);
    void (GL_APIENTRY *glFramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint);
    void (GL_APIENTRY *glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (GL_APIENTRY *glCheckFramebufferStatus)(GLenum);

    GLuint (GL_APIENTRY *glCreateShader)(GLenum);
    void (GL_APIENTRY *glDeleteShader)(GLuint);
    void (GL_APIENTRY *glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
    void (GL_APIENTRY *glCompileShader)(GLuint);
    void (GL_APIENTRY *glGetShaderiv)(GLuint, GLenum, GLint *);
    void (GL_APIENTRY *glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);

    GLuint (GL_APIENTRY *glCreateProgram)(void);
    void (GL_APIENTRY *glDeleteProgram)(GLuint);
    void (GL_APIENTRY *glAttachShader)(GLuint, GLuint);
    void (GL_APIENTRY *glDetachShader)(GLuint, GLuint);
    void (GL_APIENTRY *glLinkProgram)(GLuint);
    void (GL_APIENTRY *glGetProgramiv)(GLuint, GLenum, GLint *);
    void (GL_APIENTRY *glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
    void (GL_APIENTRY *glUseProgram)(GLuint);
    GLint (GL_APIENTRY *glGetUniformLocation)(GLuint, const GLchar *);
    GLint (GL_APIENTRY *glGetAttribLocation)(GLuint, const GLchar *);
    void (GL_APIENTRY *glUniform1i)(GLint, GLint);
    void (GL_APIENTRY *glUniform1f)(GLint, GLfloat);
    void (GL_APIENTRY *glUniform2f)(GLint, GLfloat, GLfloat);
    void (GL_APIENTRY *glUniform3f)(GLint, GLfloat, GLfloat, GLfloat);
    void (GL_APIENTRY *glUniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
    void (GL_APIENTRY *glUniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void (GL_APIENTRY *glUniformMatrix3fv)(GLint, GLsizei, GLboolean, const GLfloat *);
    void (GL_APIENTRY *glDepthMask)(GLboolean);
    void (GL_APIENTRY *glColorMask)(GLboolean, GLboolean, GLboolean, GLboolean);
    void (GL_APIENTRY *glVertexAttribDivisor)(GLuint, GLuint);
    void (GL_APIENTRY *glDrawElementsInstanced)(GLenum, GLsizei, GLenum, const void *, GLsizei);
    void (GL_APIENTRY *glBlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);

    void (GL_APIENTRY *glGenBuffers)(GLsizei, GLuint *);
    void (GL_APIENTRY *glDeleteBuffers)(GLsizei, const GLuint *);
    void (GL_APIENTRY *glBindBuffer)(GLenum, GLuint);
    void (GL_APIENTRY *glBufferData)(GLenum, intptr_t, const void *, GLenum);
    void (GL_APIENTRY *glBufferSubData)(GLenum, intptr_t, intptr_t, const void *);

    void (GL_APIENTRY *glGenVertexArrays)(GLsizei, GLuint *);
    void (GL_APIENTRY *glDeleteVertexArrays)(GLsizei, const GLuint *);
    void (GL_APIENTRY *glBindVertexArray)(GLuint);
    void (GL_APIENTRY *glEnableVertexAttribArray)(GLuint);
    void (GL_APIENTRY *glDisableVertexAttribArray)(GLuint);
    void (GL_APIENTRY *glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);

    void (GL_APIENTRY *glGenTextures)(GLsizei, GLuint *);
    void (GL_APIENTRY *glDeleteTextures)(GLsizei, const GLuint *);
    void (GL_APIENTRY *glBindTexture)(GLenum, GLuint);
    void (GL_APIENTRY *glActiveTexture)(GLenum);
    void (GL_APIENTRY *glTexParameteri)(GLenum, GLenum, GLint);
    void (GL_APIENTRY *glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
    void (GL_APIENTRY *glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);

    void (GL_APIENTRY *glDrawArrays)(GLenum, GLint, GLsizei);
    void (GL_APIENTRY *glDrawElements)(GLenum, GLsizei, GLenum, const void *);
    void (GL_APIENTRY *glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
};

static void load_procs(GlesNativeLoader *l) {
    if (l->procs_loaded || !l->backend.get_proc) return;
    l->procs_loaded = 1;
    void *ctx = l->backend.get_proc_ctx;
    GlesGetProcFn gp = l->backend.get_proc;
#define LOAD(fn) do { void *_p = gp(ctx, #fn); memcpy(&l->fn, &_p, sizeof(_p)); } while (0)
    LOAD(glGetString); LOAD(glGetError); LOAD(glGetIntegerv); LOAD(glFlush); LOAD(glFinish);
    LOAD(glViewport); LOAD(glScissor); LOAD(glEnable); LOAD(glDisable);
    LOAD(glClearColor); LOAD(glClearDepthf); LOAD(glClearDepth); LOAD(glClearStencil); LOAD(glClear);
    LOAD(glBlendFunc); LOAD(glDepthFunc); LOAD(glCullFace);
    LOAD(glGenRenderbuffers); LOAD(glDeleteRenderbuffers); LOAD(glBindRenderbuffer); LOAD(glRenderbufferStorage);
    LOAD(glGenFramebuffers); LOAD(glDeleteFramebuffers); LOAD(glBindFramebuffer);
    LOAD(glFramebufferRenderbuffer); LOAD(glFramebufferTexture2D); LOAD(glCheckFramebufferStatus);
    LOAD(glCreateShader); LOAD(glDeleteShader); LOAD(glShaderSource); LOAD(glCompileShader);
    LOAD(glGetShaderiv); LOAD(glGetShaderInfoLog);
    LOAD(glCreateProgram); LOAD(glDeleteProgram); LOAD(glAttachShader); LOAD(glDetachShader);
    LOAD(glLinkProgram); LOAD(glGetProgramiv); LOAD(glGetProgramInfoLog); LOAD(glUseProgram);
    LOAD(glGetUniformLocation); LOAD(glGetAttribLocation);
    LOAD(glUniform1i); LOAD(glUniform1f); LOAD(glUniform2f); LOAD(glUniform3f); LOAD(glUniform4f);
    LOAD(glUniformMatrix4fv); LOAD(glUniformMatrix3fv); LOAD(glDepthMask); LOAD(glColorMask);
    LOAD(glVertexAttribDivisor); LOAD(glDrawElementsInstanced); LOAD(glBlitFramebuffer);
    LOAD(glGenBuffers); LOAD(glDeleteBuffers); LOAD(glBindBuffer); LOAD(glBufferData); LOAD(glBufferSubData);
    LOAD(glGenVertexArrays); LOAD(glDeleteVertexArrays); LOAD(glBindVertexArray);
    LOAD(glEnableVertexAttribArray); LOAD(glDisableVertexAttribArray); LOAD(glVertexAttribPointer);
    LOAD(glGenTextures); LOAD(glDeleteTextures); LOAD(glBindTexture); LOAD(glActiveTexture);
    LOAD(glTexParameteri); LOAD(glTexImage2D); LOAD(glTexSubImage2D);
    LOAD(glDrawArrays); LOAD(glDrawElements); LOAD(glReadPixels);
#undef LOAD
}

// Rewrites GLSL ES shaders: when `desktop_ver > 0`, converts `#version 300 es` -> `#version
// <desktop_ver> core` and strips `precision ...;`. On both desktop OpenGL and native GLES 3.0
// (e.g. Apple EAGL), assigns declaration-order `layout(location = N)` to un-located vertex shader
// `in` attributes so linkers that sort inputs alphabetically match Mesa's declaration order.
static char *rewrite_glsl(const char *src, size_t len, int desktop_ver) {
    int is_vs = strstr(src, "gl_Position") != NULL;
    if (desktop_ver <= 0 && !is_vs) return NULL;
    char *out = malloc(len + 512);
    if (!out) return NULL;
    size_t o = 0;
    const char *p = src;
    const char *end = src + len;
    int saw_version = 0, in_main = 0, next_loc = 0;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t l = nl ? (size_t)(nl - p) + 1 : (size_t)(end - p);
        const char *t = p;
        while (t < p + l && (*t == ' ' || *t == '\t')) ++t;
        size_t rem = (size_t)(p + l - t);
        if (memchr(t, '{', rem)) in_main = 1;
        if (desktop_ver > 0 && !saw_version && rem >= 8 && memcmp(t, "#version", 8) == 0) {
            saw_version = 1;
            o += (size_t)snprintf(out + o, 48, "#version %d core\n", desktop_ver);
        } else if (desktop_ver > 0 && rem >= 10 && memcmp(t, "precision ", 10) == 0) {
            out[o++] = '\n';
        } else if (is_vs && !in_main && rem >= 3 && memcmp(t, "in ", 3) == 0) {
            o += (size_t)snprintf(out + o, 32, "layout(location = %d) ", next_loc++);
            memcpy(out + o, t, rem);
            o += rem;
        } else {
            memcpy(out + o, p, l);
            o += l;
        }
        p += l;
    }
    out[o] = '\0';
    return out;
}

static uintptr_t cb_context_create(void *ctx, int major, int minor, int shared) {
    GlesNativeLoader *l = ctx;
    return l->backend.context_create ? l->backend.context_create(l->backend.backend_ctx, major, minor, shared) : 0;
}
static void cb_context_destroy(void *ctx, uintptr_t handle) {
    GlesNativeLoader *l = ctx;
    if (l->backend.context_destroy) l->backend.context_destroy(l->backend.backend_ctx, handle);
}
static int cb_make_current(void *ctx, uintptr_t handle) {
    GlesNativeLoader *l = ctx;
    int r = l->backend.make_current ? l->backend.make_current(l->backend.backend_ctx, handle) : -1;
    if (r == 0 && handle) {
        load_procs(l);
        // Desktop OpenGL Core Profile forbids VAO 0; synthesize a default VAO for GLES apps.
        if (l->backend.glsl_desktop_version > 0 && !l->default_vao && l->glGenVertexArrays && l->glBindVertexArray) {
            l->glGenVertexArrays(1, &l->default_vao);
            l->glBindVertexArray(l->default_vao);
        }
    }
    return r;
}

static const char *cb_get_string(void *ctx, uint32_t name) {
    GlesNativeLoader *l = ctx;
    const char *raw = l->glGetString ? (const char *)l->glGetString(name) : NULL;
    if (name == GL_RENDERER_ENUM) {
        snprintf(l->renderer_buf, sizeof(l->renderer_buf), "vmia %s (%s)",
                 l->backend.backend_name ? l->backend.backend_name : "Native GL",
                 raw ? raw : "unknown");
        return l->renderer_buf;
    }
    if (name == GL_VERSION_ENUM) {
        snprintf(l->version_buf, sizeof(l->version_buf), "OpenGL ES 3.0 (%s)", raw ? raw : "native");
        return l->version_buf;
    }
    if (name == GL_SHADING_LANGUAGE_VERSION_ENUM) return "OpenGL ES GLSL ES 3.00";
    if (name == GL_VENDOR_ENUM) return raw ? raw : "vmia";
    return raw ? raw : "";
}
static uint32_t cb_get_error(void *ctx) {
    GlesNativeLoader *l = ctx;
    return l->glGetError ? l->glGetError() : 0;
}
static void cb_get_integerv(void *ctx, uint32_t pname, int32_t *out) {
    GlesNativeLoader *l = ctx;
    if (l->glGetIntegerv) l->glGetIntegerv(pname, out);
}
static void cb_flush(void *ctx) { GlesNativeLoader *l = ctx; if (l->glFlush) l->glFlush(); }
static void cb_finish(void *ctx) { GlesNativeLoader *l = ctx; if (l->glFinish) l->glFinish(); }
static void cb_viewport(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h) {
    GlesNativeLoader *l = ctx; if (l->glViewport) l->glViewport(x, y, w, h);
}
static void cb_scissor(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h) {
    GlesNativeLoader *l = ctx; if (l->glScissor) l->glScissor(x, y, w, h);
}
static void cb_enable(void *ctx, uint32_t cap) { GlesNativeLoader *l = ctx; if (l->glEnable) l->glEnable(cap); }
static void cb_disable(void *ctx, uint32_t cap) { GlesNativeLoader *l = ctx; if (l->glDisable) l->glDisable(cap); }
static void cb_clear_color(void *ctx, float r, float g, float b, float a) {
    GlesNativeLoader *l = ctx; if (l->glClearColor) l->glClearColor(r, g, b, a);
}
static void cb_clear_depthf(void *ctx, float d) {
    GlesNativeLoader *l = ctx;
    if (l->glClearDepthf) l->glClearDepthf(d);
    else if (l->glClearDepth) l->glClearDepth((double)d);
}
static void cb_clear_stencil(void *ctx, int32_t s) { GlesNativeLoader *l = ctx; if (l->glClearStencil) l->glClearStencil(s); }
static void cb_clear(void *ctx, uint32_t mask) { GlesNativeLoader *l = ctx; if (l->glClear) l->glClear(mask); }
static void cb_blend_func(void *ctx, uint32_t s, uint32_t d) { GlesNativeLoader *l = ctx; if (l->glBlendFunc) l->glBlendFunc(s, d); }
static void cb_depth_func(void *ctx, uint32_t f) { GlesNativeLoader *l = ctx; if (l->glDepthFunc) l->glDepthFunc(f); }
static void cb_cull_face(void *ctx, uint32_t m) { GlesNativeLoader *l = ctx; if (l->glCullFace) l->glCullFace(m); }

static void cb_gen_renderbuffers(void *ctx, int32_t n, uint32_t *ids) {
    GlesNativeLoader *l = ctx; if (l->glGenRenderbuffers) l->glGenRenderbuffers(n, ids);
}
static void cb_delete_renderbuffers(void *ctx, int32_t n, const uint32_t *ids) {
    GlesNativeLoader *l = ctx; if (l->glDeleteRenderbuffers) l->glDeleteRenderbuffers(n, ids);
}
static void cb_bind_renderbuffer(void *ctx, uint32_t target, uint32_t id) {
    GlesNativeLoader *l = ctx; if (l->glBindRenderbuffer) l->glBindRenderbuffer(target, id);
}
static void cb_renderbuffer_storage(void *ctx, uint32_t target, uint32_t format, int32_t w, int32_t h) {
    GlesNativeLoader *l = ctx; if (l->glRenderbufferStorage) l->glRenderbufferStorage(target, format, w, h);
}
static void cb_gen_framebuffers(void *ctx, int32_t n, uint32_t *ids) {
    GlesNativeLoader *l = ctx; if (l->glGenFramebuffers) l->glGenFramebuffers(n, ids);
}
static void cb_delete_framebuffers(void *ctx, int32_t n, const uint32_t *ids) {
    GlesNativeLoader *l = ctx; if (l->glDeleteFramebuffers) l->glDeleteFramebuffers(n, ids);
}
static void cb_bind_framebuffer(void *ctx, uint32_t target, uint32_t id) {
    GlesNativeLoader *l = ctx; if (l->glBindFramebuffer) l->glBindFramebuffer(target, id);
}
static void cb_framebuffer_renderbuffer(void *ctx, uint32_t t, uint32_t a, uint32_t rt, uint32_t rb) {
    GlesNativeLoader *l = ctx; if (l->glFramebufferRenderbuffer) l->glFramebufferRenderbuffer(t, a, rt, rb);
}
static void cb_framebuffer_texture_2d(void *ctx, uint32_t t, uint32_t a, uint32_t tt, uint32_t tx, int32_t lv) {
    GlesNativeLoader *l = ctx; if (l->glFramebufferTexture2D) l->glFramebufferTexture2D(t, a, tt, tx, lv);
}
static uint32_t cb_check_framebuffer_status(void *ctx, uint32_t t) {
    GlesNativeLoader *l = ctx; return l->glCheckFramebufferStatus ? l->glCheckFramebufferStatus(t) : 0;
}

static uint32_t cb_create_shader(void *ctx, uint32_t type) {
    GlesNativeLoader *l = ctx; return l->glCreateShader ? l->glCreateShader(type) : 0;
}
static void cb_delete_shader(void *ctx, uint32_t s) { GlesNativeLoader *l = ctx; if (l->glDeleteShader) l->glDeleteShader(s); }
static void cb_shader_source(void *ctx, uint32_t shader, const char *src, int32_t len) {
    GlesNativeLoader *l = ctx;
    if (!l->glShaderSource || !src) return;
    size_t slen = len >= 0 ? (size_t)len : strlen(src);
    char *rewritten = rewrite_glsl(src, slen, l->backend.glsl_desktop_version);
    if (rewritten) {
        const GLchar *ptrs[1] = {rewritten};
        l->glShaderSource(shader, 1, ptrs, NULL);
        free(rewritten);
        return;
    }
    const GLchar *ptrs[1] = {src};
    GLint gl_len = (GLint)slen;
    l->glShaderSource(shader, 1, ptrs, &gl_len);
}
static void cb_compile_shader(void *ctx, uint32_t s) { GlesNativeLoader *l = ctx; if (l->glCompileShader) l->glCompileShader(s); }
static void cb_get_shaderiv(void *ctx, uint32_t s, uint32_t p, int32_t *v) {
    GlesNativeLoader *l = ctx; if (l->glGetShaderiv) l->glGetShaderiv(s, p, v);
}
static void cb_get_shader_info_log(void *ctx, uint32_t s, int32_t m, int32_t *len, char *log) {
    GlesNativeLoader *l = ctx; if (l->glGetShaderInfoLog) l->glGetShaderInfoLog(s, m, len, log);
}

static uint32_t cb_create_program(void *ctx) { GlesNativeLoader *l = ctx; return l->glCreateProgram ? l->glCreateProgram() : 0; }
static void cb_delete_program(void *ctx, uint32_t p) { GlesNativeLoader *l = ctx; if (l->glDeleteProgram) l->glDeleteProgram(p); }
static void cb_attach_shader(void *ctx, uint32_t p, uint32_t s) { GlesNativeLoader *l = ctx; if (l->glAttachShader) l->glAttachShader(p, s); }
static void cb_detach_shader(void *ctx, uint32_t p, uint32_t s) { GlesNativeLoader *l = ctx; if (l->glDetachShader) l->glDetachShader(p, s); }
static void cb_link_program(void *ctx, uint32_t p) { GlesNativeLoader *l = ctx; if (l->glLinkProgram) l->glLinkProgram(p); }
static void cb_get_programiv(void *ctx, uint32_t p, uint32_t pn, int32_t *v) {
    GlesNativeLoader *l = ctx; if (l->glGetProgramiv) l->glGetProgramiv(p, pn, v);
}
static void cb_get_program_info_log(void *ctx, uint32_t p, int32_t m, int32_t *len, char *log) {
    GlesNativeLoader *l = ctx; if (l->glGetProgramInfoLog) l->glGetProgramInfoLog(p, m, len, log);
}
static void cb_use_program(void *ctx, uint32_t p) { GlesNativeLoader *l = ctx; if (l->glUseProgram) l->glUseProgram(p); }
static int32_t cb_get_uniform_location(void *ctx, uint32_t p, const char *n) {
    GlesNativeLoader *l = ctx; return l->glGetUniformLocation ? l->glGetUniformLocation(p, n) : -1;
}
static int32_t cb_get_attrib_location(void *ctx, uint32_t p, const char *n) {
    GlesNativeLoader *l = ctx; return l->glGetAttribLocation ? l->glGetAttribLocation(p, n) : -1;
}
static void cb_uniform1i(void *ctx, int32_t loc, int32_t v0) { GlesNativeLoader *l = ctx; if (l->glUniform1i) l->glUniform1i(loc, v0); }
static void cb_uniform1f(void *ctx, int32_t loc, float v0) { GlesNativeLoader *l = ctx; if (l->glUniform1f) l->glUniform1f(loc, v0); }
static void cb_uniform2f(void *ctx, int32_t loc, float v0, float v1) { GlesNativeLoader *l = ctx; if (l->glUniform2f) l->glUniform2f(loc, v0, v1); }
static void cb_uniform3f(void *ctx, int32_t loc, float v0, float v1, float v2) { GlesNativeLoader *l = ctx; if (l->glUniform3f) l->glUniform3f(loc, v0, v1, v2); }
static void cb_uniform4f(void *ctx, int32_t loc, float v0, float v1, float v2, float v3) { GlesNativeLoader *l = ctx; if (l->glUniform4f) l->glUniform4f(loc, v0, v1, v2, v3); }
static void cb_uniform_matrix4fv(void *ctx, int32_t loc, int32_t cnt, uint8_t tr, const float *v) {
    GlesNativeLoader *l = ctx; if (l->glUniformMatrix4fv) l->glUniformMatrix4fv(loc, cnt, tr, v);
}
static void cb_uniform_matrix3fv(void *ctx, int32_t loc, int32_t cnt, uint8_t tr, const float *v) {
    GlesNativeLoader *l = ctx; if (l->glUniformMatrix3fv) l->glUniformMatrix3fv(loc, cnt, tr, v);
}
static void cb_depth_mask(void *ctx, uint8_t flag) { GlesNativeLoader *l = ctx; if (l->glDepthMask) l->glDepthMask(flag); }
static void cb_color_mask(void *ctx, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    GlesNativeLoader *l = ctx; if (l->glColorMask) l->glColorMask(r, g, b, a);
}
static void cb_vertex_attrib_divisor(void *ctx, uint32_t idx, uint32_t div) {
    GlesNativeLoader *l = ctx; if (l->glVertexAttribDivisor) l->glVertexAttribDivisor(idx, div);
}
static void cb_draw_elements_instanced(void *ctx, uint32_t mode, int32_t count, uint32_t type, uint64_t off, int32_t prim) {
    GlesNativeLoader *l = ctx;
    if (l->glDrawElementsInstanced) l->glDrawElementsInstanced(mode, count, type, (const void *)(uintptr_t)off, prim);
}
static void cb_blit_framebuffer(void *ctx, int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                                int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1,
                                uint32_t mask, uint32_t filter) {
    GlesNativeLoader *l = ctx;
    if (l->glBlitFramebuffer) l->glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
}

static void cb_gen_buffers(void *ctx, int32_t n, uint32_t *ids) { GlesNativeLoader *l = ctx; if (l->glGenBuffers) l->glGenBuffers(n, ids); }
static void cb_delete_buffers(void *ctx, int32_t n, const uint32_t *ids) { GlesNativeLoader *l = ctx; if (l->glDeleteBuffers) l->glDeleteBuffers(n, ids); }
static void cb_bind_buffer(void *ctx, uint32_t t, uint32_t id) { GlesNativeLoader *l = ctx; if (l->glBindBuffer) l->glBindBuffer(t, id); }
static void cb_buffer_data(void *ctx, uint32_t t, intptr_t sz, const void *d, uint32_t u) {
    GlesNativeLoader *l = ctx; if (l->glBufferData) l->glBufferData(t, sz, d, u);
}
static void cb_buffer_sub_data(void *ctx, uint32_t t, intptr_t o, intptr_t sz, const void *d) {
    GlesNativeLoader *l = ctx; if (l->glBufferSubData) l->glBufferSubData(t, o, sz, d);
}

static void cb_gen_vertex_arrays(void *ctx, int32_t n, uint32_t *ids) { GlesNativeLoader *l = ctx; if (l->glGenVertexArrays) l->glGenVertexArrays(n, ids); }
static void cb_delete_vertex_arrays(void *ctx, int32_t n, const uint32_t *ids) { GlesNativeLoader *l = ctx; if (l->glDeleteVertexArrays) l->glDeleteVertexArrays(n, ids); }
static void cb_bind_vertex_array(void *ctx, uint32_t id) {
    GlesNativeLoader *l = ctx;
    if (l->glBindVertexArray) l->glBindVertexArray(id ? id : l->default_vao);
}
static void cb_enable_vertex_attrib_array(void *ctx, uint32_t i) { GlesNativeLoader *l = ctx; if (l->glEnableVertexAttribArray) l->glEnableVertexAttribArray(i); }
static void cb_disable_vertex_attrib_array(void *ctx, uint32_t i) { GlesNativeLoader *l = ctx; if (l->glDisableVertexAttribArray) l->glDisableVertexAttribArray(i); }
static void cb_vertex_attrib_pointer(void *ctx, uint32_t idx, int32_t sz, uint32_t ty, uint8_t norm, int32_t st, uint64_t off) {
    GlesNativeLoader *l = ctx; if (l->glVertexAttribPointer) l->glVertexAttribPointer(idx, sz, ty, norm, st, (const void *)(uintptr_t)off);
}

static void cb_gen_textures(void *ctx, int32_t n, uint32_t *ids) { GlesNativeLoader *l = ctx; if (l->glGenTextures) l->glGenTextures(n, ids); }
static void cb_delete_textures(void *ctx, int32_t n, const uint32_t *ids) { GlesNativeLoader *l = ctx; if (l->glDeleteTextures) l->glDeleteTextures(n, ids); }
static void cb_bind_texture(void *ctx, uint32_t t, uint32_t id) { GlesNativeLoader *l = ctx; if (l->glBindTexture) l->glBindTexture(t, id); }
static void cb_active_texture(void *ctx, uint32_t t) { GlesNativeLoader *l = ctx; if (l->glActiveTexture) l->glActiveTexture(t); }
static void cb_tex_parameteri(void *ctx, uint32_t t, uint32_t pn, int32_t p) { GlesNativeLoader *l = ctx; if (l->glTexParameteri) l->glTexParameteri(t, pn, p); }
static void cb_tex_image_2d(void *ctx, uint32_t t, int32_t lv, int32_t ifmt, int32_t w, int32_t h, int32_t b, uint32_t f, uint32_t ty, const void *px) {
    GlesNativeLoader *l = ctx; if (l->glTexImage2D) l->glTexImage2D(t, lv, ifmt, w, h, b, f, ty, px);
}
static void cb_tex_sub_image_2d(void *ctx, uint32_t t, int32_t lv, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t f, uint32_t ty, const void *px) {
    GlesNativeLoader *l = ctx; if (l->glTexSubImage2D) l->glTexSubImage2D(t, lv, x, y, w, h, f, ty, px);
}

static void cb_draw_arrays(void *ctx, uint32_t m, int32_t f, int32_t c) { GlesNativeLoader *l = ctx; if (l->glDrawArrays) l->glDrawArrays(m, f, c); }
static void cb_draw_elements(void *ctx, uint32_t m, int32_t c, uint32_t t, uint64_t off) {
    GlesNativeLoader *l = ctx; if (l->glDrawElements) l->glDrawElements(m, c, t, (const void *)(uintptr_t)off);
}
static void cb_read_pixels(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t f, uint32_t t, void *px) {
    GlesNativeLoader *l = ctx; if (l->glReadPixels) l->glReadPixels(x, y, w, h, f, t, px);
}

GlesNativeLoader *gles_native_loader_new(const GlesNativeBackend *backend, HostGlesApi *out_api) {
    if (!backend || !out_api) return NULL;
    GlesNativeLoader *l = calloc(1, sizeof(*l));
    if (!l) return NULL;
    l->backend = *backend;
    *out_api = (HostGlesApi){
        .ctx = l,
        .context_create = cb_context_create, .context_destroy = cb_context_destroy, .make_current = cb_make_current,
        .get_string = cb_get_string, .get_error = cb_get_error, .get_integerv = cb_get_integerv,
        .flush = cb_flush, .finish = cb_finish,
        .viewport = cb_viewport, .scissor = cb_scissor, .enable = cb_enable, .disable = cb_disable,
        .clear_color = cb_clear_color, .clear_depthf = cb_clear_depthf, .clear_stencil = cb_clear_stencil,
        .clear = cb_clear, .blend_func = cb_blend_func, .depth_func = cb_depth_func, .cull_face = cb_cull_face,
        .gen_renderbuffers = cb_gen_renderbuffers, .delete_renderbuffers = cb_delete_renderbuffers,
        .bind_renderbuffer = cb_bind_renderbuffer, .renderbuffer_storage = cb_renderbuffer_storage,
        .gen_framebuffers = cb_gen_framebuffers, .delete_framebuffers = cb_delete_framebuffers,
        .bind_framebuffer = cb_bind_framebuffer, .framebuffer_renderbuffer = cb_framebuffer_renderbuffer,
        .framebuffer_texture_2d = cb_framebuffer_texture_2d, .check_framebuffer_status = cb_check_framebuffer_status,
        .create_shader = cb_create_shader, .delete_shader = cb_delete_shader, .shader_source = cb_shader_source,
        .compile_shader = cb_compile_shader, .get_shaderiv = cb_get_shaderiv, .get_shader_info_log = cb_get_shader_info_log,
        .create_program = cb_create_program, .delete_program = cb_delete_program,
        .attach_shader = cb_attach_shader, .detach_shader = cb_detach_shader, .link_program = cb_link_program,
        .get_programiv = cb_get_programiv, .get_program_info_log = cb_get_program_info_log, .use_program = cb_use_program,
        .get_uniform_location = cb_get_uniform_location, .get_attrib_location = cb_get_attrib_location,
        .uniform1i = cb_uniform1i, .uniform1f = cb_uniform1f, .uniform2f = cb_uniform2f,
        .uniform3f = cb_uniform3f, .uniform4f = cb_uniform4f, .uniform_matrix4fv = cb_uniform_matrix4fv,
        .uniform_matrix3fv = cb_uniform_matrix3fv, .depth_mask = cb_depth_mask, .color_mask = cb_color_mask,
        .vertex_attrib_divisor = cb_vertex_attrib_divisor, .draw_elements_instanced = cb_draw_elements_instanced,
        .blit_framebuffer = cb_blit_framebuffer,
        .gen_buffers = cb_gen_buffers, .delete_buffers = cb_delete_buffers, .bind_buffer = cb_bind_buffer,
        .buffer_data = cb_buffer_data, .buffer_sub_data = cb_buffer_sub_data,
        .gen_vertex_arrays = cb_gen_vertex_arrays, .delete_vertex_arrays = cb_delete_vertex_arrays,
        .bind_vertex_array = cb_bind_vertex_array,
        .enable_vertex_attrib_array = cb_enable_vertex_attrib_array,
        .disable_vertex_attrib_array = cb_disable_vertex_attrib_array,
        .vertex_attrib_pointer = cb_vertex_attrib_pointer,
        .gen_textures = cb_gen_textures, .delete_textures = cb_delete_textures,
        .bind_texture = cb_bind_texture, .active_texture = cb_active_texture, .tex_parameteri = cb_tex_parameteri,
        .tex_image_2d = cb_tex_image_2d, .tex_sub_image_2d = cb_tex_sub_image_2d,
        .draw_arrays = cb_draw_arrays, .draw_elements = cb_draw_elements, .read_pixels = cb_read_pixels,
    };
    return l;
}

void gles_native_loader_free(GlesNativeLoader *loader) { free(loader); }
