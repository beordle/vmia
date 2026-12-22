#ifndef ELF_RUNTIME_CORE_MQUEUE_H
#define ELF_RUNTIME_CORE_MQUEUE_H

// POSIX message queues (refactor/28-sysv-ipc.md, section 9): mq_open, mq_unlink, mq_timedsend,
// mq_timedreceive, mq_notify and mq_getsetattr, and the mqueue file system, which shows the same
// queues as files. Linux's ipc/mqueue.c is the specification: the order of the checks, the errors,
// the status line a read of a queue's file gives.
//
// A queue is an object of the instance: its record and its messages are in the IPC area that every
// process maps (core/ipc/ipc_area.h, KernelSysvArea), under the area's lock, and its messages' bytes
// in the area's pool, as System V's are. A descriptor of a queue is an open file description of the
// instance from the start (KSCOPE_INSTANCE, KERNEL_REMADE_BY_MQUEUE), as a netlink socket's is: its
// record (KernelMqOpen) is that of an object of the instance's table (KERNEL_OBJECT_MQUEUE), which
// every process holding the description holds, so that its status flags are one for all of them
// and its end is the object table's, whatever way the processes holding it end. A queue goes once
// it is unlinked and no description names it: the records of descriptions whose object is gone are
// let go of first (reaped), under the area's lock, each time a queue is opened, unlinked or closed.
//
// A sleeper (a send to a full queue, a receive from an empty one) sleeps on the queue's wake point
// of the area (KERNEL_IPC_MQUEUE), and may park (core/event/park.h). Notification (mq_notify) sends
// its signal, or SIGEV_THREAD's cookie to a netlink socket, once the area's lock is let go of.
//
// Not done: a queue's records are not saved by a snapshot, which a queue refuses
// (kernel_mqueue_in_use); IPC namespaces (CLONE_NEWIPC is refused).

#include "core/fd/fd_table.h"
#include "core/types.h"

#include <stdint.h>

struct Instance;
struct KernelTask;
struct GuestMemory;
struct KernelFiles;

// The calls, by their order in both ABIs (x86-64 240..245, aarch64 180..185).
enum {
    KERNEL_MQ_OPEN, KERNEL_MQ_UNLINK, KERNEL_MQ_TIMEDSEND, KERNEL_MQ_TIMEDRECEIVE, KERNEL_MQ_NOTIFY,
    KERNEL_MQ_GETSETATTR,
};
int64_t kernel_mqueue_call(struct KernelTask *task, GuestFdTable *table, unsigned operation, const uint64_t args[6]);

// This process's file of shared description `id` (KERNEL_REMADE_BY_MQUEUE), which it holds already.
int kernel_mqueue_adopt(struct Instance *instance, KernelObjectId id, GuestFdResource *out);

// How many queues the instance has (a snapshot refuses them).
unsigned kernel_mqueue_in_use(struct Instance *instance);

// /proc/sys/fs/mqueue: queues_max, msg_max, msgsize_max, msg_default and msgsize_default.

// The mqueue file system (mount -t mqueue): every queue of the instance, by name, in one directory.
struct KernelFsType;
extern const struct KernelFsType kernel_mqueue_type;

#endif
