// The instance's virtio-gpu (virtgpu.h), as Linux's drivers/gpu/drm/virtio shows it to a process:
// a DRM render node whose resources are the host's. A resource's guest copy (its backing, which the
// guest maps) is a host memory object; the host's backend reads and writes it in transfers, and the
// device keeps it coherent with the guest's mappings around them (core/host_memory.h).
//
// Like Linux: an open file is a DRM file with its own GEM handles; its 3D context is made the first
// time it renders (execbuffer, a 3D transfer, wait); a handle's resource is attached to its file's
// context; mmap of the file at a buffer's offset (VIRTGPU_MAP) maps that buffer's backing; a PRIME
// export is a file of its own (a dma-buf) that another file imports.

#include "virtgpu.h"

#include "virgl_ledger.h"

#include "core/event/park.h"
#include "core/event/waiter.h"
#include "core/fd/fd_events.h"
#include "core/host_memory.h"
#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/net/uevent.h"
#include "core/snapshot/snapshot.h"
#include "core/task/task.h"
#include "core/types.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    DRM_TYPE = 0x64, // 'd'
    // Core DRM ioctls (include/uapi/drm/drm.h).
    NR_VERSION = 0x00, NR_GEM_CLOSE = 0x09, NR_GET_CAP = 0x0c, NR_SET_CLIENT_CAP = 0x0d,
    NR_PRIME_HANDLE_TO_FD = 0x2d, NR_PRIME_FD_TO_HANDLE = 0x2e,
    // virtio-gpu's (include/uapi/drm/virtgpu_drm.h), from DRM_COMMAND_BASE.
    NR_MAP = 0x41, NR_EXECBUFFER = 0x42, NR_GETPARAM = 0x43, NR_RESOURCE_CREATE = 0x44, NR_RESOURCE_INFO = 0x45,
    NR_TRANSFER_FROM_HOST = 0x46, NR_TRANSFER_TO_HOST = 0x47, NR_WAIT = 0x48, NR_GET_CAPS = 0x49,
    NR_RESOURCE_CREATE_BLOB = 0x4a, NR_CONTEXT_INIT = 0x4b,
    DRM_CAP_DUMB_BUFFER = 1, DRM_CAP_PRIME = 5, DRM_CAP_TIMESTAMP_MONOTONIC = 6, DRM_PRIME_CAP_IMPORT = 1,
    DRM_PRIME_CAP_EXPORT = 2,
    PARAM_3D_FEATURES = 1, PARAM_CAPSET_QUERY_FIX = 2, PARAM_RESOURCE_BLOB = 3,
    PARAM_HOST_VISIBLE = 4, PARAM_CROSS_DEVICE = 5,
    PARAM_CONTEXT_INIT = 6, PARAM_CAPSET_IDS = 7,
    BLOB_MEM_GUEST = 1, BLOB_MEM_HOST3D = 2,
    BLOB_COMMANDS_MAX = 4096, // what makes one resource
    CONTEXT_PARAM_CAPSET_ID = 1, CONTEXT_PARAM_NUM_RINGS = 2,
    BLOB_SIZE_MAX = 256u << 20,
    CONTEXT_PARAMS_MAX = 16,
    EXECBUF_FENCE_FD_IN = 1, EXECBUF_FENCE_FD_OUT = 2, EXECBUF_RING_IDX = 4,
    WAIT_NOWAIT = 1,
    DRM_CLOEXEC = 02000000, DRM_RDWR = 2,
    PAGE = 4096,
    COMMANDS_MAX = 16 << 20, // what Linux's virtio_gpu_execbuffer_ioctl takes at most
    HANDLES_MAX = 1 << 16,
    RESOURCES_MAX = 1 << 20, // of an instance
    LEDGERS_MAX = 64 << 20,  // bytes, of every context of an instance
};

// Where a buffer's backing is in the device file's mapping space: by resource, as Linux's fake
// offsets name a GEM object.
#define MAP_SHIFT 32
// The identity of a mapping of a backing (KernelFileOps.memory_object), above every tmpfs device's
// and below perf's rings (core/perf/perf.c).
#define BACKING_IDENTITY(resource) ((UINT64_C(0xfffe) << 48) | (resource))

typedef struct Resource {
    uint32_t id, refs; // handles of every file, exported buffers, and what the contexts' ledgers name
    uint32_t let_go;   // of `refs`: what ledgers no longer name (KernelGpu.let_go)
    struct Resource *next_let_go;
    uint32_t last_view[VIRGL_VIEW_WORDS]; // of a texture: the last sampler view set of it (virgl_ledger.h), or 0
    int on_host;       // the host has it: not yet, of one whose mapping a restore came to first
    uint32_t blob_mem; // of a blob: BLOB_MEM_*
    HostGpuResource info;
    uint64_t size; // of the backing
    int64_t handle;
    unsigned char *view;
    uint64_t busy; // the fence of the last submission that named it
} Resource;

struct KernelGpu {
    HostGpu host;
    KernelMutex lock;
    KernelWaiterQueue fence_waiters;
    _Atomic int unplugged;
    uint64_t generation;
    Resource **resources; // by id - 1
    uint32_t resource_count;
    uint32_t next_context;
    uint64_t next_fence;
    VirglBudget ledgers;
    Resource *let_go; // until the commands that let go of them are with the host
};

// An open file of the render node: a DRM file (or a retired handle with gpu == NULL after restore).
typedef struct {
    KernelGpu *gpu;
    uint64_t generation;
    unsigned flags;
    uint32_t context; // 0 until it renders or VIRTGPU_CONTEXT_INIT
    uint32_t capset;  // 0 for legacy implicit context, or VIRTGPU_CONTEXT_INIT capset id
    uint32_t *handles; // resource ids, by handle - 1; 0 is free
    uint32_t handle_count;
    uint32_t *held; // how many handles it has of each resource, by id - 1
    uint32_t held_count;
    VirglLedger *ledger; // of a virgl context: what it is by now; NULL when there was no memory for one
    void *cmd_buf;     // reusable scratch buffer for EXECBUFFER (avoids per-submit malloc/free)
    size_t cmd_cap;
} GpuFile;

// A buffer a PRIME export made: holds its resource.
typedef struct {
    KernelGpu *gpu;
    uint64_t generation;
    uint32_t resource;
} GpuBuffer;

static const KernelFileOps gpu_file_ops, gpu_buffer_ops;

static int gpu_file_online(const GpuFile *file) {
    return file && file->gpu && !atomic_load_explicit(&file->gpu->unplugged, memory_order_acquire) &&
           file->generation == file->gpu->generation;
}

static int gpu_buffer_online(const GpuBuffer *buffer) {
    return buffer && buffer->gpu && !atomic_load_explicit(&buffer->gpu->unplugged, memory_order_acquire) &&
           buffer->generation == buffer->gpu->generation;
}

int kernel_gpu_online(const KernelGpu *gpu) {
    return gpu != NULL && !atomic_load_explicit(&gpu->unplugged, memory_order_acquire);
}

