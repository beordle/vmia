#ifndef ELF_RUNTIME_CORE_GPU_VIRTGPU_H
#define ELF_RUNTIME_CORE_GPU_VIRTGPU_H

// The instance's GPU, as Linux's virtio-gpu driver shows it (refactor/41-gpu.md): the render node
// /dev/dri/renderD128 (226:128), its DRM ioctls and mappings, a PCI virtio device in /sys. What the
// guest's driver sends goes to the host's backend (core/host_gpu.h). Resources are the instance's,
// GEM handles an open file's. Where the instance has no GPU (Instance.gpu NULL) there is no node.

#include "core/fd/fd_table.h"
#include "core/guest.h"
#include "core/host_gpu.h"
#include "core/snapshot/snapshot.h"

struct Instance;

enum { KERNEL_GPU_MAJOR = 226, KERNEL_GPU_MINOR = 128 };
#define KERNEL_GPU_NODE "dri/renderD128"
#define KERNEL_GPU_PCI "devices/pci0000:00/0000:00:02.0"
#define KERNEL_GPU_DEVICE KERNEL_GPU_PCI "/virtio0"

typedef struct KernelGpu KernelGpu;

// A GPU whose backend is `host` (copied), for one instance: NULL without memory.
KernelGpu *kernel_gpu_new(const HostGpu *host);
void kernel_gpu_free(KernelGpu *gpu);
// Tells virgl drivers no more than the baseline `name` has (virgl_caps.h), so that a snapshot restores on another
// GPU; "host": all that this one has. Before any program asks. 0 or a negative errno.
int kernel_virtgpu_caps(KernelGpu *gpu, const char *name);
// Hot-plug lifecycle: online check, surprise/migration unplug (retires open fds -> -ENODEV,
// wakes fence waiters, emits DRM uevent), and replug with a fresh host GPU backend.
int kernel_gpu_online(const KernelGpu *gpu);
void kernel_gpu_unplug(struct Instance *instance);
void kernel_gpu_replug(struct Instance *instance, KernelGpu *replacement);
// Wakes any thread parked in VIRTGPU_WAIT once an asynchronous host fence retires (e.g. WebGPU).
void kernel_gpu_fence_signal(KernelGpu *gpu);

// Snapshot restoration of a GPU render-node descriptor (KERNEL_SNAPSHOT_FILE_GPU).
extern const KernelSnapshotFileKind kernel_gpu_snapshot_kind;
// Why a snapshot cannot hold the render node's file or exported buffer `file` ("draws with virgl",
// what a sentence that names the descriptor goes on with), or NULL: it can, or it is neither.
const char *kernel_gpu_snapshot_refusal(const GuestFdResource *file);
// The memory object behind resource `res_id` of a snapshot, `size` bytes at least, for a mapping of
// it: the file that has the resource, restored before or after, finds the same one.
int kernel_gpu_restore_backing(KernelGpu *gpu, uint32_t res_id, uint64_t size, int64_t *handle_out);

// The number of the object behind a mapping of a backing (KernelFileOps.memory_object's inode): its first 16 bits are
// KERNEL_GPU_BACKING, above every tmpfs device's and below perf's rings (core/perf/perf.c). A resource that a snapshot
// has is KERNEL_GPU_BACKING_OF its id.
#define KERNEL_GPU_BACKING UINT64_C(0xfffe)
#define KERNEL_GPU_BACKING_OF(resource) (KERNEL_GPU_BACKING << 48 | (resource))
// The resource whose backing object `number` is, or 0: the guest closed it, and only mappings have its bytes.
uint32_t kernel_gpu_backing_resource(KernelGpu *gpu, uint64_t number);

// The device in a snapshot (virtgpu_snapshot.c). Whether it goes into one whole, by the next three, and not as
// what each file says of its own; its sections, or a negative errno and why in `message`.
int kernel_virtgpu_snapshot_whole(KernelGpu *gpu);
int kernel_virtgpu_snapshot_save(KernelGpu *gpu, SnapshotWriter *out, char *message, size_t capacity);
// A SNAPSHOT_GPU, into a device that nothing has used, and a SNAPSHOT_GPU_DATA.
int kernel_virtgpu_restore_state(KernelGpu *gpu, SnapshotReader *in, char *message, size_t capacity);
int kernel_virtgpu_restore_data(KernelGpu *gpu, SnapshotReader *in);
// Once every file of the snapshot is back, and before a display shows what the programs drew: their contexts.
// Where no SNAPSHOT_GPU came, only what mappings alone brought is let go of.
int kernel_virtgpu_restore_finish(KernelGpu *gpu, char *message, size_t capacity);

// An open file of the render node; stat of the node.
int kernel_gpu_open(struct Instance *instance, unsigned flags, GuestFdResource *out);
void kernel_gpu_stat(KernelStat *status);
// Whether `file` is the render node's or a buffer it exported, and its ioctls (descriptors that a
// PRIME export makes go to `table`).
int kernel_gpu_file(const GuestFdResource *file);
// Returns the virtio-gpu resource id if `file` is a PRIME-exported dma-buf, else 0.
uint32_t kernel_gpu_dmabuf_resource(const GuestFdResource *file);
// Installs a PRIME dma-buf fd received over SCM_RIGHTS into `table`.
int kernel_gpu_dmabuf_install_right(struct Instance *instance, GuestFdTable *table,
                                    uint32_t resource_id, unsigned fd_flags);
// Whether the render node's ioctl `request` asks the host for an answer (capability sets, a blob, a
// transfer), and whether it submits commands: a host whose GPU one thread has makes the first there
// (host/common/gpu_home.h).
int kernel_gpu_ioctl_answers(uint32_t request);
int kernel_gpu_ioctl_submits(uint32_t request);
int64_t kernel_gpu_ioctl(const GuestFdResource *file, const GuestMemory *memory, GuestFdTable *table,
                         uint32_t request, uint64_t address);

#endif
