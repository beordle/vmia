// The WebAssembly host's GLES (gl.h): its contexts, and the GL commands WebGL2 does not have,
// made of ones it has (refactor/41-gpu.md, section 5). Every other command is an import of the
// module "gl" that embed/web/gl.mjs gives.

#include "host/wasm/gl.h"

#include <stdlib.h>
#include <string.h>

#include "epoxy/gl.h"

#define GL_IMPORT(name) __attribute__((import_module("gl"), import_name(#name)))

GL_IMPORT(vmia_context_create) uint32_t gl_context_create(int major, int minor, int shared);
GL_IMPORT(vmia_context_destroy) void gl_context_destroy(uint32_t context);
GL_IMPORT(vmia_make_current) int gl_make_current(uint32_t context);
// Nonzero while an asynchronous backend (WebGPU mapAsync) has a pending readback.
GL_IMPORT(vmia_gpu_async_pending) int gl_async_pending(void);
GL_IMPORT(vmia_gpu_fences_done) uint32_t gl_fences_done(void);
GL_IMPORT(vmia_gpu_export_rb) void gl_export_rb(uint32_t rb, uint32_t res_id);
GL_IMPORT(vmia_gpu_export_texture) void gl_export_texture(uint32_t texture, uint32_t res_id);
GL_IMPORT(vmia_gpu_snapshot_supported) int gl_snapshot_supported(void);
GL_IMPORT(vmia_gpu_snapshot_save_size) uint32_t gl_snapshot_save_size(void);
GL_IMPORT(vmia_gpu_snapshot_save_copy) int gl_snapshot_save_copy(void *dst, uint32_t cap);
GL_IMPORT(vmia_gpu_snapshot_restore) int gl_snapshot_restore(const void *src, uint32_t len);
GL_IMPORT(glVertexAttrib4f) void gl_vertex_attrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
GL_IMPORT(glBlitFramebuffer) void gl_blit_framebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter);
GL_IMPORT(glGetUniformBlockIndex) GLuint gl_get_uniform_block_index(GLuint prog, const GLchar *name);
GL_IMPORT(glUniformBlockBinding) void gl_uniform_block_binding(GLuint prog, GLuint block_index, GLuint binding);
GL_IMPORT(glBindBufferRange) void gl_bind_buffer_range(GLenum target, GLuint index, GLuint buf, uint32_t offset, uint32_t size);
GL_IMPORT(glCopyBufferSubData) void gl_copy_buffer_sub_data(GLenum rt, GLenum wt, uint32_t ro, uint32_t wo, uint32_t sz);
GL_IMPORT(glRenderbufferStorage) void gl_renderbuffer_storage(GLenum target, GLenum format, GLsizei width, GLsizei height);
GL_IMPORT(glDetachShader) void gl_detach_shader(GLuint program, GLuint shader);
GL_IMPORT(glUniform1f) void gl_uniform1f(GLint loc, GLfloat v0);
GL_IMPORT(glUniform2f) void gl_uniform2f(GLint loc, GLfloat v0, GLfloat v1);
GL_IMPORT(glUniform3f) void gl_uniform3f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2);
GL_IMPORT(glUniform4f) void gl_uniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
GL_IMPORT(glUniformMatrix4fv) void gl_uniform_matrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *val);
GL_IMPORT(glUniformMatrix3fv) void gl_uniform_matrix3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *val);
GL_IMPORT(glDepthMask) void gl_depth_mask(GLboolean flag);
GL_IMPORT(glColorMask) void gl_color_mask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
GL_IMPORT(glVertexAttribDivisor) void gl_vertex_attrib_divisor(GLuint idx, GLuint div);
GL_IMPORT(glDrawElementsInstanced) void gl_draw_elements_instanced(GLenum mode, GLsizei count, GLenum type, uintptr_t off, GLsizei prim);
// GL's string `name` (`index` of it for GL_EXTENSIONS, -1 for the whole), at most `capacity`
// bytes of it into `out`: its length, or -1 when there is none.
GL_IMPORT(vmia_string) int gl_string(GLenum name, int index, char *out, int capacity);
// WebGL2's getBufferSubData, which GLES has not: `size` bytes of the buffer bound to `target`
// from `offset`.
GL_IMPORT(vmia_texture_read) int gl_texture_read(GLuint texture, uint32_t level, uint32_t layer, void *out, uint32_t size);
GL_IMPORT(vmia_texture_write_depth) int gl_texture_write_depth(GLuint texture, uint32_t level, uint32_t layer, const void *bytes, uint32_t size);
GL_IMPORT(vmia_buffer_memory) void gl_buffer_memory(GLuint buffer, void *bytes, uint32_t size);
GL_IMPORT(glGetBufferSubData) void glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, void *data);