static void emit_drm_uevent(Instance *instance, const char *action) {
    if (!instance || !instance->uevents || !instance->processes) return;
    KernelUevents *queue = instance->uevents;
    char msg[512];
    int n = snprintf(msg, sizeof(msg),
                     "%s@/" KERNEL_GPU_DEVICE "/drm/renderD128%c"
                     "ACTION=%s%c"
                     "DEVPATH=/" KERNEL_GPU_DEVICE "/drm/renderD128%c"
                     "SUBSYSTEM=drm%c"
                     "DEVNAME=" KERNEL_GPU_NODE "%c"
                     "MAJOR=%d%c"
                     "MINOR=%d%c",
                     action, 0, action, 0, 0, 0, 0, KERNEL_GPU_MAJOR, 0, KERNEL_GPU_MINOR, 0);
    if (n <= 0 || (size_t)n > KERNEL_UDEV_MESSAGE_MAX) return;
    kernel_ptable_lock_word(instance->processes, &queue->lock);
    KernelUdevPacket *pkt = &queue->packets[queue->head % KERNEL_UDEV_PACKETS];
    pkt->port = 0;
    pkt->pid = 0;
    pkt->destination = 1; // NETLINK_KOBJECT_UEVENT kernel group
    pkt->length = (uint32_t)n;
    memcpy(pkt->bytes, msg, (size_t)n);
    ++queue->head;
    kernel_ptable_unlock_word(&queue->lock);
    if (instance->wake) kernel_wake_notify(instance->wake, &queue->changed, GUEST_EVENT_IN);
}

KernelGpu *kernel_gpu_new(const HostGpu *host) {
    KernelGpu *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) return NULL;
    gpu->host = *host;
    gpu->generation = 1;
    atomic_init(&gpu->unplugged, 0);
    gpu->ledgers.most = LEDGERS_MAX;
    kernel_mutex_init(&gpu->lock);
    kernel_wq_init(&gpu->fence_waiters);
    return gpu;
}

void kernel_gpu_unplug(Instance *instance) {
    if (!instance || !instance->gpu) return;
    KernelGpu *gpu = instance->gpu;
    if (atomic_exchange_explicit(&gpu->unplugged, 1, memory_order_acq_rel)) return;
    kernel_wq_notify(&gpu->fence_waiters, GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP);
    emit_drm_uevent(instance, "remove");
}

void kernel_gpu_replug(Instance *instance, KernelGpu *replacement) {
    if (!instance || !replacement) return;
    uint64_t next_gen = instance->gpu ? instance->gpu->generation + 1 : 1;
    replacement->generation = next_gen;
    atomic_store_explicit(&replacement->unplugged, 0, memory_order_release);
    instance->gpu = replacement;
    emit_drm_uevent(instance, "add");
}

void kernel_gpu_fence_signal(KernelGpu *gpu) {
    if (!gpu) return;
    kernel_wq_notify(&gpu->fence_waiters, GUEST_EVENT_IN | GUEST_EVENT_OUT);
}

static void resource_free(void *of) {
    Resource *resource = of;
    if (resource->view) host_memory_unmap(resource->view, resource->size);
    host_memory_close(resource->handle);
    free(resource);
}

// Has the host let go of `resource`, and frees it once it has: what was submitted before uses it.
static void resource_retire(KernelGpu *gpu, Resource *resource) {
    if (!resource->on_host) {
        resource_free(resource);
        return;
    }
    gpu->host.resource_destroy(gpu->host.ctx, resource->id);
    if (gpu->host.after) gpu->host.after(gpu->host.ctx, resource_free, resource);
    else resource_free(resource);
}

void kernel_gpu_free(KernelGpu *gpu) {
    if (!gpu) return;
    for (uint32_t index = 0; index < gpu->resource_count; ++index)
        if (gpu->resources[index]) resource_retire(gpu, gpu->resources[index]);
    free(gpu->resources);
    free(gpu);
}

// ---- Resources (under the lock) ----------------------------------------------------------------

static Resource *resource_of(KernelGpu *gpu, uint32_t id) {
    return id && id <= gpu->resource_count ? gpu->resources[id - 1] : NULL;
}

// What makes a blob of the host's (HostGpu.blob_create); NULL for any other resource.
typedef struct {
    const void *commands;
    uint64_t id;
    uint32_t context, commands_size;
} HostBlob;

// What a table of `count` entries grows to so that it has `needed`, at most `most`.
static uint32_t table_grown(uint32_t count, uint32_t needed, uint32_t most) {
    uint32_t grown = count ? count * 2 : 16;
    if (grown < needed) grown = needed;
    return grown > most ? most : grown;
}

