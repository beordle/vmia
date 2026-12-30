#ifndef VMIA_TESTS_CORE_VIRGL_STREAM_H
#define VMIA_TESTS_CORE_VIRGL_STREAM_H

// Virgl command streams for the tests of the ledger: a writer, and random streams that the renderer
// takes without an error (core/gpu/virgl_wire.h).

#include "core/gpu/virgl_wire.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t words[1 << 18];
    uint32_t count;
} Stream;

static inline void stream_put(Stream *s, int command, int object, const uint32_t *args, uint32_t count) {
    if (s->count + 1 + count > sizeof(s->words) / 4) abort();
    s->words[s->count++] = VIRGL_HEADER(command, object, count);
    if (count) memcpy(s->words + s->count, args, (size_t)count * 4);
    s->count += count;
}
#define PUT_OBJECT(s, command, object, ...) \
    stream_put(s, command, object, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / 4)
#define PUT(s, command, ...) PUT_OBJECT(s, command, 0, __VA_ARGS__)

#define FLOAT_1 0x3f800000u

// Text of a shader the renderer parses, padded with spaces to `length` bytes at least.
static const char vertex_text[] = "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL CONST[0]\n  0: MUL OUT[0], IN[0], CONST[0]\n  1: END\n";
static const char fragment_text[] =
    "FRAG\nDCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SAMP[1]\nDCL SVIEW[0], 2D, FLOAT\nDCL SVIEW[1], 2D, FLOAT\nDCL CONST[0..7]\n"
    "DCL CONST[1][0]\nDCL TEMP[0..1]\n  0: TEX TEMP[0], CONST[0], SAMP[0], 2D\n  1: TEX TEMP[1], CONST[7], SAMP[1], 2D\n"
    "  2: MAD TEMP[0], TEMP[0], CONST[1][0], TEMP[1]\n  3: MOV OUT[0], TEMP[0]\n  4: END\n";

// A shader's create in parts of at most `part` words of text; `first`..`last` of the parts only.
static inline void put_shader(Stream *s, uint32_t handle, uint32_t stage, uint32_t length, uint32_t part, uint32_t first,
                              uint32_t last) {
    static uint32_t text[1 << 17];
    const char *source = stage ? fragment_text : vertex_text;
    size_t size = strlen(source) + 1;
    if (length < size) length = (uint32_t)size;
    if (length > sizeof(text)) abort();
    memset(text, ' ', (length + 3) & ~3u);
    memcpy(text, source, 5);
    memcpy((char *)text + length - (size - 5), source + 5, size - 5);
    memset((char *)text + length, 0, -length & 3);
    uint32_t words = (length + 3) / 4;
    for (uint32_t index = 0, at = 0; at < words; ++index, at += part) {
        if (index < first || index > last) continue;
        uint32_t count = words - at < part ? words - at : part;
        static uint32_t args[VIRGL_COMMAND_WORDS_MAX];
        args[0] = handle, args[1] = stage, args[2] = at ? VIRGL_SHADER_CONTINUES | at * 4 : length;
        args[3] = at + count == words ? 300 : 1, args[4] = 0; // the last part's count is the one that holds
        memcpy(args + VIRGL_SHADER_HEAD, text + at, (size_t)count * 4);
        stream_put(s, VIRGL_CREATE_OBJECT, VIRGL_SHADER, args, VIRGL_SHADER_HEAD + count);
    }
}

// ---- Random streams ----------------------------------------------------------------------------

// The resources that random streams name, which the test makes: textures (2D, 4 levels, renderable),
// then buffers.
enum { RANDOM_TEXTURES = 4, RANDOM_BUFFERS = 4, RANDOM_HANDLES = 24, RANDOM_SUBS = 3, RANDOM_OWN = 100 }; // from RANDOM_OWN on: random_draw's handles

typedef struct {
    uint32_t seed;
    uint32_t first;     // the resources before the stream's: its textures are first + 1 on
    uint32_t viewports; // the host's: 1 of OpenGL ES 3.0, at most 16
    uint32_t sub;
    uint8_t subs[RANDOM_SUBS];
    uint8_t types[RANDOM_SUBS][RANDOM_OWN + 10], stages[RANDOM_SUBS][RANDOM_HANDLES + 1];
    uint8_t shaders[RANDOM_SUBS][2], vertices[RANDOM_SUBS], indices[RANDOM_SUBS]; // whether a draw finds them
    uint32_t bound[RANDOM_SUBS][VIRGL_VERTEX_ELEMENTS + 1]; // the object in each slot, 0 when it is gone
    uint32_t views[RANDOM_SUBS][4], samplers[RANDOM_SUBS][4]; // of the fragment stage: what the first slots hold
    uint32_t uniforms[RANDOM_SUBS]; // the buffer of the fragment shader's block
    uint8_t constants[RANDOM_SUBS][2]; // whether the renderer holds all a shader reads: it does not look
} Random;