static uintptr_t context_create(void *ctx, int major, int minor, int shared) {
    (void)ctx;
    return gl_context_create(major, minor, shared);
}

static void context_destroy(void *ctx, uintptr_t context) {
    (void)ctx;
    gl_context_destroy((uint32_t)context);
}

static int make_current(void *ctx, uintptr_t context) {
    (void)ctx;
    return gl_make_current((uint32_t)context);
}

static void show_texture(void *ctx, uint32_t texture, uint32_t resource) {
    (void)ctx;
    gl_export_texture(texture, resource);
}

static void buffer_memory(void *ctx, uint32_t buffer, void *bytes, uint64_t size) {
    (void)ctx;
    gl_buffer_memory(buffer, bytes, (uint32_t)size);
}

static int read_texture(void *ctx, uint32_t texture, uint32_t level, uint32_t layer, void *out, uint64_t size) {
    (void)ctx;
    return gl_texture_read(texture, level, layer, out, (uint32_t)size);
}

static int write_depth(void *ctx, uint32_t texture, uint32_t level, uint32_t layer, const void *bytes, uint64_t size) {
    (void)ctx;
    return gl_texture_write_depth(texture, level, layer, bytes, (uint32_t)size);
}

static uint32_t fences_done(void *ctx) { return (void)ctx, gl_fences_done(); }

const HostGlContexts *wasm_gl_contexts(void) {
    static const HostGlContexts contexts = {
        .create = context_create,
        .destroy = context_destroy,
        .make_current = make_current,
        .show_texture = show_texture,
        .buffer_memory = buffer_memory,
        .read_texture = read_texture,
        .write_depth = write_depth,
        .fences_done = fences_done,
    };
    return &contexts;
}

int wasm_gl_available(void) {
    // Pass shared=1 so WebGPUGl (which returns 0 for shared=0 virgl probes) reports available.
    uint32_t probe = gl_context_create(3, 0, 1);
    if (!probe) return 0;
    gl_context_destroy(probe);
    return 1;
}

// ---- Strings: GL keeps them as long as the context; these are kept for good ----------------------

static const char *kept_string(GLenum name, int index) {
    int length = gl_string(name, index, NULL, 0);
    if (length < 0) return NULL;
    char *text = malloc((size_t)length + 1);
    if (!text) return NULL;
    gl_string(name, index, text, length);
    text[length] = 0;
    return text;
}

const GLubyte *glGetString(GLenum name) {
    static struct {
        GLenum name;
        const char *text;
    } kept[8];
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); ++i) {
        if (kept[i].text && kept[i].name == name) return (const GLubyte *)kept[i].text;
        if (!kept[i].text) {
            const char *text = kept_string(name, -1);
            if (text) kept[i].name = name, kept[i].text = text;
            return (const GLubyte *)text;
        }
    }
    return (const GLubyte *)kept_string(name, -1);
}

const GLubyte *glGetStringi(GLenum name, GLuint index) {
    static const char **extensions;
    static GLuint count;
    if (name != GL_EXTENSIONS) return NULL;
    if (index >= count) {
        GLuint grown = index + 1 > 2 * count ? index + 1 : 2 * count;
        const char **more = realloc(extensions, grown * sizeof(*more));
        if (!more) return NULL;
        memset(more + count, 0, (grown - count) * sizeof(*more));
        extensions = more, count = grown;
    }
    if (!extensions[index]) extensions[index] = kept_string(name, (int)index);
    return (const GLubyte *)extensions[index];
}

