// What a resource of virglrenderer's holds (HostGpu.read and write; refactor/63-gpu-snapshot.md, section 4),
// on the WebGL2 of a browser (web.mjs): in every format and kind the renderer makes there, what the guest
// uploaded is what is read, and what is written is read again.

#include "../core/check.h"
#include "../core/virgl_stream.h"
#include "core/linux_errno.h"
#include "host/virgl/host_gpu_virgl.h"
#include "host/wasm/gl.h"
#include "port.h" // the renderer's own headers want it first
#include "util/u_format.h"
#include "virgl_hw.h"

enum { LEVELS = 3, CONTEXT = 1, SIDE = 20 };

static const HostGpu *gpu;
static uint64_t fence;
static uint32_t seed = 1, next_resource = 1;
static int images, kinds, bad;

static uint32_t any(void) {
    seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5;
    return seed;
}

static unsigned char *backing_of(uint64_t size) {
    unsigned char *bytes = calloc(1, size);
    if (!bytes) exit(1);
    return bytes;
}

// Texels of `format` that have one way to be written, where `exact` is set; others are what they are after a
// first trip (a -128 beside a -127, exponents shared in another way).
static int fill(const struct util_format_description *description, unsigned char *bytes, uint64_t size) {
    int exact = 1, first = description->channel[0].type, bits = description->channel[0].size;
    for (uint64_t i = 0; i < size; ++i) bytes[i] = (unsigned char)any();
    if (description->layout == UTIL_FORMAT_LAYOUT_OTHER) return 0;
    if (description->layout != UTIL_FORMAT_LAYOUT_PLAIN) return 1;
    if (description->format == (enum pipe_format)VIRGL_FORMAT_Z32_UNORM) exact = 0; // GLES has 24 of them
    if (first == UTIL_FORMAT_TYPE_SIGNED && description->channel[0].normalized) exact = 0;
    if (first == UTIL_FORMAT_TYPE_FLOAT && bits == 16)
        for (uint64_t i = 0; i + 2 <= size; i += 2) bytes[i + 1] &= 0xbf; // no infinity, no NaN
    if (first == UTIL_FORMAT_TYPE_FLOAT && bits == 32) {
        // Each word: from 0 to 1, which a depth has to be.
        for (uint64_t i = 0; i + 4 <= size; i += 4) {
            float value = (float)(any() >> 8) / 16777216.0f;
            uint32_t word = any() & 0xff; // the stencil beside a depth
            int stencil = description->block.bits == 64 && util_format_has_stencil(description) && i % 8 == 4;
            memcpy(bytes + i, stencil ? (void *)&word : (void *)&value, 4);
        }
    }
    if (description->format == (enum pipe_format)VIRGL_FORMAT_Z24X8_UNORM)
        for (uint64_t i = 0; i + 4 <= size; i += 4) bytes[i + 3] = 0;
    return exact;
}

static uint32_t at_level(uint32_t size, uint32_t level) { return size >> level ? size >> level : 1; }

static void differ(const char *what, const HostGpuResource *info, uint32_t level, uint32_t layer, const unsigned char *is,
                   const unsigned char *was, uint64_t size) {
    uint64_t at = 0;
    while (at < size && is[at] == was[at]) ++at;
    if (at == size) return;
    if (++bad <= 400)
        printf("%s: %s, target %u, flags %u, level %u, layer %u: byte %llu of %llu is %02x, was %02x\n", what,
               util_format_name((enum pipe_format)info->format), info->target, info->flags, level, layer,
               (unsigned long long)at, (unsigned long long)size, is[at], was[at]);
}

// `result` of a call that has to do its work.
static int done(int result, const char *what, const HostGpuResource *info, uint32_t level, uint32_t layer) {
    if (result && ++bad <= 400)
        printf("%s fails, %d: %s, target %u, flags %u, level %u, layer %u\n", what, result,
               util_format_name((enum pipe_format)info->format), info->target, info->flags, level, layer);
    return !result;
}

