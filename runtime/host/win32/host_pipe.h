#ifndef ELF_RUNTIME_WINDOWS_HOST_PIPE_H
#define ELF_RUNTIME_WINDOWS_HOST_PIPE_H

// pipe2 as a host pipe: a pair of overlapped Windows files (host_file.h) over a uniquely named
// pipe, so a child process can inherit either end and its I/O can be interrupted.

#include "../../core/guest.h"
#include "../../core/snapshot.h"
#include "../../core/event/waiter.h"

// The read end in fds[0], the write end in fds[1]. `flags` takes O_NONBLOCK and O_CLOEXEC; their
// transfers drop the locks through `block`. 0 or a negative Linux errno.
int windows_pipe_create(GuestFdTable *files, uint64_t flags, const KernelBlockHooks *block, int fds[2]);

// KERNEL_SNAPSHOT_FILE_HOST_PIPE's restore (windows_file_snapshot_kinds): an end of a new host
// pipe, which the snapshot's other end of the same pipe shares, holding what the snapshot's held.
int windows_pipe_snapshot_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                  GuestFdResource *out);

#endif
