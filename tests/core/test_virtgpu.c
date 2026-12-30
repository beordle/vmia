// The instance's virtio-gpu (core/gpu/virtgpu.h) over a backend that records what it is asked:
// the DRM ioctls Mesa's virgl driver makes, with Linux's structures (include/uapi/drm/drm.h,
// virtgpu_drm.h) written out here; a buffer's backing mapped through the file's offset and seen by
// the backend in a transfer; handles per file, PRIME export and import, and the lifetime of a
// resource that a handle or an exported buffer holds.

#include "check.h"
#include "linux_errno.h"
#include "core/gpu/virgl_caps.h"
#include "core/gpu/virgl_wire.h"
#include "core/gpu/virtgpu.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"

#include <stdlib.h>
#include <string.h>

// ---- Linux's structures ----------------------------------------------------------------------

#define IOC(direction, nr, size) (((uint32_t)(direction) << 30) | ((uint32_t)(size) << 16) | (0x64u << 8) | (nr))
#define IOWR(nr, type) IOC(3, nr, sizeof(type))
#define IOW(nr, type) IOC(1, nr, sizeof(type))

struct drm_version {
    int32_t major, minor, patchlevel;
    uint64_t name_len, name, date_len, date, desc_len, desc;
};
struct drm_gem_close { uint32_t handle, pad; };
struct drm_get_cap { uint64_t capability, value; };
struct drm_prime_handle { uint32_t handle, flags; int32_t fd; };
struct drm_virtgpu_map { uint64_t offset; uint32_t handle, pad; };
struct drm_virtgpu_execbuffer {
    uint32_t flags, size;
    uint64_t command, bo_handles;
    uint32_t num_bo_handles;
    int32_t fence_fd;
};
struct drm_virtgpu_getparam { uint64_t param, value; };
struct drm_virtgpu_resource_create {
    uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, bo_handle,
        res_handle, size, stride;
};
struct drm_virtgpu_resource_info { uint32_t bo_handle, res_handle, size, blob_mem; };
struct drm_virtgpu_3d_transfer {
    uint32_t bo_handle, x, y, z, w, h, d, level, offset, stride, layer_stride;
};
struct drm_virtgpu_3d_wait { uint32_t handle, flags; };
struct drm_virtgpu_get_caps { uint32_t cap_set_id, cap_set_ver; uint64_t addr; uint32_t size, pad; };

#define VERSION IOWR(0x00, struct drm_version)
#define GEM_CLOSE IOW(0x09, struct drm_gem_close)
#define GET_CAP IOWR(0x0c, struct drm_get_cap)
#define PRIME_HANDLE_TO_FD IOWR(0x2d, struct drm_prime_handle)
#define PRIME_FD_TO_HANDLE IOWR(0x2e, struct drm_prime_handle)
#define MAP IOWR(0x41, struct drm_virtgpu_map)
#define EXECBUFFER IOWR(0x42, struct drm_virtgpu_execbuffer)
#define GETPARAM IOWR(0x43, struct drm_virtgpu_getparam)
#define RESOURCE_CREATE IOWR(0x44, struct drm_virtgpu_resource_create)
#define RESOURCE_INFO IOWR(0x45, struct drm_virtgpu_resource_info)
#define TRANSFER_FROM_HOST IOWR(0x46, struct drm_virtgpu_3d_transfer)
#define TRANSFER_TO_HOST IOWR(0x47, struct drm_virtgpu_3d_transfer)
#define WAIT IOWR(0x48, struct drm_virtgpu_3d_wait)
#define GET_CAPS IOWR(0x49, struct drm_virtgpu_get_caps)

// ---- A backend that records ------------------------------------------------------------------

static struct {
    int contexts, attached, resources, destroyed;
    HostGpuResource made; // the last resource
    uint64_t made_size;
    uint32_t last_capset;
    unsigned char *backing[16];
    unsigned char seen; // the first byte of the backing in the last transfer to the host
    char commands[64];
    uint64_t fence;
    uint32_t blob_context, blob_commands;
    uint64_t blob, blob_size;
    int refuses; // the next submission
    int destroyed_then; // `destroyed` when the last submission came
    int no_context;
} fake;

static int capset_info(void *ctx, uint32_t index, uint32_t *id, uint32_t *version, uint32_t *size) {
    (void)ctx;
    if (index == 2) {
        *id = HOST_GPU_CAPSET_GLES, *version = 1, *size = 8;
        return 0;
    }
    if (index > 2) return -LINUX_EINVAL;
    *id = index + 1, *version = index + 1, *size = 8;
    return 0;
}
static int capset(void *ctx, uint32_t id, uint32_t version, void *out, uint32_t size) {
    (void)ctx;
    memset(out, (int)(id * 16 + version), size);
    return 0;
}
static int context_create(void *ctx, uint32_t context, uint32_t capset_id, const char *name) {
    (void)ctx, (void)context, (void)name;
    if (fake.no_context) return -LINUX_EIO;
    fake.last_capset = capset_id;
    ++fake.contexts;
    return 0;
}
static void context_destroy(void *ctx, uint32_t context) {
    (void)ctx, (void)context;
    --fake.contexts;
}
static int resource_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    (void)ctx;
    fake.made = *info, fake.made_size = size;
    fake.backing[resource] = backing;
    ++fake.resources;
    return 0;
}
static void resource_destroy(void *ctx, uint32_t resource) {
    (void)ctx;
    fake.backing[resource] = NULL;
    ++fake.destroyed;
}
static void context_attach(void *ctx, uint32_t context, uint32_t resource) {
    (void)ctx, (void)context, (void)resource;
    ++fake.attached;
}
static void context_detach(void *ctx, uint32_t context, uint32_t resource) {
    (void)ctx, (void)context, (void)resource;
    --fake.attached;
}
static int transfer(void *ctx, uint32_t context, uint32_t resource, int to_host, uint32_t level, const HostGpuBox *box,
                    uint64_t offset, uint32_t stride, uint32_t layer_stride) {
    (void)ctx, (void)context, (void)level, (void)box, (void)stride, (void)layer_stride;
    if (to_host) fake.seen = fake.backing[resource][offset];
    else fake.backing[resource][offset] = 0x77;
    return 0;
}
static int submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    (void)ctx, (void)context;
    fake.destroyed_then = fake.destroyed;
    if (fake.refuses) return -LINUX_ENOMEM;
    memcpy(fake.commands, commands, size < sizeof(fake.commands) ? size : sizeof(fake.commands));
    fake.fence = fence;
    return 0;
}
static uint64_t retired(void *ctx) {
    (void)ctx;
    return fake.fence;
}

// A blob of the host's: its bytes are the ones the guest maps.
static int blob_create(void *ctx, uint32_t context, uint32_t resource, const void *commands, uint32_t commands_size,
                       uint64_t blob, void *backing, uint64_t size) {
    (void)ctx;
    if (blob == 13) return -LINUX_EINVAL; // no such blob
    fake.blob_context = context, fake.blob = blob, fake.blob_size = size;
    fake.blob_commands = commands_size >= 4 ? *(const uint32_t *)commands : 0;
    fake.backing[resource] = backing;
    ++fake.resources;
    return 0;
}

// What a texture holds beside its backing: 4 bytes a texel, one level.
static struct {
    unsigned char texture[16][256];
    uint32_t bytes[16]; // of each, 0 of a blob
    uint32_t commands[256], context[256], count; // every word submitted, and to which context
    uint32_t failed; // a context
    int unreadable, damaged;
    uint32_t caps[VIRGL_CAPS_WORDS]; // of set 2
} whole;
enum { NO_FORMAT = 99, SOME_FORMAT = 77 }; // of views: one the host does not take, and one to look for