static uint32_t make(const HostGpuResource *info, unsigned char *backing, uint64_t size) {
    uint32_t resource = next_resource++;
    return gpu->resource_create(gpu->ctx, resource, info, backing, size) ? 0 : resource;
}

static void one_kind(HostGpuResource info) {
    const struct util_format_description *description = util_format_description((enum pipe_format)info.format);
    uint64_t room = 0;
    for (uint32_t level = 0; level <= info.last_level; ++level)
        room += (uint64_t)host_gpu_resource_layers(&info, level) *
                util_format_get_2d_size((enum pipe_format)info.format,
                                        util_format_get_stride((enum pipe_format)info.format, at_level(info.width, level)),
                                        at_level(info.height, level));
    unsigned char *backing = backing_of(room), *other = backing_of(room), *read = backing_of(room), *again = backing_of(room);
    uint32_t resource = make(&info, backing, room), copy = resource ? make(&info, other, room) : 0;
    if (!copy) goto out;
    ++kinds;
    gpu->context_attach(gpu->ctx, CONTEXT, resource);
    int exact = fill(description, backing, room);
    // What the renderer's upload does not give whole is written here first (virgl_image_write).
    int written = info.format == VIRGL_FORMAT_Z32_FLOAT_S8X24_UINT || info.format == VIRGL_FORMAT_Z24X8_UNORM;
    uint64_t at = 0;
    for (uint32_t level = 0; level <= info.last_level; ++level) {
        int64_t size = gpu->image_size(gpu->ctx, resource, level);
        CHECK(size > 0);
        for (uint32_t layer = 0; size > 0 && layer < host_gpu_resource_layers(&info, level); ++layer, at += (uint64_t)size) {
            HostGpuBox box = {.z = layer, .w = at_level(info.width, level), .h = at_level(info.height, level), .d = 1};
            uint64_t place = 0, same_place = 0;
            ++images;
            int given = written ? gpu->write(gpu->ctx, resource, level, layer, backing + at, (uint64_t)size, 0)
                                : gpu->transfer(gpu->ctx, CONTEXT, resource, 1, level, &box, at, 0, 0);
            if (!done(given, "upload", &info, level, layer) ||
                !done(gpu->read(gpu->ctx, resource, level, layer, read, (uint64_t)size, &place), "read", &info, level, layer))
                continue;
            if (exact) differ("uploaded", &info, level, layer, read, backing + at, (uint64_t)size);
            if (!done(gpu->write(gpu->ctx, copy, level, layer, read, (uint64_t)size, place), "write", &info, level, layer) ||
                !done(gpu->read(gpu->ctx, copy, level, layer, again, (uint64_t)size, &same_place), "second read", &info, level, layer))
                continue;
            differ("written", &info, level, layer, again, read, (uint64_t)size);
            CHECK_EQ(same_place, place);
        }
        if (size <= 0) break;
    }
    CHECK_EQ(gpu->image_size(gpu->ctx, resource, info.last_level + 1), -LINUX_EINVAL);
    CHECK_EQ(gpu->context_failed(gpu->ctx, CONTEXT), 0);
out:
    if (resource) gpu->resource_destroy(gpu->ctx, resource);
    if (copy) gpu->resource_destroy(gpu->ctx, copy);
    free(backing), free(other), free(read), free(again);
}

