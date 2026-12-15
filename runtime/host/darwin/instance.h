#ifndef ELF_RUNTIME_DARWIN_INSTANCE_H
#define ELF_RUNTIME_DARWIN_INSTANCE_H

// An instance on macOS (refactor/07-instance.md): a supervisor process that holds its service
// (instance_service.h: the guest's host directories, its sockets' names, its network) and starts
// its members, each a worker process (process.h). `vmia` (launch.c) starts the supervisor and
// asks it for members over its control socket, a datagram socket only this user can reach.

#include "rootfs.h"
#include "serial.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// What the supervisor holds besides the guest's directories.
typedef struct {
    int gui_host; // synchronous file requests on behalf of a host GUI
    int gpu_channel; // private supervisor to original launcher, zero if served locally
    const uint8_t *vp_key; // optional supervisor-only key for Darwin boot
    const char *record;
    unsigned record_full, record_tid;
    const char *egress; // the instance's egress setting (core/net/egress.h), for its dials; NULL: direct
    const HostSerialConfig *serial; // the host's serial ports it may give the guest; NULL: none
    const char *ir_jit_cache_path; // optional $VMIA_HOME/cache/ir-jit/<hex>.ijc file for first worker
} InstanceSettings;

// The supervisor: serves the instance at the control socket `control` until it is stopped.
// Returns the status to exit with.
int instance_serve(const char *worker, const RootfsConfig *rootfs, const InstanceSettings *settings,
                   const char *control);
// `vmia boot-darwin ROOTFS [--upper DIR]`: `upper` is NULL without --upper.
int instance_boot_darwin(const char *worker, const char *rootfs, const char *upper, const char *control);
int instance_boot_darwin_restore(const char *worker, const char *rootfs, const char *upper, const char *control,
                                 const char *restore_path, int restore_lazy, const InstanceSettings *settings);

// A member that restores a snapshot, or can be snapshotted (the first process of an instance with a
// name), or both.
struct WorkerCheckpointPublisher;
typedef struct {
    int restore; // the snapshot it continues, a file; -1: none
    int restore_remote; // non-zero when restoring from a remote URL (no local fd; PID comes from snapshot)
    // Its snapshots: the stream its images come through (checkpoint_channel.h), the gate (process.h,
    // CHECKPOINT_*), the worker's end and this process's, and what answers once an image is whole.
    // -1, -1, -1 and NULL: it takes none.
    int stream, worker_gate, launcher_gate;
    const struct WorkerCheckpointPublisher *publisher;
} InstanceCheckpoint;

// Starts a member of the instance at `control` with the start record `record` of `size` bytes
// (worker_start.h) and the standard streams `streams` (open descriptors), and waits for it to end:
// 0 with its wait status, as Linux's wait reports it, in *status; or 125 with why on stderr.
// `checkpoint` is NULL for a plain member. `ready`, unless -1, is a descriptor the member gets as
// WORKER_READY_FD (process.h), which its record must name (worker_start.h, `ready`).
int instance_member(const char *control, const char *record, size_t size, const int streams[3],
                    const InstanceCheckpoint *checkpoint, int ready, int32_t *status);

// Stops the instance: its members are killed. 0, or 125 with why on stderr.
int instance_stop(const char *control);
// Attaches the simulated camera to the instance (present) or takes it away.
int instance_camera(const char *control, int present);

// An instance of a single run's own: a supervisor over `rootfs` (instance_serve) in a child process,
// whose control socket is in a private directory, ready for its first member once this returns.
// 0, or a host errno.
typedef struct {
    pid_t supervisor;
    pthread_t gpu_thread;
    struct KernelRecording *history; // launcher mapping, valid through waitpid
    char directory[64];
    char control[96];
} PrivateInstance;
int instance_private_start(PrivateInstance *instance, const char *worker, const RootfsConfig *rootfs,
                           const InstanceSettings *settings);
// Stops it, once its members have ended, and removes its directory.
void instance_private_stop(PrivateInstance *instance);

#endif
