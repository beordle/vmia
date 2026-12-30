// The virtio-gpu in a snapshot (refactor/63-gpu-snapshot.md, sections 5 to 7): what each context is, as the
// commands that make it again (virgl_ledger.h), and what each resource holds.
//
// Two sections, before the memory that maps the backings: SNAPSHOT_GPU, the resources and contexts, and a
// SNAPSHOT_GPU_DATA for each run of bytes. They come once, with a session's first process: the device is the
// instance's. The files that have the contexts come with their processes, so what a context is waits for the
// last of them (kernel_virtgpu_restore_finish).

#include "virgl_wire.h"
#include "virtgpu_internal.h"

#include "core/host_memory.h"
#include "core/linux_errno.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/snapshot.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PIECE = 1 << 20,        // of a backing, in one section
    IMAGE_MAX = 256 << 20,  // bytes: a level of 8192 by 8192 texels
    CAPS_MAX = 1 << 16,
    LAST_VIEWS = 1,         // an object of the context that sets the last views
    BACKING = 0, IMAGE = 1, // what a run of bytes is of
    RAW = 0, LZ4 = 1, ZEROS = 2, // and how it is kept
};

typedef struct {
    uint32_t id, capset, failed, count;
    uint32_t *words; // the ledger's replay
} SavedContext;

typedef struct {
    uint32_t resource, kind, level, layer;
    uint64_t offset, place, size; // `offset`: into a backing; `place`: HostGpu.read's
} Run;

typedef struct VirtgpuRestore {
    SavedContext *contexts;
    uint32_t context_count;
    uint32_t resource_count;
    uint32_t (*views)[VIRGL_VIEW_WORDS]; // by id - 1: the last of each, which the replays do not say
    unsigned char *lent;                 // by id - 1: to the context that is being replayed
    uint32_t helper; // a context of no file's, or 0
} VirtgpuRestore;

static int say(char *message, size_t capacity, int error, const char *format, ...) __attribute__((format(printf, 4, 5)));
static int say(char *message, size_t capacity, int error, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(message, capacity, format, args);
    va_end(args);
    return error;
}

// ---- What is saved ------------------------------------------------------------------------------------

// GLES forwarding without virgl keeps its older way (virtgpu.c, file_unsaved): its state is the host's to save.
int virtgpu_saved_whole(const KernelGpu *gpu) {
    if (!gpu->host.read) return 0;
    for (const VirtgpuFile *file = gpu->files; file; file = file->next)
        if (file->context && virtgpu_capset_is_virgl(file->capset)) return 1;
    for (uint32_t i = 0; i < gpu->resource_count; ++i) {
        const VirtgpuResource *resource = gpu->resources[i];
        if (resource && (!host_gpu_resource_is_blob(&resource->info) || resource->blob_mem == VIRTGPU_BLOB_HOST3D)) return 1;
    }
    return 0;
}

int kernel_virtgpu_snapshot_whole(KernelGpu *gpu) {
    if (!kernel_gpu_online(gpu)) return 0;
    kernel_mutex_lock(&gpu->lock);
    int whole = virtgpu_saved_whole(gpu);
    kernel_mutex_unlock(&gpu->lock);
    return whole;
}

static VirtgpuFile *context_file(const KernelGpu *gpu, uint32_t context) {
    VirtgpuFile *file = gpu->files;
    while (file && file->context != context) file = file->next;
    return file;
}

// Nothing more comes of a context's commands.
static int context_failed(const VirtgpuFile *file) {
    return file->failed || (file->ledger && virgl_ledger_lost(file->ledger)) ||
           file->gpu->host.context_failed(file->gpu->host.ctx, file->context);
}

const char *virtgpu_file_unsaved(const VirtgpuFile *file) {
    if (!file->context) return NULL;
    if (file->capset == HOST_GPU_CAPSET_VULKAN) return "draws with Vulkan";
    if (!virtgpu_capset_is_virgl(file->capset)) return "draws with forwarded GLES, beside a program that draws with virgl";
    if (context_failed(file)) return NULL;
    return file->ledger ? virgl_ledger_unsaved(file->ledger) : "draws with virgl, and there was no memory to follow it";
}

// ---- Saving --------------------------------------------------------------------------------------------

static int all_zeros(const unsigned char *bytes, uint64_t size) {
    return !size || (!bytes[0] && !memcmp(bytes, bytes + 1, (size_t)size - 1));
}