static int whole_capset_info(void *ctx, uint32_t index, uint32_t *id, uint32_t *version, uint32_t *size) {
    int error = capset_info(ctx, index, id, version, size);
    if (!error && *id == 2) *size = sizeof(whole.caps);
    return error;
}
static int whole_capset(void *ctx, uint32_t id, uint32_t version, void *out, uint32_t size) {
    if (id != 2) return capset(ctx, id, version, out, size);
    memcpy(out, whole.caps, size);
    return 0;
}

static int whole_resource_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    whole.bytes[resource] = info->target ? info->width * info->height * 4 : 0;
    memset(whole.texture[resource], 0, sizeof(whole.texture[resource]));
    return resource_create(ctx, resource, info, backing, size);
}
static int whole_blob_create(void *ctx, uint32_t context, uint32_t resource, const void *commands, uint32_t commands_size,
                             uint64_t blob, void *backing, uint64_t size) {
    whole.bytes[resource] = 0;
    return blob_create(ctx, context, resource, commands, commands_size, blob, backing, size);
}
static int whole_submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    for (uint32_t i = 0; i < size / 4 && whole.count < 256; ++i)
        whole.context[whole.count] = context, whole.commands[whole.count++] = ((const uint32_t *)commands)[i];
    const uint32_t *words = commands;
    if (size >= 16 && words[0] == VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, 6) && words[3] == NO_FORMAT) {
        whole.failed = context;
        return -LINUX_EINVAL;
    }
    return submit(ctx, context, commands, size, fence);
}
static int64_t image_size(void *ctx, uint32_t resource, uint32_t level) {
    (void)ctx;
    return whole.unreadable ? -LINUX_EOPNOTSUPP : level ? -LINUX_EINVAL : (int64_t)whole.bytes[resource];
}
static int read_image(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, void *out, uint64_t size, uint64_t *place) {
    (void)ctx, (void)level;
    CHECK_EQ(layer, 0);
    CHECK_EQ(size, whole.bytes[resource]);
    memcpy(out, whole.texture[resource], size);
    *place = 1000 + resource;
    return 0;
}
static int write_image(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, const void *bytes, uint64_t size,
                       uint64_t place) {
    (void)ctx, (void)level, (void)layer;
    if (!whole.damaged) CHECK_EQ(place, 1000 + resource);
    memcpy(whole.texture[resource], bytes, size);
    return 0;
}
static int context_failed(void *ctx, uint32_t context) {
    (void)ctx;
    return context == whole.failed;
}

static const HostGpu whole_backend = {
    .capset_info = whole_capset_info, .capset = whole_capset, .context_create = context_create, .context_destroy = context_destroy,
    .resource_create = whole_resource_create, .resource_destroy = resource_destroy, .context_attach = context_attach,
    .context_detach = context_detach, .transfer = transfer, .submit = whole_submit, .retired = retired,
    .blob_create = whole_blob_create, .image_size = image_size, .read = read_image, .write = write_image,
    .context_failed = context_failed,
};

static const HostGpu backend = {
    .capset_info = capset_info, .capset = capset, .context_create = context_create, .context_destroy = context_destroy,
    .resource_create = resource_create, .resource_destroy = resource_destroy, .context_attach = context_attach,
    .context_detach = context_detach, .transfer = transfer, .submit = submit, .retired = retired,
    .blob_create = blob_create,
};

// ---- The device --------------------------------------------------------------------------------

static unsigned char arena[1 << 16];
static GuestRegion region;
static GuestMemory memory;
static GuestFdTable table;
static Instance instance;

static uint64_t at(const void *pointer) { return (uint64_t)(uintptr_t)pointer; }

static int open_node(void) {
    GuestFdResource file;
    CHECK_EQ(kernel_gpu_open(&instance, KOPEN_RDWR, &file), 0);
    CHECK(kernel_gpu_file(&file));
    return guest_fd_add(&table, file, 0);
}

static int64_t ioctl_fd(int fd, uint32_t request, void *arg) {
    GuestFileDescription *file = guest_fd_acquire(&table, fd);
    if (!file) return -LINUX_EBADF;
    int64_t result = kernel_gpu_ioctl(guest_file_resource(file), &memory, &table, request, at(arg));
    guest_file_release(file);
    return result;
}

static uint32_t create(int fd, uint32_t width, uint32_t *resource) {
    struct drm_virtgpu_resource_create *create = (void *)(arena + 0x100);
    *create = (struct drm_virtgpu_resource_create){.target = 2, .format = 1, .bind = 2, .width = width, .height = 1,
                                                   .depth = 1, .array_size = 1, .size = width * 4};
    CHECK_EQ(ioctl_fd(fd, RESOURCE_CREATE, create), 0);
    if (resource) *resource = create->res_handle;
    return create->bo_handle;
}

// What the driver asks before it renders: the device's name, its parameters and capability sets.
static void test_queries(int fd) {
    char *name = (char *)arena + 0x200;
    memset(name, 0, 16);
    struct drm_version *version = (void *)arena;
    *version = (struct drm_version){.name_len = 4, .name = at(name)};
    CHECK_EQ(ioctl_fd(fd, VERSION, version), 0);
    CHECK_EQ(version->name_len, 10); // the whole length; four bytes copied
    CHECK(!memcmp(name, "virt", 4) && !name[4]);
    CHECK_EQ(version->major, 0);

    uint64_t *value = (uint64_t *)(arena + 0x200);
    *value = 7;
    struct drm_virtgpu_getparam *param = (void *)arena;
    *param = (struct drm_virtgpu_getparam){1, at(value)}; // 3D_FEATURES
    CHECK_EQ(ioctl_fd(fd, GETPARAM, param), 0);
    CHECK_EQ(*value, 1);
    *param = (struct drm_virtgpu_getparam){3, at(value)}; // RESOURCE_BLOB
    CHECK_EQ(ioctl_fd(fd, GETPARAM, param), 0);
    CHECK_EQ(*value, 1);
    *param = (struct drm_virtgpu_getparam){6, at(value)}; // CONTEXT_INIT
    CHECK_EQ(ioctl_fd(fd, GETPARAM, param), 0);
    CHECK_EQ(*value, 1);
    *param = (struct drm_virtgpu_getparam){7, at(value)}; // CAPSET_IDS
    CHECK_EQ(ioctl_fd(fd, GETPARAM, param), 0);
    CHECK_EQ(*value, (UINT64_C(1) << 1) | (UINT64_C(1) << 2) | (UINT64_C(1) << HOST_GPU_CAPSET_GLES));
    *param = (struct drm_virtgpu_getparam){99, at(value)};
    CHECK_EQ(ioctl_fd(fd, GETPARAM, param), -LINUX_EINVAL);

    unsigned char *caps = arena + 0x200;
    memset(caps, 0, 16);
    struct drm_virtgpu_get_caps *get = (void *)arena;
    *get = (struct drm_virtgpu_get_caps){.cap_set_id = 2, .cap_set_ver = 2, .addr = at(caps), .size = 16};
    CHECK_EQ(ioctl_fd(fd, GET_CAPS, get), 0);
    CHECK_EQ(caps[0], 2 * 16 + 2);
    CHECK_EQ(caps[7], 2 * 16 + 2);
    CHECK_EQ(caps[8], 0); // no more than the set has
    get->cap_set_ver = 3;
    CHECK_EQ(ioctl_fd(fd, GET_CAPS, get), -LINUX_EINVAL);
    get->cap_set_id = 5, get->cap_set_ver = 1;
    CHECK_EQ(ioctl_fd(fd, GET_CAPS, get), -LINUX_EINVAL);

    struct drm_get_cap *cap = (void *)arena;
    *cap = (struct drm_get_cap){5, 0}; // DRM_CAP_PRIME
    CHECK_EQ(ioctl_fd(fd, GET_CAP, cap), 0);
    CHECK_EQ(cap->value, 3);
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x20, 8), arena), -LINUX_EINVAL); // a DRM ioctl the device has not
    CHECK_EQ(ioctl_fd(fd, 0x5401, arena), -LINUX_ENOTTY);           // TCGETS
}

