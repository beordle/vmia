// The GL of gl_model.h. A command that is not here is a stub that ends the test (run.sh makes those
// from the renderer's own header), so nothing the renderer does goes by unseen.

#include "gl_model.h"

#include "epoxy/gl.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Tables of state: a key and its value, in the order of the keys -----------------------------

typedef struct {
    char key[56], value[136];
} Item;
typedef struct {
    Item *items;
    int count, room;
} Table;

static int place(const Table *table, const char *key, int *found) {
    int low = 0, high = table->count;
    while (low < high) {
        int middle = (low + high) / 2, order = strcmp(table->items[middle].key, key);
        if (!order) return *found = 1, middle;
        if (order < 0) low = middle + 1; else high = middle;
    }
    return *found = 0, low;
}

static const char *get(const Table *table, const char *key) {
    int found, at = place(table, key, &found);
    return found ? table->items[at].value : "";
}

static void __attribute__((format(printf, 3, 4))) set(Table *table, const char *key, const char *format, ...) {
    int found, at = place(table, key, &found);
    if (!found) {
        if (table->count == table->room) {
            table->room = table->room ? table->room * 2 : 16;
            table->items = realloc(table->items, (size_t)table->room * sizeof(Item));
            if (!table->items) abort();
        }
        memmove(table->items + at + 1, table->items + at, (size_t)(table->count++ - at) * sizeof(Item));
        snprintf(table->items[at].key, sizeof(table->items[at].key), "%s", key);
    }
    va_list args;
    va_start(args, format);
    vsnprintf(table->items[at].value, sizeof(table->items[at].value), format, args);
    va_end(args);
}

static const char *name_of(const char *format, ...) __attribute__((format(printf, 1, 2)));
static const char *name_of(const char *format, ...) {
    static char names[8][56];
    static int next;
    char *name = names[next++ % 8];
    va_list args;
    va_start(args, format);
    vsnprintf(name, 56, format, args);
    va_end(args);
    return name;
}

// ---- Objects and contexts ------------------------------------------------------------------------

enum { TEXTURE = 1, BUFFER, SAMPLER, FRAMEBUFFER, SHADER, PROGRAM, OTHER };

typedef struct {
    int kind;
    int resource;    // which of the resources it is, from 1; 0: the renderer's own
    Table state;
    char *text;      // a shader's source; of a program, those of its shaders
    unsigned char *data; // a buffer's bytes
    size_t size;
} Object;

static Object *objects;
static unsigned object_count, object_room;
static int resources, resources_on;

typedef struct {
    int live;
    Table state;             // what every draw depends on
    GLuint program, framebuffer, read_framebuffer, texture_unit;
    GLuint textures[32], samplers[32]; // by unit: of one target each, as the renderer uses them
    GLuint array_buffer, element_buffer, uniform_buffer, other_buffers[8];
    struct {
        GLuint buffer;
        GLintptr offset;
        GLsizeiptr size;
    } uniforms[36];
    char clears[3][96];
} Context;

static Context contexts[32];
static Context *current;
static GlEvents events;

static Object *object_at(GLuint name, int kind) {
    if (!name || name >= object_count || objects[name].kind != kind) {
        fprintf(stderr, "gl_model: %u is no object of kind %d\n", name, kind);
        abort();
    }
    return &objects[name];
}

static GLuint object_make(int kind) {
    if (!object_count) object_count = 1;
    if (object_count >= object_room) {
        object_room = object_room ? object_room * 2 : 256;
        objects = realloc(objects, object_room * sizeof(*objects));
        if (!objects) abort();
    }
    objects[object_count] = (Object){.kind = kind};
    if ((kind == TEXTURE || kind == BUFFER) && resources_on) objects[object_count].resource = ++resources;
    return object_count++;
}

static void make_many(int kind, GLsizei n, GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) names[i] = object_make(kind);
}

static void drop_many(GLsizei n, const GLuint *names) {
    for (GLsizei i = 0; i < n; ++i) {
        if (!names[i]) continue;
        Object *object = &objects[names[i]];
        free(object->state.items), free(object->text), free(object->data);
        *object = (Object){0};
        for (int unit = 0; current && unit < 32; ++unit) {
            if (current->textures[unit] == names[i]) current->textures[unit] = 0;
            if (current->samplers[unit] == names[i]) current->samplers[unit] = 0;
        }
    }
}

