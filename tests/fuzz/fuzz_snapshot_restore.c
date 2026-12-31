// A snapshot restored (core/snapshot/snapshot.c, kernel_snapshot_restore and
// kernel_snapshot_restore_source): the header and every section a restore reads, into a process
// of a world that has no host underneath (restore_world.h), as a worker restores `vmia restore
// FILE` (the whole snapshot in memory) and `vmia restore --lazy https://...` (through a
// SnapshotSource, read by ranges, its memory left for later, then brought): the CPU model, the
// memory's regions, its pages (SNAPSHOT_PAGES, the pinned pack's) and the table of the others with the
// pool they are in (SNAPSHOT_COLD_PAGES, SNAPSHOT_POOL: raw, LZ4 and Zstandard groups), packed sections,
// the process and its process table, the mounts, the tmpfs files, the open files of every kind core
// makes again, the descriptors and their locks, the threads (signal state, seccomp filters, and
// the register record the engine decodes: GuestAbi.context_decode), System V IPC, the DNS map,
// the camera's slot, base references. What a host makes again of its
// own files (host kinds) is not here: such a record is refused as of a kind this world cannot make.
//
// The input is the snapshot file. The seeds are snapshots of this world itself, taken by core's
// writer (tests/fuzz/make_snapshots.c), so that a seed restores whole and its mutations reach every
// section. A write into guest memory outside what the snapshot mapped lands outside the world's
// buffer, which AddressSanitizer sees.

#include "fuzz.h"
#include "restore_world.h"

#include "abi/x86_64/context.h"
#include "core/snapshot/lazy.h"

typedef struct {
    const uint8_t *data;
    size_t size;
} Exact;

static int exact_read(void *context, uint64_t offset, size_t length, void *out) {
    const Exact *exact = context;
    if (offset > exact->size || length > exact->size - offset) return -LINUX_EINVAL;
    memcpy(out, exact->data + offset, length);
    return 0;
}

// What the engine does with a restored thread's record: decodes it into its registers.
static void decode_threads(const World *world) {
    static _Alignas(64) unsigned char xsave[4096];
    for (size_t i = 0; i < world->thread_count; ++i) {
        GuestContext context = {.xsave = xsave, .xsave_size = sizeof(xsave), .xsave_features = 7};
        (void)guest_abi_x86_64.context_decode(&context, world->regs[i], world->regs_size[i]);
    }
}

static void restore_once(const uint8_t *data, size_t size, int later) {
    World world;
    if (world_start(&world)) {
        world_end(&world);
        abort(); // the world itself must start
    }
    KernelSnapshotRestore restore;
    world_restore_init(&world, &restore);
    int error;
    if (later) {
        Exact exact = {data, size};
        SnapshotSource source = {.size = size, .read = exact_read, .context = &exact};
        SnapshotLazy lazy;
        world_lazy_init(&world, &lazy, &restore);
        restore.head_read_cap = 4096; // the smallest first read, so that later sections are read by ranges
        error = kernel_snapshot_restore_source(&restore, &source);
        FUZZ_ASSERT(world_lazy_end(&world, &lazy, !error) <= 0); // a damaged group is found only now
    } else {
        error = kernel_snapshot_restore(&restore, data, size);
    }
    FUZZ_ASSERT(error <= 0);
    FUZZ_ASSERT(memchr(restore.message, 0, sizeof(restore.message)));
    if (!error) decode_threads(&world);
    kernel_snapshot_restore_release(&restore);
    world_end(&world);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    // A copy of exactly the input's size, so that a read past it is the sanitizer's to see.
    uint8_t *copy = malloc(size ? size : 1);
    if (!copy) return 0;
    memcpy(copy, data, size);
    restore_once(copy, size, 0);
    restore_once(copy, size, 1);
    free(copy);
    return 0;
}
