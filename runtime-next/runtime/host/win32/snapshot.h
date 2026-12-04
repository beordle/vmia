#ifndef ELF_RUNTIME_WINDOWS_SNAPSHOT_H
#define ELF_RUNTIME_WINDOWS_SNAPSHOT_H

// Snapshots on Windows (core/snapshot/snapshot.h, refactor/11-snapshot.md): what both Windows workers, the
// x64 shadow worker (worker/win32_x86_64.c) and the ARM64 worker (worker/win32_aarch64.c), do alike.
// Taking one goes through the control channel (host/win32/control.h): the channel's thread freezes
// the process (kernel_snapshot_take) and the snapshot goes back to the client through the pipe.
// Restoring one reads the snapshot the launcher opened (`--restore FILE`) into the worker's empty
// process. Only the threads are the worker's: each makes its own thread objects
// (KernelSnapshotRestore.thread, kernel_snapshot_threads_add), gives them the registers through
// its engine and starts them, and parks them where they reach the kernel (kernel_signal_park).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "image.h"
#include "../../abi/isa_policy.h"
#include "core/task/program.h"
#include "core/snapshot/snapshot.h"

struct KernelProcFs;

// The worker's process, as its snapshots see it.
typedef struct {
    KernelProcess *process;
    KernelFiles *files;
    WindowsImage *image;       // its memory, allocations and heap
    struct KernelProcFs *proc; // what /proc/self shows
    KernelProgram *program;    // the program that runs, which a restore makes from the snapshot
    GuestCpuModel *cpu;        // what the guest is shown; a restore sets it to the snapshot's
    const GuestIsaPolicy *isa; // the instruction set the engine holds the guest to
    // KernelSnapshotSave.thread_state: the TLS and clear_child_tid of a thread of the process.
    void (*thread_state)(void *host, KernelTask *task, uint64_t *tls, uint64_t *clear_child_tid);
} WindowsSnapshotProcess;

// Answers the control channel the launcher handed over (`--control`, INVALID_HANDLE_VALUE: none)
// for `process`, which must stay. 0, or -1 when its thread cannot start.
int windows_snapshot_control(HANDLE pipe, const WindowsSnapshotProcess *process);

// Restores the snapshot in `file` (which this closes) into the empty process: set up as for a
// new program, with its mounts, signals and, in an instance, its process table, but no thread and
// no descriptor. `thread` makes each thread (KernelSnapshotRestore.thread) and adds it to
// `threads`, which must then hold one at least; `translator` is the
// engine's (abi/isa_policy.h), and *isa the instruction set to hold the guest to, as it was held.
// NULL, or what failed (in `message` when it is the snapshot's).
const char *windows_snapshot_restore(HANDLE file, const WindowsSnapshotProcess *process, const char *remap,
                                     const GuestIsaTranslator *translator,
                                     int (*thread)(KernelSnapshotRestore *restore,
                                                   const KernelSnapshotThreadRecord *record, KernelTask **task),
                                     const KernelSnapshotRestoredThreads *threads, GuestIsaPolicy *isa,
                                     char *message, size_t capacity);

#endif
