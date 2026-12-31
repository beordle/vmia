#ifndef VMIA_TESTS_FUZZ_RESTORE_WORLD_H
#define VMIA_TESTS_FUZZ_RESTORE_WORLD_H

// A guest process for a snapshot to be restored into, or taken of, as a worker has one, with no
// host underneath (tests/fuzz/fuzz_snapshot_restore.c, tests/fuzz/make_snapshots.c): an instance
// of its own (core/instance/instance.h, on fresh zeroed memory, as a host gives a new
// instance's), an x86-64 process of it, a descriptor table with a tmpfs named "root" mounted at "/",
// and a guest memory whose window is WORLD_LOW..WORLD_HIGH and whose bytes lie in one buffer of
// exactly that size (GuestMemory.fixed_backing): what core writes outside the window, which no
// mapping it was given covers, lands outside the buffer, for AddressSanitizer to see.
//
// The host's side (MmHost) records nothing and maps nothing: the region list is core's, and the
// bytes are always there. A restored thread is a KernelTask of the world's, which the world frees.

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "abi/isa_policy.h"
#include "core/event/kernel_lock.h"
#include "core/fd/files.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/instance/object.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/snapshot.h"
#include "core/task/signal.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    WORLD_PID = 100,
    WORLD_THREADS = 8,
};
#define WORLD_LOW UINT64_C(0x10000000)
#define WORLD_HIGH UINT64_C(0x10400000) // 4 MiB of guest addresses

static inline int world_wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    (void)process, (void)seen, (void)timeout_ns;
    return 0;
}
static inline void world_signal_posted(KernelProcess *process) { (void)process; }
static inline void world_interrupt(KernelTask *task) { (void)task; }
static inline void world_default_action(int signal) { (void)signal; }
static const HostThread world_host_thread = {.wait_signal = world_wait_signal, .signal_posted = world_signal_posted,
                                             .interrupt = world_interrupt};
static const HostProc world_host_proc = {.default_action = world_default_action};
static const Host world_host = {.thread = &world_host_thread, .proc = &world_host_proc};

// A translator that emulates nothing: the guest's model is what the host must have.
static const GuestIsaTranslator world_translator = {.machine = GUEST_X86_64};

// The guest's memory: core keeps the regions, the bytes are the buffer's, always there.
static inline int world_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                     const MmSource *source, uint64_t offset) {
    (void)space, (void)access, (void)flags, (void)source, (void)offset;
    if (start < WORLD_LOW || start > WORLD_HIGH || size > WORLD_HIGH - start) return -LINUX_ENOMEM;
    return 0;
}
static inline int world_change(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    if (start < WORLD_LOW || start > WORLD_HIGH || size > WORLD_HIGH - start) return -LINUX_EINVAL;
    return 0;
}
static inline int world_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)access;
    return world_change(space, start, size);
}
static inline int world_advise(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    (void)advice;
    return world_change(space, start, size);
}
static inline int world_move(const MmSpace *space, uint64_t old, uint64_t old_size, uint64_t to, uint64_t new_size,
                      unsigned flags) {
    (void)old, (void)old_size, (void)flags;
    return world_change(space, to, new_size);
}
static inline int world_sync(const MmSpace *space, uint64_t start, uint64_t size, uint64_t flags) {
    (void)flags;
    return world_change(space, start, size);
}
static const MmHost world_mm_host = {.map = world_map, .unmap = world_change, .protect = world_protect,
                                     .advise = world_advise, .move = world_move, .sync = world_sync};

typedef struct {
    KernelInstanceShared *shared; // fresh zeroed memory, as a host gives a new instance's
    KernelLocalInstance *local;
    KernelProcess process;
    KernelTask task; // the restoring thread: kernel_current
    GuestFdTable table;
    KernelFiles files;
    KernelTmpFs root;
    int root_ready;
    GuestMemory memory;
    MmSpace space;
    unsigned char *bytes; // WORLD_HIGH - WORLD_LOW of them: the guest's memory
    KernelTask *threads[WORLD_THREADS];
    unsigned char *regs[WORLD_THREADS];
    size_t regs_size[WORLD_THREADS];
    size_t thread_count;
    GuestCpuModel cpu;
} World;


// KernelSnapshotRestore.thread: a task of the process, which the world keeps (and frees).
static inline int world_thread(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record, KernelTask **task) {
    World *world = restore->host;
    if (world->thread_count == WORLD_THREADS) return -LINUX_EAGAIN;
    KernelTask *made = calloc(1, sizeof(*made));
    unsigned char *regs = malloc(record->regs_size ? record->regs_size : 1);
    if (!made || !regs) {
        free(made);
        free(regs);
        return -LINUX_ENOMEM;
    }
    // The registers as the worker's engine takes them: decoded, into a context of the machine's.
    memcpy(regs, record->regs, record->regs_size);
    *made = (KernelTask){.process = &world->process, .tid = (int32_t)record->tid};
    world->regs[world->thread_count] = regs;
    world->regs_size[world->thread_count] = record->regs_size;
    world->threads[world->thread_count++] = made;
    *task = made;
    return 0;
}