static void every_kind(void) {
    static const struct { uint32_t target, width, height, depth, layers; } shapes[] = {
        {HOST_GPU_TARGET_1D, SIDE, 1, 1, 1},   {HOST_GPU_TARGET_2D, SIDE, 12, 1, 1},    {HOST_GPU_TARGET_RECT, SIDE, 12, 1, 1},
        {HOST_GPU_TARGET_3D, SIDE, 12, 5, 1},  {HOST_GPU_TARGET_CUBE, 16, 16, 1, 6},    {HOST_GPU_TARGET_1D_ARRAY, SIDE, 1, 1, 3},
        {HOST_GPU_TARGET_2D_ARRAY, SIDE, 12, 1, 3},
    };
    for (uint32_t format = 1; format < VIRGL_FORMAT_MAX; ++format) {
        const struct util_format_description *description = util_format_description((enum pipe_format)format);
        if (!description || !description->block.bits || description->layout == UTIL_FORMAT_LAYOUT_SUBSAMPLED) continue;
        int depth = util_format_is_depth_or_stencil((enum pipe_format)format);
        int compressed = util_format_is_compressed((enum pipe_format)format);
        for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); ++i) {
            uint32_t target = shapes[i].target;
            // Which no GLES has. The renderer makes the resource all the same, with no texture behind it.
            if (target == HOST_GPU_TARGET_3D && (depth || compressed)) continue;
            if ((target == HOST_GPU_TARGET_1D || target == HOST_GPU_TARGET_1D_ARRAY) && compressed) continue;
            HostGpuResource info = {.target = target, .format = format,
                                    .bind = VIRGL_BIND_SAMPLER_VIEW | (depth ? VIRGL_BIND_DEPTH_STENCIL : 0),
                                    .width = shapes[i].width, .height = shapes[i].height, .depth = shapes[i].depth,
                                    .array_size = shapes[i].layers,
                                    .last_level = LEVELS - 1};
            if (info.target == HOST_GPU_TARGET_RECT) info.last_level = 0;
            one_kind(info);
            if (info.target != HOST_GPU_TARGET_2D) continue;
            info.last_level = 0, info.flags = VIRGL_RESOURCE_Y_0_TOP;
            one_kind(info);
        }
    }
}

static void buffers(void) {
    unsigned char backing[1000], read[1000];
    HostGpuResource info = {.target = HOST_GPU_TARGET_BUFFER, .format = VIRGL_FORMAT_R8_UNORM, .width = sizeof(backing),
                            .height = 1, .depth = 1, .array_size = 1};
    static const uint32_t binds[] = {VIRGL_BIND_VERTEX_BUFFER, VIRGL_BIND_INDEX_BUFFER, VIRGL_BIND_CONSTANT_BUFFER,
                                     VIRGL_BIND_STREAM_OUTPUT};
    HostGpuBox box = {.w = sizeof(backing), .h = 1, .d = 1};
    for (size_t i = 0; i < sizeof(binds) / sizeof(binds[0]); ++i) {
        uint64_t place;
        info.bind = binds[i];
        for (size_t j = 0; j < sizeof(backing); ++j) backing[j] = (unsigned char)any();
        uint32_t resource = make(&info, backing, sizeof(backing));
        CHECK(resource);
        gpu->context_attach(gpu->ctx, CONTEXT, resource);
        CHECK_EQ(gpu->transfer(gpu->ctx, CONTEXT, resource, 1, 0, &box, 0, 0, 0), 0);
        CHECK_EQ(gpu->image_size(gpu->ctx, resource, 0), sizeof(backing));
        CHECK_EQ(gpu->read(gpu->ctx, resource, 0, 0, read, sizeof(read), &place), 0);
        differ("buffer", &info, 0, 0, read, backing, sizeof(read));
        // The backing is another copy: reading and writing the host's leave it.
        for (size_t j = 0; j < sizeof(read); ++j) read[j] ^= 0x5a;
        CHECK_EQ(gpu->write(gpu->ctx, resource, 0, 0, read, sizeof(read), place), 0);
        unsigned char again[sizeof(read)];
        CHECK_EQ(gpu->read(gpu->ctx, resource, 0, 0, again, sizeof(again), &place), 0);
        differ("buffer written", &info, 0, 0, again, read, sizeof(read));
        for (size_t j = 0; j < sizeof(read); ++j) read[j] ^= 0x5a;
        differ("backing", &info, 0, 0, backing, read, sizeof(read));
        gpu->resource_destroy(gpu->ctx, resource);
        ++images;
    }
    info.bind = VIRGL_BIND_CUSTOM;
    uint32_t custom = make(&info, backing, sizeof(backing));
    CHECK(custom);
    CHECK_EQ(gpu->image_size(gpu->ctx, custom, 0), 0); // the guest's memory alone
    gpu->resource_destroy(gpu->ctx, custom);
}

