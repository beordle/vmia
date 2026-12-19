#ifndef VMIA_DARWIN_SNAPSHOT_GATE_H
#define VMIA_DARWIN_SNAPSHOT_GATE_H

// Snapshots of a macOS worker's process (core/snapshot/snapshot.h), whichever engine runs it: the
// first process of an instance with a name has the gate and the stream (process.h,
// WORKER_CHECKPOINT_CONTROL_FD and WORKER_CHECKPOINT_FD), and a thread of its own answers the gate.
// On CHECKPOINT_SAVE (or CHECKPOINT_SAVE_SAME_CPU) it freezes the process (kernel_snapshot_take: each
// thread parks where it reaches the kernel, kernel_signal_park), sends the image through the stream
// (checkpoint_channel.h), says CHECKPOINT_READY once vmia has it, and on CHECKPOINT_COMMIT ends the
// process with status 0, on CHECKPOINT_ABORT lets it go on. A snapshot it cannot take ends the
// stream with CHECKPOINT_STREAM_CANCEL and why, and the process goes on (host/darwin/launch.c).
//
// The engine says what it keeps of the process: its memory, its CPU, its threads' TLS.

#include "core/mm/mm.h"
#include "core/snapshot/snapshot.h"
#include "core/task/inprocess.h"

typedef struct {
    // Fills in what the engine keeps of the process into `save` (darwin_guest.c filled in the
    // rest): its memory in *memory, which `save` then names, its CPU and instruction set, and
    // thread_state. NULL, or why the process cannot be snapshotted now (the client is told).
    const char *(*prepare)(KernelSnapshotSave *save, MmSpace *memory);
    // Optional: when the worker hosts multiple guest processes in-process (--debug window),
    // prepare a specific in-process guest for SNAPSHOT_SESSION capture.
    KernelInprocess *inprocess;
    const char *(*prepare_process)(KernelProcess *process, KernelSnapshotSave *save, MmSpace *memory);
    // Optional: quiesce/resume host async relay callbacks (Mach poll/ingest, memory pressure)
    // before freezing / after resuming so no relay mutates memory->regions or spawns workqueue
    // threads while the process is frozen for snapshot capture.
    void (*quiesce_relays)(int enable);
    int diagnostic_fd; // where the gate says what only the worker can tell
} DarwinSnapshotEngine;

// Registers optional live VMIAWASM snapshot hooks for native Wasm32 guests running inside a Darwin worker.
typedef struct {
    int (*is_active)(void);
    int (*take)(int (*emit)(void *context, const void *data, size_t size), void *context, char *message, size_t capacity);
    void (*resume)(int end);
} DarwinWasm32SnapshotHooks;

void darwin_snapshot_gate_set_wasm32_hooks(const DarwinWasm32SnapshotHooks *hooks);

// Starts the thread that answers the gate, which the worker says it has (process.h: only a macOS
// worker's descriptors are laid out so). Once, as the process's guest code is about to run (its
// start, or its restore). 0, or -1.
int darwin_snapshot_gate_start(const DarwinSnapshotEngine *engine);
// Starts the peer checkpoint watcher thread for a forked or restored peer worker process so it
// participates in multi-process SNAPSHOT_SESSION freezes coordinated via KernelSnapshotCoord.
int darwin_snapshot_gate_start_peer(const DarwinSnapshotEngine *engine);
// A host fork's child: closes its copies of the leader's gate and stream fds, keeping gate_engine
// so darwin_snapshot_gate_start_peer() can re-arm peer checkpointing once the child is ready.
void darwin_snapshot_gate_forked(void);
// Captures a snapshot of the running in-process instance directly into `path` (used by iOS where
// there is no supervisor control socket). Returns 0 or a positive host errno, with reason in
// `message` on failure.
int darwin_snapshot_capture_file(const DarwinSnapshotEngine *engine, const char *path, int same_cpu, char *message,
                                 size_t capacity);

#endif