// Makes room for ids up to `id` in the table.
static int resources_room(KernelGpu *gpu, uint32_t id) {
    if (id <= gpu->resource_count) return 0;
    if (id > RESOURCES_MAX) return -LINUX_ENOSPC;
    uint32_t count = table_grown(gpu->resource_count, id, RESOURCES_MAX);
    Resource **grown = realloc(gpu->resources, count * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    memset(grown + gpu->resource_count, 0, (count - gpu->resource_count) * sizeof(*grown));
    gpu->resources = grown;
    gpu->resource_count = count;
    return 0;
}

// A resource `id` with a backing of `size` bytes and nothing on the host yet, in no table.
static int resource_backing_new(uint32_t id, uint64_t size, Resource **out) {
    Resource *resource = calloc(1, sizeof(*resource));
    if (!resource) return -LINUX_ENOMEM;
    int error = host_memory_create(size, &resource->handle);
    if (error) {
        free(resource);
        return error;
    }
    resource->id = id, resource->size = size;
    if (!(resource->view = host_memory_map(resource->handle, size))) error = -LINUX_ENOMEM;
    if (!error) error = host_memory_grow(resource->handle, resource->view, 0, size);
    if (error) {
        resource_free(resource);
        return error;
    }
    *out = resource;
    return 0;
}

static int resource_new(KernelGpu *gpu, const HostGpuResource *info, uint64_t size, const HostBlob *blob, Resource **out) {
    uint32_t slot = 0;
    while (slot < gpu->resource_count && gpu->resources[slot]) ++slot;
    int error = resources_room(gpu, slot + 1);
    Resource *resource;
    if (!error) error = resource_backing_new(slot + 1, size, &resource);
    if (error) return error;
    resource->info = *info;
    if (blob)
        error = gpu->host.blob_create(gpu->host.ctx, blob->context, resource->id, blob->commands, blob->commands_size,
                                      blob->id, resource->view, size);
    else error = gpu->host.resource_create(gpu->host.ctx, resource->id, info, resource->view, size);
    if (error) {
        resource_free(resource);
        return error;
    }
    resource->on_host = 1;
    resource->refs = 1;
    gpu->resources[slot] = resource;
    *out = resource;
    return 0;
}

static void resource_put(KernelGpu *gpu, Resource *resource) {
    if (--resource->refs) return;
    gpu->resources[resource->id - 1] = NULL;
    resource_retire(gpu, resource);
}

// ---- Handles (under the lock) ------------------------------------------------------------------

static Resource *handle_resource(GpuFile *file, uint32_t handle) {
    return handle && handle <= file->handle_count ? resource_of(file->gpu, file->handles[handle - 1]) : NULL;
}

// Makes room for entry `needed`, counted from 1, in a table of numbers.
static int numbers_room(uint32_t **table, uint32_t *count, uint32_t needed, uint32_t most) {
    if (needed <= *count) return 0;
    if (needed > most) return -LINUX_ENOSPC;
    uint32_t larger = table_grown(*count, needed, most);
    uint32_t *grown = realloc(*table, larger * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    memset(grown + *count, 0, (larger - *count) * sizeof(*grown));
    *table = grown;
    *count = larger;
    return 0;
}

// Whether `file` has a handle of the resource, which is then attached to its context.
static int file_holds(const GpuFile *file, uint32_t resource) {
    return resource && resource <= file->held_count && file->held[resource - 1];
}

// Puts `resource` at `handle`, which is free, and takes over the caller's reference of it.
static int handle_set(GpuFile *file, uint32_t handle, Resource *resource) {
    int error = numbers_room(&file->handles, &file->handle_count, handle, HANDLES_MAX);
    if (!error) error = numbers_room(&file->held, &file->held_count, resource->id, RESOURCES_MAX);
    if (error) return error;
    file->handles[handle - 1] = resource->id;
    if (!file->held[resource->id - 1]++ && file->context)
        file->gpu->host.context_attach(file->gpu->host.ctx, file->context, resource->id);
    return 0;
}

// A handle of `resource` in `file`, which takes one reference of it: the handle, or a negative errno.
static int64_t handle_new(GpuFile *file, Resource *resource) {
    uint32_t slot = 0;
    while (slot < file->handle_count && file->handles[slot]) ++slot;
    int error = handle_set(file, slot + 1, resource);
    return error ? error : (int64_t)slot + 1;
}

// The handle `file` has of `resource` already (as Linux's drm_prime_lookup_buf_handle), or 0.
static uint32_t handle_find(const GpuFile *file, uint32_t resource) {
    for (uint32_t slot = 0; slot < file->handle_count; ++slot)
        if (file->handles[slot] == resource) return slot + 1;
    return 0;
}

static int handle_close(GpuFile *file, uint32_t handle) {
    Resource *resource = handle_resource(file, handle);
    if (!resource) return -LINUX_EINVAL;
    file->handles[handle - 1] = 0;
    if (!--file->held[resource->id - 1] && file->context)
        file->gpu->host.context_detach(file->gpu->host.ctx, file->context, resource->id);
    resource_put(file->gpu, resource);
    return 0;
}

// ---- What a virgl context names (virgl_ledger.h), under the lock ----------------------------------

// The ledger's references keep a resource that the context still draws from after the guest closed
// its last handle: the number then means nothing else, and its contents can still be read.
static int ledger_pin(void *ctx, uint32_t id) {
    GpuFile *file = ctx;
    if (!file_holds(file, id)) return -LINUX_ENOENT;
    ++resource_of(file->gpu, id)->refs;
    return 0;
}

// The ledger is ahead of the host, which reads what the commands before this one name.
static void ledger_unpin(void *ctx, uint32_t id) {
    KernelGpu *gpu = ((GpuFile *)ctx)->gpu;
    Resource *resource = resource_of(gpu, id);
    if (resource->let_go++) return;
    resource->next_let_go = gpu->let_go;
    gpu->let_go = resource;
}

static void ledger_viewed(void *ctx, uint32_t id, const uint32_t view[VIRGL_VIEW_WORDS]) {
    Resource *resource = resource_of(((GpuFile *)ctx)->gpu, id);
    memcpy(resource->last_view, view, sizeof(resource->last_view));
}

// The host has the commands that let go of these.
static void ledgers_settle(KernelGpu *gpu) {
    for (Resource *next, *resource = gpu->let_go; resource; resource = next) {
        next = resource->next_let_go;
        uint32_t count = resource->let_go;
        resource->let_go = 0;
        resource->refs -= count - 1;
        resource_put(gpu, resource);
    }
    gpu->let_go = NULL;
}

static int capset_is_virgl(uint32_t capset) {
    return !capset || capset == HOST_GPU_CAPSET_VIRGL || capset == HOST_GPU_CAPSET_VIRGL2;
}

// The file's 3D context, made the first time it renders (Linux's virtio_gpu_create_context), with
// every resource it has a handle of.
static int context_of(GpuFile *file) {
    if (file->context) return 0;
    KernelGpu *gpu = file->gpu;
    uint32_t context = ++gpu->next_context;
    char name[32];
    snprintf(name, sizeof(name), "vmia-%u", context);
    int error = gpu->host.context_create(gpu->host.ctx, context, file->capset, name);
    if (error) return error;
    file->context = context;
    if (capset_is_virgl(file->capset))
        file->ledger = virgl_ledger_new(&(VirglLedgerOps){file, ledger_pin, ledger_unpin, ledger_viewed, &gpu->ledgers});
    for (uint32_t id = 1; id <= file->held_count; ++id)
        if (file->held[id - 1]) gpu->host.context_attach(gpu->host.ctx, context, id);
    return 0;
}

// ---- The render node's file --------------------------------------------------------------------

void kernel_gpu_stat(KernelStat *status) {
    *status = (KernelStat){.ino = 520, .mode = 0020666u, .nlink = 1, .rdev_major = KERNEL_GPU_MAJOR,
                           .rdev_minor = KERNEL_GPU_MINOR,
                           .rdev = ((uint64_t)KERNEL_GPU_MAJOR << 8) | KERNEL_GPU_MINOR, .blksize = 4096};
}

static int gpu_file_stat(void *object, KernelStat *status) {
    (void)object;
    kernel_gpu_stat(status);
    return 0;
}

static int gpu_file_get_flags(void *object) { return (int)((GpuFile *)object)->flags; }
static int gpu_file_set_flags(void *object, unsigned flags) {
    GpuFile *file = object;
    file->flags = (file->flags & KOPEN_ACCMODE) | (flags & KOPEN_NONBLOCK);
    return 0;
}

// A DRM file is readable when it has events (none: no vblank, no fence events) and always writable;
// once unplugged or retired across a snapshot, it signals POLLERR | POLLHUP.
static uint32_t gpu_file_poll(void *object) {
    return gpu_file_online((const GpuFile *)object) ? GUEST_EVENT_OUT : (GUEST_EVENT_ERR | GUEST_EVENT_HUP);
}

static void gpu_file_close(void *object) {
    GpuFile *file = object;
    KernelGpu *gpu = file->gpu;
    if (gpu) {
        kernel_mutex_lock(&gpu->lock);
        for (uint32_t handle = 1; handle <= file->handle_count; ++handle)
            if (file->handles[handle - 1]) handle_close(file, handle);
        virgl_ledger_free(file->ledger);
        if (file->context) gpu->host.context_destroy(gpu->host.ctx, file->context);
        ledgers_settle(gpu);
        kernel_mutex_unlock(&gpu->lock);
    }
    free(file->cmd_buf);
    free(file->handles);
    free(file->held);
    free(file);
}

// mmap at a buffer's offset (VIRTGPU_MAP) maps its backing, of a buffer this file has a handle of.
static int gpu_file_memory_object(void *object, uint64_t end, uint64_t *offset, int64_t *handle, uint64_t *capacity,
                                  uint64_t *inode) {
    GpuFile *file = object;
    if (!gpu_file_online(file)) return -LINUX_ENODEV;
    KernelGpu *gpu = file->gpu;
    uint32_t id = (uint32_t)(*offset >> MAP_SHIFT);
    uint64_t at = *offset & ((UINT64_C(1) << MAP_SHIFT) - 1);
    kernel_mutex_lock(&gpu->lock);
    Resource *resource = file_holds(file, id) ? resource_of(gpu, id) : NULL;
    int error = !resource ? -LINUX_EACCES : end < *offset || end - *offset > resource->size - at ? -LINUX_EINVAL : 0;
    if (!error) {
        *offset = at;
        *handle = resource->handle;
        *capacity = resource->size;
        *inode = BACKING_IDENTITY(id);
    }
    kernel_mutex_unlock(&gpu->lock);
    return error;
}

static int gpu_file_describe(void *object, char *out, size_t capacity) {
    (void)object;
    return snprintf(out, capacity, "/dev/" KERNEL_GPU_NODE) < (int)capacity ? 0 : -LINUX_ENAMETOOLONG;
}

// What of an open file a snapshot does not hold (refactor/63-gpu-snapshot.md), or NULL. The state
// of a GLES context is its host's to save (host/gles/host_gles.h); of any other context nothing is
// saved yet, nor what a resource holds on the host beside its backing.
static const char *file_unsaved(GpuFile *file) {
    const char *why = NULL;
    kernel_mutex_lock(&file->gpu->lock);
    if (file->context && file->capset == HOST_GPU_CAPSET_VULKAN) why = "draws with Vulkan";
    else if (file->context && file->capset != HOST_GPU_CAPSET_GLES) why = "draws with virgl";
    for (uint32_t handle = 1; handle <= file->handle_count && !why; ++handle) {
        const Resource *resource = handle_resource(file, handle);
        if (resource && (!host_gpu_resource_is_blob(&resource->info) || resource->blob_mem == BLOB_MEM_HOST3D))
            why = "has textures or buffers of the host's GPU";
    }
    kernel_mutex_unlock(&file->gpu->lock);
    return why;
}

static int gpu_file_snapshot(void *object, SnapshotWriter *out) {
    GpuFile *file = object;
    if (gpu_file_online(file) && file_unsaved(file)) return -LINUX_ENOTSUP;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_GPU, 1));
    snapshot_put_u32(out, file->flags);
    // Version 1: include context, capset, and active GEM handles so restore can live-rebind
    // /dev/dri/renderD128 to the target host's GPU alongside display.gpu state replay.
    KernelGpu *gpu = gpu_file_online(file) ? file->gpu : NULL;
    snapshot_put_u32(out, gpu ? file->context : 0);
    snapshot_put_u32(out, gpu ? file->capset : 0);
    uint32_t hcount = 0;
    if (gpu) {
        kernel_mutex_lock(&gpu->lock);
        for (uint32_t h = 1; h <= file->handle_count; ++h)
            if (file->handles[h - 1] && resource_of(gpu, file->handles[h - 1])) ++hcount;
        snapshot_put_u32(out, hcount);
        for (uint32_t h = 1; h <= file->handle_count; ++h) {
            uint32_t rid = file->handles[h - 1];
            Resource *res = rid ? resource_of(gpu, rid) : NULL;
            if (!res) continue;
            snapshot_put_u32(out, h);
            snapshot_put_u32(out, rid);
            snapshot_put_u64(out, res->size);
            snapshot_put_u32(out, res->info.target);
            snapshot_put_u32(out, res->info.format);
            snapshot_put_u32(out, res->info.width);
            snapshot_put_u32(out, res->info.height);
            snapshot_put_u32(out, res->info.depth);
            snapshot_put_u32(out, res->info.bind);
            snapshot_put_u32(out, res->info.flags);
        }
        kernel_mutex_unlock(&gpu->lock);
    } else {
        snapshot_put_u32(out, 0);
    }
    return out->error;
}