static int put_run(SnapshotWriter *out, const Run *run, const unsigned char *bytes, unsigned char *room) {
    uint8_t codec = RAW;
    size_t stored = (size_t)run->size, packed = 0;
    if (all_zeros(bytes, run->size)) codec = ZEROS, stored = 0;
    else if (!snapshot_lz4_compress(bytes, (size_t)run->size, room, (size_t)run->size, &packed) && packed < run->size)
        codec = LZ4, stored = packed;
    snapshot_begin(out, SNAPSHOT_GPU_DATA, SNAPSHOT_REQUIRED);
    snapshot_put_u32(out, run->resource);
    snapshot_put_u32(out, run->kind);
    snapshot_put_u32(out, run->level);
    snapshot_put_u32(out, run->layer);
    snapshot_put_u64(out, run->offset);
    snapshot_put_u64(out, run->place);
    snapshot_put_u64(out, run->size);
    snapshot_put_u8(out, codec);
    snapshot_put_bytes(out, codec == LZ4 ? room : bytes, stored);
    snapshot_end(out);
    return out->error;
}

// A blob has no images: its bytes are its backing's. What a blob says of levels nobody has checked.
static uint32_t image_levels(const VirtgpuResource *resource) {
    if (host_gpu_resource_is_blob(&resource->info) || resource->blob_mem == VIRTGPU_BLOB_HOST3D) return 0;
    return resource->info.last_level + 1;
}

// Every level's size, before anything is written: a snapshot that fails says which resource it was.
static int check_images(const KernelGpu *gpu, const VirtgpuResource *resource, int64_t *largest, char *message, size_t capacity) {
    for (uint32_t level = 0; level < image_levels(resource); ++level) {
        int64_t size = gpu->host.image_size(gpu->host.ctx, resource->id, level);
        if (size > IMAGE_MAX) size = -LINUX_EFBIG;
        if (size < 0)
            return say(message, capacity, -LINUX_ENOTSUP,
                       "resource %u of the GPU's (target %u, format %u, %ux%u, %u samples) cannot be read back", resource->id,
                       resource->info.target, resource->info.format, resource->info.width, resource->info.height,
                       resource->info.nr_samples);
        if (size > *largest) *largest = size;
    }
    return 0;
}

static int put_contents(KernelGpu *gpu, const VirtgpuResource *resource, unsigned char *bytes, unsigned char *room,
                        SnapshotWriter *out) {
    int error = 0;
    host_memory_fetch(resource->handle, 0, resource->size);
    for (uint64_t at = 0; at < resource->size && !error; at += PIECE) {
        Run run = {.resource = resource->id, .kind = BACKING, .offset = at,
                   .size = resource->size - at < PIECE ? resource->size - at : PIECE};
        if (!all_zeros(resource->view + at, run.size)) error = put_run(out, &run, resource->view + at, room);
    }
    for (uint32_t level = 0; level < image_levels(resource) && !error; ++level) {
        int64_t size = gpu->host.image_size(gpu->host.ctx, resource->id, level);
        if (size < 0) return (int)size;
        for (uint32_t layer = 0; size && layer < host_gpu_resource_layers(&resource->info, level) && !error; ++layer) {
            Run run = {.resource = resource->id, .kind = IMAGE, .level = level, .layer = layer, .size = (uint64_t)size};
            error = gpu->host.read(gpu->host.ctx, resource->id, level, layer, bytes, run.size, &run.place);
            if (!error) error = put_run(out, &run, bytes, room);
        }
    }
    return error;
}

static void put_info(SnapshotWriter *out, const HostGpuResource *info) {
    const uint32_t fields[] = {info->target, info->format, info->bind, info->width, info->height,
                               info->depth, info->array_size, info->last_level, info->nr_samples, info->flags};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) snapshot_put_u32(out, fields[i]);
}