static inline uint32_t random_of(Random *r, uint32_t below) {
    r->seed ^= r->seed << 13, r->seed ^= r->seed >> 17, r->seed ^= r->seed << 5;
    return r->seed % below;
}

static inline uint32_t random_handle(Random *r, uint8_t type) {
    for (int tries = 0; tries < 40; ++tries) {
        uint32_t handle = 1 + random_of(r, RANDOM_HANDLES);
        if (r->types[r->sub][handle] == type) return handle;
    }
    return 0;
}

static inline void random_bind(Random *r, Stream *s, uint8_t type, uint32_t handle) {
    PUT_OBJECT(s, VIRGL_BIND_OBJECT, type, handle);
    r->bound[r->sub][type] = handle;
}

// `handle` stops naming what it does: a depth and stencil state, or vertex elements, leave their
// slot, and the samplers after a sampler that goes move down.
static inline void random_forget(Random *r, uint32_t handle) {
    static const uint8_t leave[] = {VIRGL_DSA, VIRGL_VERTEX_ELEMENTS};
    for (int i = 0; i < 2; ++i)
        if (r->types[r->sub][handle] == leave[i] && r->bound[r->sub][leave[i]] == handle) r->bound[r->sub][leave[i]] = 0;
    if (r->types[r->sub][handle] == VIRGL_SAMPLER_STATE) {
        uint32_t *slots = r->samplers[r->sub], kept = 0;
        for (int i = 0; i < 4; ++i)
            if (slots[i] != handle) slots[kept++] = slots[i];
        while (kept < 4) slots[kept++] = 0;
    }
    r->types[r->sub][handle] = 0;
}

// Sets `count` slots from `start` on of the views or the samplers of a stage; views empty the rest.
static inline void random_slots(Random *r, Stream *s, uint8_t type, uint32_t stage, uint32_t start, uint32_t count,
                                const uint32_t *handles) {
    uint32_t args[2 + 8] = {stage, start}, *slots = type == VIRGL_SAMPLER_VIEW ? r->views[r->sub] : r->samplers[r->sub];
    memcpy(args + 2, handles, count * 4);
    stream_put(s, type == VIRGL_SAMPLER_VIEW ? VIRGL_SET_SAMPLER_VIEWS : VIRGL_BIND_SAMPLER_STATES, 0, args, 2 + count);
    if (stage != 1) return;
    for (uint32_t i = start; i < 4; ++i) {
        if (i < start + count) slots[i] = handles[i - start] == 77 ? 0 : handles[i - start]; // 77 names nothing
        else if (type == VIRGL_SAMPLER_VIEW) slots[i] = 0;
    }
}

static inline void random_create(Random *r, Stream *s) {
    static const uint8_t types[] = {VIRGL_BLEND, VIRGL_RASTERIZER, VIRGL_DSA, VIRGL_SHADER, VIRGL_SHADER, VIRGL_VERTEX_ELEMENTS,
                                    VIRGL_SAMPLER_VIEW, VIRGL_SAMPLER_VIEW, VIRGL_SAMPLER_STATE, VIRGL_SURFACE};
    uint32_t handle = 1 + random_of(r, RANDOM_HANDLES), type = types[random_of(r, sizeof(types))];
    uint32_t texture = r->first + 1 + random_of(r, RANDOM_TEXTURES), level = random_of(r, 4);
    random_forget(r, handle);
    r->types[r->sub][handle] = (uint8_t)type;
    switch (type) {
    case VIRGL_BLEND: {
        uint32_t rt = random_of(r, 2) | (random_of(r, 16) << 27) | 1u << 4 | 1u << 9 | 1u << 17 | 1u << 22;
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, type, handle, random_of(r, 2) << 2, 0, rt, 0, 0, 0, 0, 0, 0, 0);
        break;
    }
    case VIRGL_RASTERIZER:
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, type, handle,
                   random_of(r, 2) << 1 | random_of(r, 2) << 2 | random_of(r, 4) << 8 | random_of(r, 2) << 14 | random_of(r, 2) << 15,
                   FLOAT_1, 0, 0, FLOAT_1, 0, 0, 0);
        break;
    case VIRGL_DSA: PUT_OBJECT(s, VIRGL_CREATE_OBJECT, type, handle, random_of(r, 32), random_of(r, 8), 0, 0); break;
    case VIRGL_SHADER: {
        uint32_t stage = random_of(r, 2);
        r->stages[r->sub][handle] = (uint8_t)stage;
        put_shader(s, handle, stage, 60 + random_of(r, 200), 10 + random_of(r, 60), 0, UINT32_MAX);
        break;
    }
    case VIRGL_VERTEX_ELEMENTS:
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, type, handle, random_of(r, 4) * 4, 0, random_of(r, 4), 31 /* R32G32B32A32_FLOAT */);
        break;
    case VIRGL_SAMPLER_VIEW:
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, type, handle, texture, 67 /* R8G8B8A8_UNORM */ | 2u << 24, 0, level | 3u << 8,
                   random_of(r, 4) | 1 << 3 | 2 << 6 | 3 << 9);
        break;
    case VIRGL_SAMPLER_STATE:
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, type, handle, random_of(r, 3), 0, 0, FLOAT_1, 0, 0, 0, 0);
        break;
    case VIRGL_SURFACE: PUT_OBJECT(s, VIRGL_CREATE_OBJECT, type, handle, texture, 67, level, 0); break;
    }
}