// Its ioctls run beside the process's other calls: what they use is under the device's lock.
static const KernelFileOps gpu_file_ops = {
    .scope = KSCOPE_PROCESS, .concurrent_ioctl = 1, .poll_mask = gpu_file_poll, .get_flags = gpu_file_get_flags,
    .set_flags = gpu_file_set_flags, .stat = gpu_file_stat, .memory_object = gpu_file_memory_object,
    .describe = gpu_file_describe, .snapshot = gpu_file_snapshot, .close = gpu_file_close,
};

int kernel_gpu_open(Instance *instance, unsigned flags, GuestFdResource *out) {
    if (!instance || !kernel_gpu_online(instance->gpu)) return -LINUX_ENOENT;
    GpuFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->gpu = instance->gpu;
    file->generation = instance->gpu->generation;
    file->flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK);
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &gpu_file_ops};
    return 0;
}

// Resource `id` of a snapshot, whose backing holds `size` bytes at least, under the lock. A mapping
// of it may be restored before the file that says what it is: it is a backing only until then.
static int resource_restored(KernelGpu *gpu, uint32_t id, uint64_t size, Resource **out) {
    if (!id || id > RESOURCES_MAX || size > BLOB_SIZE_MAX) return -LINUX_EINVAL;
    size = size ? (size + PAGE - 1) & ~(uint64_t)(PAGE - 1) : PAGE;
    Resource *resource = resource_of(gpu, id);
    if (!resource) {
        int error = resources_room(gpu, id);
        if (!error) error = resource_backing_new(id, size, &resource);
        if (error) return error;
        gpu->resources[id - 1] = resource;
    } else if (size > resource->size) {
        // The mapping was of a part. What maps it now keeps the object: it must hold more itself.
        if (resource->on_host || size > host_memory_capacity(resource->size)) return -LINUX_EINVAL;
        void *view = host_memory_map(resource->handle, size);
        if (!view) return -LINUX_ENOMEM;
        int error = host_memory_grow(resource->handle, view, resource->size, size);
        host_memory_unmap(error ? view : resource->view, error ? size : resource->size);
        if (error) return error;
        resource->view = view, resource->size = size;
    }
    *out = resource;
    return 0;
}

int kernel_gpu_restore_backing(KernelGpu *gpu, uint32_t res_id, uint64_t size, int64_t *handle_out) {
    if (!kernel_gpu_online(gpu)) return -LINUX_ENODEV;
    Resource *resource;
    kernel_mutex_lock(&gpu->lock);
    int error = resource_restored(gpu, res_id, size, &resource);
    if (!error && handle_out) *handle_out = resource->handle;
    kernel_mutex_unlock(&gpu->lock);
    return error;
}

// A handle's record in a file's, version 1: what a resource was made with, but the members past
// `flags`, which are those of a blob (file_unsaved: no other resource is saved).
typedef struct {
    uint32_t handle, resource;
    uint64_t size;
    HostGpuResource info;
} HandleRecord;

