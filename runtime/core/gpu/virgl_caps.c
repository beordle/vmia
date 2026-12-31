#include "virgl_caps.h"

#include <string.h>

typedef enum {
    BITS,      // each is a thing it can do
    MOST,      // the larger, the better
    LEAST,     // the smaller, the better
    MOST_I, LEAST_I, MOST_F, LEAST_F, // of signed numbers and floats
    ALIGNMENT, // the smaller, the better; 0 where there is no such buffer
    MODES,     // `capability_bits`: two of them say how the host is, not what it can do
    TOLD,      // says something about the host that no program depends on
    NEVER,     // video codecs, which no host of vmia has
} Rule;

// The host runs GLES; colours of BGRA sRGB formats come with red and blue swapped.
enum { MODE_BITS = 1 << 19 | 1 << 29 };

static const struct {
    uint16_t words;
    uint8_t rule;
    const char *name;
} fields[] = {
    {1, MOST, "capability version"}, {16, BITS, "texture format"}, {16, BITS, "colour format to draw to"},
    {16, BITS, "depth format"}, {16, BITS, "vertex format"}, {1, BITS, "feature"}, {1, MOST, "shading language version"},
    {1, MOST, "number of texture array layers"}, {1, MOST, "number of transform feedback buffers"},
    {1, MOST, "number of dual source targets"}, {1, MOST, "number of colour buffers"}, {1, MOST, "number of samples"},
    {1, BITS, "kind of primitive"}, {1, MOST, "size of buffer textures"}, {1, MOST, "number of uniform blocks"},
    {1, MOST, "number of viewports"}, {1, MOST, "texture gather"},
    // version 2
    {1, LEAST_F, "point size"}, {1, MOST_F, "point size"}, {1, LEAST_F, "point size"}, {1, MOST_F, "point size"},
    {1, LEAST_F, "line width"}, {1, MOST_F, "line width"}, {1, LEAST_F, "line width"}, {1, MOST_F, "line width"},
    {1, MOST_F, "level of detail bias"}, {2, MOST, "geometry shader output"}, {1, MOST, "number of vertex outputs"},
    {1, MOST, "number of vertex attributes"}, {1, MOST, "number of patch varyings"}, {1, LEAST_I, "texel offset"},
    {1, MOST_I, "texel offset"}, {1, LEAST_I, "gather offset"}, {1, MOST_I, "gather offset"},
    {3, ALIGNMENT, "alignment of buffer offsets"}, {1, MODES, "feature"}, {8, TOLD, NULL /* sample locations */},
    {1, MOST, "stride of vertex attributes"}, {2, MOST, "number of shader buffers"}, {3, MOST, "number of shader images"},
    {8, MOST, "compute shader size"}, {3, MOST, "size of textures"}, {1, MOST, "number of shader buffers"},
    {14, MOST, "number of atomic counters"}, {1, MOST, "renderer version"}, {16, BITS, "format to read back"},
    {16, BITS, "format to show"}, {1, BITS, "feature"}, {1, TOLD, NULL /* memory */}, {16, TOLD, NULL /* name */},
    {1, MOST_F, "anisotropy"}, {1, MOST, "number of samplers"}, {16, BITS, "multisample format"},
    {6, MOST, "size of uniforms"}, {1 + 32 * 4, NEVER, "video codec"}, {1, MOST, "size of uniform blocks"},
    {2, MOST, "tessellation output"}, {6, MOST, "number of shader buffers"},
};

static float real(uint32_t word) {
    float value;
    memcpy(&value, &word, sizeof(value));
    return value;
}

// Whether `a` can do as much as `b`, of the rules that order.
static int as_good(uint8_t rule, uint32_t a, uint32_t b) {
    switch ((Rule)rule) {
    case MOST: return a >= b;
    case LEAST: return a <= b;
    case MOST_I: return (int32_t)a >= (int32_t)b;
    case LEAST_I: return (int32_t)a <= (int32_t)b;
    case MOST_F: return real(a) >= real(b);
    case LEAST_F: return real(a) <= real(b);
    case ALIGNMENT: return !b || (a && a <= b);
    default: return 1;
    }
}

static uint32_t limited(uint8_t rule, uint32_t cap, uint32_t limit) {
    if (rule == BITS) return cap & limit;
    if (rule == MODES) return cap & (limit | MODE_BITS);
    if (rule == NEVER) return 0;
    return as_good(rule, cap, limit) ? (rule == TOLD ? cap : limit) : cap;
}

static int missing(uint8_t rule, uint32_t host, uint32_t told) {
    if (rule == BITS) return (told & ~host) != 0;
    if (rule == MODES) return (told & ~host) != 0 || ((told ^ host) & MODE_BITS) != 0;
    if (rule == NEVER) return told != 0;
    return !as_good(rule, host, told);
}

void virgl_caps_limit(uint32_t *caps, const uint32_t *limits, size_t words) {
    size_t at = 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        for (uint16_t left = fields[i].words; left && at < words; --left, ++at)
            caps[at] = limited(fields[i].rule, caps[at], limits[at]);
}

const char *virgl_caps_missing(const uint32_t *host, const uint32_t *told, size_t words) {
    size_t at = 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        for (uint16_t left = fields[i].words; left && at < words; --left, ++at)
            if (missing(fields[i].rule, host[at], told[at])) return fields[i].name;
    return NULL;
}

