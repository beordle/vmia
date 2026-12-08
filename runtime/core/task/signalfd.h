#ifndef ELF_RUNTIME_CORE_SIGNALFD_H
#define ELF_RUNTIME_CORE_SIGNALFD_H

// signalfd: a file that takes the pending signals in its mask of the process that reads it, the
// reading thread's own first (kernel_current), as rt_sigtimedwait would; Linux's reads current's,
// whichever process made the file, so a fork child or a process the file was passed to with
// SCM_RIGHTS reads its own. Its readiness follows the signals posted: the host calls
// kernel_signalfd_wake when it can (not in a signal handler: it takes locks), usually from
// HostThread.signal_posted.

#include "core/fd/fd_table.h"
#include "core/task/task.h"

// signalfd4(old_fd, mask, flags): a new signalfd of `process`, or new settings for old_fd.
int64_t kernel_signalfd(GuestFdTable *files, KernelProcess *process, int old_fd, uint64_t mask, unsigned flags);

// A signal was posted to `process` or one of its threads: the signalfds it read, polled or made
// look again.
void kernel_signalfd_wake(KernelProcess *process);
// `process` ends: no signalfd reads for it any more, and its storage is no signalfd's.
void kernel_signalfd_process_end(KernelProcess *process);
// `to` goes on as `from` (kernel_vfork_become): the signalfds that watched `from` watch `to`.
void kernel_signalfd_process_moved(KernelProcess *to, KernelProcess *from);
// In a host fork's child, before another thread runs: the lock of the signalfds' lists is no one's.
void kernel_signalfd_forked(void);

int kernel_signalfd_is_resource(GuestFdResource resource);
struct SnapshotReader;
int kernel_signalfd_handoff_put(const GuestFdResource *resource, struct SnapshotWriter *out);
int kernel_signalfd_handoff_get(KernelProcess *process, struct SnapshotReader *in, GuestFdResource *out);
// `process`'s signalfd of shared description `id` (core/fd/shared_status.h), which it holds already.
int kernel_signalfd_adopt(KernelProcess *process, KernelObjectId id, GuestFdResource *out);

// How a restore makes a signalfd again (core/snapshot/snapshot.h), for KernelSnapshotRestore.process.
struct KernelSnapshotFileKind;
extern const struct KernelSnapshotFileKind kernel_signalfd_snapshot_kind;

#endif