// One more command (or the parts of a shader) that the renderer takes.
static inline void random_command(Random *r, Stream *s) {
    uint32_t stage = random_of(r, 2), buffer = random_of(r, 3) ? r->first + 1 + RANDOM_TEXTURES + random_of(r, RANDOM_BUFFERS) : 0;
    uint32_t args[110] = {0}, count, start;
    switch (random_of(r, 34)) {
    default: random_create(r, s); break; // from 22 on
    case 0: {
        uint32_t handle = 1 + random_of(r, RANDOM_HANDLES);
        PUT_OBJECT(s, VIRGL_DESTROY_OBJECT, 1 + random_of(r, 8), handle);
        random_forget(r, handle);
        break;
    }
    case 1: case 2: {
        static const uint8_t types[] = {VIRGL_BLEND, VIRGL_RASTERIZER, VIRGL_RASTERIZER, VIRGL_DSA, VIRGL_VERTEX_ELEMENTS};
        uint8_t type = types[random_of(r, sizeof(types))];
        random_bind(r, s, type, random_of(r, 5) ? random_handle(r, type) : 0);
        break;
    }
    case 3: {
        uint32_t handle = random_of(r, 6) ? random_handle(r, VIRGL_SHADER) : 0;
        PUT(s, VIRGL_BIND_SHADER, handle, stage);
        if (!handle || r->stages[r->sub][handle] == stage) r->shaders[r->sub][stage] = handle != 0;
        break;
    }
    case 4:
        start = random_of(r, 6), count = random_of(r, 8);
        for (uint32_t i = 0; i < count; ++i) args[i] = random_of(r, 4) ? random_handle(r, VIRGL_SAMPLER_STATE) : 77;
        random_slots(r, s, VIRGL_SAMPLER_STATE, stage, start, count, args);
        break;
    case 5: case 6: case 7:
        start = random_of(r, 4), count = random_of(r, 6);
        for (uint32_t i = 0; i < count; ++i) args[i] = random_of(r, 5) ? random_handle(r, VIRGL_SAMPLER_VIEW) : 0;
        random_slots(r, s, VIRGL_SAMPLER_VIEW, stage, start, count, args);
        break;
    case 8: {
        args[2] = random_handle(r, VIRGL_SURFACE), args[3] = random_of(r, 2) ? random_handle(r, VIRGL_SURFACE) : 0;
        args[0] = args[2] ? 1 + random_of(r, 2) : 0, args[1] = 0;
        stream_put(s, VIRGL_SET_FRAMEBUFFER, 0, args, 2 + args[0]);
        break;
    }
    case 9: case 10:
        args[0] = r->viewports > 1 ? random_of(r, 3) : 0, count = r->viewports > 1 ? 1 + random_of(r, 3) : 1;
        for (uint32_t i = 0; i < 6 * count; ++i) {
            float value = (float)random_of(r, 64) + 1, sign = random_of(r, 4) ? 1 : -1;
            value *= i % 6 == 1 ? sign : 1;
            memcpy(&args[1 + i], &value, 4);
        }
        stream_put(s, VIRGL_SET_VIEWPORTS, 0, args, 1 + 6 * count);
        break;
    case 11: PUT(s, VIRGL_SET_SCISSORS, random_of(r, r->viewports), random_of(r, 64), 64 + random_of(r, 64)); break;
    case 12:
        count = random_of(r, 5);
        for (uint32_t i = 0; i < count; ++i) {
            args[3 * i] = random_of(r, 5) * 4, args[3 * i + 1] = random_of(r, 9) * 4;
            args[3 * i + 2] = random_of(r, 4) ? r->first + 1 + RANDOM_TEXTURES + random_of(r, RANDOM_BUFFERS) : 0;
        }
        stream_put(s, VIRGL_SET_VERTEX_BUFFERS, 0, args, 3 * count);
        r->vertices[r->sub] = count == 4 && args[2] && args[5] && args[8] && args[11];
        break;
    case 13:
        r->indices[r->sub] = random_of(r, 3) && buffer;
        if (r->indices[r->sub]) PUT(s, VIRGL_SET_INDEX_BUFFER, buffer, 2, random_of(r, 8) * 2);
        else PUT(s, VIRGL_SET_INDEX_BUFFER, 0);
        break;
    case 14:
        start = random_of(r, 4);
        PUT(s, VIRGL_SET_UNIFORM_BUFFER, stage, start, random_of(r, 4) * 256, 64, buffer);
        if (stage == 1 && start == 1) r->uniforms[r->sub] = buffer;
        break;
    case 15: case 16:
        args[0] = stage, args[1] = 0, count = random_of(r, 70) + (r->constants[r->sub][stage] ? 0 : 32);
        r->constants[r->sub][stage] = 1;
        for (uint32_t i = 0; i < count; ++i) {
            float value = (float)random_of(r, 1000) / 250 - 2;
            memcpy(&args[2 + i], &value, 4);
        }
        stream_put(s, VIRGL_SET_CONSTANTS, 0, args, 2 + count);
        break;
    case 17: PUT(s, VIRGL_SET_STENCIL, random_of(r, 65536)); break;
    case 18: PUT(s, VIRGL_SET_BLEND_COLOR, FLOAT_1, 0, random_of(r, 2) * FLOAT_1, 0); break;
    case 19: PUT(s, VIRGL_SET_TWEAK, random_of(r, 4), 1 + random_of(r, 9)); break;
    case 20: {
        uint32_t sub = random_of(r, RANDOM_SUBS);
        if (sub && !r->subs[sub]) {
            PUT(s, VIRGL_CREATE_SUB_CONTEXT, sub);
            r->subs[sub] = 1, r->sub = sub;
        } else if (sub && !random_of(r, 6)) {
            PUT(s, VIRGL_DESTROY_SUB_CONTEXT, sub);
            r->subs[sub] = 0;
            memset(r->types[sub], 0, sizeof(r->types[sub]));
            memset(r->shaders[sub], 0, sizeof(r->shaders[sub]));
            memset(r->bound[sub], 0, sizeof(r->bound[sub]));
            memset(r->views[sub], 0, sizeof(r->views[sub]));
            memset(r->samplers[sub], 0, sizeof(r->samplers[sub]));
            memset(r->constants[sub], 0, sizeof(r->constants[sub]));
            r->vertices[sub] = r->indices[sub] = 0;
            r->uniforms[sub] = 0;
            if (r->sub == sub) r->sub = 0;
        } else {
            PUT(s, VIRGL_SET_SUB_CONTEXT, sub);
            r->sub = sub;
        }
        break;
    }
    case 21:
        for (uint32_t i = 0; i < 32; ++i) args[i] = random_of(r, 100);
        stream_put(s, random_of(r, 2) ? VIRGL_SET_CLIP : VIRGL_SET_POLYGON_STIPPLE, 0, args, 32);
        break;
    }
}

