#pragma once

#include <stddef.h>
#include <stdio.h>
#include <stdint.h>

#include "core/instance/instance.h"
#include "core/snapshot/session_coord.h"
#include "core/snapshot/snapshot.h"
#include "core/util/debug_options.h"

// Shared POSIX multi-host-process session snapshot coordination (leader and peer).
// Used by both host/darwin/snapshot_gate.c and worker/linux_x86_64.c to drive
// Instance.snapshot_coord (KernelSnapshotCoord) without duplicating the protocol.

// The switches of the session snapshot (core/util/debug_options.h), which the workers that take
// one list.
extern const DebugOptionInfo snapshot_session_debug_options[];

// `--debug snapshot-hold`, for tests: says "snapshot-hold: waiting" on stderr and waits (10 seconds
// at most) until the instance has a live process besides `leader_pid`. The leader calls it as a
// snapshot begins, before it freezes its own process, so that a test can fork a process in that
// gap deterministically (tests/linux/run.sh, snapshot-fork-before-freeze).
void posix_snapshot_debug_hold(Instance *inst, int32_t leader_pid);

// `--debug snapshot-exit-hold`, for tests: a process that ends calls it once its first thread is
// gone (the process table has it ending, kernel_ptable_ending) and before its host process goes. It
// says "snapshot-exit-hold: waiting" on stderr and waits (10 seconds at most) until a snapshot under
// way lists it and the leader has decided about it, so that a test holds a member mid-exit while
// the snapshot is taken (tests/linux/run.sh, snapshot-member-exiting).
void posix_snapshot_debug_exit_hold(Instance *inst, int32_t pid);

// `--debug snapshot-hold-ends`, for tests: a worker's thread that takes in the ends of its children
// on its own (the Linux worker's reaper, host/linux/process_table.c) calls it before it does. While
// a snapshot of the instance is under way it waits, as macOS's relay does, which the freeze holds
// back in every member (quiesce_relays): a member that ends then becomes a zombie only through the
// snapshot's own collect (kernel_ptable_collect; tests/linux/run.sh, snapshot-member-exiting-held).
void posix_snapshot_debug_hold_ends(Instance *inst);

// Collects all live guest PIDs in `inst->processes`, placing `leader_pid` at index 0.
// Returns 0 on success, or -1 if the instance has more than SNAPSHOT_SESSION_LIMIT live processes.
int posix_snapshot_collect_live_pids(Instance *inst, int32_t leader_pid, uint32_t pids[SNAPSHOT_SESSION_LIMIT],
                                     unsigned *count_out);

// The leader's two steps, each 0 or a negative Linux errno with why in `err_msg`. The first returns once
// every guest thread of the instance is stopped, FREEZING to all peers FROZEN: what the members share but
// none of them saves is taken between the two. The second has each peer save itself, CAPTURING to all
// peers CAPTURED.
int posix_snapshot_leader_freeze(Instance *inst, int same_cpu, const uint32_t *pids, unsigned count, char *err_msg,
                                 size_t err_cap);
int posix_snapshot_leader_capture(Instance *inst, char *err_msg, size_t err_cap);

// Leader: fetches a captured peer's snapshot image from the broker into `out_buf`.
// Returns 0 on success, or a negative Linux errno on failure (with `err_msg` populated).
int posix_snapshot_leader_fetch_peer(Instance *inst, unsigned member_index, SnapshotBuffer *out_buf, char *err_msg,
                                     size_t err_cap);

// Leader: commits the session snapshot so frozen peers exit cleanly.
void posix_snapshot_leader_commit(Instance *inst);

// Leader: aborts an in-flight multi-process snapshot, waits for peers to resume, releases broker
// handles, and resets coordinator state to SNAPSHOT_COORD_IDLE.
void posix_snapshot_leader_abort(Instance *inst, unsigned count);

// Host-specific callbacks for a peer worker participating in a multi-process snapshot.
typedef struct PosixSnapshotPeerOps {
    // Called before freezing the peer's guest threads (optional; may be NULL).
    // Used to quiesce host async relays (e.g. Darwin Mach poll/workqueue spawners) before locks are held.
    void (*before_freeze)(void *opaque, KernelProcess *process);
    // Called after the peer's guest threads are frozen (optional; may be NULL).
    void (*after_freeze)(void *opaque, KernelProcess *process);
    // Called after the peer's guest threads are resumed on abort (optional; may be NULL).
    void (*after_resume)(void *opaque, KernelProcess *process);
    // Populates `save` and `memory` for `kernel_snapshot_capture` (required).
    // Returns NULL on success, or a human-readable refusal reason on failure.
    const char *(*prepare)(void *opaque, KernelSnapshotSave *save, MmSpace *memory);
    // Called when the leader commits the snapshot and the peer must terminate (optional; defaults to _exit(0)).
    void (*on_commit)(void *opaque);
} PosixSnapshotPeerOps;

// Peer watcher loop: waits on `process->instance->snapshot_coord` and participates in every
// leader-initiated multi-process snapshot epoch until the peer process exits.
void posix_snapshot_peer_serve(KernelProcess *process, const PosixSnapshotPeerOps *ops, void *opaque);

// Multi-process restore barrier run after `kernel_snapshot_restore_source()` for each member.
// On failure (`restore_error != 0`), signals failure to the session coordinator and returns `restore_error`.
// For the leader (`member_idx == 0`), waits for all peers, finalizes session tmpfs and shared handles,
// releases `restore`, invokes optional `on_leader_ready`, and releases peers via `leader_go`.
// For peers (`member_idx > 0`), records host PID in `inst->processes` and waits for `leader_go`.
int posix_snapshot_restore_member_barrier(Instance *inst, KernelSnapshotRestore *restore, unsigned member_idx,
                                          unsigned member_count, int restore_error,
                                          int (*on_leader_ready)(void *opaque, KernelSnapshotRestore *restore), void *opaque);

// Instance-wide snapshot freeze gate for fork/execve entry points on POSIX workers (Darwin & Linux).
// Prevents spawning new processes or starting execve while the instance is entering/in a
// multi-process snapshot freeze. Releases locks while waiting and returns -LINUX_ERESTARTNOINTR
// once this process enters freezing so the caller rewinds to the syscall instruction and parks
// cleanly at the safepoint.
int posix_snapshot_freeze_gate(KernelTask *task);
