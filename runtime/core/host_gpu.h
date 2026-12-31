#ifndef ELF_RUNTIME_CORE_HOST_GPU_H
#define ELF_RUNTIME_CORE_HOST_GPU_H

// What the virtio-gpu device (core/gpu/virtgpu.h; refactor/41-gpu.md) asks of a host: the commands
// a virtio-gpu device's host side executes in a virtual machine monitor. A host that has a GPU for
// its guests gives the instance one table (KernelGpu); its backend runs what the guest's driver
// serialized (virgl's command streams) on the host's GPU. Contexts and resources are named by the
// device's ids. Each call returns 0 or a negative Linux errno unless it says otherwise.

#include <stddef.h>
#include <stdint.h>

// A box of a resource's level, in texels (layers in z for an array).
typedef struct {
    uint32_t x, y, z, w, h, d;
} HostGpuBox;

// A resource as the guest's driver describes it (drm_virtgpu_resource_create): Gallium's target,
// format and bind flags, the size of level 0, and how many levels, layers and samples.
typedef struct {
    uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags;
} HostGpuResource;

// Whether it is a blob (drm_virtgpu_resource_create_blob): bytes with no format, which no renderer
// draws with. Its target tells nothing: Gallium's target 0 is a buffer, whose format is one.
static inline int host_gpu_resource_is_blob(const HostGpuResource *info) { return !info->format; }

// Gallium's targets (enum pipe_texture_target).
enum {
    HOST_GPU_TARGET_BUFFER = 0,
    HOST_GPU_TARGET_1D = 1,
    HOST_GPU_TARGET_2D = 2,
    HOST_GPU_TARGET_3D = 3,
    HOST_GPU_TARGET_CUBE = 4,
    HOST_GPU_TARGET_RECT = 5,
    HOST_GPU_TARGET_1D_ARRAY = 6,
    HOST_GPU_TARGET_2D_ARRAY = 7,
    HOST_GPU_TARGET_CUBE_ARRAY = 8,
};

// The images of `level` (HostGpu.read).
static inline uint32_t host_gpu_resource_layers(const HostGpuResource *info, uint32_t level) {
    switch (info->target) {
    case HOST_GPU_TARGET_3D: return info->depth >> level ? info->depth >> level : 1;
    case HOST_GPU_TARGET_CUBE: return 6;
    case HOST_GPU_TARGET_1D_ARRAY:
    case HOST_GPU_TARGET_2D_ARRAY:
    case HOST_GPU_TARGET_CUBE_ARRAY: return info->array_size;
    default: return 1;
    }
}

// The capability sets of virgl, as virtio-gpu numbers them (include/uapi/drm/virtgpu_drm.h).
enum {
    HOST_GPU_CAPSET_VIRGL = 1,
    HOST_GPU_CAPSET_VIRGL2 = 2,
};

// Private capset ID for vmia's GLES 3.0 command-stream forwarding (refactor/42-gles.md, section 4.2).
// Linux include/uapi/linux/virtio_gpu.h uses 1..6 (virgl, virgl2, gfxstream-vulkan, venus,
// cross-domain, drm) and crosvm/rutabaga reserves 7..15; 25 is conflict-free and fits in the
// 64-bit VIRTGPU_PARAM_CAPSET_IDS bitmask.
enum {
    HOST_GPU_CAPSET_GLES = 25,
    HOST_GPU_CAPSET_VULKAN = 26,
};