static uint32_t hash_of(const void *bytes, size_t size) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) hash = (hash ^ ((const unsigned char *)bytes)[i]) * 16777619u;
    return hash;
}

// ---- Events --------------------------------------------------------------------------------------

static char event[1 << 16];
static size_t event_size;

static void __attribute__((format(printf, 1, 2))) say(const char *format, ...) {
    va_list args;
    va_start(args, format);
    event_size += (size_t)vsnprintf(event + event_size, sizeof(event) - event_size, format, args);
    va_end(args);
    if (event_size >= sizeof(event)) abort();
}

static void event_end(void) {
    if (events.count == events.room) {
        events.room = events.room ? events.room * 2 : 256;
        events.events = realloc(events.events, (size_t)events.room * sizeof(char *));
    }
    events.events[events.count++] = strdup(event);
    event_size = 0;
}

static void say_table(const char *title, const Table *table) {
    for (int i = 0; i < table->count; ++i)
        if (strcmp(table->items[i].value, "none")) // as one never set
            say("%s%s = %s\n", title, table->items[i].key, table->items[i].value);
}

static void say_framebuffer(void) {
    if (current->framebuffer) say_table("  framebuffer ", &object_at(current->framebuffer, FRAMEBUFFER)->state);
}

static void say_buffer(GLuint name) {
    if (!name) { say("none"); return; }
    const Object *buffer = object_at(name, BUFFER);
    if (buffer->resource) say("resource %d", buffer->resource);
    else say("own, bytes %08x of %zu", hash_of(buffer->data, buffer->data ? buffer->size : 0), buffer->size);
}

// Whether a draw looks at `key`: not at what belongs to a test that is off.
static int matters(const char *key) {
    // Without a color buffer nothing is written that blending, dithering or a mask would change.
    if (!strcmp(key, "cap 0bd0") || !strcmp(key, "cap 0be2") || !strcmp(key, "color mask") || !strncmp(key, "blend ", 6)) {
        const Table *framebuffer = current->framebuffer ? &object_at(current->framebuffer, FRAMEBUFFER)->state : NULL;
        int colors = !framebuffer;
        for (GLenum at = GL_COLOR_ATTACHMENT0; framebuffer && at < GL_COLOR_ATTACHMENT0 + 8; ++at) {
            const char *what = get(framebuffer, name_of("%04x", at));
            colors += *what && strcmp(what, "none");
        }
        if (!colors) return 0;
    }
    static const struct { const char *key, *cap; } owners[] = {
        {"cull face", "cap 0b44"},      {"depth func", "cap 0b71"},  {"depth mask", "cap 0b71"}, {"stencil ", "cap 0b90"},
        {"blend ", "cap 0be2"},         {"scissor", "cap 0c11"},     {"polygon offset", "cap 8037"},
    };
    for (size_t i = 0; i < sizeof(owners) / sizeof(owners[0]); ++i)
        if (!strncmp(key, owners[i].key, strlen(owners[i].key))) return !strcmp(get(&current->state, owners[i].cap), "1");
    if (strncmp(key, "attribute ", 10)) return 1;
    // Of an attribute that is off GL uses the constant, of one that is on the array.
    int on = !strcmp(get(&current->state, name_of("%.*s on", 10 + (int)strcspn(key + 10, " "), key)), "1");
    int constant = !strcmp(strrchr(key, ' '), " is");
    return on ? !constant : constant;
}

static void __attribute__((format(printf, 1, 2))) draw(const char *format, ...) {
    va_list args;
    va_start(args, format);
    event_size += (size_t)vsnprintf(event + event_size, sizeof(event) - event_size, format, args);
    va_end(args);
    say("\n");
    for (int i = 0; i < current->state.count; ++i) {
        const Item *item = &current->state.items[i];
        if (matters(item->key)) say("  %s = %s\n", item->key, item->value);
    }
    say_framebuffer();
    const Object *program = object_at(current->program, PROGRAM);
    say("  program %08x\n", hash_of(program->text, strlen(program->text)));
    for (int i = 0; i < program->state.count; ++i) {
        const Item *item = &program->state.items[i];
        const char *name = item->key + strcspn(item->key, " ") + 1;
        if (!strncmp(item->key, "block ", 6)) {
            int at = atoi(item->value);
            say("  block %s: %td+%td of ", name, current->uniforms[at].offset, current->uniforms[at].size);
            say_buffer(current->uniforms[at].buffer);
            say("\n");
        } else if (strstr(name, "samp")) {
            int unit = atoi(item->value);
            GLuint texture = current->textures[unit], sampler = current->samplers[unit];
            say("  sampler %s: %d\n", name, texture ? object_at(texture, TEXTURE)->resource : -1);
            if (texture) say_table("    ", &object_at(texture, TEXTURE)->state);
            if (sampler) say_table("    sampler ", &object_at(sampler, SAMPLER)->state);
        } else {
            say("  uniform %s = %s\n", name, item->value);
        }
    }
    event_end();
}

