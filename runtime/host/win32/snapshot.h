#ifndef ELF_RUNTIME_WINDOWS_SNAPSHOT_H
#define ELF_RUNTIME_WINDOWS_SNAPSHOT_H

// Snapshots on Windows (core/snapshot/snapshot.h, refactor/11-snapshot.md): what both Windows workers, the
// x64 shadow worker (host/win32/shadow_x86_64.c) and the ARM64 worker (host/win32/shadow_aarch64.c), do alike.
// Taking one goes through the control channel (host/win32/control.h): the channel's thread freezes
// the process (kernel_snapshot_take) and the snapshot goes back to the client through the pipe.
// Restoring one reads the snapshot the launcher opened (`--restore FILE`) into the worker's empty
// process. Only the threads are the worker's: each makes its own thread objects
// (KernelSnapshotRestore.thread, kernel_snapshot_threads_add), gives them the registers through
// its engine and starts them, and parks them where they reach the kernel (kernel_signal_park).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "control.h"
#include "image.h"
#include "host_file.h"
#include "../../abi/isa_policy.h"
#include "core/task/program.h"
#include "core/snapshot/device.h"
#include "core/snapshot/snapshot.h"
#include "core/instance/instance.h"

struct KernelProcFs;
struct WindowsSnapshotProcess;

enum { WIN_CHECKPOINT_IDLE, WIN_CHECKPOINT_FREEZE, WIN_CHECKPOINT_CAPTURE,
       WIN_CHECKPOINT_ABORT, WIN_CHECKPOINT_EXIT, WIN_CHECKPOINT_RESTORE, WIN_CHECKPOINT_RUN, WIN_CHECKPOINT_LOCAL };
enum { WIN_MEMBER_WAIT, WIN_MEMBER_FREEZING, WIN_MEMBER_FROZEN, WIN_MEMBER_CAPTURED, WIN_MEMBER_DONE };

typedef struct {
    uint32_t pid, host;
    volatile LONG state;
    int error;
    char message[160]; // with an error: why, for the client that asked for the snapshot
    uint64_t size;
    int64_t lease;
} WindowsCheckpointMember;

typedef struct {
    int64_t lease[2];
    uint64_t restored_key;
} WindowsCheckpointPipe;

// This staging area belongs to the Windows broker and its workers. It is
// never serialized. References in the file index the session catalog.
typedef struct WindowsCheckpoint {
    volatile LONG phase, enabled, capture_index;
    LONG same_cpu; // the capture under way may be one that only resumes on a CPU like this one
    LONG capture_generation;
    unsigned count;
    WindowsCheckpointMember member[SNAPSHOT_SESSION_LIMIT];
    WindowsFileRecord descriptions[SNAPSHOT_SESSION_OBJECT_LIMIT];
    WindowsCheckpointPipe pipes[SNAPSHOT_SESSION_OBJECT_LIMIT];
} WindowsCheckpoint;

typedef struct {
    KernelInstanceShared kernel;
    WindowsCheckpoint checkpoint;
} WindowsSharedInstance;

extern WindowsCheckpoint *windows_checkpoint;

WindowsSharedInstance *windows_snapshot_map_instance(HANDLE section);
int windows_snapshot_open_file(HANDLE file, const void **data, size_t *size);
int windows_snapshot_join(HANDLE section, const struct WindowsSnapshotProcess *process, int enable);
int windows_snapshot_wait_release(void);
int windows_snapshot_ready(unsigned member);
int windows_snapshot_session_pipe(KernelSnapshotRestore *restore, const KernelSnapshotHostPipe *record,
                                  GuestFdResource *out);

// The worker's process, as its snapshots see it.
typedef struct WindowsSnapshotProcess {
    KernelProcess *process;
    KernelFiles *files;
    WindowsImage *image;       // its memory, allocations and heap
    struct KernelProcFs *proc; // what /proc/self shows
    KernelProgram *program;    // the program that runs, which a restore makes from the snapshot
    GuestCpuModel *cpu;        // what the guest is shown; a restore sets it to the snapshot's
    const GuestIsaPolicy *isa; // the instruction set the engine holds the guest to
    // KernelSnapshotSave.thread_state: the thread bases and clear_child_tid of a thread of the process.
    void (*thread_state)(void *host, KernelTask *task, KernelSnapshotThread *thread);
    // Optional: why no snapshot can be taken now (a host process that runs other guest processes
    // beside this one, refactor/22-single-process.md, section 15), or NULL.
    const char *(*busy)(void);
    // Optional: save/restore virtual devices (SNAPSHOT_DEVICE).
    int (*extra_save)(void *host, SnapshotWriter *out);
    int (*restore_devices)(const KernelSnapshotDeviceInbox *inbox, KernelSnapshotRestore *restore);
} WindowsSnapshotProcess;

// Answers the commands the launcher hands this worker from the control channel of an instance
// that has a name (host/win32/control.h), on `take` (INVALID_HANDLE_VALUE: none), for `process`,
// which must stay: snapshots, the instance's devices (camera-attach, camera-detach, audio-attach,
// audio-detach, audio-select output|input ID), and with `spawn` (NULL: none) vmia exec
// (windows_control_exec). 0, or -1 when its thread cannot start.
int windows_snapshot_control(HANDLE take, const WindowsSnapshotProcess *process, WindowsControlSpawn spawn);

// Restores member `index` of the snapshot in `file` (which this closes; 0 for a snapshot of one
// process) into the empty process: set up as for a new program, with its mounts, signals and its
// process table, but no thread and no descriptor. `thread` makes each thread
// (KernelSnapshotRestore.thread) and adds it to `threads`, which must then hold one at least;
// `translator` is the engine's (abi/isa_policy.h), and *isa the instruction set to hold the guest
// to, as it was held. NULL, or what failed (in `message` when it is the snapshot's).
// The guest machine of member `index` of the snapshot `file` (the only one of a snapshot of one
// process), from its header, without restoring anything: what picks the worker's engine. The file
// stays open. 0, or a negative errno.
int windows_snapshot_machine(HANDLE file, const char *restore_url, unsigned index, GuestMachine *machine);
const char *windows_snapshot_restore_member(HANDLE file, const char *restore_url, int restore_lazy,
                                     unsigned index, const WindowsSnapshotProcess *process,
                                     const char *remap, const GuestIsaTranslator *translator,
                                     int (*thread)(KernelSnapshotRestore *, const KernelSnapshotThreadRecord *, KernelTask **),
                                     const KernelSnapshotRestoredThreads *threads, GuestIsaPolicy *isa,
                                     char *message, size_t capacity);

#endif