// A buffer the guest maps and writes, which the host then reads; and one the host writes.
static void test_buffer(int fd) {
    uint32_t resource;
    uint32_t handle = create(fd, 1024, &resource);
    CHECK_EQ(fake.contexts, 0); // made when the file renders
    struct drm_virtgpu_resource_info *info = (void *)arena;
    *info = (struct drm_virtgpu_resource_info){.bo_handle = handle};
    CHECK_EQ(ioctl_fd(fd, RESOURCE_INFO, info), 0);
    CHECK_EQ(info->res_handle, resource);
    CHECK_EQ(info->size, 4096);

    struct drm_virtgpu_map *map = (void *)arena;
    *map = (struct drm_virtgpu_map){.handle = handle};
    CHECK_EQ(ioctl_fd(fd, MAP, map), 0);
    GuestFileDescription *file = guest_fd_acquire(&table, fd);
    const GuestFdResource *node = guest_file_resource(file);
    uint64_t offset = map->offset, capacity, inode;
    int64_t object;
    CHECK_EQ(node->ops->memory_object(node->metadata, offset + 4096, &offset, &object, &capacity, &inode), 0);
    CHECK_EQ(offset, 0);
    CHECK_EQ(capacity, 4096);
    uint64_t beyond = map->offset;
    CHECK_EQ(node->ops->memory_object(node->metadata, beyond + 8192, &beyond, &object, &capacity, &inode), -LINUX_EINVAL);
    uint64_t other = (uint64_t)(resource + 1) << 32;
    CHECK_EQ(node->ops->memory_object(node->metadata, other + 4096, &other, &object, &capacity, &inode), -LINUX_EACCES);
    guest_file_release(file);

    unsigned char *view = host_memory_map(object, capacity);
    CHECK(view != NULL);
    if (!view) return;
    view[16] = 0x42;
    host_memory_publish(object, 0, capacity);
    struct drm_virtgpu_3d_transfer *transfer = (void *)arena;
    *transfer = (struct drm_virtgpu_3d_transfer){.bo_handle = handle, .w = 4, .h = 1, .d = 1, .offset = 16};
    CHECK_EQ(ioctl_fd(fd, TRANSFER_TO_HOST, transfer), 0);
    CHECK_EQ(fake.contexts, 1);
    CHECK_EQ(fake.attached, 1);
    CHECK_EQ(fake.seen, 0x42);
    *transfer = (struct drm_virtgpu_3d_transfer){.bo_handle = handle, .w = 4, .h = 1, .d = 1, .offset = 32};
    CHECK_EQ(ioctl_fd(fd, TRANSFER_FROM_HOST, transfer), 0);
    host_memory_fetch(object, 0, capacity);
    CHECK_EQ(view[32], 0x77);
    transfer->offset = 4096;
    CHECK_EQ(ioctl_fd(fd, TRANSFER_TO_HOST, transfer), -LINUX_EINVAL);
    host_memory_unmap(view, capacity);

    char *commands = (char *)arena + 0x200;
    strcpy(commands, "draw");
    uint32_t *handles = (uint32_t *)(arena + 0x300);
    handles[0] = handle;
    struct drm_virtgpu_execbuffer *exec = (void *)arena;
    *exec = (struct drm_virtgpu_execbuffer){.size = 5, .command = at(commands), .bo_handles = at(handles),
                                            .num_bo_handles = 1, .fence_fd = -1};
    CHECK_EQ(ioctl_fd(fd, EXECBUFFER, exec), 0);
    CHECK(!strcmp(fake.commands, "draw"));

    handles[0] = 99;
    CHECK_EQ(ioctl_fd(fd, EXECBUFFER, exec), -LINUX_ENOENT);
    exec->flags = 2; // a fence fd out: not with version 0.0
    CHECK_EQ(ioctl_fd(fd, EXECBUFFER, exec), -LINUX_EINVAL);

    struct drm_virtgpu_3d_wait *wait = (void *)arena;
    *wait = (struct drm_virtgpu_3d_wait){.handle = handle, .flags = 1};
    CHECK_EQ(ioctl_fd(fd, WAIT, wait), 0);
    uint64_t done = fake.fence;
    fake.fence = 0; // a backend that has not retired it yet
    CHECK_EQ(ioctl_fd(fd, WAIT, wait), -LINUX_EBUSY);
    fake.fence = done;

    // A submission the host refuses: nothing waits for a fence that never retires.
    fake.refuses = 1;
    handles[0] = handle;
    *exec = (struct drm_virtgpu_execbuffer){.size = 5, .command = at(commands), .bo_handles = at(handles),
                                            .num_bo_handles = 1, .fence_fd = -1};
    CHECK_EQ(ioctl_fd(fd, EXECBUFFER, exec), -LINUX_ENOMEM);
    fake.refuses = 0;
    *transfer = (struct drm_virtgpu_3d_transfer){.bo_handle = handle, .w = 4, .h = 1, .d = 1, .offset = 32};
    CHECK_EQ(ioctl_fd(fd, TRANSFER_FROM_HOST, transfer), 0);
    *wait = (struct drm_virtgpu_3d_wait){.handle = handle, .flags = 1};
    CHECK_EQ(ioctl_fd(fd, WAIT, wait), 0);

    struct drm_gem_close *close = (void *)arena;
    *close = (struct drm_gem_close){.handle = handle};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), 0);
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), -LINUX_EINVAL);
    CHECK_EQ(fake.attached, 0);
    CHECK_EQ(fake.destroyed, 1);
}

// A buffer one file exports and another imports is one resource, until the last holder lets go.
static void test_prime(int fd) {
    int second = open_node();
    uint32_t resource;
    uint32_t handle = create(fd, 64, &resource);
    struct drm_prime_handle *prime = (void *)arena;
    *prime = (struct drm_prime_handle){.handle = handle, .flags = 02000000, .fd = -1};
    CHECK_EQ(ioctl_fd(fd, PRIME_HANDLE_TO_FD, prime), 0);
    int buffer = prime->fd;
    CHECK(buffer > second);
    CHECK_EQ(guest_fd_get_flags(&table, buffer), GUEST_FD_CLOEXEC);

    *prime = (struct drm_prime_handle){.fd = buffer};
    CHECK_EQ(ioctl_fd(fd, PRIME_FD_TO_HANDLE, prime), 0);
    CHECK_EQ(prime->handle, handle); // the handle the file has already
    *prime = (struct drm_prime_handle){.fd = buffer};
    CHECK_EQ(ioctl_fd(second, PRIME_FD_TO_HANDLE, prime), 0);
    uint32_t imported = prime->handle;
    struct drm_virtgpu_resource_info *info = (void *)arena;
    *info = (struct drm_virtgpu_resource_info){.bo_handle = imported};
    CHECK_EQ(ioctl_fd(second, RESOURCE_INFO, info), 0);
    CHECK_EQ(info->res_handle, resource);
    *prime = (struct drm_prime_handle){.fd = fd}; // the node is no buffer
    CHECK_EQ(ioctl_fd(second, PRIME_FD_TO_HANDLE, prime), -LINUX_EINVAL);

    int destroyed = fake.destroyed;
    struct drm_gem_close *close = (void *)arena;
    *close = (struct drm_gem_close){.handle = handle};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), 0);
    CHECK_EQ(guest_fd_close(&table, second), 0);
    CHECK_EQ(fake.destroyed, destroyed); // the exported buffer holds it
    CHECK_EQ(guest_fd_close(&table, buffer), 0);
    CHECK_EQ(fake.destroyed, destroyed + 1);
}