static void put_resource(SnapshotWriter *out, const KernelGpu *gpu, const VirtgpuResource *resource) {
    // The ledger is ahead of the host, which may not have taken the view of a context that is past use.
    const VirtgpuFile *viewer = resource->last_view[0] ? context_file(gpu, resource->viewer) : NULL;
    int viewed = !viewer || !context_failed(viewer);
    size_t opened = snapshot_open_record(out);
    snapshot_put_u32(out, resource->id);
    snapshot_put_u32(out, resource->blob_mem);
    snapshot_put_u64(out, resource->size);
    put_info(out, &resource->info);
    for (int i = 0; i < VIRGL_VIEW_WORDS; ++i) snapshot_put_u32(out, viewed ? resource->last_view[i] : 0);
    snapshot_put_u64(out, resource->blob.id);
    snapshot_put_u32(out, resource->blob.context);
    snapshot_put_u32(out, resource->blob.size);
    if (resource->blob.size) snapshot_put_bytes(out, resource->blob.commands, resource->blob.size);
    snapshot_close_record(out, opened);
}

static int put_context(SnapshotWriter *out, const VirtgpuFile *file) {
    VirglWords words = {0};
    int failed = context_failed(file), error = failed ? 0 : virgl_ledger_replay(file->ledger, &words);
    if (!error) {
        size_t opened = snapshot_open_record(out);
        snapshot_put_u32(out, file->context);
        snapshot_put_u32(out, file->capset);
        snapshot_put_u32(out, (uint32_t)failed);
        snapshot_put_u32(out, words.count);
        for (uint32_t i = 0; i < words.count; ++i) snapshot_put_u32(out, words.words[i]);
        snapshot_close_record(out, opened);
    }
    free(words.words);
    return error;
}

// What the programs' driver was told the GPU can do.
static int put_caps(const KernelGpu *gpu, SnapshotWriter *out) {
    uint32_t id = 0, version = 0, size = 0;
    for (uint32_t index = 0; !gpu->host.capset_info(gpu->host.ctx, index, &id, &version, &size); ++index) {
        if (id != HOST_GPU_CAPSET_VIRGL2 || size > CAPS_MAX) continue;
        void *caps = calloc(1, size ? size : 1);
        int error = caps ? virtgpu_caps(gpu, id, version, caps, size) : -LINUX_ENOMEM;
        if (!error) {
            snapshot_put_u32(out, id);
            snapshot_put_u32(out, version);
            snapshot_put_u32(out, size);
            snapshot_put_bytes(out, caps, size);
        }
        free(caps);
        return error;
    }
    return -LINUX_ENOTSUP;
}

static int save_locked(KernelGpu *gpu, SnapshotWriter *out, char *message, size_t capacity) {
    uint32_t resources = 0, contexts = 0;
    int64_t largest = PIECE;
    int error = 0;
    for (const VirtgpuFile *file = gpu->files; file; file = file->next) {
        const char *why = virtgpu_file_unsaved(file);
        if (why) return say(message, capacity, -LINUX_ENOTSUP, "a program %s, which a snapshot does not hold yet", why);
        contexts += file->context != 0;
    }
    for (uint32_t i = 0; i < gpu->resource_count; ++i) {
        if (!gpu->resources[i]) continue;
        ++resources;
        if ((error = check_images(gpu, gpu->resources[i], &largest, message, capacity))) return error;
    }
    snapshot_begin(out, SNAPSHOT_GPU, SNAPSHOT_REQUIRED);
    error = put_caps(gpu, out);
    snapshot_put_u32(out, gpu->next_context);
    snapshot_put_u32(out, gpu->resource_count);
    snapshot_put_u32(out, resources);
    for (uint32_t i = 0; i < gpu->resource_count; ++i)
        if (gpu->resources[i]) put_resource(out, gpu, gpu->resources[i]);
    snapshot_put_u32(out, contexts);
    for (const VirtgpuFile *file = gpu->files; file && !error; file = file->next)
        if (file->context) error = put_context(out, file);
    if (error) {
        snapshot_cancel(out);
        return say(message, capacity, error, "the state of the GPU's contexts cannot be saved");
    }
    snapshot_end(out);
    unsigned char *bytes = malloc((size_t)largest), *room = malloc((size_t)largest);
    if (!bytes || !room) error = say(message, capacity, -LINUX_ENOMEM, "no memory to read the GPU's resources");
    for (uint32_t i = 0; i < gpu->resource_count && !error; ++i) {
        const VirtgpuResource *resource = gpu->resources[i];
        if (resource && (error = put_contents(gpu, resource, bytes, room, out)))
            say(message, capacity, error, "resource %u of the GPU's (target %u, format %u, %ux%u) cannot be saved", resource->id,
                resource->info.target, resource->info.format, resource->info.width, resource->info.height);
    }
    free(bytes);
    free(room);
    return error;
}