// A clear of one slice of a 3D texture, which the renderer attaches as no other layer.
static void drawn_slice(void) {
    enum { WIDTH = 8, SLICES = 4, BYTES = WIDTH * WIDTH * 4 };
    unsigned char backing[SLICES * BYTES], read[BYTES], *was = backing;
    HostGpuResource info = {.target = HOST_GPU_TARGET_3D, .format = VIRGL_FORMAT_B8G8R8A8_UNORM,
                            .bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW, .width = WIDTH, .height = WIDTH,
                            .depth = SLICES, .array_size = 1};
    memset(backing, 0x11, sizeof(backing));
    uint32_t resource = make(&info, backing, sizeof(backing)), one, half;
    CHECK(resource);
    gpu->context_attach(gpu->ctx, CONTEXT, resource);
    HostGpuBox box = {.w = WIDTH, .h = WIDTH, .d = SLICES};
    CHECK_EQ(gpu->transfer(gpu->ctx, CONTEXT, resource, 1, 0, &box, 0, 0, 0), 0);
    float values[] = {1.0f, 0.2f};
    memcpy(&one, &values[0], 4), memcpy(&half, &values[1], 4);
    static Stream stream;
    stream.count = 0;
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_SURFACE, 7, resource, VIRGL_FORMAT_B8G8R8A8_UNORM, 0, 2 | 2 << 16);
    PUT(&stream, VIRGL_SET_FRAMEBUFFER, 1, 0, 7);
    PUT(&stream, VIRGL_CLEAR, 4 /* the first colour buffer */, one, half, 0, one, 0, 0, 0);
    CHECK_EQ(gpu->submit(gpu->ctx, CONTEXT, stream.words, stream.count * 4, ++fence), 0);
    for (uint32_t slice = 0; slice < SLICES; ++slice) {
        uint64_t place;
        unsigned char cleared[BYTES];
        for (int i = 0; i < BYTES; i += 4) cleared[i] = 0, cleared[i + 1] = 51, cleared[i + 2] = 255, cleared[i + 3] = 255;
        CHECK_EQ(gpu->read(gpu->ctx, resource, 0, slice, read, BYTES, &place), 0);
        differ("a slice drawn to", &info, 0, slice, read, slice == 2 ? cleared : was, BYTES);
    }
    CHECK_EQ(gpu->context_failed(gpu->ctx, CONTEXT), 0);
    gpu->resource_destroy(gpu->ctx, resource);
}

static void failed_context(void) {
    CHECK_EQ(gpu->context_create(gpu->ctx, CONTEXT + 1, HOST_GPU_CAPSET_VIRGL2, "failed"), 0);
    CHECK_EQ(gpu->context_failed(gpu->ctx, CONTEXT + 1), 0);
    static Stream stream;
    stream.count = 0;
    PUT(&stream, VIRGL_SET_VERTEX_BUFFERS, 16, 0, 4096 /* no such resource */);
    gpu->submit(gpu->ctx, CONTEXT + 1, stream.words, stream.count * 4, ++fence);
    CHECK_EQ(gpu->context_failed(gpu->ctx, CONTEXT + 1), 1);
    CHECK_EQ(gpu->context_failed(gpu->ctx, CONTEXT), 0);
    gpu->context_destroy(gpu->ctx, CONTEXT + 1);
}

int main(void) {
    char why[128];
    gpu = host_gpu_virgl_start(wasm_gl_contexts(), why, sizeof(why));
    if (!gpu) {
        printf("no renderer: %s\n", why);
        return 1;
    }
    CHECK_EQ(gpu->context_create(gpu->ctx, CONTEXT, HOST_GPU_CAPSET_VIRGL2, "test"), 0);
    buffers();
    drawn_slice();
    failed_context();
    every_kind();
    gpu->context_destroy(gpu->ctx, CONTEXT);
    host_gpu_virgl_stop();
    printf("contents on WebGL2: %d kinds of resource, %d images, %d differ\n", kinds, images, bad);
    CHECK(kinds > 100);
    return bad || check_result();
}