GlEvents gl_model_events(void) {
    GlEvents out = events;
    events = (GlEvents){0};
    return out;
}

void gl_events_free(GlEvents *list) {
    for (int i = 0; i < list->count; ++i) free(list->events[i]);
    free(list->events);
    *list = (GlEvents){0};
}

void gl_model_resources(int on) { resources_on = on; }

void gl_model_reset(void) {
    current = NULL;
    for (GLuint name = 1; name < object_count; ++name) drop_many(1, &name);
    free(objects);
    objects = NULL, object_count = object_room = 0;
    for (int i = 0; i < 32; ++i) free(contexts[i].state.items);
    memset(contexts, 0, sizeof(contexts));
    resources = resources_on = 0;
    gl_events_free(&events);
}

// ---- Commands that set state every draw depends on ------------------------------------------------

#define SET(key, ...) set(&current->state, key, __VA_ARGS__)

static void cap(GLenum name, int on) { SET(name_of("cap %04x", name), "%d", on); }
void glEnable(GLenum name) { cap(name, 1); }
void glDisable(GLenum name) { cap(name, 0); }
static void cap_at(GLenum name, GLuint index, int on) {
    for (GLuint i = 0; i < 8; ++i) if (name == GL_BLEND && i == index) SET(name_of("cap %04x %u", name, i), "%d", on);
}
void glEnableIndexedEXT(GLenum name, GLuint index) { cap_at(name, index, 1); }
void glDisableIndexedEXT(GLenum name, GLuint index) { cap_at(name, index, 0); }
void glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { SET("blend color", "%g %g %g %g", r, g, b, a); }
void glBlendEquationSeparate(GLenum rgb, GLenum alpha) { SET("blend equation", "%04x %04x", rgb, alpha); }
void glBlendEquation(GLenum mode) { glBlendEquationSeparate(mode, mode); }
void glBlendFuncSeparate(GLenum sr, GLenum dr, GLenum sa, GLenum da) { SET("blend func", "%04x %04x %04x %04x", sr, dr, sa, da); }
void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) { SET("color mask", "%d%d%d%d", r, g, b, a); }
void glCullFace(GLenum mode) { SET("cull face", "%04x", mode); }
void glDepthFunc(GLenum func) { SET("depth func", "%04x", func); }
void glDepthMask(GLboolean flag) { SET("depth mask", "%d", flag); }
void glDepthRangefOES(GLclampf n, GLclampf f) { SET("depth range", "%g %g", n, f); }
void glFrontFace(GLenum mode) { SET("front face", "%04x", mode); }
void glLineWidth(GLfloat width) { SET("line width", "%g", width); }
void glPolygonOffset(GLfloat factor, GLfloat units) { SET("polygon offset", "%g %g", factor, units); }
void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) { SET("scissor", "%d %d %d %d", x, y, w, h); }
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) { SET("viewport", "%d %d %d %d", x, y, w, h); }
static void stencil(GLenum face, const char *what, unsigned a, unsigned b, unsigned c) {
    if (face != GL_BACK) SET(name_of("stencil %s front", what), "%x %x %x", a, b, c);
    if (face != GL_FRONT) SET(name_of("stencil %s back", what), "%x %x %x", a, b, c);
}
void glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask) { stencil(face, "func", func, (unsigned)ref, mask); }
void glStencilFunc(GLenum func, GLint ref, GLuint mask) { stencil(GL_FRONT_AND_BACK, "func", func, (unsigned)ref, mask); }
void glStencilOpSeparate(GLenum face, GLenum a, GLenum b, GLenum c) { stencil(face, "op", a, b, c); }
void glStencilOp(GLenum a, GLenum b, GLenum c) { stencil(GL_FRONT_AND_BACK, "op", a, b, c); }
void glStencilMaskSeparate(GLenum face, GLuint mask) { stencil(face, "mask", mask, 0, 0); }
void glStencilMask(GLuint mask) { stencil(GL_FRONT_AND_BACK, "mask", mask, 0, 0); }

