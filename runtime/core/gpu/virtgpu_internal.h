#ifndef ELF_RUNTIME_CORE_GPU_VIRTGPU_INTERNAL_H
#define ELF_RUNTIME_CORE_GPU_VIRTGPU_INTERNAL_H

// The virtio-gpu device's own: what virtgpu.c (the ioctls) and virtgpu_snapshot.c share. All of it is
// under KernelGpu.lock.

#include "virgl_caps.h"
#include "virgl_ledger.h"
#include "virtgpu.h"

#include "core/event/waiter.h"
#include "core/host_gpu.h"
#include "core/host_sync.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    VIRTGPU_BLOB_GUEST = 1, VIRTGPU_BLOB_HOST3D = 2, // VIRTGPU_BLOB_MEM_*
    VIRTGPU_BLOB_COMMANDS_MAX = 4096, // what makes one resource
    VIRTGPU_HANDLES_MAX = 1 << 16,
    VIRTGPU_RESOURCES_MAX = 1 << 20, // of an instance
};

// What makes a blob of the host's (HostGpu.blob_create): commands of `context`, which name it `id`.
typedef struct {
    void *commands;
    uint64_t id;
    uint32_t context, size;
} VirtgpuBlob;

typedef struct VirtgpuResource {
    uint32_t id, refs; // handles of every file, exported buffers, and what the contexts' ledgers name
    uint32_t let_go;   // of `refs`: what ledgers no longer name (KernelGpu.let_go)
    struct VirtgpuResource *next_let_go;
    uint32_t serial;   // tells it from another that had its id before; 0 of one a snapshot had
    uint32_t last_view[VIRGL_VIEW_WORDS]; // of a texture: the last sampler view set of it (virgl_ledger.h), or 0
    uint32_t viewer;   // the context that set it
    int on_host;       // the host has it: not yet, of one whose mapping a restore came to first
    uint32_t blob_mem; // of a blob: VIRTGPU_BLOB_*
    VirtgpuBlob blob;  // of a blob of the host's: what made it
    HostGpuResource info;
    uint64_t size; // of the backing
    int64_t handle;
    unsigned char *view;
    uint64_t busy; // the fence of the last submission that named it
} VirtgpuResource;

struct KernelGpu {
    HostGpu host;
    uint32_t *limits; // what virgl drivers are not told more than (virgl_caps.h), or NULL
    size_t limit_words;
    KernelMutex lock;
    KernelWaiterQueue fence_waiters;
    _Atomic int unplugged;
    uint64_t generation;
    VirtgpuResource **resources; // by id - 1
    uint32_t resource_count;
    uint32_t next_context, next_serial;
    uint64_t next_fence;
    VirglBudget ledgers;
    VirtgpuResource *let_go; // until the commands that let go of them are with the host
    struct VirtgpuFile *files; // the open ones
    struct VirtgpuRestore *restore; // while a snapshot is (virtgpu_snapshot.c)
};

// An open file of the render node: a DRM file (or a retired handle with gpu == NULL after restore).
typedef struct VirtgpuFile {
    KernelGpu *gpu;
    uint64_t generation;
    struct VirtgpuFile *next; // of the device's
    unsigned flags;
    uint32_t context; // 0 until it renders or VIRTGPU_CONTEXT_INIT
    uint32_t capset;  // 0 for legacy implicit context, or VIRTGPU_CONTEXT_INIT capset id
    uint32_t *handles; // resource ids, by handle - 1; 0 is free
    uint32_t handle_count;
    uint32_t *held; // how many handles it has of each resource, by id - 1
    uint32_t held_count;
    VirglLedger *ledger; // of a virgl context: what it is by now; NULL when there was no memory for one
    uint32_t restored_context; // the context it had in the snapshot that is being restored, not made yet
    int failed;          // its context was past use when the snapshot it comes from was taken
    void *cmd_buf;     // reusable scratch buffer for EXECBUFFER (avoids per-submit malloc/free)
    size_t cmd_cap;
} VirtgpuFile;

// A buffer a PRIME export made: holds its resource.
typedef struct {
    KernelGpu *gpu;
    uint64_t generation;
    uint32_t resource;
} VirtgpuBuffer;

static inline int virtgpu_online(const KernelGpu *gpu, uint64_t generation) {
    return gpu && !atomic_load_explicit(&gpu->unplugged, memory_order_acquire) && generation == gpu->generation;
}

int virtgpu_capset_is_virgl(uint32_t capset);

// `size` bytes of capability set `id`, as programs are told it.
int virtgpu_caps(const KernelGpu *gpu, uint32_t id, uint32_t version, void *caps, uint32_t size);
// Holds what virgl drivers are told from now on to `words` of limits (copied).
int virtgpu_limit(KernelGpu *gpu, const uint32_t *limits, size_t words);

VirtgpuResource *virtgpu_resource(const KernelGpu *gpu, uint32_t id);
void virtgpu_resource_put(KernelGpu *gpu, VirtgpuResource *resource);
// Has the host let go of a resource that no table has, and frees it once it has.
void virtgpu_resource_retire(KernelGpu *gpu, VirtgpuResource *resource);
// Resource `id` of a snapshot, whose backing holds `size` bytes at least. A mapping of it may be restored
// before what says what it is: it is a backing only until then.
int virtgpu_resource_restored(KernelGpu *gpu, uint32_t id, uint64_t size, VirtgpuResource **out);

// A file of the device's with nothing in it, in the device's list; and one out of it, with all it had.
VirtgpuFile *virtgpu_file_new(KernelGpu *gpu, unsigned flags);
void virtgpu_file_free(VirtgpuFile *file);
int virtgpu_file_holds(const VirtgpuFile *file, uint32_t resource);
// Puts `resource` at `handle`, which is free, and takes over the caller's reference of it.
int virtgpu_handle_set(VirtgpuFile *file, uint32_t handle, VirtgpuResource *resource);
VirglLedger *virtgpu_ledger_new(VirtgpuFile *file);
// The host has the commands that let go of what the ledgers no longer name.
void virtgpu_ledgers_settle(KernelGpu *gpu);

// ---- virtgpu_snapshot.c --------------------------------------------------------------------------------

// Whether a snapshot holds the device's whole state, in sections of its own (kernel_virtgpu_snapshot_save).
int virtgpu_saved_whole(const KernelGpu *gpu);
// Why such a snapshot cannot hold `file`, or NULL.
const char *virtgpu_file_unsaved(const VirtgpuFile *file);
void virtgpu_restore_free(KernelGpu *gpu);
// While a snapshot is restored: lets `file`'s context name a resource that the guest has no handle of
// any more. Whether there is one.
int virtgpu_lend(VirtgpuFile *file, uint32_t resource);

#endif
