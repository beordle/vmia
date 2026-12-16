#ifndef ELF_RUNTIME_CORE_SNAPSHOT_SESSION_COORD_H
#define ELF_RUNTIME_CORE_SNAPSHOT_SESSION_COORD_H

// Multi-host-process snapshot session coordinator in KernelInstanceShared (pointer-free).
// Shared by all multi-host-process hosts (Darwin, Linux, Win64) to coordinate freeze, member
// capture, commit/abort, and multi-worker restore barriers without host-specific checkpoint IPC.

#include "core/event/wake.h"
#include "core/instance/object.h"

#include <stdatomic.h>
#include <stdint.h>

enum {
    SNAPSHOT_SESSION_LIMIT = 256,
    SNAPSHOT_SESSION_OBJECT_LIMIT = 8192,
    SNAPSHOT_DARWIN_BACKINGS_MAX = 2048,
};

enum {
    SNAPSHOT_COORD_IDLE = 0,
    SNAPSHOT_COORD_FREEZING = 1,  // leader asked peers to freeze guest threads
    SNAPSHOT_COORD_CAPTURING = 2, // all peers frozen; peers capture & hold their image fd
    SNAPSHOT_COORD_COMMIT = 3,    // snapshot published; peers exit(0)
    SNAPSHOT_COORD_ABORT = 4,     // snapshot aborted or non-exit; peers resume
};

enum {
    SNAPSHOT_MEMBER_IDLE = 0,
    SNAPSHOT_MEMBER_FROZEN = 1,
    SNAPSHOT_MEMBER_CAPTURED = 2,
    SNAPSHOT_MEMBER_FAILED = 3,
    SNAPSHOT_MEMBER_DONE = 4,
    // The peer took part and is stopping its threads (kernel_snapshot_freeze): a freeze that times
    // out with a peer here was answered, one with a peer IDLE never reached it.
    SNAPSHOT_MEMBER_FREEZING = 5,
    // The leader found the member ending (kernel_ptable_ending) before it froze: it takes no part,
    // and the leader waits for it to become a zombie (or a freed record), kept in the process table,
    // and then counts it DONE (refactor/11-snapshot.md, "成员是冻结之后的进程").
    SNAPSHOT_MEMBER_ENDING = 6,
};

enum {
    SNAPSHOT_SHARED_NONE = 0,
    SNAPSHOT_SHARED_HANDLE = 1, // broker hold_handle id (host files/streams)
    SNAPSHOT_SHARED_PIPE = 2,   // KernelObjectId in Instance.fifos
    SNAPSHOT_SHARED_PTY = 3,    // KernelObjectId in Instance.ptys
};

typedef struct {
    int32_t pid;
    uint32_t role; // SnapshotMemberRole
    _Atomic uint32_t status;
    int64_t image_handle_id; // broker hold_handle id of peer's captured image file
    uint64_t image_size;
    int32_t error;
    char message[128];
} KernelSnapshotCoordMember;

typedef struct {
    uint8_t kind; // SNAPSHOT_SHARED_*
    uint8_t reserved[3];
    uint32_t flags; // KOPEN_* open flags
    int64_t handle_id;
    KernelObjectId object_id;
} KernelSnapshotSharedEntry;

typedef struct {
    uint32_t old_index;
    uint32_t old_generation;
    uint32_t kind; // KERNEL_OBJECT_DARWIN_MEMORY or KERNEL_OBJECT_DARWIN_SURFACE
    uint32_t reserved;
    uint64_t size;
    int64_t handle_id;     // broker hold_handle id of the restored backing
    KernelObjectId new_id; // restored KernelObjectId in Instance.objects
} KernelSnapshotDarwinBacking;