// Vertex attributes: one that is off is not drawn from; what it had stays GL's.
void glEnableVertexAttribArray(GLuint index) { SET(name_of("attribute %u on", index), "1"); }
void glDisableVertexAttribArray(GLuint index) { SET(name_of("attribute %u on", index), "0"); }
static void pointer(GLuint index, const char *how, GLint size, GLenum type, int normal, GLsizei stride, const void *at) {
    SET(name_of("attribute %u from", index), "%s %d %04x %d %d %p of %d", how, size, type, normal, stride, at,
        object_at(current->array_buffer, BUFFER)->resource);
}
void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normal, GLsizei stride, const void *at) {
    pointer(index, "float", size, type, normal, stride, at);
}
void glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const void *at) {
    pointer(index, "integer", size, type, 0, stride, at);
}
void glVertexAttribDivisorARB(GLuint index, GLuint divisor) { SET(name_of("attribute %u divisor", index), "%u", divisor); }
static void constant(GLuint index, const GLfloat *v, int count) {
    GLfloat all[4] = {0, 0, 0, 1};
    memcpy(all, v, (size_t)count * sizeof(*v));
    SET(name_of("attribute %u is", index), "%g %g %g %g", all[0], all[1], all[2], all[3]);
}
void glVertexAttrib1fv(GLuint index, const GLfloat *v) { constant(index, v, 1); }
void glVertexAttrib2fv(GLuint index, const GLfloat *v) { constant(index, v, 2); }
void glVertexAttrib3fv(GLuint index, const GLfloat *v) { constant(index, v, 3); }
void glVertexAttrib4fv(GLuint index, const GLfloat *v) { constant(index, v, 4); }

// ---- Objects' commands ---------------------------------------------------------------------------

void glGenTextures(GLsizei n, GLuint *names) { make_many(TEXTURE, n, names); }
void glGenBuffersARB(GLsizei n, GLuint *names) { make_many(BUFFER, n, names); }
void glGenBuffers(GLsizei n, GLuint *names) { make_many(BUFFER, n, names); }
void glGenSamplers(GLsizei n, GLuint *names) { make_many(SAMPLER, n, names); }
void glGenFramebuffers(GLsizei n, GLuint *names) { make_many(FRAMEBUFFER, n, names); }
void glGenVertexArrays(GLsizei n, GLuint *names) { make_many(OTHER, n, names); }
void glGenTransformFeedbacks(GLsizei n, GLuint *names) { make_many(OTHER, n, names); }
void glDeleteTextures(GLsizei n, const GLuint *names) { drop_many(n, names); }
void glDeleteBuffers(GLsizei n, const GLuint *names) { drop_many(n, names); }
void glDeleteSamplers(GLsizei n, const GLuint *names) { drop_many(n, names); }
void glDeleteFramebuffers(GLsizei n, const GLuint *names) { drop_many(n, names); }
void glDeleteVertexArrays(GLsizei n, const GLuint *names) { drop_many(n, names); }
void glDeleteTransformFeedbacks(GLsizei n, const GLuint *names) { drop_many(n, names); }
void glDeleteShader(GLuint name) { drop_many(1, &name); }
void glDeleteProgram(GLuint name) { drop_many(1, &name); }
void glBindVertexArray(GLuint name) { (void)name; } // the renderer has one of each context's
void glBindTransformFeedback(GLenum target, GLuint name) { (void)target, (void)name; }

