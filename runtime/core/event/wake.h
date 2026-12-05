#ifndef ELF_RUNTIME_CORE_WAKE_H
#define ELF_RUNTIME_CORE_WAKE_H

// Waking a thread of another process of the instance (refactor/14-unix-sockets.md, section 7).
//
// Shared state that a thread may wait for (an AF_UNIX endpoint, a channel) embeds a wake point:
// two sequence numbers, bumped when what readers (`in`) or writers (`out`) wait for changes, and
// a bit for each process that may be waiting. Each process has a doorbell in the instance's
// memory (KernelWakeArea) and a relay thread sleeping on it through the host; a notification
// rings the doorbell of every watcher, and the relay wakes the process's own waiters, which sleep
// on a KernelWaiterQueue per watched point (a KernelWakeWatch) as they sleep on any kernel object:
// blocking calls, poll, select and epoll alike. A notification of a watcher in the notifier's own
// process wakes its queue directly.
//
// The protocol of a waiter: subscribe to the watch's queue, arm (kernel_wake_arm), then look at
// the shared state; sleep only when it is still not ready. Whoever changes the state does so
// first, and then notifies: either the waiter's arm comes first and the notification reaches it,
// or its look comes after the change.

#include "../instance/instance_limits.h"
#include "../host_sync.h"
#include "../instance/process_table.h"
#include "waiter.h"

#include <stdatomic.h>
#include <stdint.h>

typedef struct {
    _Atomic uint32_t in, out;
    _Atomic uint64_t watchers[KERNEL_WAKE_DOORBELLS / 64];
} KernelWakePoint;

typedef struct {
    _Atomic int32_t pid; // the guest process it belongs to; 0 when free
    uint32_t reserved;
    int64_t host;        // its host process, where the host's wake goes
    _Atomic uint32_t ring;
    _Atomic uint32_t sleeping;
} KernelWakeDoorbell;

// In the instance's shared memory (core/instance/instance.h). Pointer-free; zeroed is formatted.
typedef struct {
    KernelWakeDoorbell doorbells[KERNEL_WAKE_DOORBELLS];
} KernelWakeArea;

// What the host does for waking. NULL members, or no host at all: only the notifier's own process
// is woken (a process that is its instance's only one).
typedef struct {
    // Sleeps while *word is `seen` (it may return early). Only a relay thread calls it.
    void (*wait)(void *context, _Atomic uint32_t *word, uint32_t seen);
    // Wakes whoever of host process `host` sleeps on `word` (a doorbell's ring).
    void (*wake)(void *context, int64_t host, _Atomic uint32_t *word);
    // Runs run(argument) on a new host thread that takes no guest signal and never ends. 0 or a
    // negative Linux errno.
    int (*thread)(void *context, void (*run)(void *argument), void *argument);
} KernelWakeHost;

// One watched point in this process.
typedef struct KernelWakeWatch {
    struct KernelWakeWatch *next, *prev;
    KernelWakePoint *point;
    uint32_t in_seen, out_seen;
    KernelWaiterQueue queue;
} KernelWakeWatch;

// The host's, where it has one (host/linux/host_wake.c, host/win32/wake.c; macOS has none).
const KernelWakeHost *kernel_wake_host(void);

// A process's view.
typedef struct {
    KernelWakeArea *area;
    KernelProcessTable *table; // who this process is (its `self`, and its record's host process)
    const KernelWakeHost *host;
    void *context;
    int32_t pid;   // the guest pid its doorbell is under; 0 until its first arm
    KernelMutex lock; // the watches (below the file locks, above the waiter queues' locks)
    KernelWakeWatch *watches;
    _Atomic int doorbell; // its index, -1 until the first arm
    int relay;            // the relay thread runs
} KernelWake;

void kernel_wake_init(KernelWake *wake, KernelWakeArea *area, KernelProcessTable *table, const KernelWakeHost *host,
                      void *context);
// In a fork child that the host's fork copied the parent's memory into: forgets the parent's
// doorbell and relay (threads do not survive fork) and takes its own at its first arm. Safe when
// a thread of the parent held the lock at the fork.
void kernel_wake_forked(KernelWake *wake);
void kernel_wake_destroy(KernelWake *wake);

// Starts and ends watching `point` (its queue is where this process's waiters sleep).
void kernel_wake_watch(KernelWake *wake, KernelWakeWatch *watch, KernelWakePoint *point);
void kernel_wake_unwatch(KernelWake *wake, KernelWakeWatch *watch);
// This process may wait for `point`: what it waits for was not ready.
void kernel_wake_arm(KernelWake *wake, KernelWakePoint *point);
// What waiters of `point` wait for changed: GUEST_EVENT_IN, _HUP, _RDHUP and _ERR are the
// readers' side, GUEST_EVENT_OUT (and _HUP, _ERR) the writers'. Call with no lock held but the
// caller's own file locks.
void kernel_wake_notify(KernelWake *wake, KernelWakePoint *point, uint32_t events);

// The doorbell of guest process `pid` is free again: the process is gone.
void kernel_wake_process_gone(KernelWakeArea *area, int32_t pid);

#endif
