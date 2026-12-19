#ifndef ELF_RUNTIME_CORE_IPC_AREA_H
#define ELF_RUNTIME_CORE_IPC_AREA_H

// What System V IPC (sysvipc.c) and POSIX message queues (mqueue.c) share: the instance's IPC
// records (KernelSysvArea, in the memory every process of the instance maps) under their one lock
// word, the wake points their sleepers wait on, the pool their messages' bytes are kept in, and how
// a call sleeps for one of its objects (refactor/28-sysv-ipc.md). Linux's ipc/ has one per kind;
// here one area holds them all, so that a lock order between them never arises.

#include "core/event/point_sleep.h"
#include "core/event/park.h"
#include "core/event/waiter.h"
#include "core/event/wake.h"
#include "core/ipc/sysvipc.h"

#include <stdint.h>

struct Instance;
struct KernelTask;
struct KernelProcessTable;

// Where a process finds the records: its instance's, or, without an instance's shared memory, its
// own (made at its first call; their wake-ups stay in the process).
typedef struct {
    KernelSysvArea *area;
    struct Instance *instance; // NULL for the process's own records
    struct KernelProcessTable *table;
    KernelWake *wake;
} KernelIpcSpace;

// 0, or -ENOMEM when the process's own records could not be made.
int kernel_ipc_space(struct Instance *instance, KernelIpcSpace *space);
// The area's lock: the instance's lock word (kernel_ptable_lock_word: a holder that died does not
// wedge the instance), or the process's mutex. Nothing that takes it takes another of the IPC's.
void kernel_ipc_lock(const KernelIpcSpace *space);
void kernel_ipc_unlock(const KernelIpcSpace *space);

// The kinds of objects whose sleepers share the area's wake points, by kind and index.
enum { KERNEL_IPC_QUEUE, KERNEL_IPC_SET, KERNEL_IPC_SEGMENT, KERNEL_IPC_MQUEUE, KERNEL_IPC_KINDS };
KernelWakePoint *kernel_ipc_point(const KernelIpcSpace *space, unsigned kind, uint32_t index);
// What a sleeper of `kind` `index` waits for changed. With the lock released.
void kernel_ipc_notify(const KernelIpcSpace *space, unsigned kind, uint32_t index);

// One thread's sleep on an object's wake point (core/event/point_sleep.h). A parked one keeps
// semop's GETNCNT or GETZCNT record, which counts the parked thread meanwhile. The record is the
// instance's: only the process that made it lets it go (a fork's child lets go of its other
// threads' parked calls).
typedef struct {
    KernelPointSleep sleep; // first: the parked sleep on the heap is this structure
    KernelIpcSpace space;
    uint32_t record; // semop's waiters[] record (index + 1) while parked, 0 for none
    int32_t pid;     // the process that made it
} KernelIpcSleep;

// The sleep of `task`'s call on object `index` of `kind`, `stack` where it sleeps if it does not
// park.
KernelIpcSleep *kernel_ipc_sleep_begin(const KernelIpcSpace *space, struct KernelTask *task, KernelIpcSleep *stack,
                                       unsigned kind, uint32_t index);
// Before each look at what the sleeper waits for.
void kernel_ipc_sleep_arm(const KernelIpcSpace *space, KernelIpcSleep *sleeper);
// Sleeps until woken (0), `deadline` (monotonic; -1 for none: -EAGAIN after it) or a signal
// (-EINTR). The task's locks go meanwhile. A parking one parks instead (KERNEL_PARK), with semop's
// `record` (0 for none).
int64_t kernel_ipc_sleep_wait(KernelIpcSleep *sleeper, struct KernelTask *task, int64_t deadline, uint32_t record);
// `stack` is the caller's, which kernel_ipc_sleep_begin used when the sleep does not park.
void kernel_ipc_sleep_end(const KernelIpcSpace *space, KernelIpcSleep *sleeper, const KernelIpcSleep *stack);

// Messages (KernelSysvArea.messages), their bytes in units of the pool. Under the lock.
// A message of `size` bytes of `text`, on no queue yet (index + 1), or 0 when the pools are full.
uint32_t kernel_ipc_message_new(KernelSysvArea *area, int64_t type, const unsigned char *text, uint32_t size);
void kernel_ipc_message_read(const KernelSysvArea *area, const KernelSysvMessage *message, unsigned char *out,
                             uint32_t size);
void kernel_ipc_message_free(KernelSysvArea *area, uint32_t index);

#endif