void glActiveTexture(GLenum unit) { current->texture_unit = unit - GL_TEXTURE0; }
void glBindTexture(GLenum target, GLuint name) {
    (void)target;
    current->textures[current->texture_unit] = name;
}
void glBindSampler(GLuint unit, GLuint name) { current->samplers[unit] = name; }
static Table *texture_state(void) { return &object_at(current->textures[current->texture_unit], TEXTURE)->state; }
void glTexParameteri(GLenum target, GLenum name, GLint value) { (void)target, set(texture_state(), name_of("%04x", name), "%d", value); }
void glTexParameterf(GLenum target, GLenum name, GLfloat value) { (void)target, set(texture_state(), name_of("%04x", name), "%g", value); }
void glTexParameteriv(GLenum target, GLenum name, const GLint *v) { (void)target, set(texture_state(), name_of("%04x", name), "%d %d %d %d", v[0], v[1], v[2], v[3]); }
void glTexParameterIuiv(GLenum target, GLenum name, const GLuint *v) { glTexParameteriv(target, name, (const GLint *)v); }
void glTexStorage2D(GLenum target, GLsizei levels, GLenum format, GLsizei width, GLsizei height) {
    if (current->textures[current->texture_unit]) set(texture_state(), "storage", "%04x %d %04x %dx%d", target, levels, format, width, height);
}
void glTexStorage3D(GLenum target, GLsizei levels, GLenum format, GLsizei width, GLsizei height, GLsizei depth) {
    (void)depth;
    glTexStorage2D(target, levels, format, width, height);
}
void glTexImage2D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLint border, GLenum format,
                  GLenum type, const void *pixels) {
    (void)target, (void)level, (void)internal, (void)width, (void)height, (void)border, (void)format, (void)type, (void)pixels;
}
void glTexImage3D(GLenum target, GLint level, GLint internal, GLsizei width, GLsizei height, GLsizei depth, GLint border,
                  GLenum format, GLenum type, const void *pixels) {
    (void)depth;
    glTexImage2D(target, level, internal, width, height, border, format, type, pixels);
}
void glPixelStorei(GLenum name, GLint value) { (void)name, (void)value; }

void glSamplerParameteri(GLuint name, GLenum which, GLint value) { set(&object_at(name, SAMPLER)->state, name_of("%04x", which), "%d", value); }
void glSamplerParameterf(GLuint name, GLenum which, GLfloat value) { set(&object_at(name, SAMPLER)->state, name_of("%04x", which), "%g", value); }
void glSamplerParameterIuiv(GLuint name, GLenum which, const GLuint *v) {
    set(&object_at(name, SAMPLER)->state, name_of("%04x", which), "%u %u %u %u", v[0], v[1], v[2], v[3]);
}

static GLuint *buffer_binding(GLenum target) {
    switch (target) {
    case GL_ARRAY_BUFFER: return &current->array_buffer;
    case GL_ELEMENT_ARRAY_BUFFER: return &current->element_buffer;
    case GL_UNIFORM_BUFFER: return &current->uniform_buffer;
    default: return &current->other_buffers[target % 8];
    }
}
void glBindBuffer(GLenum target, GLuint name) { *buffer_binding(target) = name; }
void glBindBufferARB(GLenum target, GLuint name) { glBindBuffer(target, name); }
void glBindBufferRange(GLenum target, GLuint index, GLuint name, GLintptr offset, GLsizeiptr size) {
    if (target != GL_UNIFORM_BUFFER) abort();
    current->uniform_buffer = name;
    current->uniforms[index].buffer = name, current->uniforms[index].offset = offset, current->uniforms[index].size = size;
}
void glBindBufferBase(GLenum target, GLuint index, GLuint name) { glBindBufferRange(target, index, name, 0, 0); }
static Object *bound_buffer(GLenum target) { return object_at(*buffer_binding(target), BUFFER); }
void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    Object *buffer = bound_buffer(target);
    (void)usage;
    free(buffer->data);
    buffer->data = calloc(1, (size_t)size + 1);
    buffer->size = (size_t)size;
    if (data) memcpy(buffer->data, data, (size_t)size);
}
void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    Object *buffer = bound_buffer(target);
    if ((size_t)(offset + size) > buffer->size) abort();
    memcpy(buffer->data + offset, data, (size_t)size);
}
void *glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    Object *buffer = bound_buffer(target);
    (void)access;
    static unsigned char zeros[64]; // past the end, which the renderer does not check
    return (size_t)(offset + length) <= buffer->size ? buffer->data + offset : zeros;
}
GLboolean glUnmapBuffer(GLenum target) { return (void)target, GL_TRUE; }