typedef struct {
    _Atomic uint32_t epoch;       // incremented per checkpoint round
    _Atomic uint32_t state;       // SNAPSHOT_COORD_*
    _Atomic uint32_t capture_active; // concurrency limiter during SNAPSHOT_COORD_CAPTURING
    uint32_t same_cpu;
    uint32_t member_count;
    KernelWakePoint wake;         // rung on every state/member/barrier transition
    KernelSnapshotCoordMember members[SNAPSHOT_SESSION_LIMIT];
    // Multi-worker restore coordination:
    _Atomic uint32_t restore_leader_ready; // 1 once leader finished PROCESS_TABLE + TMPFS + shared_files; 2 = failed
    _Atomic uint32_t restore_arrived;      // count of workers at the start barrier
    _Atomic uint32_t restore_go;           // 1 = all workers resume guest code; 2 = abort
    // One freshly allocated object per core file description. Peers may arrive concurrently
    // even when the leader has no descriptor for this object. Zero until first publication.
    _Atomic uint64_t core_descriptions[SNAPSHOT_SESSION_OBJECT_LIMIT + 1];
    KernelSnapshotSharedEntry shared_files[SNAPSHOT_SESSION_OBJECT_LIMIT + 1];
    uint32_t darwin_backing_count;
    KernelSnapshotDarwinBacking darwin_backings[SNAPSHOT_DARWIN_BACKINGS_MAX];
} KernelSnapshotCoord;

// Shared multi-worker restore barrier helpers (used by Darwin AArch64/x86-64 and Linux x86-64).
static inline const KernelSnapshotDarwinBacking *snapshot_coord_find_darwin_backing(
    const KernelSnapshotCoord *coord, uint32_t old_index, uint32_t old_generation) {
    if (!coord || !old_index) return NULL;
    uint32_t count = coord->darwin_backing_count;
    if (count > SNAPSHOT_DARWIN_BACKINGS_MAX) count = SNAPSHOT_DARWIN_BACKINGS_MAX;
    for (uint32_t i = 0; i < count; ++i) {
        if (coord->darwin_backings[i].old_index == old_index &&
            coord->darwin_backings[i].old_generation == old_generation)
            return &coord->darwin_backings[i];
    }
    return NULL;
}

static inline int snapshot_coord_restore_wait_leader(KernelSnapshotCoord *coord, unsigned timeout_ms,
                                                     void (*sleep_1ms)(void)) {
    uint32_t lr = atomic_load_explicit(&coord->restore_leader_ready, memory_order_acquire);
    unsigned waited_ms = 0;
    while (lr == 0 && waited_ms < timeout_ms) {
        sleep_1ms();
        ++waited_ms;
        lr = atomic_load_explicit(&coord->restore_leader_ready, memory_order_acquire);
    }
    return lr == 1 ? 0 : -1;
}

static inline void snapshot_coord_restore_signal_fail(KernelSnapshotCoord *coord, unsigned member_idx) {
    if (member_idx == 0) atomic_store_explicit(&coord->restore_leader_ready, 2, memory_order_release);
    else atomic_store_explicit(&coord->restore_go, 2, memory_order_release);
}

static inline int snapshot_coord_restore_leader_wait(KernelSnapshotCoord *coord, unsigned member_count,
                                                     unsigned timeout_ms, void (*sleep_1ms)(void)) {
    atomic_store_explicit(&coord->restore_leader_ready, 1, memory_order_release);
    atomic_fetch_add_explicit(&coord->restore_arrived, 1, memory_order_acq_rel);
    unsigned waited_ms = 0;
    while (atomic_load_explicit(&coord->restore_arrived, memory_order_acquire) < member_count &&
           atomic_load_explicit(&coord->restore_go, memory_order_acquire) != 2 &&
           waited_ms < timeout_ms) {
        sleep_1ms();
        ++waited_ms;
    }
    if (atomic_load_explicit(&coord->restore_arrived, memory_order_acquire) < member_count ||
        atomic_load_explicit(&coord->restore_go, memory_order_acquire) == 2) {
        atomic_store_explicit(&coord->restore_go, 2, memory_order_release);
        return -1;
    }
    return 0;
}

static inline void snapshot_coord_restore_leader_go(KernelSnapshotCoord *coord) {
    atomic_store_explicit(&coord->restore_go, 1, memory_order_release);
}

static inline int snapshot_coord_restore_peer_wait(KernelSnapshotCoord *coord, unsigned timeout_ms,
                                                   void (*sleep_1ms)(void)) {
    atomic_fetch_add_explicit(&coord->restore_arrived, 1, memory_order_acq_rel);
    uint32_t go = atomic_load_explicit(&coord->restore_go, memory_order_acquire);
    unsigned waited_ms = 0;
    while (go == 0 && waited_ms < timeout_ms) {
        sleep_1ms();
        ++waited_ms;
        go = atomic_load_explicit(&coord->restore_go, memory_order_acquire);
    }
    return go == 1 ? 0 : -1;
}

#endif
