/* A guest's GLES 3.0 on EGL without a window (EGL_MESA_platform_surfaceless), for the GPU check
 * (tests/web/page.mjs; refactor/41-gpu.md): clears a 64x64 framebuffer, draws a triangle with a
 * shader, reads the pixels back and prints some of them on stdout, and the renderer on stderr. With
 * /dev/dri/renderD128 Mesa renders through virtio-gpu (virgl); without it, with llvmpipe: what it
 * prints on stdout is the same.
 *
 * Linked against the guest's own libEGL and libGLESv2 (tests/web/run.sh), with their few
 * prototypes here: Khronos' headers are not in a root file system. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef void *EGLDisplay, *EGLConfig, *EGLContext, *EGLSurface;
typedef int32_t EGLint;
typedef unsigned EGLBoolean, EGLenum;
typedef unsigned GLenum, GLuint, GLbitfield;
typedef int GLint, GLsizei;
typedef float GLfloat;
typedef unsigned char GLubyte, GLboolean;
typedef char GLchar;

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native, const intptr_t *attributes);
EGLBoolean eglInitialize(EGLDisplay display, EGLint *major, EGLint *minor);
EGLBoolean eglBindAPI(EGLenum api);
EGLContext eglCreateContext(EGLDisplay display, EGLConfig config, EGLContext share, const EGLint *attributes);
EGLBoolean eglMakeCurrent(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context);
EGLBoolean eglDestroyContext(EGLDisplay display, EGLContext context);
EGLBoolean eglTerminate(EGLDisplay display);
EGLint eglGetError(void);

const GLubyte *glGetString(GLenum name);
GLenum glGetError(void);
void glGenRenderbuffers(GLsizei n, GLuint *names);
void glBindRenderbuffer(GLenum target, GLuint name);
void glRenderbufferStorage(GLenum target, GLenum format, GLsizei width, GLsizei height);
void glGenFramebuffers(GLsizei n, GLuint *names);
void glBindFramebuffer(GLenum target, GLuint name);
void glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint name);
GLenum glCheckFramebufferStatus(GLenum target);
void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glClear(GLbitfield mask);
GLuint glCreateShader(GLenum type);
void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *source, const GLint *length);
void glCompileShader(GLuint shader);
void glGetShaderiv(GLuint shader, GLenum name, GLint *value);
void glGetShaderInfoLog(GLuint shader, GLsizei size, GLsizei *length, GLchar *log);
GLuint glCreateProgram(void);
void glAttachShader(GLuint program, GLuint shader);
void glLinkProgram(GLuint program);
void glGetProgramiv(GLuint program, GLenum name, GLint *value);
void glUseProgram(GLuint program);
void glGenBuffers(GLsizei n, GLuint *names);
void glBindBuffer(GLenum target, GLuint name);
void glBufferData(GLenum target, intptr_t size, const void *data, GLenum usage);
void glGenVertexArrays(GLsizei n, GLuint *names);
void glBindVertexArray(GLuint name);
void glEnableVertexAttribArray(GLuint index);
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *offset);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void *pixels);
void glFinish(void);

enum {
    EGL_NONE = 0x3038, EGL_OPENGL_ES_API = 0x30a0,
    EGL_CONTEXT_MAJOR_VERSION = 0x3098, EGL_PLATFORM_SURFACELESS_MESA = 0x31dd,
    GL_RENDERER = 0x1f01, GL_VERSION = 0x1f02, GL_RENDERBUFFER = 0x8d41, GL_RGBA8 = 0x8058, GL_FRAMEBUFFER = 0x8d40,
    GL_COLOR_ATTACHMENT0 = 0x8ce0, GL_FRAMEBUFFER_COMPLETE = 0x8cd5, GL_COLOR_BUFFER_BIT = 0x4000,
    GL_VERTEX_SHADER = 0x8b31, GL_FRAGMENT_SHADER = 0x8b30, GL_COMPILE_STATUS = 0x8b81, GL_LINK_STATUS = 0x8b82,
    GL_ARRAY_BUFFER = 0x8892, GL_STATIC_DRAW = 0x88e4, GL_FLOAT = 0x1406, GL_TRIANGLES = 0x0004, GL_RGBA = 0x1908,
    GL_UNSIGNED_BYTE = 0x1401,
};
enum { SIZE = 64 };

static void fail(const char *what) {
    fprintf(stderr, "gl_triangle: %s (EGL 0x%x, GL 0x%x)\n", what, (unsigned)eglGetError(), glGetError());
    exit(1);
}

static GLuint shader(GLenum type, const char *source) {
    GLuint name = glCreateShader(type);
    glShaderSource(name, 1, &source, NULL);
    glCompileShader(name);
    GLint compiled = 0;
    glGetShaderiv(name, GL_COMPILE_STATUS, &compiled);
    if (!compiled) {
        char log[1024] = "";
        glGetShaderInfoLog(name, sizeof(log), NULL, log);
        fprintf(stderr, "gl_triangle: shader: %s\n", log);
        exit(1);
    }
    return name;
}

int main(void) {
    EGLDisplay display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
    if (!display || !eglInitialize(display, NULL, NULL)) fail("no EGL display");
    if (!eglBindAPI(EGL_OPENGL_ES_API)) fail("no GLES");
    /* No config: the context draws only into its own framebuffers (EGL_KHR_no_config_context). */
    static const EGLint context_attributes[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
    EGLContext context = eglCreateContext(display, NULL, NULL, context_attributes);
    if (!context || !eglMakeCurrent(display, NULL, NULL, context)) fail("no GLES 3 context");
    fprintf(stderr, "gl_triangle: %s, %s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));

    GLuint color, framebuffer;
    glGenRenderbuffers(1, &color);
    glBindRenderbuffer(GL_RENDERBUFFER, color);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, SIZE, SIZE);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fail("framebuffer incomplete");

    GLuint program = glCreateProgram();
    glAttachShader(program, shader(GL_VERTEX_SHADER,
        "#version 300 es\n"
        "in vec2 position;\n"
        "in vec3 color;\n"
        "out vec3 shade;\n"
        "void main() { shade = color; gl_Position = vec4(position, 0.0, 1.0); }\n"));
    glAttachShader(program, shader(GL_FRAGMENT_SHADER,
        "#version 300 es\n"
        "precision mediump float;\n"
        "in vec3 shade;\n"
        "out vec4 result;\n"
        "void main() { result = vec4(shade, 1.0); }\n"));
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) fail("the program does not link");
    glUseProgram(program);

    /* Red at every corner: every pixel of the triangle is exactly red on any GPU. */
    static const GLfloat vertices[] = {
        -0.75f, -0.75f, 1.0f, 0.0f, 0.0f,
         0.75f, -0.75f, 1.0f, 0.0f, 0.0f,
        -0.75f,  0.75f, 1.0f, 0.0f, 0.0f,
    };
    GLuint array, buffer;
    glGenVertexArrays(1, &array);
    glBindVertexArray(array);
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, 0, 5 * sizeof(GLfloat), (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, 0, 5 * sizeof(GLfloat), (const void *)(2 * sizeof(GLfloat)));

    glViewport(0, 0, SIZE, SIZE);
    glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    static unsigned char pixels[SIZE * SIZE * 4];
    glReadPixels(0, 0, SIZE, SIZE, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glFinish();
    if (glGetError()) fail("a GL error");

    /* Inside the triangle (lower left), outside it (upper right), and the corners of the image. */
    static const int at[][2] = {{16, 16}, {24, 12}, {12, 40}, {48, 48}, {60, 30}, {0, 0}, {63, 63}};
    for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); ++i) {
        const unsigned char *p = &pixels[(at[i][1] * SIZE + at[i][0]) * 4];
        printf("%d,%d: %u %u %u %u\n", at[i][0], at[i][1], p[0], p[1], p[2], p[3]);
    }
    eglMakeCurrent(display, NULL, NULL, NULL);
    eglDestroyContext(display, context);
    eglTerminate(display);
    return 0;
}