static int handle_restore(GpuFile *file, const HandleRecord *record) {
    KernelGpu *gpu = file->gpu;
    if (!record->handle || record->handle > HANDLES_MAX) return -LINUX_EINVAL;
    if (handle_resource(file, record->handle)) return -LINUX_EINVAL;
    Resource *resource;
    int error;
    if ((error = resource_restored(gpu, record->resource, record->size, &resource))) return error;
    if (!resource->on_host) {
        resource->info = record->info;
        resource->blob_mem = BLOB_MEM_GUEST;
        error = gpu->host.resource_create(gpu->host.ctx, resource->id, &resource->info, resource->view, resource->size);
        if (error) return error;
        resource->on_host = 1;
    }
    if ((error = handle_set(file, record->handle, resource))) return error;
    ++resource->refs;
    return 0;
}

static int capset_offered(KernelGpu *gpu, uint32_t capset) {
    uint32_t id = 0, version = 0, size = 0;
    for (uint32_t index = 0; !gpu->host.capset_info(gpu->host.ctx, index, &id, &version, &size); ++index)
        if (id == capset) return 1;
    return 0;
}

// A file whose GPU is lost: every call of it is -ENODEV, as after an unplug, and what it mapped
// keeps its bytes. That is what a restore gives where the instance has no GPU, or none that takes
// the file's context.
static int gpu_file_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                            GuestFdResource *out) {
    unsigned flags = snapshot_get_u32(in);
    if (in->error || (flags & ~(KOPEN_ACCMODE | KOPEN_NONBLOCK)) || (flags & KOPEN_ACCMODE) > KOPEN_RDWR)
        return -LINUX_EINVAL;
    uint32_t context = 0, capset = 0, count = 0;
    if (version >= 1 && in->position < in->size) {
        context = snapshot_get_u32(in);
        capset = snapshot_get_u32(in);
        count = snapshot_get_u32(in);
        if (in->error || count > HANDLES_MAX) return -LINUX_EINVAL;
    }
    GpuFile *file = calloc(1, sizeof(*file));
    HandleRecord *records = count ? calloc(count, sizeof(*records)) : NULL;
    if (!file || (count && !records)) {
        free(file);
        free(records);
        return -LINUX_ENOMEM;
    }
    file->flags = flags;
    Instance *instance = restore && restore->process ? restore->process->instance : NULL;
    KernelGpu *gpu = instance && kernel_gpu_online(instance->gpu) ? instance->gpu : NULL;
    // Of a context that draws with virgl or Vulkan an earlier version wrote its number and nothing
    // it held.
    if (gpu && context && (capset != HOST_GPU_CAPSET_GLES || !capset_offered(gpu, capset))) gpu = NULL;
    for (uint32_t i = 0; i < count; ++i) {
        HandleRecord *record = &records[i];
        record->handle = snapshot_get_u32(in);
        record->resource = snapshot_get_u32(in);
        record->size = snapshot_get_u64(in);
        record->info = (HostGpuResource){.array_size = 1};
        record->info.target = snapshot_get_u32(in);
        record->info.format = snapshot_get_u32(in);
        record->info.width = snapshot_get_u32(in);
        record->info.height = snapshot_get_u32(in);
        record->info.depth = snapshot_get_u32(in);
        record->info.bind = snapshot_get_u32(in);
        record->info.flags = snapshot_get_u32(in);
        if (!host_gpu_resource_is_blob(&record->info)) gpu = NULL;
    }
    int error = in->error;
    if (!error && gpu) {
        file->gpu = gpu, file->generation = gpu->generation;
        kernel_mutex_lock(&gpu->lock);
        if (context) {
            error = gpu->host.context_create(gpu->host.ctx, context, capset, "restore");
            if (!error) {
                file->context = context, file->capset = capset;
                if (context > gpu->next_context) gpu->next_context = context;
            }
        }
        for (uint32_t i = 0; i < count && !error; ++i) error = handle_restore(file, &records[i]);
        kernel_mutex_unlock(&gpu->lock);
    }
    free(records);
    if (error) {
        gpu_file_close(file);
        return error;
    }
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &gpu_file_ops};
    return 0;
}

const KernelSnapshotFileKind kernel_gpu_snapshot_kind = {KERNEL_SNAPSHOT_FILE_GPU, 1, gpu_file_restore, NULL};

// ---- Exported buffers (dma-bufs) ----------------------------------------------------------------

static int gpu_buffer_stat(void *object, KernelStat *status) {
    *status = (KernelStat){.ino = 0x10000u + ((GpuBuffer *)object)->resource, .mode = 0100600u, .nlink = 1,
                           .blksize = 4096};
    return 0;
}

static int gpu_buffer_memory_object(void *object, uint64_t end, uint64_t *offset, int64_t *handle, uint64_t *capacity,
                                    uint64_t *inode) {
    GpuBuffer *buffer = object;
    if (!gpu_buffer_online(buffer)) return -LINUX_ENODEV;
    KernelGpu *gpu = buffer->gpu;
    kernel_mutex_lock(&gpu->lock);
    Resource *resource = resource_of(gpu, buffer->resource);
    int error = !resource ? -LINUX_EBADF : end < *offset || end > resource->size ? -LINUX_EINVAL : 0;
    if (!error) {
        *handle = resource->handle;
        *capacity = resource->size;
        *inode = BACKING_IDENTITY(buffer->resource);
    }
    kernel_mutex_unlock(&gpu->lock);
    return error;
}

static void gpu_buffer_close(void *object) {
    GpuBuffer *buffer = object;
    kernel_mutex_lock(&buffer->gpu->lock);
    Resource *resource = resource_of(buffer->gpu, buffer->resource);
    if (resource) resource_put(buffer->gpu, resource);
    kernel_mutex_unlock(&buffer->gpu->lock);
    free(buffer);
}

static int gpu_buffer_describe(void *object, char *out, size_t capacity) {
    return snprintf(out, capacity, "/dmabuf:virtio-gpu-%u", ((GpuBuffer *)object)->resource) < (int)capacity
               ? 0 : -LINUX_ENAMETOOLONG;
}

static const KernelFileOps gpu_buffer_ops = {
    .scope = KSCOPE_PROCESS, .concurrent_ioctl = 1, .stat = gpu_buffer_stat, .memory_object = gpu_buffer_memory_object,
    .describe = gpu_buffer_describe, .close = gpu_buffer_close,
};

const char *kernel_gpu_snapshot_refusal(const GuestFdResource *file) {
    if (file->ops == &gpu_buffer_ops) return "is a buffer of the GPU's that another program may hold";
    if (file->ops != &gpu_file_ops || !gpu_file_online(file->metadata)) return NULL;
    return file_unsaved(file->metadata);
}

int kernel_gpu_file(const GuestFdResource *file) { return file->ops == &gpu_file_ops || file->ops == &gpu_buffer_ops; }

uint32_t kernel_gpu_dmabuf_resource(const GuestFdResource *file) {
    if (!file || file->ops != &gpu_buffer_ops || !file->metadata) return 0;
    return ((const GpuBuffer *)file->metadata)->resource;
}