// ---- Mapped buffers: a copy in this memory --------------------------------------------------------
// WebGL2 maps no buffer. A mapping is a copy of the range, read from the buffer first when it is
// mapped for reading, and written back when it is unmapped (or flushed) when it is for writing.
// GL allows one mapping of a buffer at a time; virglrenderer maps through the buffer's target, so
// a mapping is found by its target.

typedef struct {
    GLenum target;
    GLintptr offset;
    GLsizeiptr length;
    GLbitfield access;
    unsigned char *copy;
} Mapping;

static Mapping mappings[8];

static Mapping *mapping(GLenum target) {
    for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i)
        if (mappings[i].copy && mappings[i].target == target) return &mappings[i];
    return NULL;
}

void *glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    if (mapping(target) || length <= 0) return NULL;
    Mapping *free_one = NULL;
    for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]) && !free_one; ++i)
        if (!mappings[i].copy) free_one = &mappings[i];
    if (!free_one) return NULL;
    unsigned char *copy = malloc((size_t)length);
    if (!copy) return NULL;
    if (access & GL_MAP_READ_BIT) glGetBufferSubData(target, offset, length, copy);
    *free_one = (Mapping){.target = target, .offset = offset, .length = length, .access = access, .copy = copy};
    return copy;
}

void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    Mapping *map = mapping(target);
    if (!map || offset < 0 || length < 0 || offset + length > map->length) return;
    glBufferSubData(target, map->offset + offset, length, map->copy + offset);
}

GLboolean glUnmapBuffer(GLenum target) {
    Mapping *map = mapping(target);
    if (!map) return GL_FALSE;
    if ((map->access & GL_MAP_WRITE_BIT) && !(map->access & GL_MAP_FLUSH_EXPLICIT_BIT))
        glBufferSubData(target, map->offset, map->length, map->copy);
    free(map->copy);
    map->copy = NULL;
    return GL_TRUE;
}

// ---- HostGlesApi adapter over the "gl" wasm imports (WebGL2 or WebGPU) --------------------------

// GL_EXT_buffer_storage is virglrenderer's (HostGlContexts.buffer_memory): the guests whose GLES
// commands are forwarded have no command that makes such a buffer, so theirs has it not.
static const char *without_buffer_storage(const char *extensions) {
    static char *text;
    static const char name[] = "GL_EXT_buffer_storage";
    if (text || !extensions || !(text = strdup(extensions))) return text;
    char *at = strstr(text, name);
    if (at) {
        const char *rest = at + strlen(name);
        rest += *rest == ' ';
        memmove(at, rest, strlen(rest) + 1);
    }
    return text;
}

