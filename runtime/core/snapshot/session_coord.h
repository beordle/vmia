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
    SNAPSHOT_SESSION_LIMIT = 16,
    SNAPSHOT_SESSION_OBJECT_LIMIT = 512,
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
    _Atomic uint32_t epoch;       // incremented per checkpoint round
    _Atomic uint32_t state;       // SNAPSHOT_COORD_*
    uint32_t same_cpu;
    uint32_t member_count;
    KernelWakePoint wake;         // rung on every state/member/barrier transition
    KernelSnapshotCoordMember members[SNAPSHOT_SESSION_LIMIT];
    // Multi-worker restore coordination:
    _Atomic uint32_t restore_leader_ready; // 1 once leader finished PROCESS_TABLE + TMPFS + shared_files; 2 = failed
    _Atomic uint32_t restore_arrived;      // count of workers at the start barrier
    _Atomic uint32_t restore_go;           // 1 = all workers resume guest code; 2 = abort
    KernelSnapshotSharedEntry shared_files[SNAPSHOT_SESSION_OBJECT_LIMIT + 1];
} KernelSnapshotCoord;

#endif