int kernel_virtgpu_snapshot_save(KernelGpu *gpu, SnapshotWriter *out, char *message, size_t capacity) {
    if (!kernel_gpu_online(gpu)) return 0;
    kernel_mutex_lock(&gpu->lock);
    int error = virtgpu_saved_whole(gpu) ? save_locked(gpu, out, message, capacity) : 0;
    kernel_mutex_unlock(&gpu->lock);
    return error;
}

// ---- Restoring -----------------------------------------------------------------------------------------

void virtgpu_restore_free(KernelGpu *gpu) {
    VirtgpuRestore *restore = gpu->restore;
    if (!restore) return;
    for (uint32_t i = 0; i < restore->context_count; ++i) free(restore->contexts[i].words);
    free(restore->contexts);
    free(restore->views);
    free(restore->lent);
    free(restore);
    gpu->restore = NULL;
}

// The bytes of the payload that are left, as a record's count of `size` each has to fit.
static int fits(const SnapshotReader *in, uint64_t count, uint64_t size) {
    return !in->error && count <= (in->size - in->position) / size;
}

// The programs go on with what their driver was told of the GPU: the one here has it all, or cannot run them. What it
// has beside that, a driver that asks from now on is not told either: it shares textures with the others.
static int caps_restored(KernelGpu *gpu, SnapshotReader *in, char *message, size_t capacity) {
    uint32_t id = snapshot_get_u32(in), version = snapshot_get_u32(in), size = snapshot_get_u32(in);
    if (id != HOST_GPU_CAPSET_VIRGL2 || size > CAPS_MAX || size % 4 || !fits(in, size, 1)) return -LINUX_EINVAL;
    uint32_t *told = malloc((size_t)size + 1), *here = calloc(1, (size_t)size + 1);
    int error = told && here ? 0 : -LINUX_ENOMEM;
    if (!error) {
        snapshot_get_bytes(in, told, size);
        error = gpu->host.capset(gpu->host.ctx, id, version, here, size);
        const char *missing = error ? NULL : virgl_caps_missing(here, told, size / 4);
        if (error) say(message, capacity, error, "the GPU here has no virgl driver");
        else if (missing)
            error = say(message, capacity, -LINUX_ENOTSUP,
                        "the programs were told of a GPU that can do more than the one here (%s)", missing);
        else error = virtgpu_limit(gpu, told, size / 4);
    }
    free(told);
    free(here);
    return error;
}

static int resource_restored(KernelGpu *gpu, SnapshotReader *stream) {
    SnapshotReader in;
    if (snapshot_get_record(stream, &in)) return -LINUX_EINVAL;
    uint32_t id = snapshot_get_u32(&in), blob_mem = snapshot_get_u32(&in);
    uint64_t size = snapshot_get_u64(&in);
    uint32_t fields[10];
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) fields[i] = snapshot_get_u32(&in);
    if (in.error || !id || id > gpu->restore->resource_count || blob_mem > VIRTGPU_BLOB_HOST3D) return -LINUX_EINVAL;
    for (int i = 0; i < VIRGL_VIEW_WORDS; ++i) gpu->restore->views[id - 1][i] = snapshot_get_u32(&in);
    VirtgpuBlob blob = {.id = snapshot_get_u64(&in)};
    blob.context = snapshot_get_u32(&in), blob.size = snapshot_get_u32(&in);
    if (in.error || blob.size > VIRTGPU_BLOB_COMMANDS_MAX || blob.size % 4 || !fits(&in, blob.size, 1)) return -LINUX_EINVAL;
    VirtgpuResource *resource;
    int error = virtgpu_resource_restored(gpu, id, size, &resource);
    if (error) return error;
    if (resource->on_host || resource->blob.commands || resource->size != size) return -LINUX_EINVAL;
    resource->info = (HostGpuResource){fields[0], fields[1], fields[2], fields[3], fields[4],
                                       fields[5], fields[6], fields[7], fields[8], fields[9]};
    resource->blob_mem = blob_mem;
    if (blob_mem == VIRTGPU_BLOB_HOST3D) { // made by its context's commands (blobs_restored)
        if (!(blob.commands = malloc(blob.size ? blob.size : 1))) return -LINUX_ENOMEM;
        snapshot_get_bytes(&in, blob.commands, blob.size);
        resource->blob = blob;
        return in.error;
    }
    error = gpu->host.resource_create(gpu->host.ctx, id, &resource->info, resource->view, size);
    resource->on_host = !error;
    return error;
}