static const char *gles_get_string(void *ctx, uint32_t name) {
    (void)ctx;
    const char *text = (const char *)glGetString(name);
    return name == GL_EXTENSIONS ? without_buffer_storage(text) : text;
}
static uint32_t gles_get_error(void *ctx) { (void)ctx; return glGetError(); }
static void gles_get_integerv(void *ctx, uint32_t pname, int32_t *out) { (void)ctx; glGetIntegerv(pname, out); }
static void gles_flush(void *ctx) { (void)ctx; glFlush(); }
static void gles_finish(void *ctx) { (void)ctx; glFinish(); }
static void gles_viewport(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h) { (void)ctx; glViewport(x, y, w, h); }
static void gles_scissor(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h) { (void)ctx; glScissor(x, y, w, h); }
static void gles_enable(void *ctx, uint32_t cap) { (void)ctx; glEnable(cap); }
static void gles_disable(void *ctx, uint32_t cap) { (void)ctx; glDisable(cap); }
static void gles_clear_color(void *ctx, float r, float g, float b, float a) { (void)ctx; glClearColor(r, g, b, a); }
static void gles_clear_depthf(void *ctx, float d) { (void)ctx; glClearDepthf(d); }
static void gles_clear_stencil(void *ctx, int32_t s) { (void)ctx; glClearStencil(s); }
static void gles_clear(void *ctx, uint32_t mask) { (void)ctx; glClear(mask); }
static void gles_blend_func(void *ctx, uint32_t sf, uint32_t df) { (void)ctx; glBlendFuncSeparate(sf, df, sf, df); }
static void gles_depth_func(void *ctx, uint32_t f) { (void)ctx; glDepthFunc(f); }
static void gles_cull_face(void *ctx, uint32_t m) { (void)ctx; glCullFace(m); }
static void gles_gen_rb(void *ctx, int32_t n, uint32_t *ids) { (void)ctx; glGenRenderbuffers(n, ids); }
static void gles_del_rb(void *ctx, int32_t n, const uint32_t *ids) { (void)ctx; glDeleteRenderbuffers(n, ids); }
static void gles_bind_rb(void *ctx, uint32_t t, uint32_t id) { (void)ctx; glBindRenderbuffer(t, id); }
static void gles_rb_storage(void *ctx, uint32_t t, uint32_t f, int32_t w, int32_t h) { (void)ctx; gl_renderbuffer_storage(t, f, w, h); }
static void gles_gen_fb(void *ctx, int32_t n, uint32_t *ids) { (void)ctx; glGenFramebuffers(n, ids); }
static void gles_del_fb(void *ctx, int32_t n, const uint32_t *ids) { (void)ctx; glDeleteFramebuffers(n, ids); }
static void gles_bind_fb(void *ctx, uint32_t t, uint32_t id) { (void)ctx; glBindFramebuffer(t, id); }
static void gles_fb_rb(void *ctx, uint32_t t, uint32_t a, uint32_t rbt, uint32_t rb) { (void)ctx; glFramebufferRenderbuffer(t, a, rbt, rb); }
static void gles_fb_tex2d(void *ctx, uint32_t t, uint32_t a, uint32_t tt, uint32_t tex, int32_t l) { (void)ctx; glFramebufferTexture2D(t, a, tt, tex, l); }
static uint32_t gles_check_fb(void *ctx, uint32_t t) { (void)ctx; return glCheckFramebufferStatus(t); }
static uint32_t gles_create_shader(void *ctx, uint32_t t) { (void)ctx; return glCreateShader(t); }
static void gles_del_shader(void *ctx, uint32_t s) { (void)ctx; glDeleteShader(s); }
static void gles_shader_src(void *ctx, uint32_t s, const char *src, int32_t len) { (void)ctx; glShaderSource(s, 1, &src, &len); }
static void gles_compile_shader(void *ctx, uint32_t s) { (void)ctx; glCompileShader(s); }
static void gles_get_shaderiv(void *ctx, uint32_t s, uint32_t p, int32_t *v) { (void)ctx; glGetShaderiv(s, p, v); }
static void gles_get_shader_log(void *ctx, uint32_t s, int32_t m, int32_t *l, char *log) { (void)ctx; glGetShaderInfoLog(s, m, l, log); }
static uint32_t gles_create_prog(void *ctx) { (void)ctx; return glCreateProgram(); }
static void gles_del_prog(void *ctx, uint32_t p) { (void)ctx; glDeleteProgram(p); }
static void gles_attach_shader(void *ctx, uint32_t p, uint32_t s) { (void)ctx; glAttachShader(p, s); }
static void gles_detach_shader(void *ctx, uint32_t p, uint32_t s) { (void)ctx; gl_detach_shader(p, s); }
static void gles_link_prog(void *ctx, uint32_t p) { (void)ctx; glLinkProgram(p); }
static void gles_get_progiv(void *ctx, uint32_t p, uint32_t pn, int32_t *v) { (void)ctx; glGetProgramiv(p, pn, v); }
static void gles_get_prog_log(void *ctx, uint32_t p, int32_t m, int32_t *l, char *log) { (void)ctx; glGetProgramInfoLog(p, m, l, log); }
static void gles_use_prog(void *ctx, uint32_t p) { (void)ctx; glUseProgram(p); }
static int32_t gles_get_uloc(void *ctx, uint32_t p, const char *n) { (void)ctx; return glGetUniformLocation(p, n); }
static int32_t gles_get_aloc(void *ctx, uint32_t p, const char *n) { (void)ctx; return glGetAttribLocation(p, n); }
static void gles_u1i(void *ctx, int32_t l, int32_t v0) { (void)ctx; glUniform1i(l, v0); }
static void gles_u1f(void *ctx, int32_t l, float v0) { (void)ctx; gl_uniform1f(l, v0); }
static void gles_u2f(void *ctx, int32_t l, float v0, float v1) { (void)ctx; gl_uniform2f(l, v0, v1); }
static void gles_u3f(void *ctx, int32_t l, float v0, float v1, float v2) { (void)ctx; gl_uniform3f(l, v0, v1, v2); }
static void gles_u4f(void *ctx, int32_t l, float v0, float v1, float v2, float v3) { (void)ctx; gl_uniform4f(l, v0, v1, v2, v3); }
static void gles_umat4(void *ctx, int32_t l, int32_t c, uint8_t tr, const float *v) { (void)ctx; gl_uniform_matrix4fv(l, c, tr, v); }
static void gles_umat3(void *ctx, int32_t l, int32_t c, uint8_t tr, const float *v) { (void)ctx; gl_uniform_matrix3fv(l, c, tr, v); }
static void gles_depth_mask(void *ctx, uint8_t f) { (void)ctx; gl_depth_mask(f); }
static void gles_color_mask(void *ctx, uint8_t r, uint8_t g, uint8_t b, uint8_t a) { (void)ctx; gl_color_mask(r, g, b, a); }
static void gles_attrib_div(void *ctx, uint32_t idx, uint32_t div) { (void)ctx; gl_vertex_attrib_divisor(idx, div); }
static void gles_draw_elem_inst(void *ctx, uint32_t m, int32_t c, uint32_t t, uint64_t off, int32_t p) {
    (void)ctx; gl_draw_elements_instanced(m, c, t, (uintptr_t)off, p);
}
static void gles_gen_buf(void *ctx, int32_t n, uint32_t *ids) { (void)ctx; glGenBuffers(n, ids); }
static void gles_del_buf(void *ctx, int32_t n, const uint32_t *ids) { (void)ctx; glDeleteBuffers(n, ids); }
static void gles_bind_buf(void *ctx, uint32_t t, uint32_t id) { (void)ctx; glBindBuffer(t, id); }
static void gles_buf_data(void *ctx, uint32_t t, intptr_t sz, const void *d, uint32_t u) { (void)ctx; glBufferData(t, sz, d, u); }
static void gles_buf_sub(void *ctx, uint32_t t, intptr_t o, intptr_t sz, const void *d) { (void)ctx; glBufferSubData(t, o, sz, d); }
static void gles_gen_vao(void *ctx, int32_t n, uint32_t *ids) { (void)ctx; glGenVertexArrays(n, ids); }
static void gles_del_vao(void *ctx, int32_t n, const uint32_t *ids) { (void)ctx; glDeleteVertexArrays(n, ids); }
static void gles_bind_vao(void *ctx, uint32_t id) { (void)ctx; glBindVertexArray(id); }
static void gles_en_vaa(void *ctx, uint32_t i) { (void)ctx; glEnableVertexAttribArray(i); }
static void gles_dis_vaa(void *ctx, uint32_t i) { (void)ctx; glDisableVertexAttribArray(i); }
static void gles_vap(void *ctx, uint32_t i, int32_t sz, uint32_t t, uint8_t n, int32_t st, uint64_t off) {
    (void)ctx;
    glVertexAttribPointer(i, sz, t, n, st, (const void *)(uintptr_t)off);
}
static void gles_gen_tex(void *ctx, int32_t n, uint32_t *ids) { (void)ctx; glGenTextures(n, ids); }
static void gles_del_tex(void *ctx, int32_t n, const uint32_t *ids) { (void)ctx; glDeleteTextures(n, ids); }
static void gles_bind_tex(void *ctx, uint32_t t, uint32_t id) { (void)ctx; glBindTexture(t, id); }
static void gles_act_tex(void *ctx, uint32_t t) { (void)ctx; glActiveTexture(t); }
static void gles_tex_parami(void *ctx, uint32_t t, uint32_t p, int32_t v) { (void)ctx; glTexParameteri(t, p, v); }
static void gles_tex_img2d(void *ctx, uint32_t t, int32_t l, int32_t ifmt, int32_t w, int32_t h, int32_t b, uint32_t f, uint32_t ty, const void *px) {
    (void)ctx;
    glTexImage2D(t, l, ifmt, w, h, b, f, ty, px);
}
static void gles_tex_sub2d(void *ctx, uint32_t t, int32_t l, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t f, uint32_t ty, const void *px) {
    (void)ctx;
    glTexSubImage2D(t, l, x, y, w, h, f, ty, px);
}
static void gles_draw_arrays(void *ctx, uint32_t m, int32_t f, int32_t c) { (void)ctx; glDrawArrays(m, f, c); }
static void gles_draw_elements(void *ctx, uint32_t m, int32_t c, uint32_t t, uint64_t o) {
    (void)ctx;
    glDrawElements(m, c, t, (const void *)(uintptr_t)o);
}
static void gles_read_pixels(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t f, uint32_t t, void *px) {
    (void)ctx;
    glReadPixels(x, y, w, h, f, t, px);
}
static int gles_async_pending(void *ctx) { (void)ctx; return gl_async_pending(); }
static void gles_export_rb(void *ctx, uint32_t rb, uint32_t res_id) { (void)ctx; gl_export_rb(rb, res_id); }
static void gles_va4f(void *ctx, uint32_t idx, float x, float y, float z, float w) { (void)ctx; gl_vertex_attrib4f(idx, x, y, z, w); }
static void gles_blit_fb(void *ctx, int32_t sx0, int32_t sy0, int32_t sx1, int32_t sy1,
                         int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1,
                         uint32_t mask, uint32_t filter) {
    (void)ctx;
    gl_blit_framebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
}
static uint32_t gles_get_ubo_idx(void *ctx, uint32_t prog, const char *name) {
    (void)ctx;
    return gl_get_uniform_block_index(prog, name);
}
static void gles_ubo_bind(void *ctx, uint32_t prog, uint32_t block_idx, uint32_t binding) {
    (void)ctx;
    gl_uniform_block_binding(prog, block_idx, binding);
}
static void gles_bind_buf_range(void *ctx, uint32_t target, uint32_t index, uint32_t buf, uint64_t offset, uint64_t size) {
    (void)ctx;
    gl_bind_buffer_range(target, index, buf, (uint32_t)offset, (uint32_t)size);
}
static void gles_copy_buf_sub(void *ctx, uint32_t rt, uint32_t wt, uint64_t ro, uint64_t wo, uint64_t sz) {
    (void)ctx;
    gl_copy_buffer_sub_data(rt, wt, (uint32_t)ro, (uint32_t)wo, (uint32_t)sz);
}