// VIRTGPU_CONTEXT_INIT with capset and VIRTGPU_RESOURCE_CREATE_BLOB (BLOB_MEM_GUEST).
static void test_fence_buffer(int fd) {
    // Mesa's fence without fence descriptors: a buffer made after the commands, waited for. Its
    // array size is 0; what sizes make a resource is the renderer's to say (Linux checks none).
    struct drm_virtgpu_resource_create *fence = (void *)(arena + 0x100);
    *fence = (struct drm_virtgpu_resource_create){.format = 64, .bind = 1u << 17, .width = 8, .height = 1, .depth = 1, .size = 8};
    CHECK_EQ(ioctl_fd(fd, RESOURCE_CREATE, fence), 0);
    CHECK(fence->bo_handle != 0);
    struct drm_virtgpu_3d_wait *made = (void *)(arena + 0x180);
    *made = (struct drm_virtgpu_3d_wait){.handle = fence->bo_handle};
    CHECK_EQ(ioctl_fd(fd, WAIT, made), 0);
    struct drm_gem_close *unref = (void *)(arena + 0x180);
    *unref = (struct drm_gem_close){.handle = fence->bo_handle};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, unref), 0);
    CHECK_EQ(fake.backing[fence->res_handle] == NULL, 1);
}

static void test_context_init_and_blob(void) {
    int fd = open_node();
    CHECK(fd >= 0);
    struct { uint64_t param, value; } *params = (void *)(arena + 0x200);
    params[0].param = 1; // VIRTGPU_CONTEXT_PARAM_CAPSET_ID
    params[0].value = HOST_GPU_CAPSET_GLES;
    struct { uint32_t num_params, pad; uint64_t ctx_set_params; } *ci = (void *)arena;
    ci->num_params = 1;
    ci->pad = 0;
    ci->ctx_set_params = at(params);
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4b, 16), ci), 0);
    CHECK_EQ(fake.last_capset, HOST_GPU_CAPSET_GLES);
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4b, 16), ci), -LINUX_EINVAL);

    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } *blob = (void *)arena;
    memset(blob, 0, sizeof(*blob));
    blob->blob_mem = 1; // VIRTGPU_BLOB_MEM_GUEST
    blob->blob_flags = 1; // MAPPABLE
    blob->size = 8192;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), 0);
    CHECK(blob->bo_handle != 0);
    CHECK(blob->res_handle != 0);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
}

// VIRTGPU_BLOB_MEM_HOST3D: a resource that commands of the context make, mapped by the guest.
static void test_host_blob(void) {
    int fd = open_node();
    uint64_t *value = (void *)(arena + 0x300);
    struct drm_virtgpu_getparam *param = (void *)(arena + 0x280);
    *param = (struct drm_virtgpu_getparam){.param = 4, .value = at(value)}; // VIRTGPU_PARAM_HOST_VISIBLE
    *value = 7;
    CHECK_EQ(ioctl_fd(fd, GETPARAM, param), 0);
    CHECK_EQ(*value & 0xffffffffu, 1);

    uint32_t *commands = (void *)(arena + 0x400);
    commands[0] = 0x1234, commands[1] = 0;
    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } *blob = (void *)arena, request = {.blob_mem = 2, .blob_flags = 1, .size = 8192, .cmd_size = 8, .cmd = at(commands), .blob_id = 42};
    *blob = request;
    int made = fake.resources;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), 0);
    CHECK_EQ(fake.resources, made + 1);
    CHECK_EQ(fake.blob, 42);
    CHECK_EQ(fake.blob_size, 8192);
    CHECK_EQ(fake.blob_commands, 0x1234);
    CHECK(fake.blob_context != 0);
    uint32_t handle = blob->bo_handle;
    CHECK(fake.backing[blob->res_handle] != NULL);

    struct drm_virtgpu_resource_info *info = (void *)arena;
    *info = (struct drm_virtgpu_resource_info){.bo_handle = handle};
    CHECK_EQ(ioctl_fd(fd, RESOURCE_INFO, info), 0);
    CHECK_EQ(info->size, 8192);
    CHECK_EQ(info->blob_mem, 2);

    // Commands that are no whole words, too many or not there; a blob the host does not know.
    *blob = request, blob->cmd_size = 6;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), -LINUX_EINVAL);
    *blob = request, blob->cmd_size = 8192;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), -LINUX_EINVAL);
    *blob = request, blob->cmd = 8;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), -LINUX_EFAULT);
    *blob = request, blob->blob_id = 13;
    CHECK(ioctl_fd(fd, IOC(3, 0x4a, 48), blob) < 0);
    // Commands are the host's blobs', not the guest's.
    *blob = request, blob->blob_mem = 1;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), -LINUX_EINVAL);
    CHECK_EQ(fake.resources, made + 1);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
}

// A buffer that a virgl context draws from is there until the context lets go of it, also when the
// guest closed its last handle, and until the host has the commands that let go.
static void draw_from(int fd, uint32_t resource) {
    uint32_t *commands = (void *)(arena + 0x400);
    commands[0] = VIRGL_HEADER(VIRGL_SET_VERTEX_BUFFERS, 0, 3), commands[1] = 16, commands[2] = 0, commands[3] = resource;
    struct drm_virtgpu_execbuffer *exec = (void *)(arena + 0x100);
    *exec = (struct drm_virtgpu_execbuffer){.command = at(commands), .size = 16};
    CHECK_EQ(ioctl_fd(fd, EXECBUFFER, exec), 0);
}

static void test_ledger(void) {
    int fd = open_node(), other = open_node(), before = fake.destroyed;
    uint32_t first, second, third, handles[2] = {create(fd, 16, &first), create(fd, 16, &second)};
    struct drm_gem_close *close = (void *)(arena + 0x200);
    draw_from(fd, first);
    *close = (struct drm_gem_close){.handle = handles[0]};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), 0);
    CHECK_EQ(fake.destroyed, before);
    create(fd, 16, &third);
    CHECK(third != first); // the number still means the first
    draw_from(fd, second);
    CHECK_EQ(fake.destroyed_then, before);
    CHECK_EQ(fake.destroyed, before + 1);
    CHECK(fake.backing[first] == NULL && fake.backing[second] != NULL);
    create(fd, 16, &third);
    CHECK_EQ(third, first); // free again
    // A context cannot name what its file has no handle of: it is in error, and holds nothing more.
    draw_from(other, second);
    CHECK_EQ(guest_fd_close(&table, other), 0);
    CHECK_EQ(fake.destroyed, before + 1);
    *close = (struct drm_gem_close){.handle = handles[1]};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), 0);
    CHECK(fake.backing[second] != NULL);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    CHECK_EQ(fake.destroyed, before + 4);
}

// What the file `fd` is in a snapshot, into `buf`: what its hook returned.
static int save_file(int fd, SnapshotBuffer *buf) {
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, buf);
    snapshot_begin(&writer, SNAPSHOT_FILE, 0);
    GuestFileDescription *file = guest_fd_acquire(&table, fd);
    const GuestFdResource *resource = guest_file_resource(file);
    int error = resource->ops->snapshot ? resource->ops->snapshot(resource->metadata, &writer) : -LINUX_ENOTSUP;
    CHECK_EQ(kernel_gpu_snapshot_refusal(resource) != NULL, error == -LINUX_ENOTSUP);
    guest_file_release(file);
    if (error) snapshot_cancel(&writer);
    else snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    return error;
}

// The file of `buf`, whose record is of `version`, in the instance's GPU as it is now.
static int restore_file(const SnapshotBuffer *buf, uint32_t version, GuestFdResource *out) {
    SnapshotReader stream, reader = {0};
    uint32_t type = 0, flags;
    CHECK_EQ(snapshot_reader_init(&stream, buf->data, buf->size), 0);
    CHECK_EQ(snapshot_next(&stream, &type, &flags, &reader), 1);
    CHECK_EQ(snapshot_get_u32(&reader), KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_GPU, version));
    KernelProcess process = {.instance = &instance};
    KernelSnapshotRestore restore = {.process = &process};
    return kernel_gpu_snapshot_kind.restore(&restore, version, &reader, out);
}