static int context_record(SavedContext *context, SnapshotReader *stream) {
    SnapshotReader in;
    if (snapshot_get_record(stream, &in)) return -LINUX_EINVAL;
    context->id = snapshot_get_u32(&in), context->capset = snapshot_get_u32(&in);
    context->failed = snapshot_get_u32(&in);
    uint32_t count = snapshot_get_u32(&in);
    if (!context->id || !virtgpu_capset_is_virgl(context->capset) || !fits(&in, count, 4)) return -LINUX_EINVAL;
    if (!(context->words = malloc((size_t)count * 4 + 4))) return -LINUX_ENOMEM;
    for (uint32_t i = 0; i < count; ++i) context->words[i] = snapshot_get_u32(&in);
    context->count = count;
    return in.error;
}

static int state_restored(KernelGpu *gpu, SnapshotReader *in, char *message, size_t capacity) {
    if (gpu->restore) return -LINUX_EINVAL;
    int error = caps_restored(gpu, in, message, capacity);
    if (error) return error;
    VirtgpuRestore *restore = gpu->restore = calloc(1, sizeof(*restore));
    if (!restore) return -LINUX_ENOMEM;
    uint32_t next_context = snapshot_get_u32(in);
    restore->resource_count = snapshot_get_u32(in);
    if (in->error || restore->resource_count > VIRTGPU_RESOURCES_MAX) return -LINUX_EINVAL;
    restore->views = calloc((size_t)restore->resource_count + 1, sizeof(*restore->views));
    restore->lent = calloc((size_t)restore->resource_count + 1, 1);
    if (!restore->views || !restore->lent) return -LINUX_ENOMEM;
    for (uint32_t i = 0, count = snapshot_get_u32(in); i < count; ++i)
        if ((error = resource_restored(gpu, in))) return error;
    uint32_t contexts = snapshot_get_u32(in);
    if (!fits(in, contexts, 4)) return -LINUX_EINVAL;
    if (!(restore->contexts = calloc((size_t)contexts + 1, sizeof(*restore->contexts)))) return -LINUX_ENOMEM;
    for (uint32_t i = 0; i < contexts; ++i) {
        SavedContext *context = &restore->contexts[restore->context_count++];
        if ((error = context_record(context, in))) return error;
        if (context->id > next_context) return -LINUX_EINVAL;
    }
    if (next_context > gpu->next_context) gpu->next_context = next_context;
    return in->error;
}

static int image_restored(KernelGpu *gpu, const Run *run, const unsigned char *bytes) {
    const VirtgpuResource *resource = virtgpu_resource(gpu, run->resource);
    if (!resource->on_host || run->layer >= host_gpu_resource_layers(&resource->info, run->level) ||
        gpu->host.image_size(gpu->host.ctx, resource->id, run->level) != (int64_t)run->size)
        return -LINUX_EINVAL;
    return gpu->host.write(gpu->host.ctx, resource->id, run->level, run->layer, bytes, run->size, run->place);
}

static int run_restored(KernelGpu *gpu, SnapshotReader *in) {
    Run run = {.resource = snapshot_get_u32(in)};
    run.kind = snapshot_get_u32(in), run.level = snapshot_get_u32(in), run.layer = snapshot_get_u32(in);
    run.offset = snapshot_get_u64(in), run.place = snapshot_get_u64(in), run.size = snapshot_get_u64(in);
    uint8_t codec = snapshot_get_u8(in);
    VirtgpuResource *resource = in->error || !gpu->restore ? NULL : virtgpu_resource(gpu, run.resource);
    if (!resource || run.kind > IMAGE || codec > ZEROS || !run.size || run.size > IMAGE_MAX) return -LINUX_EINVAL;
    int backing = run.kind == BACKING;
    if (backing ? run.offset > resource->size || run.size > resource->size - run.offset : run.level >= image_levels(resource))
        return -LINUX_EINVAL;
    const unsigned char *stored = in->data + in->position;
    size_t left = in->size - in->position;
    unsigned char *bytes = backing ? resource->view + run.offset : malloc((size_t)run.size);
    if (!bytes) return -LINUX_ENOMEM;
    int error = 0;
    if (codec == ZEROS) memset(bytes, 0, (size_t)run.size);
    else if (codec == LZ4) error = snapshot_lz4_decompress(stored, left, bytes, (size_t)run.size);
    else if (left < run.size) error = -LINUX_EINVAL;
    else memcpy(bytes, stored, (size_t)run.size);
    if (backing) {
        if (!error) host_memory_publish(resource->handle, run.offset, run.size);
        return error;
    }
    if (!error) error = image_restored(gpu, &run, bytes);
    free(bytes);
    return error;
}

