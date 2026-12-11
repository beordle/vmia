#ifndef ELF_RUNTIME_HOST_POSIX_SNAPSHOT_LAZY_H
#define ELF_RUNTIME_HOST_POSIX_SNAPSHOT_LAZY_H

// POSIX (Linux & macOS) host primitives for core/snapshot/lazy.h (refactor/11-snapshot.md).
//
// Provides:
//   - PosixSnapshotFileSource: thread-safe pread(2)-based SnapshotSource for local files.
//   - PosixSnapshotLazyHost: PROT_NONE arming, atomic-view filling (Linux /proc/self/mem,
//     macOS vm_remap second view, with mprotect fallback), and a dedicated service thread that
//     handles both async-signal-safe SIGSEGV/SIGBUS fault requests (over pipes) and optional
//     background sequential prefetch.

#include "core/snapshot/lazy.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    int fd;
    uint64_t size;
} PosixSnapshotFileSource;

// Initializes a SnapshotSource backed by open file descriptor `fd` (caller retains ownership).
// Returns 0 or a negative Linux errno.
int posix_snapshot_source_file_init(SnapshotSource *source, PosixSnapshotFileSource *backing, int fd);

typedef struct PosixSnapshotLazyHost {
    const GuestMemory *memory;
    SnapshotLazy *lazy;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int mem_fd;           // Linux /proc/self/mem (-1 if unavailable or on macOS)
    int req_pipe[2];      // async-signal-safe fault request channel -> service thread
    int ack_pipe[2];      // service thread -> faulting thread reply channel
    atomic_flag pipe_lock; // serializes concurrent signal handlers on req_pipe/ack_pipe
    pthread_t service;
    pid_t service_pid;    // host PID that owns `service` and `mem_fd` (detects post-fork child)
    int service_running;
    int background_fetch; // nonzero: service thread also prefetches remaining chunks while idle
    int fatal_exit;       // nonzero (default): ops->fatal prints and _exit(125); 0: record only (tests)
    int last_fatal;
    char fatal_message[160];
} PosixSnapshotLazyHost;

// Initializes host primitives and populates `ops`. Must be paired with posix_snapshot_lazy_host_destroy.
int posix_snapshot_lazy_host_init(PosixSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops);
void posix_snapshot_lazy_host_destroy(PosixSnapshotLazyHost *host);

// Starts the dedicated pager service thread for `lazy`. When `background_fetch` is nonzero, the
// service thread fills remaining chunks sequentially whenever no demand fault is pending.
int posix_snapshot_lazy_start(PosixSnapshotLazyHost *host, SnapshotLazy *lazy, int background_fetch);

// Stops and joins the pager service thread.
void posix_snapshot_lazy_stop(PosixSnapshotLazyHost *host);

// Async-signal-safe fault entry point for SIGSEGV / SIGBUS handlers.
// Returns 1 if `fault_addr` was a missing chunk (now filled; retry instruction),
// 0 if not a missing chunk, or < 0 on fatal error.
int posix_snapshot_lazy_fault(PosixSnapshotLazyHost *host, uint64_t fault_addr);
int posix_snapshot_lazy_chunk_ready(PosixSnapshotLazyHost *host, uint64_t fault_addr);

// Sleeps 1 ms (passed to snapshot_coord_restore_* barrier helpers).
void posix_snapshot_sleep_1ms(void);

#endif
