#ifndef ELF_RUNTIME_CORE_PIDFD_H
#define ELF_RUNTIME_CORE_PIDFD_H

// pidfds (refactor/04-kernel.md, 4f "pidfd"): an open file that names one process of the instance,
// or with PIDFD_THREAD one thread, by its canonical id and the identity of that id's allocation
// (KernelPidRecord.identity), so that an id used again later is not the process it names. What
// makes one: pidfd_open and clone's CLONE_PIDFD (a thread's with CLONE_THREAD); what uses one:
// poll (readable once the process or thread has ended, and hung up once it is gone),
// pidfd_send_signal, waitid(P_PIDFD) and ioctl's PIDFD_GET_INFO. A pidfd needs the instance's
// process table: without one (the macOS worker) these calls answer ENOSYS.
//
// Readiness follows the instance's wake point of ended threads and processes (KernelInstanceShared
// .task_exits), which kernel_task_exit, kernel_process_exit and kernel_instance_process_gone notify.

#include "core/fd/fd_table.h"
#include "core/task/task.h"

#include <stdint.h>

struct Instance;
struct SnapshotReader;
struct SnapshotWriter;

enum {
    KERNEL_PIDFD_NONBLOCK = 04000, // PIDFD_NONBLOCK, which is O_NONBLOCK
    KERNEL_PIDFD_THREAD = 0200,    // PIDFD_THREAD, which is O_EXCL: one thread, not its process
    // clone's CLONE_PIDFD: the child the clone makes does not have it, as on Linux, where the
    // descriptor is installed after the child's table is copied. A copy that a fork made while it
    // was marked closes in the child (KernelFileOps.after_fork), whether the host's fork copied
    // memory or handed the descriptors over (core/task/exec_record.c); the clone clears the mark
    // once the child exists (kernel_pidfd_cloned).
    KERNEL_PIDFD_CLONING = 0x40000000,
};

// A new pidfd of process `pid` (canonical) of `instance`, or with KERNEL_PIDFD_THREAD of thread
// `pid`, whose allocation is `identity`, with open flags `flags` (KOPEN_NONBLOCK,
// KERNEL_PIDFD_THREAD, KERNEL_PIDFD_CLONING). 0 or -ENOMEM.
int kernel_pidfd_create(struct Instance *instance, int32_t pid, uint64_t identity, unsigned flags, GuestFdResource *out);

// The clone that made `resource` with KERNEL_PIDFD_CLONING is done: it is a pidfd like any other.
void kernel_pidfd_cloned(const GuestFdResource *resource);

// pidfd_open(pid, flags): a close-on-exec descriptor in `files` of the process `pid` names as the
// caller sees it.
int64_t kernel_pidfd_open(KernelTask *task, GuestFdTable *files, int64_t pid, uint64_t flags);

// pidfd_send_signal(fd, signal, info, flags): `fd` is a pidfd or an open /proc/ID directory.
int64_t kernel_pidfd_send_signal(KernelTask *task, const GuestFdTable *files, int64_t fd, uint64_t signal,
                                 uint64_t info, uint64_t flags);

// The process the pidfd `fd` of `files` names (waitid's P_PIDFD): its canonical pid (a thread's id
// for a pidfd of a thread, which no wait finds unless it is its group's first), 0 when it is gone,
// and whether the pidfd is nonblocking. 0, or -EBADF when `fd` is no pidfd.
int kernel_pidfd_target(const GuestFdTable *files, int fd, int32_t *pid, int *nonblock);

// Whether `resource` is a pidfd.
int kernel_pidfd_is_resource(const GuestFdResource *resource);

// What an exec handoff (core/task/exec_record.c) writes of a pidfd and makes again from it.
int kernel_pidfd_handoff_put(const GuestFdResource *resource, struct SnapshotWriter *out);
int kernel_pidfd_handoff_get(struct Instance *instance, struct SnapshotReader *in, GuestFdResource *out);

// How a restore makes a pidfd again (core/snapshot/snapshot.h).
struct KernelSnapshotFileKind;
extern const struct KernelSnapshotFileKind kernel_pidfd_snapshot_kind;

// Whether `resource` is a pidfd that a clone in progress made (KERNEL_PIDFD_CLONING), which a fork
// child does not keep.
int kernel_pidfd_cloning(const GuestFdResource *resource);

#endif
