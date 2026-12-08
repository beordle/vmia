#ifndef ELF_RUNTIME_WINDOWS_FORK_H
#define ELF_RUNTIME_WINDOWS_FORK_H

// fork on Windows, which cannot copy a process: the parent writes a snapshot of itself into an
// unnamed section, and starts a new worker process (`vmia.exe --fork SECTION`) that inherits the
// section and the handles the snapshot names, and rebuilds the parent at the same addresses.
//
// A snapshot is a list of tagged parts. The worker chooses what goes in it (its registers, file
// descriptors, signal state, its own bookkeeping) and how to read it back; the guest's memory has
// parts of its own, which this module writes and restores (windows_snapshot_add_memory). Parts are
// written as they are when the child is started: the parent's thread that forks holds the worker's
// locks meanwhile, and the snapshot of another thread's memory writes is as racy as on Linux.

#include "../../core/guest.h"

#include <stddef.h>
#include <stdint.h>

typedef struct WindowsSnapshot WindowsSnapshot;

// A fork child runs in its parent's sandbox: an AppContainer, or none when the launcher started the
// first worker in none (WindowsWorkerOptions.unsandboxed). Each snapshot records which, so that the
// child knows what to require of itself and tells its own children.
void windows_snapshot_set_unsandboxed(int unsandboxed);

// ---- In the parent ------------------------------------------------------------------------------

WindowsSnapshot *windows_snapshot_new(void);
void windows_snapshot_free(WindowsSnapshot *snapshot);

// A part, tag below 0x10000 (the memory's are above). `data` is read when the child starts.
int windows_snapshot_add(WindowsSnapshot *snapshot, uint32_t tag, const void *data, size_t size);
// A part whose bytes need the child PID. Runs in the parent before the child resumes.
int windows_snapshot_add_prepared(WindowsSnapshot *snapshot, uint32_t tag, const void *context, size_t size,
                                  int (*prepare)(void *out, const void *context, size_t size, uint32_t pid));

// The guest's memory: its host reservations, its regions and their stack, and what the readable
// private ones hold. Shared regions are views of sections the child inherits and maps again
// (windows_allocations_list).
int windows_snapshot_add_memory(WindowsSnapshot *snapshot, const GuestMemory *memory);

// A handle the child inherits, at the same value: it must be inheritable. The caller keeps it.
int windows_snapshot_inherit(WindowsSnapshot *snapshot, void *handle);

// The child's standard input, output and error (vmia exec's, which are its client's): handles it
// inherits, as windows_snapshot_inherit's, and has as its own standard handles, which its guest's
// descriptors 0, 1 and 2 are then made of. A NULL one it has none of. Without this, the child has
// the parent's. 0, or a negative Linux errno.
int windows_snapshot_streams(WindowsSnapshot *snapshot, void *const streams[3]);

// Starts the child, suspended: its process handle (SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION
// and more), the handle of its thread, which the caller resumes and closes, and its pid. 0, or a
// negative Linux errno.
int windows_snapshot_spawn(WindowsSnapshot *snapshot, void **process, void **thread, int32_t *pid);

// ---- In the child -------------------------------------------------------------------------------

typedef struct {
    const unsigned char *base;
    size_t size;
} WindowsSnapshotView;

// Whether the parent that wrote the snapshot in `section` ran in no sandbox: 1 or 0, or -1 when it
// is not a snapshot. `section` stays open.
int windows_snapshot_unsandboxed(void *section);

// Maps the section the command line named. 0, or -1 when it is not a snapshot.
int windows_snapshot_open(void *section, WindowsSnapshotView *view);
void windows_snapshot_close(WindowsSnapshotView *view);

// A part by its tag, or NULL; with its size in *size.
const void *windows_snapshot_find(const WindowsSnapshotView *view, uint32_t tag, size_t *size);

// Rebuilds the memory where it was, each region with the host protection `protection` gives its
// guest permissions, and gives `memory` its regions (allocated) and stack. 0, or -1 when an
// address the parent used is taken in this process.
int windows_snapshot_restore_memory(const WindowsSnapshotView *view, GuestMemory *memory,
                                    unsigned long (*protection)(unsigned permissions));

#endif