static inline int world_start(World *world) {
    memset(world, 0, sizeof(*world));
    void *shared = mmap(NULL, sizeof(KernelInstanceShared), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return -1;
    world->shared = shared;
    world->local = kernel_local_instance_alloc();
    if (!world->local) return -1;
    if (kernel_local_instance_init(world->local, world->shared, 1, NULL, NULL, NULL)) {
        kernel_local_instance_free(world->local);
        world->local = NULL;
        return -1;
    }
    // The instance's first process, as a worker's starts: in its process table.
    if (kernel_ptable_add_process(&world->local->processes, WORLD_PID, 0, 17, 1, 1, "world") != WORLD_PID) return -1;
    world->local->processes.self = WORLD_PID;
    world->process = (KernelProcess){.pid = WORLD_PID, .instance = &world->local->instance, .machine = GUEST_X86_64,
                                     .abi = &guest_abi_x86_64, .host = &world_host};
    kernel_locks_init(&world->process.locks);
    world->task = (KernelTask){.process = &world->process, .tid = WORLD_PID};
    kernel_current = &world->task;
    guest_fd_table_init(&world->table);
    if (kernel_files_init(&world->files, &world->table, GUEST_X86_64, NULL)) return -1;
    world->process.files = &world->files;
    if (kernel_tmpfs_attach(&world->root, &world->local->instance, "root")) return -1;
    world->root_ready = 1;
    if (!kernel_files_mount(&world->files, "/", &kernel_tmpfs_ops, &world->root, (KernelFsNode){0}, 0)) return -1;
    world->bytes = calloc(1, (size_t)(WORLD_HIGH - WORLD_LOW));
    if (!world->bytes) return -1;
    world->memory = (GuestMemory){.page_size = 4096, .fixed_start = WORLD_LOW, .fixed_end = WORLD_HIGH,
                                  .fixed_backing = world->bytes, .objects = world->local->instance.objects};
    world->space = (MmSpace){.memory = &world->memory, .low = WORLD_LOW, .high = WORLD_HIGH, .host = &world_mm_host};
    world->process.memory = &world->memory;
    if (guest_cpu_model_init(&world->cpu, GUEST_X86_64, (GuestCpuBaseline)guest_cpu_baseline_parse(GUEST_X86_64, "x86-64-v2"),
                             NULL, NULL))
        return -1;
    return 0;
}

static inline void world_restore_init(World *world, KernelSnapshotRestore *restore) {
    *restore = (KernelSnapshotRestore){.process = &world->process, .files = &world->files, .memory = &world->space,
                                       .thread = world_thread, .host = world,
                                       .translator = &world_translator};
}

// What a lazy restore leaves for later (core/snapshot/lazy.h): nothing is armed, no access faults, and what
// is brought is written into the world's bytes, as far as it lies in them.
static inline int world_arm(void *host, uint64_t start, size_t length, int shared) {
    (void)shared;
    return world_change(&((World *)host)->space, start, length);
}
static inline int world_fill(void *host, uint64_t start, size_t length, const void *data, unsigned perms, int shared) {
    World *world = host;
    (void)perms, (void)shared;
    int error = world_change(&world->space, start, length);
    if (!error) memcpy(world->bytes + (start - WORLD_LOW), data, length);
    return error;
}
static const SnapshotLazyOps world_lazy_ops = {.arm = world_arm, .fill = world_fill, .lazy_images = 1};

static inline void world_lazy_init(World *world, SnapshotLazy *lazy, KernelSnapshotRestore *restore) {
    snapshot_lazy_init(lazy, &world->memory, NULL, &world_lazy_ops, world, 0);
    restore->lazy = lazy;
}

// Brings all that is left, if `drain`, and ends the pager. The source is needed until here.
static inline int world_lazy_end(World *world, SnapshotLazy *lazy, int drain) {
    int error = drain ? snapshot_lazy_drain(lazy) : 0;
    world->memory.lazy = NULL;
    snapshot_lazy_destroy(lazy);
    return error;
}

static inline void world_end(World *world) {
    for (size_t i = 0; i < world->thread_count; ++i) {
        kernel_signal_queue_clear(&world->threads[i]->pending);
        free(world->threads[i]);
        free(world->regs[i]);
    }
    kernel_signal_queue_clear(&world->process.shared_pending);
    guest_fd_table_close_all(&world->table);
    kernel_files_release(&world->files);
    if (world->root_ready) (void)kernel_tmpfs_destroy(&world->root);
    // The instance's list of who maps its objects, as a host's teardown of a process empties it.
    kernel_objects_forget(&world->memory);
    mm_regions_release(&world->memory);
    guest_regions_dispose(&world->memory);
    free(world->bytes);
    if (world->local) {
        kernel_local_instance_destroy(world->local);
        kernel_local_instance_free(world->local);
    }
    if (world->shared) munmap(world->shared, sizeof(KernelInstanceShared));
    kernel_current = NULL;
}

#endif