void glBindFramebuffer(GLenum target, GLuint name) {
    if (target != GL_READ_FRAMEBUFFER) current->framebuffer = name;
    if (target != GL_DRAW_FRAMEBUFFER) current->read_framebuffer = name;
}
static void attach(GLenum target, GLenum attachment, GLenum face, GLuint name, GLint level, GLint layer) {
    GLuint to = target == GL_READ_FRAMEBUFFER ? current->read_framebuffer : current->framebuffer;
    const char *key = name_of("%04x", attachment);
    Table *state = &object_at(to, FRAMEBUFFER)->state;
    if (!name) set(state, key, "none");
    else set(state, key, "resource %d %04x level %d layer %d", object_at(name, TEXTURE)->resource, face, level, layer);
}
void glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum face, GLuint name, GLint level) { attach(target, attachment, face, name, level, 0); }
void glFramebufferTextureLayer(GLenum target, GLenum attachment, GLuint name, GLint level, GLint layer) { attach(target, attachment, 0, name, level, layer); }
void glDrawBuffers(GLsizei n, const GLenum *names) {
    char all[80] = "";
    for (GLsizei i = 0; i < n; ++i) snprintf(all + strlen(all), sizeof(all) - strlen(all), " %04x", names[i]);
    if (current->framebuffer) set(&object_at(current->framebuffer, FRAMEBUFFER)->state, "draw buffers", "%s", all);
}
void glReadBuffer(GLenum name) { (void)name; }
GLenum glCheckFramebufferStatus(GLenum target) { return (void)target, GL_FRAMEBUFFER_COMPLETE; }

// ---- Shaders and programs --------------------------------------------------------------------------

GLuint glCreateShader(GLenum type) { return (void)type, object_make(SHADER); }
GLuint glCreateProgram(void) {
    GLuint name = object_make(PROGRAM);
    objects[name].text = strdup("");
    return name;
}
void glShaderSource(GLuint name, GLsizei count, const GLchar *const *strings, const GLint *lengths) {
    Object *shader = object_at(name, SHADER);
    size_t size = 1;
    for (GLsizei i = 0; i < count; ++i) size += lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
    free(shader->text);
    shader->text = calloc(1, size);
    for (GLsizei i = 0, at = 0; i < count; ++i) {
        size_t length = lengths && lengths[i] >= 0 ? (size_t)lengths[i] : strlen(strings[i]);
        memcpy(shader->text + at, strings[i], length);
        at += (GLsizei)length;
    }
}
void glCompileShader(GLuint name) { (void)name; }
void glAttachShader(GLuint program, GLuint name) {
    Object *to = object_at(program, PROGRAM), *shader = object_at(name, SHADER);
    size_t before = strlen(to->text);
    to->text = realloc(to->text, before + strlen(shader->text) + 1);
    strcpy(to->text + before, shader->text);
}
void glLinkProgram(GLuint name) { (void)name; }
void glGetShaderiv(GLuint name, GLenum which, GLint *value) { (void)name, *value = which == GL_COMPILE_STATUS; }
void glGetProgramiv(GLuint name, GLenum which, GLint *value) { (void)name, *value = which == GL_LINK_STATUS; }
void glUseProgram(GLuint name) { current->program = name; }
void glBindAttribLocation(GLuint program, GLuint index, const GLchar *name) { (void)program, (void)index, (void)name; }

// Whether `name`, without an index, is a word of the program.
static int program_has(GLuint program, const char *name) {
    const char *text = object_at(program, PROGRAM)->text;
    size_t length = strcspn(name, "[");
    for (const char *at = text; (at = strstr(at, name_of("%.*s", (int)length, name))); at += length) {
        char after = at[length], before = at == text ? ' ' : at[-1];
#define WORD(c) (((c) >= '0' && (c) <= '9') || ((c) >= 'a' && (c) <= 'z') || ((c) >= 'A' && (c) <= 'Z') || (c) == '_')
        if (!WORD(after) && !WORD(before)) return 1;
    }
    return 0;
}