typedef struct HostGpu {
    void *ctx;
    // Capability set `index` (0, 1, ...): its id, highest version and size; -EINVAL past the last.
    int (*capset_info)(void *ctx, uint32_t index, uint32_t *id, uint32_t *version, uint32_t *size);
    // Capability set `id` of `version`, `size` bytes of it into `out` (what is past its own size zeroed).
    int (*capset)(void *ctx, uint32_t id, uint32_t version, void *out, uint32_t size);
    // A rendering context of the guest's (one per open file of the device that renders), with
    // `capset` from VIRTGPU_CONTEXT_INIT (0 when created implicitly for legacy virgl), and `name`
    // for the host's debugging.
    int (*context_create)(void *ctx, uint32_t context, uint32_t capset, const char *name);
    void (*context_destroy)(void *ctx, uint32_t context);
    // A resource whose guest copy (its backing) is the `size` bytes at `backing`, memory of this
    // process that stays valid until resource_destroy was carried out (`after`). The device keeps it
    // coherent with the guest's mappings around transfers (core/host_memory.h).
    int (*resource_create)(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size);
    // A resource that `context`'s commands `commands` make as their blob `blob`, a buffer whose bytes
    // the guest writes and reads while the GPU uses it (GL's persistent, coherent mappings). They are
    // the `size` bytes at `backing`, as resource_create's: what a submission uses of them is what
    // they hold when it runs, and what the GPU writes is there when it has retired. NULL: the host
    // has no such buffers, and the guest's driver is told so.
    int (*blob_create)(void *ctx, uint32_t context, uint32_t resource, const void *commands, uint32_t commands_size,
                       uint64_t blob, void *backing, uint64_t size);
    void (*resource_destroy)(void *ctx, uint32_t resource);
    // Calls then(of) once all that was asked before is carried out, on whatever thread that is: a
    // host that queues what has no answer still reads the backing of a resource that was let go of.
    // NULL: the host queues nothing, and the device goes on by itself.
    void (*after)(void *ctx, void (*then)(void *of), void *of);
    // Whether `context`'s commands may name `resource` (a resource is attached when one of the
    // context's files has a handle of it).
    void (*context_attach)(void *ctx, uint32_t context, uint32_t resource);
    void (*context_detach)(void *ctx, uint32_t context, uint32_t resource);
    // Copies `box` of level `level` between the resource and its backing (`to_host`: the backing's
    // bytes to the resource), the backing's at `offset` with rows `stride` and layers `layer_stride`
    // bytes apart (0: the resource's own).
    int (*transfer)(void *ctx, uint32_t context, uint32_t resource, int to_host, uint32_t level, const HostGpuBox *box,
                    uint64_t offset, uint32_t stride, uint32_t layer_stride);
    // Runs `size` bytes of `context`'s commands, then fence `fence` (increasing for the device):
    // retired once what came before it is done. With an error `fence` is not used: the next has it.
    int (*submit)(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence);
    // The highest fence retired, after it looked for what retired since it was last asked.
    uint64_t (*retired)(void *ctx);

    // What a resource holds on the host, for a snapshot (refactor/63-gpu-snapshot.md, section 4), asked when
    // all that was submitted has retired. It is images: a layer (a cube's face, a 3D texture's slice;
    // host_gpu_resource_layers) of a level; a buffer is one. NULL, all four: it cannot be had, and
    // a snapshot of a context that draws is refused.
    // The bytes of an image of `level`: 0 when the resource holds nothing its backing does not, -EOPNOTSUPP
    // when it is of a kind that cannot be read.
    int64_t (*image_size)(void *ctx, uint32_t resource, uint32_t level);
    // The image's bytes, all `size` of them, as a guest lays them out for a transfer with rows and layers
    // packed: exact, or an error. `place` is the host's own, kept with the bytes and given back with them.
    int (*read)(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, void *out, uint64_t size, uint64_t *place);
    int (*write)(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, const void *bytes, uint64_t size,
                 uint64_t place);
    // Whether `context` is past use after an error of its commands.
    int (*context_failed)(void *ctx, uint32_t context);
} HostGpu;

// The device's fences where two backends share them, each with the submissions of its own contexts: a
// backend that forwards commands of one kind (GLES, Vulkan) in front of one that draws the others
// (virglrenderer). The device has one row of fences and asks for the highest below which all is done
// (HostGpu.retired); a backend knows its own alone.
typedef struct {
    uint64_t own, other; // the last fence each was given
    uint64_t retired;    // as last answered: it never goes back
} HostGpuFences;

// What is done of both, of what is done of each. While one has something to do, nothing above what it
// has done counts: its next fence may be anywhere above.
static inline uint64_t host_gpu_fences_retired(HostGpuFences *fences, uint64_t own_done, uint64_t other_done) {
    uint64_t done = fences->own > fences->other ? fences->own : fences->other;
    if (own_done < fences->own && own_done < done) done = own_done;
    if (other_done < fences->other && other_done < done) done = other_done;
    if (done > fences->retired) fences->retired = done;
    return fences->retired;
}

#endif