// Binds something in most of the slots a draw looks at, and then takes some of it away again.
static inline void random_arm(Random *r, Stream *s) {
    static const uint8_t bound[] = {VIRGL_BLEND, VIRGL_RASTERIZER, VIRGL_DSA, VIRGL_VERTEX_ELEMENTS};
    uint32_t args[6];
    for (int i = 0; i < 10; ++i) random_create(r, s);
    for (uint32_t i = 0; i < sizeof(bound); ++i) {
        uint32_t handle = random_handle(r, bound[i]);
        if (handle) random_bind(r, s, bound[i], handle);
    }
    for (int type = VIRGL_SAMPLER_VIEW; type <= VIRGL_SAMPLER_STATE; ++type) {
        for (uint32_t i = 0; i < 4; ++i) args[i] = random_handle(r, (uint8_t)type);
        random_slots(r, s, (uint8_t)type, 1, 0, 4, args);
    }
    for (int i = 0; i < 6; ++i) {
        uint32_t handle = 1 + random_of(r, RANDOM_HANDLES);
        if (random_of(r, 2)) {
            random_command(r, s);
        } else if (random_of(r, 2)) {
            PUT_OBJECT(s, VIRGL_DESTROY_OBJECT, 0, handle);
            random_forget(r, handle);
        } else {
            random_bind(r, s, bound[random_of(r, sizeof(bound))], 0);
        }
    }
}