// Uniforms and blocks have the same number in every program.
static char known[256][48];
static GLint number_of(const char *name) {
    GLint i = 0;
    while (known[i][0] && strcmp(known[i], name)) ++i;
    if (i == 255) abort();
    snprintf(known[i], sizeof(known[i]), "%s", name);
    return i;
}
GLint glGetUniformLocation(GLuint program, const GLchar *name) { return program_has(program, name) ? number_of(name) : -1; }
GLuint glGetUniformBlockIndex(GLuint program, const GLchar *name) { return program_has(program, name) ? (GLuint)number_of(name) : GL_INVALID_INDEX; }
void glGetActiveUniformBlockiv(GLuint program, GLuint block, GLenum name, GLint *value) { (void)program, (void)block, (void)name, *value = 1024; }
void glUniformBlockBinding(GLuint program, GLuint block, GLuint binding) {
    set(&object_at(program, PROGRAM)->state, name_of("block %s", known[block]), "%u", binding);
}
GLint glGetAttribLocation(GLuint program, const GLchar *name) {
    return program_has(program, name) ? atoi(name + strcspn(name, "0123456789")) : -1;
}
static void uniform(GLint location, const void *bytes, size_t size) {
    if (location < 0) return;
    set(&object_at(current->program, PROGRAM)->state, name_of("uniform %s", known[location]), "%08x of %zu bytes", hash_of(bytes, size), size);
}
void glUniform1i(GLint location, GLint value) {
    if (location >= 0) set(&object_at(current->program, PROGRAM)->state, name_of("uniform %s", known[location]), "%d", value);
}
void glUniform1iv(GLint location, GLsizei count, const GLint *v) { uniform(location, v, (size_t)count * 4); }
void glUniform4uiv(GLint location, GLsizei count, const GLuint *v) { uniform(location, v, (size_t)count * 16); }
void glUniform4f(GLint location, GLfloat a, GLfloat b, GLfloat c, GLfloat d) { uniform(location, (GLfloat[]){a, b, c, d}, 16); }

// ---- Draws and clears ----------------------------------------------------------------------------

static int elements(void) { return current->element_buffer ? object_at(current->element_buffer, BUFFER)->resource : 0; }
void glDrawArrays(GLenum mode, GLint first, GLsizei count) { draw("draw %u %d %d", mode, first, count); }
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *at) { draw("draw %u %d of %d, %04x %p", mode, count, elements(), type, at); }
void glDrawRangeElements(GLenum mode, GLuint low, GLuint high, GLsizei count, GLenum type, const void *at) {
    (void)low, (void)high;
    glDrawElements(mode, count, type, at);
}
static void clear(const char *what, int depth) {
    say("clear %s\n", what);
    for (int i = 0; i < 3; ++i) say("  %s\n", current->clears[i]);
    say("  mask %s\n", get(&current->state, "color mask"));
    if (depth) say("  depth mask %s\n", get(&current->state, "depth mask"));
    if (matters("scissor")) say("  scissor %s\n", get(&current->state, "scissor"));
    say_framebuffer();
    event_end();
}
void glClear(GLbitfield mask) { clear(name_of("%x", mask), mask & GL_DEPTH_BUFFER_BIT); }
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { snprintf(current->clears[0], 96, "%g %g %g %g", r, g, b, a); }
void glClearDepthf(GLfloat depth) { snprintf(current->clears[1], 96, "%g", depth); }
void glClearStencil(GLint value) { snprintf(current->clears[2], 96, "%d", value); }
void glClearBufferfv(GLenum buffer, GLint index, const GLfloat *v) { clear(name_of("%04x %d: %g", buffer, index, v[0]), buffer == GL_DEPTH); }
void glFlush(void) {}
void glFinish(void) {}
static char fence;
GLsync glFenceSync(GLenum condition, GLbitfield flags) { return (void)condition, (void)flags, (GLsync)&fence; }
void glDeleteSync(GLsync sync) { (void)sync; }
GLenum glClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout) { return (void)sync, (void)flags, (void)timeout, GL_ALREADY_SIGNALED; }

// ---- Questions -------------------------------------------------------------------------------------

