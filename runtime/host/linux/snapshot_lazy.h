#ifndef ELF_RUNTIME_HOST_LINUX_SNAPSHOT_LAZY_H
#define ELF_RUNTIME_HOST_LINUX_SNAPSHOT_LAZY_H

// Linux host primitives for core/snapshot/lazy.h (refactor/11-snapshot.md).
//
// Prefers userfaultfd(2) (UFFDIO_REGISTER_MODE_MISSING + UFFDIO_COPY) when the kernel allows
// unprivileged kernel-mode page fault handling (so host syscalls touching guest memory block
// transparently until the chunk is copied). Automatically falls back to PosixSnapshotLazyHost
// (PROT_NONE + /proc/self/mem + SIGSEGV) when userfaultfd is unavailable or restricted.

#include "host/posix/snapshot_lazy.h"

#include <pthread.h>
#include <stdint.h>

typedef struct LinuxSnapshotLazyHost {
    PosixSnapshotLazyHost posix; // fallback & shared mutex/cond/file helpers
    int use_uffd;                // nonzero when userfaultfd mode is active
    int uffd;                    // userfaultfd descriptor (-1 if fallback)
    int wake_pipe[2];            // wakes uffd service thread on stop
    pthread_t uffd_thread;
    int uffd_running;
} LinuxSnapshotLazyHost;

int linux_snapshot_lazy_host_init(LinuxSnapshotLazyHost *host, const GuestMemory *memory,
                                  SnapshotLazyOps *ops);
void linux_snapshot_lazy_host_destroy(LinuxSnapshotLazyHost *host);

int linux_snapshot_lazy_start(LinuxSnapshotLazyHost *host, SnapshotLazy *lazy, int background_fetch);
void linux_snapshot_lazy_stop(LinuxSnapshotLazyHost *host);

// SIGSEGV on a PROT_NONE page. Return 1 to retry, 0 to let the engine handle the fault.
// The caller keeps last_retry (initially zero) in the faulting host thread, not the snapshot.
int linux_snapshot_lazy_fault(LinuxSnapshotLazyHost *host, uint64_t fault_addr, uint64_t *last_retry);

#endif