int kernel_gpu_dmabuf_install_right(Instance *instance, GuestFdTable *table,
                                    uint32_t resource_id, unsigned fd_flags) {
    KernelGpu *gpu = instance ? instance->gpu : NULL;
    if (!gpu || !table || !resource_id) return -LINUX_ENOENT;
    kernel_mutex_lock(&gpu->lock);
    Resource *resource = resource_of(gpu, resource_id);
    if (!resource || !resource->on_host) {
        kernel_mutex_unlock(&gpu->lock);
        return -LINUX_ENOENT;
    }
    GpuBuffer *buffer = malloc(sizeof(*buffer));
    if (!buffer) {
        kernel_mutex_unlock(&gpu->lock);
        return -LINUX_ENOMEM;
    }
    *buffer = (GpuBuffer){gpu, gpu->generation, resource->id};
    ++resource->refs;
    kernel_mutex_unlock(&gpu->lock);
    GuestFdResource opened = {.metadata = buffer, .kind = GUEST_FILE_KERNEL, .ops = &gpu_buffer_ops};
    int fd = guest_fd_add(table, opened, fd_flags);
    if (fd < 0) {
        gpu_buffer_close(buffer);
        return fd;
    }
    return fd;
}

// ---- ioctl --------------------------------------------------------------------------------------

static uint32_t u32(const unsigned char *bytes, size_t offset) {
    uint32_t value;
    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}
static uint64_t u64(const unsigned char *bytes, size_t offset) {
    uint64_t value;
    memcpy(&value, bytes + offset, sizeof(value));
    return value;
}
static void put32(unsigned char *bytes, size_t offset, uint32_t value) { memcpy(bytes + offset, &value, sizeof(value)); }
static void put64(unsigned char *bytes, size_t offset, uint64_t value) { memcpy(bytes + offset, &value, sizeof(value)); }

// DRM_IOCTL_VERSION: virtio_gpu 0.0.0 (no fence fds: Mesa's virgl waits on resources instead).
static int drm_version(const GuestMemory *memory, unsigned char *arg) {
    static const char *const strings[] = {"virtio_gpu", "0", "virtio GPU"};
    put32(arg, 0, 0), put32(arg, 4, 0), put32(arg, 8, 0);
    for (int index = 0; index < 3; ++index) {
        size_t length = strlen(strings[index]);
        uint64_t capacity = u64(arg, 16 + 16 * index), address = u64(arg, 24 + 16 * index);
        size_t copied = capacity < length ? (size_t)capacity : length;
        if (copied && guest_copy_out(memory, address, strings[index], copied)) return -LINUX_EFAULT;
        put64(arg, 16 + 16 * index, length);
    }
    return 0;
}

static int get_param(KernelGpu *gpu, const GuestMemory *memory, const unsigned char *arg) {
    uint64_t value = 0;
    switch (u64(arg, 0)) {
    case PARAM_3D_FEATURES: case PARAM_CAPSET_QUERY_FIX: case PARAM_RESOURCE_BLOB: case PARAM_CONTEXT_INIT:
        value = 1;
        break;
    case PARAM_CAPSET_IDS: {
        uint32_t id = 0, ver = 0, sz = 0;
        for (uint32_t i = 0; gpu->host.capset_info(gpu->host.ctx, i, &id, &ver, &sz) == 0; ++i)
            if (id < 64) value |= UINT64_C(1) << id;
        break;
    }
    case PARAM_HOST_VISIBLE: value = gpu->host.blob_create != NULL; break;
    case PARAM_CROSS_DEVICE: value = 0; break;
    default: return -LINUX_EINVAL;
    }
    return guest_copy_out(memory, u64(arg, 8), &value, sizeof(value)) ? -LINUX_EFAULT : 0;
}

static int context_init(GpuFile *file, const GuestMemory *memory, const unsigned char *arg) {
    if (file->context) return -LINUX_EINVAL;
    uint32_t num_params = u32(arg, 0);
    uint64_t params_ptr = u64(arg, 8);
    if (!num_params || num_params > CONTEXT_PARAMS_MAX || !params_ptr) return -LINUX_EINVAL;
    uint32_t capset = 0;
    int has_capset = 0;
    for (uint32_t i = 0; i < num_params; ++i) {
        unsigned char pbuf[16];
        if (guest_copy_in(memory, params_ptr + (uint64_t)i * 16, pbuf, sizeof(pbuf))) return -LINUX_EFAULT;
        uint64_t param = u64(pbuf, 0), val = u64(pbuf, 8);
        if (param == CONTEXT_PARAM_CAPSET_ID) {
            if (has_capset || val > UINT32_MAX) return -LINUX_EINVAL;
            capset = (uint32_t)val;
            has_capset = 1;
        } else if (param == CONTEXT_PARAM_NUM_RINGS) {
            if (val != 1) return -LINUX_EINVAL;
        } else {
            return -LINUX_EINVAL;
        }
    }
    if (!has_capset) return -LINUX_EINVAL;
    // Verify the host offers this capset.
    KernelGpu *gpu = file->gpu;
    int found = 0;
    uint32_t id = 0, ver = 0, sz = 0;
    for (uint32_t i = 0; gpu->host.capset_info(gpu->host.ctx, i, &id, &ver, &sz) == 0; ++i) {
        if (id == capset) { found = 1; break; }
    }
    if (!found) return -LINUX_EINVAL;
    file->capset = capset;
    return context_of(file);
}