GLenum glGetError(void) { return GL_NO_ERROR; }
const GLubyte *glGetString(GLenum name) {
    return (const GLubyte *)(name == GL_VERSION ? "OpenGL ES 3.0 (model)" : name == GL_SHADING_LANGUAGE_VERSION ? "OpenGL ES GLSL ES 3.00" : "model");
}
const GLubyte *glGetStringi(GLenum name, GLuint index) { return (void)name, (void)index, NULL; }
void glGetIntegerv(GLenum name, GLint *value) {
    switch (name) {
    case GL_MAX_DRAW_BUFFERS: *value = 8; break;
    case GL_MAX_VERTEX_ATTRIBS: *value = 16; break;
    case GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS: *value = 32; break;
    case GL_MAX_TEXTURE_SIZE: case GL_MAX_3D_TEXTURE_SIZE: case GL_MAX_CUBE_MAP_TEXTURE_SIZE: *value = 4096; break;
    case GL_MAX_ARRAY_TEXTURE_LAYERS: *value = 256; break;
    case GL_MAX_UNIFORM_BLOCK_SIZE: *value = 16384; break;
    case GL_MAX_VERTEX_UNIFORM_BLOCKS: *value = 12; break;
    case GL_MAX_VERTEX_UNIFORM_COMPONENTS: case GL_MAX_FRAGMENT_UNIFORM_COMPONENTS: *value = 1024; break;
    case GL_MAX_VERTEX_OUTPUT_COMPONENTS: *value = 64; break;
    case GL_MAX_SAMPLES: *value = 4; break;
    case GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT: *value = 256; break;
    case GL_DRAW_FRAMEBUFFER_BINDING: *value = (GLint)current->framebuffer; break;
    default: *value = 0; break;
    }
}
void glGetFloatv(GLenum name, GLfloat *value) { (void)name, value[0] = value[1] = 1; }
void glGetInteger64v(GLenum name, GLint64 *value) { (void)name, *value = 0; }

// ---- Contexts ---------------------------------------------------------------------------------------

static int make_current(void *ctx, uintptr_t context) {
    (void)ctx;
    current = context ? &contexts[context] : NULL;
    return 0;
}

static uintptr_t create(void *ctx, int major, int minor, int shared) {
    (void)ctx, (void)shared;
    if (major != 3 || minor) return 0;
    uintptr_t id = 1;
    while (id < 32 && contexts[id].live) ++id;
    if (id == 32) return 0;
    contexts[id] = (Context){.live = 1};
    Context *before = current;
    current = &contexts[id];
    // GL's initial state, as its own commands set it.
    static const GLenum caps[] = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_POLYGON_OFFSET_FILL, GL_SCISSOR_TEST, GL_STENCIL_TEST,
                                  GL_RASTERIZER_DISCARD, GL_SAMPLE_ALPHA_TO_COVERAGE, GL_PRIMITIVE_RESTART_FIXED_INDEX,
                                  GL_SAMPLE_COVERAGE};
    for (unsigned i = 0; i < sizeof(caps) / sizeof(caps[0]); ++i) glDisable(caps[i]);
    glEnable(GL_DITHER);
    glBlendColor(0, 0, 0, 0), glBlendEquation(GL_FUNC_ADD), glBlendFuncSeparate(GL_ONE, GL_ZERO, GL_ONE, GL_ZERO);
    glColorMask(1, 1, 1, 1), glCullFace(GL_BACK), glDepthFunc(GL_LESS), glDepthMask(1), glDepthRangefOES(0, 1);
    glFrontFace(GL_CCW), glLineWidth(1), glPolygonOffset(0, 0), glScissor(0, 0, 0, 0), glViewport(0, 0, 0, 0);
    glStencilFunc(GL_ALWAYS, 0, ~0u), glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP), glStencilMask(~0u);
    glClearColor(0, 0, 0, 0), glClearDepthf(1), glClearStencil(0);
    current = before;
    return id;
}

static void destroy(void *ctx, uintptr_t context) {
    (void)ctx;
    if (current == &contexts[context]) current = NULL;
    free(contexts[context].state.items);
    contexts[context] = (Context){0};
}

const HostGlContexts gl_model = {.create = create, .destroy = destroy, .make_current = make_current};

// ---- What of Mesa's operating system layer the renderer calls -----------------------------------------
// vmia.wasm links none of it (its linker drops the callers); here nothing of the environment is read.

void os_log_message(const char *message);
void os_log_message(const char *message) { fputs(message, stderr); }
const char *os_get_option(const char *name);
const char *os_get_option(const char *name) { return (void)name, NULL; }
int os_dupfd_cloexec(int fd);
int os_dupfd_cloexec(int fd) { return (void)fd, -1; }