// A draw or a clear, and before it what it cannot do without.
static inline void random_draw(Random *r, Stream *s) {
    if (!random_of(r, 5)) {
        PUT(s, VIRGL_CLEAR, 1u << 2, FLOAT_1, 0, random_of(r, 9) * FLOAT_1 / 8, 0, 0, 0, 0);
        return;
    }
    for (uint32_t stage = 0; stage < 2; ++stage) {
        if (r->shaders[r->sub][stage]) continue;
        put_shader(s, RANDOM_OWN + stage, stage, 0, 1000, 0, 0);
        PUT(s, VIRGL_BIND_SHADER, RANDOM_OWN + stage, stage);
        r->shaders[r->sub][stage] = 1;
    }
    if (!r->uniforms[r->sub]) {
        r->uniforms[r->sub] = r->first + 1 + RANDOM_TEXTURES + random_of(r, RANDOM_BUFFERS);
        PUT(s, VIRGL_SET_UNIFORM_BUFFER, 1, 1, 0, 64, r->uniforms[r->sub]);
    }
    if (!r->views[r->sub][0] || !r->views[r->sub][1]) {
        const uint32_t handles[2] = {RANDOM_OWN + 6, RANDOM_OWN + 7};
        for (uint32_t i = 0; i < 2; ++i)
            PUT_OBJECT(s, VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, handles[i], r->first + 1 + random_of(r, RANDOM_TEXTURES), 67 | 2u << 24, 0,
                       3u << 8, 1 << 3 | 2 << 6 | 3 << 9);
        random_slots(r, s, VIRGL_SAMPLER_VIEW, 1, 0, 2, handles);
    }
    if (!r->samplers[r->sub][0] || !r->samplers[r->sub][1]) {
        // Made anew it is gone from the slots.
        const uint32_t handles[2] = {RANDOM_OWN + 8, RANDOM_OWN + 8};
        random_forget(r, RANDOM_OWN + 8);
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_STATE, RANDOM_OWN + 8, 0, 0, 0, FLOAT_1, 0, 0, 0, 0);
        r->types[r->sub][RANDOM_OWN + 8] = VIRGL_SAMPLER_STATE;
        random_slots(r, s, VIRGL_SAMPLER_STATE, 1, 0, 2, handles);
    }
    if (!r->bound[r->sub][VIRGL_BLEND]) {
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, VIRGL_BLEND, RANDOM_OWN + 2, 0, 0, 15u << 27, 0, 0, 0, 0, 0, 0, 0);
        random_bind(r, s, VIRGL_BLEND, RANDOM_OWN + 2);
    }
    if (!r->bound[r->sub][VIRGL_RASTERIZER]) {
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, VIRGL_RASTERIZER, RANDOM_OWN + 3, 1 << 1, FLOAT_1, 0, 0, FLOAT_1, 0, 0, 0);
        random_bind(r, s, VIRGL_RASTERIZER, RANDOM_OWN + 3);
    }
    if (!r->bound[r->sub][VIRGL_DSA]) {
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, VIRGL_DSA, RANDOM_OWN + 4, 0, 0, 0, 0);
        random_bind(r, s, VIRGL_DSA, RANDOM_OWN + 4);
    }
    if (!r->bound[r->sub][VIRGL_VERTEX_ELEMENTS]) {
        PUT_OBJECT(s, VIRGL_CREATE_OBJECT, VIRGL_VERTEX_ELEMENTS, RANDOM_OWN + 5, 0, 0, 0, 31);
        random_bind(r, s, VIRGL_VERTEX_ELEMENTS, RANDOM_OWN + 5);
    }
    if (!r->vertices[r->sub]) {
        uint32_t args[12];
        for (uint32_t i = 0; i < 4; ++i)
            args[3 * i] = random_of(r, 5) * 4, args[3 * i + 1] = i * 4, args[3 * i + 2] = r->first + 1 + RANDOM_TEXTURES + random_of(r, RANDOM_BUFFERS);
        stream_put(s, VIRGL_SET_VERTEX_BUFFERS, 0, args, 12);
        r->vertices[r->sub] = 1;
    }
    uint32_t mode = random_of(r, 4) ? 4 : 0;
    PUT(s, VIRGL_DRAW, 0, 3, mode, r->indices[r->sub] && random_of(r, 2), 0, 0, 0, 0, 0, 0, UINT32_MAX, 0);
}

#endif
