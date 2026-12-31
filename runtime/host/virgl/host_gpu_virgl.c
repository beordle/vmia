// The GPU on virglrenderer (host_gpu_virgl.h): each primitive of core/host_gpu.h is a call of
// virglrenderer's API, as a virtual machine monitor makes it for virtio-gpu's 3D commands.

#include "host/virgl/host_gpu_virgl.h"
#include "host/virgl/virgl_contents.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>

#include "core/linux_errno.h"
#include "virglrenderer.h"
#include "virgl_hw.h" // struct virgl_box, VIRGL_BIND_*

// virglrenderer's capability sets, in the order the device lists them.
static const uint32_t capsets[] = {HOST_GPU_CAPSET_VIRGL, HOST_GPU_CAPSET_VIRGL2};

// A resource whose bytes are the guest's memory: GL's buffer of it.
typedef struct Blob {
    struct Blob *next;
    uint32_t resource, buffer;
} Blob;

static struct {
    const HostGlContexts *gl;
    // Fences: virglrenderer's are 32 bits, the device's 64; the highest one made, and retired.
    uint64_t made, retired;
    uint32_t done; // of GL's, when last polled
    struct Blob *blobs;
    HostGpu gpu;
    int started;
} state;

// virglrenderer returns a positive errno of this host's C library, whose numbers need not be Linux's, or -1.
static int linux_error(int result) {
    if (!result) return 0;
    return result == ENOMEM ? -LINUX_ENOMEM : -LINUX_EINVAL;
}

// ---- virglrenderer's callbacks ------------------------------------------------------------------

static void write_fence(void *cookie, uint32_t fence) {
    (void)cookie;
    // The 64-bit fence whose low half this is: the latest made at or below it.
    uint64_t full = (state.made & ~(uint64_t)UINT32_MAX) | fence;
    if (full > state.made) full -= (uint64_t)1 << 32;
    if (full > state.retired) state.retired = full;
}

static virgl_renderer_gl_context create_gl_context(void *cookie, int scanout, struct virgl_renderer_gl_ctx_param *param) {
    (void)cookie, (void)scanout;
    return (virgl_renderer_gl_context)state.gl->create(state.gl->ctx, param->major_ver, param->minor_ver, param->shared);
}

static void destroy_gl_context(void *cookie, virgl_renderer_gl_context context) {
    (void)cookie;
    state.gl->destroy(state.gl->ctx, (uintptr_t)context);
}

static int make_current(void *cookie, int scanout, virgl_renderer_gl_context context) {
    (void)cookie, (void)scanout;
    return state.gl->make_current(state.gl->ctx, (uintptr_t)context);
}

// Its messages end a line or do not, as each was written.
static void log_message(enum virgl_log_level_flags level, const char *message, void *cookie) {
    (void)cookie;
    if (level < VIRGL_LOG_LEVEL_ERROR) return;
    fprintf(stderr, "vmia: virglrenderer: %.*s\n", (int)strcspn(message, "\n"), message);
}

static struct virgl_renderer_callbacks callbacks = {
    .version = 1,
    .write_fence = write_fence,
    .create_gl_context = create_gl_context,
    .destroy_gl_context = destroy_gl_context,
    .make_current = make_current,
};

// ---- The primitives -----------------------------------------------------------------------------

static int capset_info(void *ctx, uint32_t index, uint32_t *id, uint32_t *version, uint32_t *size) {
    (void)ctx;
    if (index >= sizeof(capsets) / sizeof(capsets[0])) return -LINUX_EINVAL;
    *id = capsets[index];
    virgl_renderer_get_cap_set(*id, version, size);
    return 0;
}

static int capset(void *ctx, uint32_t id, uint32_t version, void *out, uint32_t size) {
    (void)ctx;
    uint32_t highest = 0, whole = 0;
    virgl_renderer_get_cap_set(id, &highest, &whole);
    if (!whole || version > highest) return -LINUX_EINVAL;
    unsigned char *caps = calloc(1, whole);
    if (!caps) return -LINUX_ENOMEM;
    // It tries framebuffers in the context that is current, and leaves none bound: not a program's.
    virgl_renderer_force_ctx_0();
    virgl_renderer_fill_caps(id, version, caps);
    // virglrenderer offers these buffers where it knows how the GPU maps its memory; here the bytes
    // are the guest's own (HostGlContexts.buffer_memory).
    if (id == HOST_GPU_CAPSET_VIRGL2 && state.gl->buffer_memory)
        ((union virgl_caps *)caps)->v2.capability_bits |= VIRGL_CAP_ARB_BUFFER_STORAGE;
    memset(out, 0, size);
    memcpy(out, caps, size < whole ? size : whole);
    free(caps);
    return 0;
}