static int resource_create_blob(GpuFile *file, const GuestMemory *memory, unsigned char *arg) {
    uint32_t blob_mem = u32(arg, 0), blob_flags = u32(arg, 4), commands_size = u32(arg, 28);
    uint64_t size = u64(arg, 16);
    int of_host = blob_mem == BLOB_MEM_HOST3D && file->gpu->host.blob_create;
    if (blob_mem != BLOB_MEM_GUEST && !of_host) return -LINUX_EINVAL;
    if (!size || size > BLOB_SIZE_MAX) return -LINUX_EINVAL;
    size = (size + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    HostGpuResource info = {.width = (uint32_t)size, .height = 1, .depth = 1, .array_size = 1, .flags = blob_flags};
    uint32_t commands[BLOB_COMMANDS_MAX / 4];
    HostBlob blob = {.commands = commands, .commands_size = commands_size, .id = u64(arg, 40)};
    int error = 0;
    if (of_host) {
        if (commands_size % 4 || commands_size > BLOB_COMMANDS_MAX) return -LINUX_EINVAL;
        if ((error = context_of(file))) return error;
        blob.context = file->context;
        if (guest_copy_in(memory, u64(arg, 32), commands, commands_size)) return -LINUX_EFAULT;
    } else if (commands_size) {
        return -LINUX_EINVAL; // commands are the host's blobs'
    }
    Resource *resource;
    // The host runs the commands in the context: one that sets state as well is followed as any.
    if (of_host && file->ledger) virgl_ledger_submit(file->ledger, commands, commands_size / 4, 1);
    error = resource_new(file->gpu, &info, size, of_host ? &blob : NULL, &resource);
    ledgers_settle(file->gpu);
    if (error) return error;
    resource->blob_mem = blob_mem;
    int64_t handle = handle_new(file, resource);
    if (handle < 0) {
        resource_put(file->gpu, resource);
        return (int)handle;
    }
    put32(arg, 8, (uint32_t)handle);
    put32(arg, 12, resource->id);
    return 0;
}

// VIRTGPU_GET_CAPS: capability set `id` of a version the host has.
static int get_caps(KernelGpu *gpu, const GuestMemory *memory, const unsigned char *arg) {
    uint32_t id = u32(arg, 0), version = u32(arg, 4), size = u32(arg, 16);
    uint32_t found_id = 0, max_version = 0, max_size = 0;
    for (uint32_t index = 0;; ++index) {
        if (gpu->host.capset_info(gpu->host.ctx, index, &found_id, &max_version, &max_size)) return -LINUX_EINVAL;
        if (found_id == id) break;
    }
    if (version > max_version) return -LINUX_EINVAL;
    if (size > max_size) size = max_size;
    void *caps = calloc(1, size ? size : 1);
    if (!caps) return -LINUX_ENOMEM;
    int error = gpu->host.capset(gpu->host.ctx, id, version, caps, size);
    if (!error && guest_copy_out(memory, u64(arg, 8), caps, size)) error = -LINUX_EFAULT;
    free(caps);
    return error;
}

static int resource_create(GpuFile *file, unsigned char *arg) {
    HostGpuResource info = {u32(arg, 0), u32(arg, 4), u32(arg, 8), u32(arg, 12), u32(arg, 16), u32(arg, 20),
                            u32(arg, 24), u32(arg, 28), u32(arg, 32), u32(arg, 36)};
    uint64_t size = u32(arg, 48);
    size = size ? (size + PAGE - 1) & ~(uint64_t)(PAGE - 1) : PAGE; // as Linux's virtio_gpu_resource_create_ioctl,
    // which leaves it to the renderer what sizes make a resource (Mesa's fences are buffers of 0 layers)
    Resource *resource;
    int error = resource_new(file->gpu, &info, size, NULL, &resource);
    if (error) return error;
    int64_t handle = handle_new(file, resource);
    if (handle < 0) {
        resource_put(file->gpu, resource);
        return (int)handle;
    }
    put32(arg, 40, (uint32_t)handle);
    put32(arg, 44, resource->id);
    return 0;
}

static int resource_transfer(GpuFile *file, const unsigned char *arg, int to_host) {
    KernelGpu *gpu = file->gpu;
    Resource *resource = handle_resource(file, u32(arg, 0));
    if (!resource) return -LINUX_ENOENT;
    int error = context_of(file);
    if (error) return error;
    HostGpuBox box = {u32(arg, 4), u32(arg, 8), u32(arg, 12), u32(arg, 16), u32(arg, 20), u32(arg, 24)};
    uint64_t offset = u32(arg, 32);
    if (offset >= resource->size) return -LINUX_EINVAL;
    // The guest wrote the backing through its mappings: the host reads it now; or the host writes it,
    // which the guest's mappings see after.
    if (to_host) host_memory_fetch(resource->handle, 0, resource->size);
    error = gpu->host.transfer(gpu->host.ctx, file->context, resource->id, to_host, u32(arg, 28), &box, offset,
                               u32(arg, 36), u32(arg, 40));
    if (!to_host) host_memory_publish(resource->handle, 0, resource->size);
    resource->busy = gpu->next_fence; // the transfer is ordered after what was submitted
    return error;
}

static int execbuffer(GpuFile *file, const GuestMemory *memory, const unsigned char *arg) {
    KernelGpu *gpu = file->gpu;
    uint32_t flags = u32(arg, 0), size = u32(arg, 4), count = u32(arg, 24);
    if (flags & ~(uint32_t)(EXECBUF_FENCE_FD_IN | EXECBUF_FENCE_FD_OUT | EXECBUF_RING_IDX)) return -LINUX_EINVAL;
    if (flags & (EXECBUF_FENCE_FD_IN | EXECBUF_FENCE_FD_OUT)) return -LINUX_EINVAL; // no fence fds (version 0.0)
    if (size > COMMANDS_MAX || count > HANDLES_MAX) return -LINUX_EINVAL;
    int error = context_of(file);
    if (error) return error;
    uint32_t stack_handles[16];
    uint32_t *handles = NULL;
    if (count > 0) handles = (count <= 16u) ? stack_handles : malloc(count * sizeof(*handles));
    size_t need = size ? (size_t)size : 1u;
    if (need > file->cmd_cap) {
        size_t ncap = need < 65536u ? 65536u : need;
        void *nb = realloc(file->cmd_buf, ncap);
        if (nb) { file->cmd_buf = nb; file->cmd_cap = ncap; }
    }
    void *commands = (need <= file->cmd_cap) ? file->cmd_buf : NULL;
    if ((count && !handles) || !commands) error = -LINUX_ENOMEM;
    if (!error && count && guest_copy_in(memory, u64(arg, 16), handles, count * sizeof(*handles))) error = -LINUX_EFAULT;
    if (!error && guest_copy_in(memory, u64(arg, 8), commands, size)) error = -LINUX_EFAULT;
    for (uint32_t index = 0; index < count && !error; ++index) {
        Resource *res = handle_resource(file, handles[index]);
        if (!res) error = -LINUX_ENOENT;
        else host_memory_fetch(res->handle, 0, res->size);
    }
    if (!error) {
        uint64_t fence = ++gpu->next_fence;
        if (file->ledger) virgl_ledger_submit(file->ledger, commands, size / 4, 0);
        error = gpu->host.submit(gpu->host.ctx, file->context, commands, size, fence);
        if (error) --gpu->next_fence; // the host will not retire it: nothing may wait for it
        for (uint32_t index = 0; index < count && !error; ++index) {
            Resource *res = handle_resource(file, handles[index]);
            res->busy = fence;
            host_memory_publish(res->handle, 0, res->size);
        }
        ledgers_settle(gpu);
    }
    if (handles && handles != stack_handles) free(handles);
    return error;
}

// VIRTGPU_WAIT: until what was submitted naming the buffer is done. Synchronous backends (WebGL2)
// retire immediately; asynchronous backends (WebGPU mapAsync) park the caller via KERNEL_PARK and
// wake it with kernel_gpu_fence_signal() without needing SharedArrayBuffer or COOP/COEP.
static int64_t resource_wait(GpuFile *file, const unsigned char *arg) {
    KernelGpu *gpu = file->gpu;
    Resource *resource = handle_resource(file, u32(arg, 0));
    if (!resource) return -LINUX_ENOENT;
    int error = context_of(file);
    if (error) return error;
    for (;;) {
        if (!gpu_file_online(file)) return -LINUX_ENODEV;
        if (gpu->host.retired(gpu->host.ctx) >= resource->busy) {
            host_memory_publish(resource->handle, 0, resource->size);
            return 0;
        }
        if (u32(arg, 4) & WAIT_NOWAIT) return -LINUX_EBUSY;
        if (kernel_current && kernel_park_may(kernel_current)) {
            KernelParkWait *w = kernel_park_reserve(kernel_current, 1);
            if (!w) return -LINUX_ENOMEM;
            w[0].queue = &gpu->fence_waiters;
            w[0].waiter.blocker = kernel_park_blocker(kernel_current);
            w[0].waiter.interest_mask = GUEST_EVENT_IN | GUEST_EVENT_OUT;
            kernel_wq_add(&gpu->fence_waiters, &w[0].waiter);
            if (gpu->host.retired(gpu->host.ctx) >= resource->busy) {
                kernel_park_drop(w, 1);
                host_memory_publish(resource->handle, 0, resource->size);
                return 0;
            }
            return kernel_park_hold(kernel_current, 1, 0, NULL, -1);
        }
        kernel_mutex_unlock(&gpu->lock);
        kernel_mutex_lock(&gpu->lock);
        if (!(resource = handle_resource(file, u32(arg, 0)))) return -LINUX_ENOENT;
    }
}

static int prime_export(GpuFile *file, GuestFdTable *table, unsigned char *arg) {
    Resource *resource = handle_resource(file, u32(arg, 0));
    uint32_t flags = u32(arg, 4);
    if (!resource) return -LINUX_ENOENT;
    if (flags & ~(uint32_t)(DRM_CLOEXEC | DRM_RDWR)) return -LINUX_EINVAL;
    GpuBuffer *buffer = malloc(sizeof(*buffer));
    if (!buffer) return -LINUX_ENOMEM;
    *buffer = (GpuBuffer){file->gpu, file->generation, resource->id};
    ++resource->refs;
    GuestFdResource opened = {.metadata = buffer, .kind = GUEST_FILE_KERNEL, .ops = &gpu_buffer_ops};
    int fd = guest_fd_add(table, opened, flags & DRM_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
    if (fd < 0) {
        resource_put(file->gpu, resource);
        free(buffer);
        return fd;
    }
    put32(arg, 8, (uint32_t)fd);
    return 0;
}

// `description` is the caller's, who lets go of it without the lock: the last reference of a
// buffer takes the lock to close it.
static int prime_import(GpuFile *file, GuestFileDescription *description, unsigned char *arg) {
    if (!description) return -LINUX_EBADF;
    const GuestFdResource *other = guest_file_resource(description);
    int error = 0;
    if (other->ops != &gpu_buffer_ops || ((GpuBuffer *)other->metadata)->gpu != file->gpu) error = -LINUX_EINVAL;
    Resource *resource = error ? NULL : resource_of(file->gpu, ((GpuBuffer *)other->metadata)->resource);
    if (!error && !resource) error = -LINUX_EBADF;
    uint32_t handle = resource ? handle_find(file, resource->id) : 0;
    if (!error && !handle) {
        ++resource->refs;
        int64_t made = handle_new(file, resource);
        if (made < 0) {
            resource_put(file->gpu, resource);
            error = (int)made;
        } else {
            handle = (uint32_t)made;
        }
    }
    if (!error) put32(arg, 0, handle);
    return error;
}

static int64_t file_ioctl(GpuFile *file, const GuestMemory *memory, GuestFdTable *table, uint32_t nr, unsigned char *arg) {
    if (!gpu_file_online(file)) return -LINUX_ENODEV;
    KernelGpu *gpu = file->gpu;
    switch (nr) {
    case NR_VERSION: return drm_version(memory, arg);
    case NR_GET_CAP:
        switch (u64(arg, 0)) {
        case DRM_CAP_DUMB_BUFFER: case DRM_CAP_TIMESTAMP_MONOTONIC: put64(arg, 8, 1); return 0;
        case DRM_CAP_PRIME: put64(arg, 8, DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT); return 0;
        default: put64(arg, 8, 0); return 0;
        }
    case NR_SET_CLIENT_CAP: return -LINUX_EINVAL; // none of the modesetting ones: a render node
    }
    GuestFileDescription *buffer = nr == NR_PRIME_FD_TO_HANDLE ? guest_fd_acquire(table, (int)u32(arg, 8)) : NULL;
    kernel_mutex_lock(&gpu->lock);
    int64_t result;
    switch (nr) {
    case NR_GETPARAM: result = get_param(gpu, memory, arg); break;
    case NR_GET_CAPS: result = get_caps(gpu, memory, arg); break;
    case NR_GEM_CLOSE: result = handle_close(file, u32(arg, 0)); break;
    case NR_RESOURCE_CREATE: result = resource_create(file, arg); break;
    case NR_RESOURCE_CREATE_BLOB: result = resource_create_blob(file, memory, arg); break;
    case NR_CONTEXT_INIT: result = context_init(file, memory, arg); break;
    case NR_RESOURCE_INFO: {
        Resource *resource = handle_resource(file, u32(arg, 0));
        result = resource ? 0 : -LINUX_ENOENT;
        if (resource) put32(arg, 4, resource->id), put32(arg, 8, (uint32_t)resource->size), put32(arg, 12, resource->blob_mem);
        break;
    }
    case NR_MAP: {
        Resource *resource = handle_resource(file, u32(arg, 8));
        result = resource ? 0 : -LINUX_ENOENT;
        if (resource) put64(arg, 0, (uint64_t)resource->id << MAP_SHIFT);
        break;
    }
    case NR_TRANSFER_TO_HOST: case NR_TRANSFER_FROM_HOST: result = resource_transfer(file, arg, nr == NR_TRANSFER_TO_HOST); break;
    case NR_EXECBUFFER: result = execbuffer(file, memory, arg); break;
    case NR_WAIT: result = resource_wait(file, arg); break;
    case NR_PRIME_HANDLE_TO_FD: result = prime_export(file, table, arg); break;
    case NR_PRIME_FD_TO_HANDLE: result = prime_import(file, buffer, arg); break;
    default: result = -LINUX_EINVAL; break;
    }
    kernel_mutex_unlock(&gpu->lock);
    if (buffer) guest_file_release(buffer);
    return result;
}

int kernel_gpu_ioctl_answers(uint32_t request) {
    switch (request & 0xff) {
    case NR_GETPARAM: case NR_GET_CAPS: case NR_CONTEXT_INIT: case NR_RESOURCE_CREATE_BLOB:
    case NR_TRANSFER_FROM_HOST: case NR_TRANSFER_TO_HOST: return 1;
    default: return 0;
    }
}

int kernel_gpu_ioctl_submits(uint32_t request) { return (request & 0xff) == NR_EXECBUFFER; }

int64_t kernel_gpu_ioctl(const GuestFdResource *resource, const GuestMemory *memory, GuestFdTable *table,
                         uint32_t request, uint64_t address) {
    // _IOC: direction (1 written to the kernel, 2 read from it), size, type, number. As Linux's
    // drm_ioctl, the argument is the caller's size of it, zero-extended to the kernel's.
    uint32_t nr = request & 0xff, type = (request >> 8) & 0xff, size = (request >> 16) & 0x3fff, direction = request >> 30;
    if (resource->ops == &gpu_buffer_ops) return -LINUX_ENOTTY; // DMA_BUF_IOCTL_SYNC and the rest: nothing to do
    if (type != DRM_TYPE) return -LINUX_ENOTTY;
    unsigned char arg[128] = {0};
    if (size > sizeof(arg)) return -LINUX_EINVAL;
    if ((direction & 1) && size && guest_copy_in(memory, address, arg, size)) return -LINUX_EFAULT;
    int64_t result = file_ioctl(resource->metadata, memory, table, nr, arg);
    if (!result && (direction & 2) && size && guest_copy_out(memory, address, arg, size)) return -LINUX_EFAULT;
    return result;
}