static uint32_t guest_blob(int fd, uint64_t size, uint32_t *resource) {
    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } *blob = (void *)arena;
    memset(blob, 0, sizeof(*blob));
    blob->blob_mem = 1, blob->blob_flags = 1, blob->size = size;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), 0);
    *resource = blob->res_handle;
    return blob->bo_handle;
}

static void context_init(int fd, uint32_t capset_id) {
    uint64_t *param = (void *)(arena + 0x200);
    param[0] = 1, param[1] = capset_id;
    struct { uint32_t count, pad; uint64_t params; } *init = (void *)arena;
    init->count = 1, init->pad = 0, init->params = at(param);
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4b, 16), init), 0);
}

// A GLES context's file in another instance: its context, buffers and handles again, each made once
// and with what it was made with, also where a mapping of the buffer was restored first.
static void test_snapshot_gles(void) {
    KernelGpu *before = instance.gpu;
    int fd = open_node();
    context_init(fd, HOST_GPU_CAPSET_GLES);
    uint32_t gone_resource, resource;
    uint32_t gone = guest_blob(fd, 4096, &gone_resource), handle = guest_blob(fd, 5 * 4096, &resource);
    struct drm_gem_close *close = (void *)arena;
    *close = (struct drm_gem_close){.handle = gone};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), 0);
    SnapshotBuffer buf = {0};
    CHECK_EQ(save_file(fd, &buf), 0);

    for (int mapped_first = 0; mapped_first < 2; ++mapped_first) {
        KernelGpu *fresh = instance.gpu = kernel_gpu_new(&backend);
        int made = fake.resources, contexts = fake.contexts, attached = fake.attached, destroyed = fake.destroyed;
        int64_t object = -1, again = -1;
        if (mapped_first) { // of a part of it
            CHECK_EQ(kernel_gpu_restore_backing(fresh, resource, 4096, &object), 0);
            CHECK_EQ(fake.resources, made); // nothing says yet what it is
        }
        GuestFdResource file = {0};
        CHECK_EQ(restore_file(&buf, 1, &file), 0);
        CHECK_EQ(fake.resources, made + 1);
        CHECK_EQ(fake.made_size, 5 * 4096);
        CHECK_EQ(fake.made.width, 5 * 4096);
        CHECK_EQ(fake.made.array_size, 1);
        CHECK_EQ(fake.contexts, contexts + 1);
        CHECK_EQ(fake.last_capset, HOST_GPU_CAPSET_GLES);
        CHECK_EQ(fake.attached, attached + 1);
        CHECK_EQ(kernel_gpu_restore_backing(fresh, resource, 5 * 4096, &again), 0);
        if (mapped_first) CHECK_EQ(again, object);
        int second = guest_fd_add(&table, file, 0);
        CHECK(second >= 0);
        struct drm_virtgpu_resource_info *info = (void *)arena;
        *info = (struct drm_virtgpu_resource_info){.bo_handle = handle};
        CHECK_EQ(ioctl_fd(second, RESOURCE_INFO, info), 0);
        CHECK_EQ(info->res_handle, resource);
        CHECK_EQ(info->size, 5 * 4096);
        CHECK_EQ(info->blob_mem, 1);
        *info = (struct drm_virtgpu_resource_info){.bo_handle = gone};
        CHECK_EQ(ioctl_fd(second, RESOURCE_INFO, info), -LINUX_ENOENT);
        // The handle is the only holder.
        *close = (struct drm_gem_close){.handle = handle};
        CHECK_EQ(ioctl_fd(second, GEM_CLOSE, close), 0);
        CHECK_EQ(fake.destroyed, destroyed + 1);
        CHECK_EQ(guest_fd_close(&table, second), 0);
        CHECK_EQ(fake.contexts, contexts);
        kernel_gpu_free(fresh);
    }

    // A backing no file claims was never the host's, and goes with the device.
    KernelGpu *fresh = instance.gpu = kernel_gpu_new(&backend);
    int destroyed = fake.destroyed;
    CHECK_EQ(kernel_gpu_restore_backing(fresh, 3, 4096, NULL), 0);
    CHECK_EQ(kernel_gpu_restore_backing(fresh, 0, 4096, NULL), -LINUX_EINVAL);
    CHECK_EQ(kernel_gpu_restore_backing(fresh, 3, UINT64_MAX, NULL), -LINUX_EINVAL);
    kernel_gpu_free(fresh);
    CHECK_EQ(fake.destroyed, destroyed);

    // Where the host makes no context of it, the restore fails and leaves nothing.
    fresh = instance.gpu = kernel_gpu_new(&backend);
    int contexts = fake.contexts;
    GuestFdResource file = {0};
    fake.no_context = 1;
    CHECK_EQ(restore_file(&buf, 1, &file), -LINUX_EIO);
    fake.no_context = 0;
    CHECK_EQ(fake.contexts, contexts);
    kernel_gpu_free(fresh);

    free(buf.data);
    instance.gpu = before;
    CHECK_EQ(guest_fd_close(&table, fd), 0);
}

// What the host holds and nothing saves is said, not lost: a virgl context, a texture, an exported
// buffer. A record an earlier version wrote of such a context comes back as a device that is gone.
static void test_snapshot_refused(void) {
    int fd = open_node();
    SnapshotBuffer buf = {0};
    context_init(fd, HOST_GPU_CAPSET_VIRGL2);
    CHECK_EQ(save_file(fd, &buf), -LINUX_ENOTSUP);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    fd = open_node();
    uint32_t handle = create(fd, 16, NULL);
    CHECK_EQ(save_file(fd, &buf), -LINUX_ENOTSUP);
    struct drm_prime_handle *prime = (void *)arena;
    *prime = (struct drm_prime_handle){.handle = handle, .fd = -1};
    CHECK_EQ(ioctl_fd(fd, PRIME_HANDLE_TO_FD, prime), 0);
    int buffer = prime->fd;
    CHECK_EQ(save_file(buffer, &buf), -LINUX_ENOTSUP);
    CHECK_EQ(guest_fd_close(&table, buffer), 0);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    free(buf.data);

    buf = (SnapshotBuffer){0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, &buf);
    snapshot_begin(&writer, SNAPSHOT_FILE, 0);
    snapshot_put_u32(&writer, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_GPU, 1));
    const uint32_t record[] = {KOPEN_RDWR, 5, HOST_GPU_CAPSET_VIRGL2, 1, 1, 1, 4096, 0, 2, 1, 16, 1, 1, 2, 0};
    for (size_t i = 0; i < sizeof(record) / sizeof(*record); ++i) snapshot_put_u32(&writer, record[i]);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    int contexts = fake.contexts, made = fake.resources;
    GuestFdResource file = {0};
    CHECK_EQ(restore_file(&buf, 1, &file), 0);
    free(buf.data);
    CHECK_EQ(fake.contexts, contexts);
    CHECK_EQ(fake.resources, made);
    CHECK_EQ(file.ops->poll_mask(file.metadata), GUEST_EVENT_ERR | GUEST_EVENT_HUP);
    int lost = guest_fd_add(&table, file, 0);
    CHECK_EQ(guest_fd_close(&table, lost), 0);
}

static int save_device(SnapshotBuffer *buf, char *message) {
    SnapshotWriter writer;
    message[0] = 0;
    snapshot_writer_init(&writer, snapshot_collect, buf);
    int error = kernel_virtgpu_snapshot_save(instance.gpu, &writer, message, 256);
    if (!error) CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    return error;
}

static int restore_device(const SnapshotBuffer *buf, char *message) {
    SnapshotReader stream, in;
    uint32_t type, flags;
    int error = 0, more;
    message[0] = 0;
    CHECK_EQ(snapshot_reader_init(&stream, buf->data, buf->size), 0);
    while (!error && (more = snapshot_next(&stream, &type, &flags, &in)) > 0) {
        CHECK(type == SNAPSHOT_GPU || type == SNAPSHOT_GPU_DATA);
        CHECK(flags & SNAPSHOT_REQUIRED);
        error = type == SNAPSHOT_GPU ? kernel_virtgpu_restore_state(instance.gpu, &in, message, 256)
                                     : kernel_virtgpu_restore_data(instance.gpu, &in);
    }
    return error;
}

