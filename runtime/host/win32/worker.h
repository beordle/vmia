#ifndef ELF_RUNTIME_WINDOWS_WORKER_H
#define ELF_RUNTIME_WINDOWS_WORKER_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stddef.h>

#include "core/instance/worker_start.h"

// Everything a Windows worker starts a guest with, whichever guest architecture it runs: what the
// launcher (host/win32/launcher.c) made of the command line's RunSpec (core/instance/run_spec.h)
// for a process that can open no host path. It hands it to the worker in a read-only section
// (host/win32/worker_options.h): the worker reads nothing from its own Windows environment, which
// the AppContainer worker does not get.
//
// Handles are open, inheritable handles that the worker owns; INVALID_HANDLE_VALUE stands for an
// absent one. Strings are UTF-8.
enum { WINDOWS_WORKER_MOUNTS = 8 };

// A host directory in the guest (-v, or --root for the one at "/"), opened by the launcher
// (FILE_LIST_DIRECTORY).
typedef struct {
    const char *guest_path;
    HANDLE root;
    int read_only;
    int project; // explicit -v, including an unsandboxed one
    int brokered; // an explicit sandboxed directory mount
    int immutable; // nothing changes it while the instance runs (core/fs/indexfs.h); read-only
} WindowsWorkerMount;

typedef struct {
    // The root file system, when no mount is at "/": a read-only Linux root file system pack
    // (core/fs/imagefs.h), or absent for an empty one in memory.
    HANDLE rootfs;
    int rootfs_writable;           // what the guest changes of the pack stays in memory (core/fs/root.h)
    HANDLE rootfs_upper;           // --upper over the pack or the root directory (FILE_LIST_DIRECTORY)
    WindowsWorkerMount mounts[WINDOWS_WORKER_MOUNTS];
    size_t mount_count;
    // The process's part of the RunSpec, as every host's worker is started with it
    // (core/instance/worker_start.h). Its `dns` holds the rules themselves: the launcher read a
    // rules file (--dns rules:FILE), which the worker could not open. For a restore its `restore`
    // is set and the snapshot (below) has the program, its arguments and environment.
    WorkerStart start;
    // The instance the guest's first process starts (host/win32/broker.h): the section of its shared
    // memory, read-write, and the name of its broker's pipe. The x86-64 worker needs both.
    HANDLE instance;
    const char *broker;
    // Snapshots (refactor/11-snapshot.md). `snapshot` is one to continue, read-only, in place of
    // a program (start.remap lists the mounts that stand for the snapshot's whatever they are,
    // KernelSnapshotRestore.remap). `control` is the pipe the launcher hands this worker the
    // commands of an instance that has a name on (host/win32/control.h); absent: none.
    HANDLE snapshot;
    unsigned snapshot_index;
    char pack_hash[65]; // launcher digest of the inherited read-locked rootfs handle
    HANDLE control;
    // The launcher started the worker in no AppContainer (--sandbox none), which the worker then
    // does not require of itself or its fork children; 0: it must run in one.
    int unsandboxed;
    // `vmia run -d` (core/instance/launch.h): the write end of a pipe where the worker says, with
    // windows_worker_ready, that its first program is about to run or its snapshot to resume.
    HANDLE ready;
    void *storage; // the strings windows_worker_options_read copied, which it points into
} WindowsWorkerOptions;

// The worker's entry points, which the launcher (host/win32/launcher.c) calls. Each worker build
// links one worker that defines both: host/win32/shadow_x86_64.c for x86-64 guests, host/win32/shadow_aarch64.c
// for AArch64 guests.
// The worker also states what its instances can be started with (instance_host,
// core/instance/launch.h): the platform and the devices are the worker's.

// Runs the guest `options` describes, in this process. Returns only on failure, with the status
// the worker exits with.
int windows_run_worker(const WindowsWorkerOptions *options);

// One byte on `ready` (WindowsWorkerOptions.ready), which is then closed, unless it is
// INVALID_HANDLE_VALUE: the guest is about to run. Once; a later call does nothing.
void windows_worker_ready(HANDLE ready);

// A fork child (host/win32/fork.h): rebuilds the process the snapshot in `section` describes, and
// goes on as its child. Returns only on failure; a worker that does not fork always fails.
int windows_run_fork(HANDLE section);

#endif