static int context_create(void *ctx, uint32_t context, uint32_t capset, const char *name) {
    (void)ctx, (void)capset;
    return linux_error(virgl_renderer_context_create(context, (uint32_t)strlen(name), name));
}

static void context_destroy(void *ctx, uint32_t context) {
    (void)ctx;
    virgl_renderer_context_destroy(context);
}

static int resource_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    (void)ctx;
    // virglrenderer keeps the vector, not a copy of it, until the backing is detached.
    struct iovec *vector = malloc(sizeof(*vector));
    if (!vector) return -LINUX_ENOMEM;
    vector->iov_base = backing;
    vector->iov_len = (size_t)size;
    struct virgl_renderer_resource_create_args args = {
        .handle = resource, .target = info->target, .format = info->format, .bind = info->bind,
        .width = info->width, .height = info->height, .depth = info->depth, .array_size = info->array_size,
        .last_level = info->last_level, .nr_samples = info->nr_samples, .flags = info->flags,
    };
    // As a monitor does for virtio-gpu's two commands: a vector given to create itself does not
    // reach the renderer's resource, which TRANSFER3D in a command stream reads.
    int error = linux_error(virgl_renderer_resource_create(&args, NULL, 0));
    if (!error && (error = linux_error(virgl_renderer_resource_attach_iov((int)resource, vector, 1))))
        virgl_renderer_resource_unref(resource);
    if (error) {
        free(vector);
        return error;
    }
    // What the guest's driver makes to hand to a compositor.
    struct virgl_renderer_resource_info made;
    if (state.gl->show_texture && (info->bind & (VIRGL_BIND_SCANOUT | VIRGL_BIND_SHARED)) &&
        !virgl_renderer_resource_get_info((int)resource, &made) && made.tex_id)
        state.gl->show_texture(state.gl->ctx, made.tex_id, resource);
    return 0;
}

static int blob_create(void *ctx, uint32_t context, uint32_t resource, const void *commands, uint32_t commands_size,
                       uint64_t blob, void *backing, uint64_t size) {
    (void)ctx;
    int error = linux_error(virgl_renderer_submit_cmd((void *)commands, (int)context, (int)(commands_size / 4)));
    if (error) return error;
    Blob *made = calloc(1, sizeof(*made));
    if (!made) return -LINUX_ENOMEM;
    struct virgl_renderer_resource_create_blob_args args = {
        .res_handle = resource, .ctx_id = context, .blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D,
        .blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE, .blob_id = blob, .size = size,
    };
    struct virgl_renderer_resource_info info;
    error = linux_error(virgl_renderer_resource_create_blob(&args));
    if (error) {
        free(made);
        return error;
    }
    // Only buffers are made with bytes of the guest's (VIRGL_RESOURCE_FLAG_MAP_PERSISTENT), and
    // GL's are of the size asked for: the backing is that, in whole pages.
    error = linux_error(virgl_renderer_resource_get_info((int)resource, &info));
    if (!error && (!info.tex_id || info.height != 1 || info.width > size)) error = -LINUX_EINVAL;
    if (error) {
        virgl_renderer_resource_unref(resource);
        free(made);
        return error;
    }
    *made = (Blob){.next = state.blobs, .resource = resource, .buffer = info.tex_id};
    state.blobs = made;
    state.gl->buffer_memory(state.gl->ctx, made->buffer, backing, info.width);
    return 0;
}

static void resource_destroy(void *ctx, uint32_t resource) {
    (void)ctx;
    for (Blob **link = &state.blobs; *link; link = &(*link)->next) {
        Blob *blob = *link;
        if (blob->resource != resource) continue;
        // The renderer may hold the buffer longer than the guest does, its bytes it may not.
        state.gl->buffer_memory(state.gl->ctx, blob->buffer, NULL, 0);
        *link = blob->next;
        free(blob);
        break;
    }
    struct iovec *vector = NULL;
    int count = 0;
    if (state.gl->show_texture) state.gl->show_texture(state.gl->ctx, 0, resource);
    virgl_renderer_resource_detach_iov((int)resource, &vector, &count);
    virgl_renderer_resource_unref(resource);
    free(vector);
}