static unsigned char *map_node(int fd, uint32_t handle, uint32_t resource) {
    struct drm_virtgpu_map *map = (void *)arena;
    *map = (struct drm_virtgpu_map){.handle = handle};
    CHECK_EQ(ioctl_fd(fd, MAP, map), 0);
    return fake.backing[resource];
}

static uint32_t submitted(uint32_t context, uint32_t word) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < whole.count; ++i) count += whole.context[i] == context && whole.commands[i] == word;
    return count;
}

// A program that draws with virgl: every resource's backing and texels, also of one it has no handle of any
// more; a blob its commands made; its context's state; a second program's; a context past use.
static void test_snapshot_whole(void) {
    KernelGpu *before = instance.gpu;
    memset(&whole, 0, sizeof(whole));
    instance.gpu = kernel_gpu_new(&whole_backend);
    CHECK(instance.gpu != NULL);
    int fd = open_node(), other = open_node(), broken = open_node(), idle = open_node();
    uint32_t kept, closed, blob_id, texture, theirs;
    uint32_t kept_handle = create(fd, 16, &kept), closed_handle = create(fd, 16, &closed);
    draw_from(fd, closed);
    struct drm_gem_close *close = (void *)(arena + 0x200);
    *close = (struct drm_gem_close){.handle = closed_handle};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), 0);
    uint32_t blob_handle = guest_blob(fd, 3 << 20, &blob_id); // in several pieces, one of them of zeros
    map_node(fd, blob_handle, blob_id)[(2 << 20) + 5] = 9;
    fake.backing[blob_id][3] = 7;
    map_node(fd, kept_handle, kept)[0] = 21;
    memset(whole.texture[kept], 0x31, 64);
    for (int i = 0; i < 64; ++i) whole.texture[closed][i] = (unsigned char)(i * 7);

    // A texture with a view of it, last set by the second program, which has a texture of its own.
    uint32_t *words = (void *)(arena + 0x400);
    create(other, 16, &theirs);
    const uint32_t view[] = {VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, 6), 5, theirs, 1, 0, 0, 0x688,
                             VIRGL_HEADER(VIRGL_SET_SAMPLER_VIEWS, 0, 3), 1, 0, 5};
    memcpy(words, view, sizeof(view));
    struct drm_virtgpu_execbuffer *exec = (void *)(arena + 0x100);
    *exec = (struct drm_virtgpu_execbuffer){.command = at(words), .size = sizeof(view)};
    CHECK_EQ(ioctl_fd(other, EXECBUFFER, exec), 0);

    // A blob of the host's.
    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } *blob = (void *)arena;
    words[0] = 0x1234, words[1] = 0;
    memset(blob, 0, sizeof(*blob));
    blob->blob_mem = 2, blob->blob_flags = 1, blob->size = 4096, blob->cmd_size = 8, blob->cmd = at(words), blob->blob_id = 42;
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x4a, 48), blob), 0);
    texture = blob->res_handle;
    fake.backing[texture][100] = 55;

    draw_from(broken, kept); // it has no handle of it
    char message[256];
    SnapshotBuffer device = {0}, files[4] = {{0}};
    CHECK_EQ(kernel_virtgpu_snapshot_whole(instance.gpu), 1);
    CHECK_EQ(save_device(&device, message), 0);
    const int fds[4] = {fd, other, broken, idle};
    for (int i = 0; i < 4; ++i) CHECK_EQ(save_file(fds[i], &files[i]), 0);
    whole.unreadable = 1;
    SnapshotBuffer refused = {0};
    CHECK_EQ(save_device(&refused, message), -LINUX_ENOTSUP);
    CHECK(strstr(message, "cannot be read back") != NULL);
    free(refused.data);
    whole.unreadable = 0;

    // Another host.
    for (int i = 0; i < 4; ++i) CHECK_EQ(guest_fd_close(&table, fds[i]), 0);
    kernel_gpu_free(instance.gpu);
    CHECK_EQ(fake.contexts, 0);
    memset(&whole, 0, sizeof(whole));
    instance.gpu = kernel_gpu_new(&whole_backend);
    int64_t handle = -1;
    CHECK_EQ(restore_device(&device, message), 0);
    CHECK_EQ(kernel_gpu_restore_backing(instance.gpu, blob_id, 8192, &handle), 0); // a mapping of a part
    GuestFdResource back[4];
    for (int i = 0; i < 4; ++i) CHECK_EQ(restore_file(&files[i], 2, &back[i]), 0);
    CHECK_EQ(fake.contexts, 0);
    CHECK_EQ(kernel_virtgpu_restore_finish(instance.gpu, message, sizeof(message)), 0);
    CHECK_EQ(fake.contexts, 3);
    CHECK(fake.backing[blob_id][3] == 7 && fake.backing[blob_id][(2 << 20) + 5] == 9 && !fake.backing[blob_id][4]);
    CHECK_EQ(fake.backing[kept][0], 21);
    CHECK_EQ(whole.texture[kept][63], 0x31);
    CHECK_EQ(whole.texture[closed][9], 63);
    CHECK_EQ(fake.backing[texture][100], 55);
    CHECK_EQ(fake.blob, 42);
    CHECK_EQ(fake.blob_commands, 0x1234);
    CHECK_EQ(submitted(1, VIRGL_HEADER(VIRGL_SET_VERTEX_BUFFERS, 0, 3)), 1);
    CHECK_EQ(submitted(2, VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, 6)), 1);
    CHECK_EQ(submitted(3, VIRGL_HEADER(VIRGL_SET_VERTEX_BUFFERS, 0, 3)), 0);
    for (int i = 0; i < 4; ++i) back[i].ops->poll_mask(back[i].metadata);

    // The programs go on: the buffer without a handle is there until the context lets go of it, the broken
    // context takes nothing, and what is made now has a number of its own.
    int gone = fake.destroyed;
    int now[4];
    for (int i = 0; i < 4; ++i) now[i] = guest_fd_add(&table, back[i], 0);
    uint32_t fresh, words_then = whole.count;
    draw_from(now[2], kept);
    CHECK_EQ(whole.count, words_then);
    create(now[0], 16, &fresh);
    CHECK(fresh != kept && fresh != closed && fresh != blob_id && fresh != texture && fresh != theirs);
    draw_from(now[0], kept);
    CHECK_EQ(fake.destroyed, gone + 1);
    CHECK(fake.backing[closed] == NULL);
    draw_from(now[3], kept); // makes its context
    CHECK_EQ(fake.contexts, 4);

    // Saved again, it is the same state.
    SnapshotBuffer again = {0};
    CHECK_EQ(save_device(&again, message), 0);
    free(again.data);
    for (int i = 0; i < 4; ++i) CHECK_EQ(guest_fd_close(&table, now[i]), 0);
    kernel_gpu_free(instance.gpu);

    // Damaged at any byte, it is restored or refused.
    whole.damaged = 1;
    for (size_t at_byte = 0; at_byte < device.size && at_byte < 1200; ++at_byte) {
        instance.gpu = kernel_gpu_new(&whole_backend);
        SnapshotBuffer damaged = {.data = malloc(device.size), .size = device.size};
        CHECK(damaged.data != NULL);
        memcpy(damaged.data, device.data, device.size);
        damaged.data[at_byte] ^= 0x41;
        SnapshotReader probe;
        if (at_byte >= 32 && !snapshot_reader_init(&probe, damaged.data, damaged.size)) {
            SnapshotReader in;
            uint32_t type, flags;
            int error = 0;
            while (!error && snapshot_next(&probe, &type, &flags, &in) > 0)
                error = type == SNAPSHOT_GPU        ? kernel_virtgpu_restore_state(instance.gpu, &in, message, sizeof(message))
                        : type == SNAPSHOT_GPU_DATA ? kernel_virtgpu_restore_data(instance.gpu, &in)
                                                    : 0;
            GuestFdResource some[4] = {{0}};
            for (int i = 0; i < 4 && !error; ++i) error = restore_file(&files[i], 2, &some[i]);
            if (!error) kernel_virtgpu_restore_finish(instance.gpu, message, sizeof(message));
            for (int i = 0; i < 4; ++i)
                if (some[i].ops) some[i].ops->close(some[i].metadata);
        }
        free(damaged.data);
        kernel_gpu_free(instance.gpu);
    }
    free(device.data);
    for (int i = 0; i < 4; ++i) free(files[i].data);
    instance.gpu = before;
}

