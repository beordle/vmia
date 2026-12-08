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
// GL's string `name` (`index` of it for GL_EXTENSIONS, -1 for the whole), at most `capacity`
// bytes of it into `out`: its length, or -1 when there is none.
GL_IMPORT(vmia_string) int gl_string(GLenum name, int index, char *out, int capacity);
// WebGL2's getBufferSubData, which GLES has not: `size` bytes of the buffer bound to `target`
// from `offset`.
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

const HostGlContexts *wasm_gl_contexts(void) {
    static const HostGlContexts contexts = {
        .create = context_create,
        .destroy = context_destroy,
        .make_current = make_current,
    };
    return &contexts;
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