int kernel_virtgpu_restore_state(KernelGpu *gpu, SnapshotReader *in, char *message, size_t capacity) {
    kernel_mutex_lock(&gpu->lock);
    int error = gpu->host.read ? state_restored(gpu, in, message, capacity)
                               : say(message, capacity, -LINUX_ENOTSUP, "the GPU here cannot take the state of another");
    kernel_mutex_unlock(&gpu->lock);
    return error;
}

int kernel_virtgpu_restore_data(KernelGpu *gpu, SnapshotReader *in) {
    kernel_mutex_lock(&gpu->lock);
    int error = run_restored(gpu, in);
    kernel_mutex_unlock(&gpu->lock);
    return error;
}

// ---- The contexts, once every file is back ---------------------------------------------------------------

int virtgpu_lend(VirtgpuFile *file, uint32_t id) {
    KernelGpu *gpu = file->gpu;
    if (!gpu->restore || id > gpu->restore->resource_count || !virtgpu_resource(gpu, id)) return 0;
    if (!gpu->restore->lent[id - 1]) {
        gpu->restore->lent[id - 1] = 1;
        gpu->host.context_attach(gpu->host.ctx, file->context, id);
    }
    return 1;
}

static int submit(KernelGpu *gpu, uint32_t context, const uint32_t *words, uint32_t count) {
    if (!count) return 0;
    int error = gpu->host.submit(gpu->host.ctx, context, words, count * 4, gpu->next_fence + 1);
    if (!error) ++gpu->next_fence;
    return error;
}

// A context that no file has: where the one that made a blob is gone, and for the last views.
static int helper_context(KernelGpu *gpu, uint32_t *out) {
    if (!gpu->restore->helper) {
        uint32_t context = ++gpu->next_context;
        int error = gpu->host.context_create(gpu->host.ctx, context, HOST_GPU_CAPSET_VIRGL2, "vmia-restore");
        if (error) return error;
        gpu->restore->helper = context;
    }
    *out = gpu->restore->helper;
    return 0;
}

static int blobs_restored(KernelGpu *gpu) {
    for (uint32_t i = 0; i < gpu->resource_count; ++i) {
        VirtgpuResource *resource = gpu->resources[i];
        if (!resource || resource->on_host || !resource->blob.commands) continue;
        if (!gpu->host.blob_create) return -LINUX_ENOTSUP;
        uint32_t context = resource->blob.context;
        const VirtgpuFile *file = context_file(gpu, context);
        int error = file && !file->failed ? 0 : helper_context(gpu, &context);
        if (!error)
            error = gpu->host.blob_create(gpu->host.ctx, context, resource->id, resource->blob.commands, resource->blob.size,
                                          resource->blob.id, resource->view, resource->size);
        if (error) return error;
        resource->on_host = 1;
    }
    return 0;
}

static int context_restored(KernelGpu *gpu, const SavedContext *saved) {
    VirtgpuFile *file = context_file(gpu, saved->id);
    if (!file || file->failed) return 0;
    if (file->ledger) return -LINUX_EINVAL; // two records of one context
    for (uint32_t id = 1; id <= file->held_count; ++id)
        if (file->held[id - 1]) gpu->host.context_attach(gpu->host.ctx, saved->id, id);
    if (!(file->ledger = virtgpu_ledger_new(file))) return -LINUX_ENOMEM;
    virgl_ledger_submit(file->ledger, saved->words, saved->count, 0);
    int error = virgl_ledger_lost(file->ledger) ? -LINUX_EINVAL : submit(gpu, saved->id, saved->words, saved->count);
    for (uint32_t id = 1; id <= gpu->restore->resource_count; ++id) {
        if (!gpu->restore->lent[id - 1]) continue;
        gpu->restore->lent[id - 1] = 0;
        gpu->host.context_detach(gpu->host.ctx, saved->id, id);
    }
    virtgpu_ledgers_settle(gpu);
    if (!error && gpu->host.context_failed(gpu->host.ctx, saved->id)) error = -LINUX_EINVAL;
    return error;
}

