#ifndef ELF_RUNTIME_HOST_WIN32_SNAPSHOT_LAZY_H
#define ELF_RUNTIME_HOST_WIN32_SNAPSHOT_LAZY_H

// Windows (x64 & ARM64) host primitives for core/snapshot/lazy.h (refactor/11-snapshot.md).
//
// Provides:
//   - Win32SnapshotFileSource: thread-safe ReadFile(OVERLAPPED) SnapshotSource for local files.
//   - Win32SnapshotLazyHost: PAGE_NOACCESS arming, SuspendThread-guarded atomic fill for private
//     memory, and a dedicated Win32 service thread that handles VEH fault requests off the
//     faulting guest stack plus optional background sequential prefetch.

#include "core/snapshot/lazy.h"

#include <stddef.h>
#include <stdint.h>
#include <windows.h>

typedef struct {
    HANDLE handle;
    uint64_t size;
} Win32SnapshotFileSource;

int win32_snapshot_source_file_init(SnapshotSource *source, Win32SnapshotFileSource *backing, HANDLE handle);

typedef struct Win32SnapshotLazyHost {
    const GuestMemory *memory;
    SnapshotLazy *lazy;
    SRWLOCK lock;
    CONDITION_VARIABLE cond;
    // Optional worker hooks to suspend/resume other guest threads while temporarily opening
    // private pages PAGE_READWRITE during fill (keeps concurrent readers from seeing half-filled pages).
    void (*suspend_others)(void *worker);
    void (*resume_others)(void *worker);
    void *worker;

    // Single-request handoff from VEH to service thread (avoids heap/IO on guest stack).
    CRITICAL_SECTION fault_cs;
    HANDLE req_event;
    HANDLE ack_event;
    uint64_t req_addr;
    int req_stop;
    int req_reply;

    HANDLE service_thread;
    int service_running;
    int background_fetch;
    int fatal_exit;
    int last_fatal;
    char fatal_message[160];
} Win32SnapshotLazyHost;

int win32_snapshot_lazy_host_init(Win32SnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops);
void win32_snapshot_lazy_host_destroy(Win32SnapshotLazyHost *host);

int win32_snapshot_lazy_start(Win32SnapshotLazyHost *host, SnapshotLazy *lazy, int background_fetch);
void win32_snapshot_lazy_stop(Win32SnapshotLazyHost *host);

// Called from a VEH handler on EXCEPTION_ACCESS_VIOLATION.
// Returns 1 if `fault_addr` belonged to a missing chunk (now filled; return EXCEPTION_CONTINUE_EXECUTION),
// 0 if not a missing chunk, or < 0 on fatal error.
int win32_snapshot_lazy_fault(Win32SnapshotLazyHost *host, uint64_t fault_addr);

#endif
