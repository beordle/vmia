#ifndef ELF_RUNTIME_CORE_GPU_VIRGL_WIRE_H
#define ELF_RUNTIME_CORE_GPU_VIRGL_WIRE_H

// The virgl command stream, as far as core reads it: what a guest's Mesa writes with
// VIRTGPU_EXECBUFFER and the host's renderer runs (refactor/41-gpu.md, section 6). A command is a
// header word, (command) | (object type) << 8 | (words that follow) << 16, and those words. The
// numbers are the renderer's own (third_party/virglrenderer/src/virgl_protocol.h, p_defines.h,
// p_state.h), which core does not include; tests/gpu/wire_matches.c asserts that they agree.

#include <stdint.h>

enum {
    VIRGL_NOP = 0, VIRGL_CREATE_OBJECT = 1, VIRGL_BIND_OBJECT = 2, VIRGL_DESTROY_OBJECT = 3,
    VIRGL_SET_VIEWPORTS = 4, VIRGL_SET_FRAMEBUFFER = 5, VIRGL_SET_VERTEX_BUFFERS = 6, VIRGL_CLEAR = 7,
    VIRGL_DRAW = 8, VIRGL_INLINE_WRITE = 9, VIRGL_SET_SAMPLER_VIEWS = 10, VIRGL_SET_INDEX_BUFFER = 11,
    VIRGL_SET_CONSTANTS = 12, VIRGL_SET_STENCIL = 13, VIRGL_SET_BLEND_COLOR = 14, VIRGL_SET_SCISSORS = 15,
    VIRGL_BLIT = 16, VIRGL_COPY_REGION = 17, VIRGL_BIND_SAMPLER_STATES = 18, VIRGL_BEGIN_QUERY = 19,
    VIRGL_END_QUERY = 20, VIRGL_GET_QUERY_RESULT = 21, VIRGL_SET_POLYGON_STIPPLE = 22, VIRGL_SET_CLIP = 23,
    VIRGL_SET_SAMPLE_MASK = 24, VIRGL_SET_STREAMOUT_TARGETS = 25, VIRGL_SET_RENDER_CONDITION = 26,
    VIRGL_SET_UNIFORM_BUFFER = 27, VIRGL_SET_SUB_CONTEXT = 28, VIRGL_CREATE_SUB_CONTEXT = 29,
    VIRGL_DESTROY_SUB_CONTEXT = 30, VIRGL_BIND_SHADER = 31, VIRGL_SET_TESS = 32, VIRGL_SET_MIN_SAMPLES = 33,
    VIRGL_SET_SHADER_BUFFERS = 34, VIRGL_SET_SHADER_IMAGES = 35, VIRGL_MEMORY_BARRIER = 36, VIRGL_LAUNCH_GRID = 37,
    VIRGL_SET_FRAMEBUFFER_NO_ATTACH = 38, VIRGL_TEXTURE_BARRIER = 39, VIRGL_SET_ATOMIC_BUFFERS = 40,
    VIRGL_SET_DEBUG_FLAGS = 41, VIRGL_GET_QUERY_RESULT_BUFFER = 42, VIRGL_TRANSFER = 43, VIRGL_END_TRANSFERS = 44,
    VIRGL_COPY_TRANSFER = 45, VIRGL_SET_TWEAK = 46, VIRGL_CLEAR_TEXTURE = 47, VIRGL_RESOURCE_CREATE = 48,
    VIRGL_RESOURCE_SET_TYPE = 49, VIRGL_GET_MEMORY_INFO = 50, VIRGL_STRING_MARKER = 51, VIRGL_LINK_SHADER = 52,
    VIRGL_VIDEO_FIRST = 53, VIRGL_VIDEO_LAST = 61, VIRGL_CLEAR_SURFACE = 62, VIRGL_GET_RESOURCE_LAYOUT = 63,
    VIRGL_COMMANDS = 64,
};

enum {
    VIRGL_BLEND = 1, VIRGL_RASTERIZER = 2, VIRGL_DSA = 3, VIRGL_SHADER = 4, VIRGL_VERTEX_ELEMENTS = 5,
    VIRGL_SAMPLER_VIEW = 6, VIRGL_SAMPLER_STATE = 7, VIRGL_SURFACE = 8, VIRGL_QUERY = 9, VIRGL_STREAMOUT_TARGET = 10,
    VIRGL_MSAA_SURFACE = 11,
};

enum {
    VIRGL_STAGES = 6, // vertex, fragment, geometry, tessellation control and evaluation, compute
    VIRGL_STAGE_COMPUTE = 5,
    VIRGL_SAMPLERS_MAX = 32,
    VIRGL_VIEWS_MAX = 128, // sampler views of a stage
    VIRGL_UNIFORM_BUFFERS_MAX = 32,
    VIRGL_VERTEX_BUFFERS_MAX = 32,
    VIRGL_COLOR_BUFFERS_MAX = 8,
    VIRGL_VIEWPORTS_MAX = 16,
    VIRGL_STREAMOUT_MAX = 16,
    VIRGL_STREAMOUT_OUTPUTS_MAX = 64,
    VIRGL_TWEAKS = 3,
    VIRGL_COMMAND_WORDS_MAX = 0xffff, // after the header

    VIRGL_RASTERIZER_WORDS = 9,
    VIRGL_RASTERIZER_HALF_Z = 1 << 2, // of its first word after the handle

    // CREATE_OBJECT of a shader: handle, stage, length, tokens, outputs, then for outputs 4 strides
    // and two words of each, then the text. The length is the text's whole one in bytes; with
    // SHADER_CONTINUES it is where this part of the text goes, of a shader whose first part came.
    VIRGL_SHADER_STAGE = 1, VIRGL_SHADER_LENGTH = 2, VIRGL_SHADER_TOKENS = 3, VIRGL_SHADER_OUTPUTS = 4,
    VIRGL_SHADER_HEAD = 5,
};
#define VIRGL_SHADER_CONTINUES (UINT32_C(1) << 31)

#define VIRGL_HEADER(command, object, words) ((uint32_t)(command) | (uint32_t)(object) << 8 | (uint32_t)(words) << 16)

typedef struct {
    uint8_t command, object;
    uint16_t length;      // of `args`, words
    const uint32_t *args; // what follows the header
} VirglCommand;

// The command at word `*at` of the `count` at `words`, and moves `*at` past it: 1; 0 at the end;
// -1 where the renderer stops reading, at a number that is no command or a length past the end.
static inline int virgl_next(const uint32_t *words, uint32_t count, uint32_t *at, VirglCommand *out) {
    if (*at >= count) return 0;
    uint32_t header = words[*at], length = header >> 16;
    if ((header & 0xff) >= VIRGL_COMMANDS || length > count - *at - 1) return -1;
    *out = (VirglCommand){(uint8_t)header, (uint8_t)(header >> 8), (uint16_t)length, words + *at + 1};
    *at += 1 + length;
    return 1;
}

#endif