// Setting a sampler view changes the texture itself, for every context (virgl_ledger.h): the replays left each as
// their last view of it did, in another order than the program. A view that is refused was refused then too, by a
// context that is gone: the texture stays as it is.
static int views_restored(KernelGpu *gpu) {
    for (uint32_t i = 0; i < gpu->restore->resource_count; ++i) {
        const uint32_t *view = gpu->restore->views[i];
        VirtgpuResource *resource = virtgpu_resource(gpu, i + 1);
        uint32_t context;
        if (!view[0] || !resource) continue;
        int error = helper_context(gpu, &context);
        if (error) return error;
        gpu->host.context_attach(gpu->host.ctx, context, i + 1);
        const uint32_t words[] = {
            VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, 1 + VIRGL_VIEW_WORDS), LAST_VIEWS,
            view[0], view[1], view[2], view[3], view[4],
            VIRGL_HEADER(VIRGL_SET_SAMPLER_VIEWS, 0, 3), 1 /* the fragment shader's */, 0, LAST_VIEWS,
        };
        if (submit(gpu, context, words, sizeof(words) / sizeof(words[0])) || gpu->host.context_failed(gpu->host.ctx, context)) {
            gpu->host.context_destroy(gpu->host.ctx, context);
            gpu->restore->helper = 0; // the next has another
            continue;
        }
        memcpy(resource->last_view, view, sizeof(resource->last_view));
        resource->viewer = context;
    }
    return 0;
}

static int finish(KernelGpu *gpu, char *message, size_t capacity) {
    VirtgpuRestore *restore = gpu->restore;
    for (uint32_t i = 0; i < restore->context_count; ++i) {
        const SavedContext *saved = &restore->contexts[i];
        VirtgpuFile *file = gpu->files;
        while (file && file->restored_context != saved->id) file = file->next;
        if (!file) continue; // no process of the snapshot has it
        int error = gpu->host.context_create(gpu->host.ctx, saved->id, saved->capset, "restore");
        if (error) return say(message, capacity, error, "the GPU here makes no context");
        file->context = saved->id, file->capset = saved->capset, file->failed = saved->failed != 0;
        file->restored_context = 0;
    }
    for (const VirtgpuFile *file = gpu->files; file; file = file->next)
        if (file->restored_context) return say(message, capacity, -LINUX_EINVAL, "a context of the GPU's is missing");
    int error = blobs_restored(gpu);
    if (!error && restore->helper && gpu->host.context_failed(gpu->host.ctx, restore->helper)) error = -LINUX_EINVAL;
    if (error) return say(message, capacity, error, "the GPU here does not make the program's buffers");
    for (uint32_t i = 0; i < restore->context_count; ++i)
        if ((error = context_restored(gpu, &restore->contexts[i])))
            return say(message, capacity, error, "the GPU here does not take the state of context %u", restore->contexts[i].id);
    if ((error = views_restored(gpu))) return say(message, capacity, error, "the GPU here makes no context");
    if (restore->helper) gpu->host.context_destroy(gpu->host.ctx, restore->helper);
    return 0;
}

// Lets go of what no file has a handle of, and no context names. Mappings keep the bytes.
static void retire_unclaimed(KernelGpu *gpu) {
    for (uint32_t i = 0; i < gpu->resource_count; ++i) {
        VirtgpuResource *resource = gpu->resources[i];
        if (!resource || resource->refs) continue;
        gpu->resources[i] = NULL;
        virtgpu_resource_retire(gpu, resource);
    }
}

int kernel_virtgpu_restore_finish(KernelGpu *gpu, char *message, size_t capacity) {
    if (!gpu) return 0;
    kernel_mutex_lock(&gpu->lock);
    int error = gpu->restore ? finish(gpu, message, capacity) : 0;
    if (!error) retire_unclaimed(gpu);
    virtgpu_restore_free(gpu);
    kernel_mutex_unlock(&gpu->lock);
    return error;
}