// ---- Baselines -------------------------------------------------------------------------------------------
// WebGL2 as browsers on desktops have it over any of their GPUs, over D3D 11, Metal, GL and Vulkan: OpenGL ES 3.0
// and float colour buffers (EXT_color_buffer_float), blending by buffer (OES_draw_buffers_indexed), anisotropy and
// the compressed formats of desktops (S3TC, RGTC, BPTC), which a GL 3.0 in the guest needs. Not in it: ETC2, which
// desktops lack, and what one browser has and another not (clip control, depth clamp, 16-bit normalized formats).
static const uint32_t es30_bc[VIRGL_CAPS_WORDS] = {
    [0] = 2, // the capability version
    // Formats: to sample, to draw to, to read back, by the renderer's number (enum virgl_formats).
    [1] = 0xf0370786, 0x00000000, 0x58002c0b, 0x701fff30, 0x10100048, 0x77760001, 0xaaaaabff, 0xa00073e0,
        0x00000007, 0x00900000,
    [17] = 0xb0000786, 0x00000000, 0x5800000b, 0x10000130, 0x10000048, 0x77760001, 0xaaaaab77, 0x200073c0,
        0x00000000, 0x00900000,
    [140] = 0xb0000786, 0x00000000, 0x5800000b, 0x10000130, 0x10000040, 0x77760001, 0xaaaaab77, 0x200071c0,
        0x00000000, 0x00900000,
    // Features: separate blending, primitive restart, instances, seamless cubes, occlusion queries, streamout.
    [65] = 0x00002d43,
    // Shading language, layers, streamout, colour buffers, samples, primitives, uniform blocks, viewports.
    [66] = 130, 2048, 4, 0, 8, 4, 0x7f, 0, 13, 1,
    // A point of 1 to 64 pixels, a line of 1, a bias of 2.
    [77] = 0x3f800000, 0x42800000, [81] = 0x3f800000, 0x3f800000, [85] = 0x40000000,
    [88] = 30, 16, // vertex outputs, attributes
    [91] = 0xfffffff8, 7, // texel offsets
    [96] = 256, // uniform buffers' alignment
    [98] = 0x960a6015, // without VIRGL_CAP_CLIP_HALFZ
    [107] = 2048, // an attribute's stride
    [121] = 8192, 2048, 8192, // sizes of 2D, 3D and cube textures
    [139] = 23, // the renderer's version
    // To show.
    [156] = UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
        UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
    [172] = 0x80, // copies between a buffer and a texture both ways
    [190] = 0x41800000, 32, 1, // anisotropy of 16, samplers, multisampled: none but nothing
    [208] = 16384, 16384, // uniforms of the vertex and fragment shaders, bytes
    [343] = 16384, // a uniform block: ES 3.0's least, and all that ANGLE has over Metal (every browser of a Mac)
};

// The same without desktops' formats and with phones' limits. A guest's GL is 2.1 on it.
static const uint32_t es30[VIRGL_CAPS_WORDS] = {
    [0] = 2, // the capability version
    // Formats: to sample, to draw to, to read back, by the renderer's number (enum virgl_formats).
    [1] = 0xf0370786, 0x00000000, 0x58002c0b, 0x70000130, 0x10100048, 0x77760001, 0xaaaaabff, 0x200073e0,
        0x00000000, 0x00900000,
    [17] = 0xb0000786, 0x00000000, 0x5800000b, 0x10000130, 0x10000048, 0x77760001, 0xaaaaab77, 0x200073c0,
        0x00000000, 0x00900000,
    [140] = 0xb0000786, 0x00000000, 0x5800000b, 0x10000130, 0x10000040, 0x77760001, 0xaaaaab77, 0x200071c0,
        0x00000000, 0x00900000,
    [65] = 0x00002d40, // features: primitive restart, instances, seamless cubes, occlusion queries, streamout
    // Shading language, layers, streamout, colour buffers, samples, primitives, uniform blocks, viewports.
    [66] = 130, 2048, 4, 0, 4, 4, 0x7f, 0, 13, 1,
    // A point of 1 to 64 pixels, a line of 1, a bias of 2.
    [77] = 0x3f800000, 0x42800000, [81] = 0x3f800000, 0x3f800000, [85] = 0x40000000,
    [88] = 16, 16, // vertex outputs, attributes
    [91] = 0xfffffff8, 7, // texel offsets
    [96] = 256, // uniform buffers' alignment
    [98] = 0x960a6015, // without VIRGL_CAP_CLIP_HALFZ
    [107] = 2048, // an attribute's stride
    [121] = 8192, 2048, 8192, // sizes of 2D, 3D and cube textures
    [139] = 23, // the renderer's version
    // To show.
    [156] = UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
        UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX,
    [172] = 0x80, // copies between a buffer and a texture both ways
    [190] = 0x41800000, 32, 1, // anisotropy of 16, samplers, multisampled: none but nothing
    [208] = 4096, 4096, // uniforms of the vertex and fragment shaders, bytes
    [343] = 16384, // a uniform block
};

const uint32_t *virgl_caps_baseline(const char *name) {
    if (!strcmp(name, "virgl-es30-bc")) return es30_bc;
    if (!strcmp(name, "virgl-es30")) return es30;
    return NULL;
}