static void context_attach(void *ctx, uint32_t context, uint32_t resource) {
    (void)ctx;
    virgl_renderer_ctx_attach_resource((int)context, (int)resource);
}

static void context_detach(void *ctx, uint32_t context, uint32_t resource) {
    (void)ctx;
    virgl_renderer_ctx_detach_resource((int)context, (int)resource);
}

static int transfer(void *ctx, uint32_t context, uint32_t resource, int to_host, uint32_t level, const HostGpuBox *box,
                    uint64_t offset, uint32_t stride, uint32_t layer_stride) {
    (void)ctx;
    struct virgl_box area = {.x = box->x, .y = box->y, .z = box->z, .w = box->w, .h = box->h, .d = box->d};
    // No vector: the resource's own backing.
    if (to_host)
        return linux_error(virgl_renderer_transfer_write_iov(resource, context, (int)level, stride, layer_stride, &area,
                                                             offset, NULL, 0));
    return linux_error(virgl_renderer_transfer_read_iov(resource, context, level, stride, layer_stride, &area, offset,
                                                        NULL, 0));
}

static int submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    (void)ctx;
    // virglrenderer never writes the buffer (virglrenderer.h).
    int error = linux_error(virgl_renderer_submit_cmd((void *)commands, (int)context, (int)(size / 4)));
    if (error) return error;
    state.made = fence;
    return linux_error(virgl_renderer_create_fence((int)(uint32_t)fence, context));
}

static uint64_t retired(void *ctx) {
    (void)ctx;
    if (state.retired == state.made) return state.retired;
    uint32_t done = state.gl->fences_done ? state.gl->fences_done(state.gl->ctx) : state.done + 1;
    if (done != state.done) virgl_renderer_poll();
    state.done = done;
    return state.retired;
}

// ---- What resources hold ------------------------------------------------------------------------

static int64_t image_size(void *ctx, uint32_t resource, uint32_t level) {
    (void)ctx;
    for (const Blob *blob = state.blobs; blob; blob = blob->next)
        if (blob->resource == resource) return 0; // its bytes are the guest's memory
    return virgl_image_size(state.gl, resource, level);
}

static int read_image(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, void *out, uint64_t size,
                      uint64_t *place) {
    (void)ctx;
    return virgl_image_read(state.gl, resource, level, layer, out, size, place);
}

static int write_image(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, const void *bytes, uint64_t size,
                       uint64_t place) {
    (void)ctx;
    return virgl_image_write(state.gl, resource, level, layer, bytes, size, place);
}

// The renderer refuses every submission of a context after an error of its commands: also an empty one. It
// does not look when the context is the current one, so another is made that first.
static int context_failed(void *ctx, uint32_t context) {
    (void)ctx;
    uint32_t nothing = 0;
    virgl_renderer_force_ctx_0();
    return virgl_renderer_submit_cmd(&nothing, (int)context, 1) != 0;
}

const HostGpu *host_gpu_virgl_start(const HostGlContexts *gl, char *why, unsigned why_size) {
    if (state.started) {
        snprintf(why, why_size, "virglrenderer is already started");
        return NULL;
    }
    state.gl = gl;
    state.made = state.retired = 0;
    state.done = 0;
    virgl_set_log_callback(log_message, NULL, NULL);
    int error = virgl_renderer_init(&state, VIRGL_RENDERER_USE_GLES, &callbacks);
    if (error) {
        snprintf(why, why_size, "virglrenderer found no GLES 3.0 or later (%d)", error);
        return NULL;
    }
    state.started = 1;
    state.gpu = (HostGpu){
        .ctx = &state,
        .capset_info = capset_info,
        .capset = capset,
        .context_create = context_create,
        .context_destroy = context_destroy,
        .resource_create = resource_create,
        .resource_destroy = resource_destroy,
        .blob_create = gl->buffer_memory ? blob_create : NULL,
        .context_attach = context_attach,
        .context_detach = context_detach,
        .transfer = transfer,
        .submit = submit,
        .retired = retired,
        .image_size = image_size,
        .read = read_image,
        .write = write_image,
        .context_failed = context_failed,
    };
    return &state.gpu;
}

void host_gpu_virgl_stop(void) {
    if (!state.started) return;
    virgl_renderer_cleanup(&state);
    state.started = 0;
}