static int gles_snapshot_save(void *ctx, uint8_t **out_buf, size_t *out_len) {
    (void)ctx;
    *out_buf = NULL;
    *out_len = 0;
    uint32_t sz = gl_snapshot_save_size();
    if (!sz) return 0;
    uint8_t *buf = malloc(sz);
    if (!buf) return -12; // -ENOMEM
    int got = gl_snapshot_save_copy(buf, sz);
    if (got < 0) { free(buf); return -5; }
    *out_buf = buf;
    *out_len = (size_t)got;
    return 0;
}
static int gles_snapshot_restore(void *ctx, const uint8_t *buf, size_t len) {
    (void)ctx;
    if (!len) return 0;
    return gl_snapshot_restore(buf, (uint32_t)len) == 0 ? 0 : -5;
}

const HostGlesApi *wasm_gles_api(void) {
    static HostGlesApi api = {
        .context_create = context_create, .context_destroy = context_destroy, .make_current = make_current,
        .get_string = gles_get_string, .get_error = gles_get_error, .get_integerv = gles_get_integerv,
        .flush = gles_flush, .finish = gles_finish,
        .viewport = gles_viewport, .scissor = gles_scissor, .enable = gles_enable, .disable = gles_disable,
        .clear_color = gles_clear_color, .clear_depthf = gles_clear_depthf, .clear_stencil = gles_clear_stencil,
        .clear = gles_clear, .blend_func = gles_blend_func, .depth_func = gles_depth_func, .cull_face = gles_cull_face,
        .gen_renderbuffers = gles_gen_rb, .delete_renderbuffers = gles_del_rb,
        .bind_renderbuffer = gles_bind_rb, .renderbuffer_storage = gles_rb_storage,
        .gen_framebuffers = gles_gen_fb, .delete_framebuffers = gles_del_fb,
        .bind_framebuffer = gles_bind_fb, .framebuffer_renderbuffer = gles_fb_rb,
        .framebuffer_texture_2d = gles_fb_tex2d, .check_framebuffer_status = gles_check_fb,
        .create_shader = gles_create_shader, .delete_shader = gles_del_shader,
        .shader_source = gles_shader_src, .compile_shader = gles_compile_shader,
        .get_shaderiv = gles_get_shaderiv, .get_shader_info_log = gles_get_shader_log,
        .create_program = gles_create_prog, .delete_program = gles_del_prog,
        .attach_shader = gles_attach_shader, .detach_shader = gles_detach_shader,
        .link_program = gles_link_prog, .get_programiv = gles_get_progiv,
        .get_program_info_log = gles_get_prog_log, .use_program = gles_use_prog,
        .get_uniform_location = gles_get_uloc, .get_attrib_location = gles_get_aloc,
        .uniform1i = gles_u1i, .uniform1f = gles_u1f, .uniform2f = gles_u2f,
        .uniform3f = gles_u3f, .uniform4f = gles_u4f, .uniform_matrix4fv = gles_umat4,
        .uniform_matrix3fv = gles_umat3, .depth_mask = gles_depth_mask, .color_mask = gles_color_mask,
        .vertex_attrib_divisor = gles_attrib_div, .draw_elements_instanced = gles_draw_elem_inst,
        .gen_buffers = gles_gen_buf, .delete_buffers = gles_del_buf,
        .bind_buffer = gles_bind_buf, .buffer_data = gles_buf_data, .buffer_sub_data = gles_buf_sub,
        .gen_vertex_arrays = gles_gen_vao, .delete_vertex_arrays = gles_del_vao,
        .bind_vertex_array = gles_bind_vao, .enable_vertex_attrib_array = gles_en_vaa,
        .disable_vertex_attrib_array = gles_dis_vaa, .vertex_attrib_pointer = gles_vap,
        .gen_textures = gles_gen_tex, .delete_textures = gles_del_tex,
        .bind_texture = gles_bind_tex, .active_texture = gles_act_tex,
        .tex_parameteri = gles_tex_parami, .tex_image_2d = gles_tex_img2d, .tex_sub_image_2d = gles_tex_sub2d,
        .draw_arrays = gles_draw_arrays, .draw_elements = gles_draw_elements,
        .read_pixels = gles_read_pixels, .async_pending = gles_async_pending, .export_renderbuffer = gles_export_rb,
        .vertex_attrib4f = gles_va4f, .blit_framebuffer = gles_blit_fb,
        .get_uniform_block_index = gles_get_ubo_idx,
        .uniform_block_binding = gles_ubo_bind,
        .bind_buffer_range = gles_bind_buf_range,
        .copy_buffer_sub_data = gles_copy_buf_sub,
    };
    if (gl_snapshot_supported()) {
        api.snapshot_save = gles_snapshot_save;
        api.snapshot_restore = gles_snapshot_restore;
    } else {
        api.snapshot_save = NULL;
        api.snapshot_restore = NULL;
    }
    return &api;
}