static void told(int fd, uint32_t caps[VIRGL_CAPS_WORDS]) {
    struct drm_virtgpu_get_caps *get = (void *)arena;
    *get = (struct drm_virtgpu_get_caps){.cap_set_id = 2, .cap_set_ver = 2, .addr = at(arena + 0x1000), .size = sizeof(whole.caps)};
    CHECK_EQ(ioctl_fd(fd, GET_CAPS, get), 0);
    memcpy(caps, arena + 0x1000, sizeof(whole.caps));
}

static int set_view(int fd, uint32_t resource, uint32_t format) {
    uint32_t *words = (void *)(arena + 0x400);
    const uint32_t view[] = {VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, 6), 5, resource, format, 0, 0, 0x688,
                             VIRGL_HEADER(VIRGL_SET_SAMPLER_VIEWS, 0, 3), 1, 0, 5};
    memcpy(words, view, sizeof(view));
    struct drm_virtgpu_execbuffer *exec = (void *)(arena + 0x100);
    *exec = (struct drm_virtgpu_execbuffer){.command = at(words), .size = sizeof(view)};
    return (int)ioctl_fd(fd, EXECBUFFER, exec);
}

// A device of its own for what follows, and back.
static KernelGpu *whole_device(const char *caps, KernelGpu *before) {
    if (instance.gpu != before) kernel_gpu_free(instance.gpu);
    uint32_t has[VIRGL_CAPS_WORDS];
    memcpy(has, whole.caps, sizeof(has));
    memset(&whole, 0, sizeof(whole));
    memcpy(whole.caps, has, sizeof(has));
    instance.gpu = kernel_gpu_new(&whole_backend);
    CHECK_EQ(kernel_virtgpu_caps(instance.gpu, caps), 0);
    return instance.gpu;
}

// What programs are told of the GPU, and what another one has to have.
static void test_snapshot_caps(void) {
    KernelGpu *before = instance.gpu;
    const uint32_t *wide = virgl_caps_baseline("virgl-es30-bc"), *narrow = virgl_caps_baseline("virgl-es30");
    uint32_t caps[VIRGL_CAPS_WORDS], resource;
    char message[256];
    enum { SAMPLED = 1 + 3, S3TC = 1 << 9 }; // the word of the formats to sample that has S3TC's
    memcpy(whole.caps, wide, sizeof(whole.caps));
    whole.caps[SAMPLED] |= 1u << 31;
    CHECK(!(wide[SAMPLED] >> 31) && (wide[SAMPLED] & S3TC) && !(narrow[SAMPLED] & S3TC));
    whole_device("host", before);
    int fd = open_node();
    told(fd, caps);
    CHECK(!memcmp(caps, whole.caps, sizeof(caps)));
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    whole_device("virgl-es30", before);
    fd = open_node();
    told(fd, caps);
    CHECK_EQ(caps[SAMPLED], narrow[SAMPLED]);
    CHECK_EQ(kernel_virtgpu_caps(instance.gpu, "virgl-es31"), -LINUX_EINVAL);
    CHECK_EQ(guest_fd_close(&table, fd), 0);

    whole_device("virgl-es30-bc", before);
    fd = open_node();
    create(fd, 16, &resource);
    draw_from(fd, resource);
    SnapshotBuffer device = {0};
    CHECK_EQ(save_device(&device, message), 0);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    whole_device("host", before); // one that has more tells no more
    CHECK_EQ(restore_device(&device, message), 0);
    fd = open_node();
    told(fd, caps);
    CHECK_EQ(caps[SAMPLED], wide[SAMPLED]);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    whole.caps[SAMPLED] &= ~(uint32_t)S3TC;
    whole_device("host", before);
    CHECK_EQ(restore_device(&device, message), -LINUX_ENOTSUP);
    CHECK(strstr(message, "texture format") != NULL);
    free(device.data);
    kernel_gpu_free(instance.gpu);
    instance.gpu = before;
}

