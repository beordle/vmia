// What virglrenderer's resources hold (virgl_contents.h).

#include "host/virgl/virgl_contents.h"

#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#include "core/linux_errno.h"
#include "virglrenderer.h"
#include "virgl_hw.h"
// The renderer's own view of a resource: its public one has neither the levels nor where the guest's
// copy of a level was, which a copy between formats GLES cannot render to reads (vrend_resource_copy_fallback).
#ifdef __clang__
#pragma clang diagnostic push
#else
#pragma GCC diagnostic push
#endif
#include "port.h" // first, and it turns the compiler's warnings off
#include "util/u_format.h"
#include "virgl_resource.h"
#include "vrend_renderer.h"
#ifdef __clang__
#pragma clang diagnostic pop
#else
#pragma GCC diagnostic pop
#endif

static struct vrend_resource *resource_of(uint32_t id) {
    struct virgl_resource *resource = virgl_resource_lookup(id);
    return resource ? (struct vrend_resource *)resource->pipe_resource : NULL;
}

static uint32_t at_level(uint32_t size, uint32_t level) { return size >> level ? size >> level : 1; }

int64_t virgl_image_size(const HostGlContexts *gl, uint32_t id, uint32_t level) {
    const struct vrend_resource *resource = resource_of(id);
    if (!resource || level > resource->base.last_level) return -LINUX_EINVAL;
    if (!resource->gl_id) return 0; // kept in the guest's memory alone
    if (resource->base.target == PIPE_BUFFER) return resource->base.width0;
    const struct util_format_description *format = util_format_description(resource->base.format);
    if (!gl->read_texture || resource->base.nr_samples > 1 || resource->egl_image || !format ||
        format->layout == UTIL_FORMAT_LAYOUT_SUBSAMPLED) // colours shared by two texels: GL keeps them in another way
        return -LINUX_EOPNOTSUPP;
    return (int64_t)util_format_get_nblocks(resource->base.format, at_level(resource->base.width0, level),
                                            at_level(resource->base.height0, level)) *
           util_format_get_blocksize(resource->base.format);
}

// ---- Between GL's bytes and the guest's ---------------------------------------------------------
// What the renderer does to the guest's bytes on their way to a GLES texture (vrend_renderer_transfer_write_iov),
// undone.

static void swap_red_and_blue(unsigned char *texels, uint64_t size) {
    for (uint64_t i = 0; i + 4 <= size; i += 4) {
        unsigned char red = texels[i];
        texels[i] = texels[i + 2];
        texels[i + 2] = red;
    }
}

static void turn_over(unsigned char *rows, uint64_t size, uint32_t count) {
    uint64_t row = size / count;
    for (uint32_t i = 0; i < count / 2; ++i) {
        unsigned char *a = rows + i * row, *b = rows + (count - 1 - i) * row;
        for (uint64_t j = 0; j < row; ++j) {
            unsigned char byte = a[j];
            a[j] = b[j];
            b[j] = byte;
        }
    }
}

// Depths of 24 bits: the guest's are the low ones of 32, GL's the high ones.
static void move_depths(void *texels, uint64_t size, int to_gl) {
    for (uint64_t i = 0; i + 4 <= size; i += 4) {
        uint32_t depth;
        memcpy(&depth, (char *)texels + i, 4);
        depth = to_gl ? depth << 8 : depth >> 8;
        memcpy((char *)texels + i, &depth, 4);
    }
}

// ---- One image ----------------------------------------------------------------------------------

static int transfer(const struct vrend_resource *resource, uint32_t id, uint32_t level, uint32_t layer, void *bytes,
                    uint64_t size, int to_host) {
    struct virgl_box box = {.z = layer, .w = at_level(resource->base.width0, level),
                            .h = at_level(resource->base.height0, level), .d = 1};
    struct iovec vector = {.iov_base = bytes, .iov_len = (size_t)size};
    int error = to_host ? virgl_renderer_transfer_write_iov(id, 0, (int)level, 0, 0, &box, 0, &vector, 1)
                        : virgl_renderer_transfer_read_iov(id, 0, level, 0, 0, &box, 0, &vector, 1);
    return error ? -LINUX_EIO : 0;
}

int virgl_image_read(const HostGlContexts *gl, uint32_t id, uint32_t level, uint32_t layer, void *out, uint64_t size,
                     uint64_t *place) {
    const struct vrend_resource *resource = resource_of(id);
    int64_t whole = virgl_image_size(gl, id, level);
    if (whole <= 0) return whole ? (int)whole : -LINUX_EINVAL;
    if ((uint64_t)whole != size) return -LINUX_EINVAL;
    *place = 0;
    if (resource->base.target == PIPE_BUFFER) return transfer(resource, id, 0, 0, out, size, 0);
    int error = gl->read_texture(gl->ctx, resource->gl_id, level, layer, out, size);
    if (error) return error;
    if (level < VR_MAX_TEXTURE_2D_LEVELS) *place = resource->mipmap_offsets[level];
    if (vrend_format_is_bgra((enum virgl_formats)resource->base.format)) swap_red_and_blue(out, size);
    if (resource->base.format == (enum pipe_format)VIRGL_FORMAT_Z24X8_UNORM) move_depths(out, size, 0);
    if (resource->y_0_top)
        turn_over(out, size, util_format_get_nblocksy(resource->base.format, at_level(resource->base.height0, level)));
    return 0;
}

int virgl_image_write(const HostGlContexts *gl, uint32_t id, uint32_t level, uint32_t layer, const void *bytes,
                      uint64_t size, uint64_t place) {
    struct vrend_resource *resource = resource_of(id);
    int64_t whole = virgl_image_size(gl, id, level);
    if (whole <= 0) return whole ? (int)whole : -LINUX_EINVAL;
    if ((uint64_t)whole != size) return -LINUX_EINVAL;
    int error, depth = resource->base.format == (enum pipe_format)VIRGL_FORMAT_Z24X8_UNORM;
    // The renderer's upload rounds a depth of 24 bits to 16, and GLES 3.0 takes no bytes of a float with a stencil.
    if (depth || resource->base.format == (enum pipe_format)VIRGL_FORMAT_Z32_FLOAT_S8X24_UINT) {
        unsigned char *own = malloc((size_t)size);
        if (!own) return -LINUX_ENOMEM;
        memcpy(own, bytes, (size_t)size);
        if (depth) move_depths(own, size, 1);
        if (resource->y_0_top) turn_over(own, size, at_level(resource->base.height0, level));
        error = gl->write_depth(gl->ctx, resource->gl_id, level, layer, own, size);
        free(own);
    } else error = transfer(resource, id, level, layer, (void *)(uintptr_t)bytes, size, 1);
    if (error) return error;
    if (resource->base.target != PIPE_BUFFER && level < VR_MAX_TEXTURE_2D_LEVELS) resource->mipmap_offsets[level] = place;
    return 0;
}
