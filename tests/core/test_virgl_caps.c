// What a virgl driver is told of the GPU (core/gpu/virgl_caps.h), with the renderer's own structure: a baseline takes
// away and never adds, and a GPU is refused for exactly what it lacks.

#include "check.h"
#include "core/gpu/virgl_caps.h"

#include <stdbool.h>
#include <string.h>

#include "third_party/virglrenderer/src/virgl_hw.h"

typedef union {
    struct virgl_caps_v2 v2;
    uint32_t words[VIRGL_CAPS_WORDS];
} Caps;
_Static_assert(sizeof(struct virgl_caps_v2) == sizeof(uint32_t[VIRGL_CAPS_WORDS]), "the layout of virgl_caps_v2");

static Caps baseline(const char *name) {
    Caps caps;
    CHECK(virgl_caps_baseline(name) != NULL);
    memcpy(&caps, virgl_caps_baseline(name), sizeof(caps));
    return caps;
}

static const char *missing(const Caps *host, const Caps *told) {
    return virgl_caps_missing(host->words, told->words, VIRGL_CAPS_WORDS);
}

static int has(const struct virgl_supported_format_mask *mask, unsigned format) {
    return mask->bitmask[format / 32] >> (format % 32) & 1;
}

// `host` with one field worse than the baseline: refused for `name`, and never told more than it has.
#define WORSE(change, reason) do { \
        Caps host = baseline("virgl-es30-bc"), told = host, met = host; \
        host.v2.change; \
        const char *why = missing(&host, &told); \
        CHECK(why && !strcmp(why, reason)); \
        virgl_caps_limit(met.words, host.words, VIRGL_CAPS_WORDS); \
        CHECK(!missing(&host, &met)); \
        CHECK(!missing(&told, &met)); \
    } while (0)

int main(void) {
    CHECK(!virgl_caps_baseline("host") && !virgl_caps_baseline(""));
    Caps desktop = baseline("virgl-es30-bc"), phone = baseline("virgl-es30");
    CHECK(!missing(&desktop, &desktop));
    CHECK(!missing(&desktop, &phone));
    CHECK(missing(&phone, &desktop) != NULL);
    CHECK(has(&desktop.v2.v1.sampler, VIRGL_FORMAT_DXT5_RGBA) && !has(&phone.v2.v1.sampler, VIRGL_FORMAT_DXT5_RGBA));
    CHECK(!has(&desktop.v2.v1.sampler, VIRGL_FORMAT_ETC2_RGB8));
    CHECK(has(&phone.v2.v1.sampler, VIRGL_FORMAT_R8G8B8A8_UNORM) && has(&phone.v2.v1.render, VIRGL_FORMAT_R8G8B8A8_UNORM));
    CHECK_EQ(desktop.v2.v1.max_render_targets, 8);
    CHECK_EQ(desktop.v2.v1.glsl_level, 130);
    CHECK_EQ(desktop.v2.max_vertex_attribs, 16);
    CHECK_EQ(desktop.v2.max_texel_offset, 7);
    CHECK_EQ(desktop.v2.min_texel_offset, -8);
    CHECK_EQ(desktop.v2.uniform_buffer_offset_alignment, 256);
    CHECK(desktop.v2.capability_bits & VIRGL_CAP_HOST_IS_GLES);
    CHECK(!(desktop.v2.capability_bits & VIRGL_CAP_CLIP_HALFZ));
    CHECK_EQ(desktop.v2.max_vertex_attrib_stride, 2048);
    CHECK_EQ(desktop.v2.max_texture_2d_size, 8192);
    CHECK_EQ(desktop.v2.max_uniform_block_size, 16384); // ANGLE's over Metal
    CHECK_EQ(desktop.v2.max_const_buffer_size[1], 16384);
    CHECK(desktop.v2.max_anisotropy == 16.0f && desktop.v2.max_aliased_point_size == 64.0f);

    WORSE(v1.sampler.bitmask[0] &= ~2u, "texture format");
    WORSE(v1.render.bitmask[2] = 0, "colour format to draw to");
    WORSE(v1.bset.indep_blend_func = 0, "feature");
    WORSE(v1.max_render_targets = 4, "number of colour buffers");
    WORSE(max_aliased_point_size = 63.5f, "point size");
    WORSE(min_aliased_point_size = 2.0f, "point size");
    WORSE(min_texel_offset = -7, "texel offset");
    WORSE(max_texel_offset = -1, "texel offset");
    WORSE(uniform_buffer_offset_alignment = 512, "alignment of buffer offsets");
    WORSE(uniform_buffer_offset_alignment = 0, "alignment of buffer offsets");
    WORSE(max_texture_cube_size = 4096, "size of textures");
    WORSE(capability_bits &= ~VIRGL_CAP_COPY_TRANSFER, "feature");
    WORSE(max_const_buffer_size[1] = 8192, "size of uniforms");
    WORSE(max_uniform_block_size = 8192, "size of uniform blocks");

    // More is no reason, nor what says who the GPU is; but how the host draws is.
    Caps more = desktop;
    more.v2.max_texture_2d_size = 16384, more.v2.uniform_buffer_offset_alignment = 16, more.v2.max_compute_grid_size[0] = 9;
    more.v2.v1.sampler.bitmask[15] = 1, more.v2.max_video_memory = 7, more.v2.shader_buffer_offset_alignment = 4;
    strcpy(more.v2.renderer, "another");
    CHECK(!missing(&more, &desktop));
    Caps met = more;
    virgl_caps_limit(met.words, desktop.words, VIRGL_CAPS_WORDS);
    CHECK_EQ(met.v2.max_texture_2d_size, 8192);
    CHECK_EQ(met.v2.uniform_buffer_offset_alignment, 256);
    CHECK_EQ(met.v2.shader_buffer_offset_alignment, 0);
    CHECK_EQ(met.v2.max_compute_grid_size[0], 0);
    CHECK(!strcmp(met.v2.renderer, "another"));
    more.v2.capability_bits |= VIRGL_CAP_BGRA_SRGB_IS_EMULATED;
    CHECK(missing(&more, &desktop) != NULL);

    // Version 1 is the beginning.
    CHECK(virgl_caps_missing(phone.words, desktop.words, 1) == NULL);
    CHECK_EQ(offsetof(struct virgl_caps_v2, min_aliased_point_size), VIRGL_CAPS_V1_WORDS * 4);
    return check_result();
}