// What a guest does that no driver would, and a snapshot is taken of, and restored, all the same.
static void test_snapshot_odd(void) {
    KernelGpu *before = instance.gpu;
    char message[256];
    memset(whole.caps, 0, sizeof(whole.caps));
    whole_device("host", before);
    int fd = open_node(), broken = open_node(), left = open_node();
    uint32_t drawn, viewed, later, drawn_left;
    create(fd, 16, &drawn);
    draw_from(fd, drawn);

    // Memory that says it has levels.
    struct drm_virtgpu_resource_create *blob = (void *)(arena + 0x100);
    *blob = (struct drm_virtgpu_resource_create){.last_level = UINT32_MAX, .size = 64};
    CHECK_EQ(ioctl_fd(fd, RESOURCE_CREATE, blob), 0);
    // A texture whose backing is larger than any blob.
    struct drm_virtgpu_resource_create *large = (void *)(arena + 0x100);
    *large = (struct drm_virtgpu_resource_create){.target = 2, .format = 1, .bind = 2, .width = 16, .height = 1, .depth = 1,
                                                  .array_size = 1, .size = 257u << 20};
    CHECK_EQ(ioctl_fd(fd, RESOURCE_CREATE, large), 0);
    uint32_t large_id = large->res_handle;
    fake.backing[large_id][(257u << 20) - 1] = 3;
    // A view that the host refuses: of a context that is there, and of one that is gone.
    create(broken, 16, &viewed);
    CHECK_EQ(set_view(broken, viewed, 1), 0);
    CHECK_EQ(set_view(broken, viewed, NO_FORMAT), -LINUX_EINVAL);
    create(left, 16, &later);
    struct drm_prime_handle *prime = (void *)arena;
    *prime = (struct drm_prime_handle){.handle = 1, .fd = -1};
    CHECK_EQ(ioctl_fd(left, PRIME_HANDLE_TO_FD, prime), 0);
    int buffer = prime->fd;
    *prime = (struct drm_prime_handle){.fd = buffer};
    CHECK_EQ(ioctl_fd(fd, PRIME_FD_TO_HANDLE, prime), 0);
    struct drm_prime_handle *second = (void *)arena;
    *second = (struct drm_prime_handle){.handle = create(left, 16, &drawn_left), .fd = -1};
    CHECK_EQ(ioctl_fd(left, PRIME_HANDLE_TO_FD, second), 0);
    int seconds = second->fd;
    *second = (struct drm_prime_handle){.fd = seconds};
    CHECK_EQ(ioctl_fd(fd, PRIME_FD_TO_HANDLE, second), 0);
    CHECK_EQ(guest_fd_close(&table, seconds), 0);
    uint32_t failed = whole.failed;
    CHECK_EQ(set_view(left, drawn_left, SOME_FORMAT), 0); // which the texture keeps, without its context
    CHECK_EQ(set_view(left, later, NO_FORMAT), -LINUX_EINVAL);
    whole.failed = failed;
    CHECK_EQ(guest_fd_close(&table, left), 0);
    CHECK_EQ(guest_fd_close(&table, buffer), 0);

    // The number of a backing's object says whose it is while the guest has the buffer, and not of the next with its id.
    uint32_t closed, next, handle = create(fd, 16, &closed);
    struct drm_virtgpu_map *map = (void *)arena;
    *map = (struct drm_virtgpu_map){.handle = handle};
    CHECK_EQ(ioctl_fd(fd, MAP, map), 0);
    GuestFileDescription *file = guest_fd_acquire(&table, fd);
    const GuestFdResource *node = guest_file_resource(file);
    uint64_t offset = map->offset, capacity, number;
    int64_t object;
    CHECK_EQ(node->ops->memory_object(node->metadata, offset + 4096, &offset, &object, &capacity, &number), 0);
    guest_file_release(file);
    CHECK_EQ(number >> 48, KERNEL_GPU_BACKING);
    CHECK_EQ(kernel_gpu_backing_resource(instance.gpu, number), closed);
    struct drm_gem_close *close = (void *)arena;
    *close = (struct drm_gem_close){.handle = handle};
    CHECK_EQ(ioctl_fd(fd, GEM_CLOSE, close), 0);
    CHECK_EQ(kernel_gpu_backing_resource(instance.gpu, number), 0);
    create(fd, 16, &next);
    CHECK_EQ(next, closed);
    CHECK_EQ(kernel_gpu_backing_resource(instance.gpu, number), 0);

    SnapshotBuffer device = {0}, files[2] = {{0}};
    CHECK_EQ(save_device(&device, message), 0);
    CHECK_EQ(save_file(fd, &files[0]), 0);
    CHECK_EQ(save_file(broken, &files[1]), 0);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    CHECK_EQ(guest_fd_close(&table, broken), 0);
    whole_device("host", before);
    CHECK_EQ(restore_device(&device, message), 0);
    GuestFdResource back[2];
    for (int i = 0; i < 2; ++i) CHECK_EQ(restore_file(&files[i], 2, &back[i]), 0);
    CHECK_EQ(kernel_virtgpu_restore_finish(instance.gpu, message, sizeof(message)), 0);
    CHECK_EQ(fake.backing[large_id][(257u << 20) - 1], 3);
    uint32_t views = 0;
    for (uint32_t i = 3; i < whole.count; ++i)
        views += whole.commands[i] == SOME_FORMAT && whole.commands[i - 1] == drawn_left && whole.commands[i - 3] == VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, 6);
    CHECK_EQ(views, 1);
    CHECK_EQ(submitted(1, NO_FORMAT) + submitted(2, NO_FORMAT) + submitted(3, NO_FORMAT), 0); // no program's context sees it
    CHECK_EQ(kernel_gpu_backing_resource(instance.gpu, KERNEL_GPU_BACKING_OF(next)), next);
    for (int i = 0; i < 2; ++i) back[i].ops->close(back[i].metadata);
    CHECK_EQ(fake.contexts, 0);
    free(device.data);
    for (int i = 0; i < 2; ++i) free(files[i].data);

    // A backing that only a mapping brought, without the device's state: nothing of it stays.
    whole_device("host", before);
    int64_t mapped = -1;
    CHECK_EQ(kernel_gpu_restore_backing(instance.gpu, 5, 4096, &mapped), 0);
    CHECK_EQ(kernel_gpu_backing_resource(instance.gpu, KERNEL_GPU_BACKING_OF(5)), 5);
    CHECK_EQ(kernel_virtgpu_restore_finish(instance.gpu, message, sizeof(message)), 0);
    CHECK_EQ(kernel_gpu_backing_resource(instance.gpu, KERNEL_GPU_BACKING_OF(5)), 0);
    kernel_gpu_free(instance.gpu);
    instance.gpu = before;
}

static void test_hotplug_and_snapshot(void) {
    int fd = open_node();
    CHECK(fd >= 0);

    // Snapshot an open GPU render-node descriptor as a retired handle (no host VRAM state).
    SnapshotBuffer buf = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, &buf);
    snapshot_begin(&writer, SNAPSHOT_FILE, 0);
    snapshot_put_u32(&writer, 1); // description index
    snapshot_put_u64(&writer, 0); // no shared description key
    GuestFileDescription *desc = guest_fd_acquire(&table, fd);
    CHECK(desc != NULL);
    const GuestFdResource *res = guest_file_resource(desc);
    CHECK(res->ops->snapshot != NULL);
    CHECK_EQ(res->ops->snapshot(res->metadata, &writer), 0);
    guest_file_release(desc);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);

    // Restore the retired descriptor: ioctl returns -ENODEV, poll returns ERR|HUP, close is clean.
    SnapshotReader stream, reader = {0};
    uint32_t type = 0, flags;
    CHECK_EQ(snapshot_reader_init(&stream, buf.data, buf.size), 0);
    CHECK_EQ(snapshot_next(&stream, &type, &flags, &reader), 1);
    CHECK_EQ(type, SNAPSHOT_FILE);
    CHECK_EQ(snapshot_get_u32(&reader), 1);
    CHECK_EQ(snapshot_get_u64(&reader), 0);
    uint32_t kind = snapshot_get_u32(&reader);
    CHECK_EQ(kind, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_GPU, 1));
    GuestFdResource retired = {0};
    CHECK_EQ(kernel_gpu_snapshot_kind.restore(NULL, 1, &reader, &retired), 0);
    free(buf.data);
    int rfd = guest_fd_add(&table, retired, 0);
    CHECK(rfd >= 0);
    if (retired.ops) CHECK_EQ(retired.ops->poll_mask(retired.metadata), GUEST_EVENT_ERR | GUEST_EVENT_HUP);
    struct { uint64_t cap, val; } *gc = (void *)arena;
    gc->cap = 1;
    CHECK_EQ(ioctl_fd(rfd, IOC(3, 0x0c, 16), gc), -LINUX_ENODEV);
    CHECK_EQ(guest_fd_close(&table, rfd), 0);

    // Hot-unplug: existing open fd returns -ENODEV and new opens return -ENOENT.
    KernelGpu *old_gpu = instance.gpu;
    kernel_gpu_unplug(&instance);
    CHECK_EQ(kernel_gpu_online(old_gpu), 0);
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x0c, 16), gc), -LINUX_ENODEV);
    GuestFdResource nope = {0};
    CHECK_EQ(kernel_gpu_open(&instance, 0, &nope), -LINUX_ENOENT);

    // Hot-replug: new GPU comes online, new open succeeds, old fd still returns -ENODEV.
    KernelGpu *fresh = kernel_gpu_new(&backend);
    CHECK(fresh != NULL);
    kernel_gpu_replug(&instance, fresh);
    CHECK_EQ(kernel_gpu_online(instance.gpu), 1);
    CHECK_EQ(ioctl_fd(fd, IOC(3, 0x0c, 16), gc), -LINUX_ENODEV);
    int fd2 = open_node();
    CHECK(fd2 >= 0);
    CHECK_EQ(ioctl_fd(fd2, IOC(3, 0x0c, 16), gc), 0);

    CHECK_EQ(guest_fd_close(&table, fd), 0);
    CHECK_EQ(guest_fd_close(&table, fd2), 0);
    kernel_gpu_free(old_gpu);
}

int main(void) {
    region = (GuestRegion){.start = {at(arena)}, .size = sizeof(arena), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    guest_fd_table_init(&table);
    instance.gpu = kernel_gpu_new(&backend);
    CHECK(instance.gpu != NULL);
    int fd = open_node();
    CHECK(fd >= 0);
    test_queries(fd);
    test_buffer(fd);
    test_prime(fd);
    test_context_init_and_blob();
    test_host_blob();
    test_ledger();
    test_fence_buffer(fd);
    uint32_t left = create(fd, 16, NULL); // a handle the file still has when it closes
    CHECK(left != 0);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    test_snapshot_gles();
    test_snapshot_refused();
    test_snapshot_whole();
    test_snapshot_caps();
    test_snapshot_odd();
    test_hotplug_and_snapshot();
    CHECK_EQ(fake.contexts, 0);
    CHECK_EQ(fake.resources, fake.destroyed);
    guest_fd_table_close_all(&table);
    kernel_gpu_free(instance.gpu);
    return check_result();
}
