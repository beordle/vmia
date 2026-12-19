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

#include "core/instance/instance_limits.h"
#include "core/host_sync.h"
#include "core/instance/process_table.h"
#include "core/event/waiter.h"
#include "core/sched/sched.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    _Atomic uint32_t in, out;
    _Atomic uint64_t watchers[KERNEL_WAKE_DOORBELLS / 64];
} KernelWakePoint;

// A guest thread of the doorbell's process that sleeps by itself for what another process notifies
// (kernel_wake_direct_wait), which that notifier wakes without the relay. `key` is 0 when the slot
// is free; else the point it sleeps for (its offset in the instance's memory, plus 1), or
// KERNEL_WAKE_DIRECT_ANY for any point of this process's; a notifier that takes the slot sets
// KERNEL_WAKE_DIRECT_TAKEN and the key of the point it notified. `seq` is what the sleeper sleeps
// on, `sleeping` says it does.
enum { KERNEL_WAKE_DIRECT = 4 };
#define KERNEL_WAKE_DIRECT_TAKEN UINT32_C(0x80000000)
#define KERNEL_WAKE_DIRECT_ANY UINT32_C(0x7fffffff)
typedef struct {
    _Atomic uint32_t key, seq, sleeping, reserved;
} KernelWakeDirect;

typedef struct {
    _Atomic int32_t pid; // the guest process it belongs to; 0 when free, -1 while claiming
    _Atomic uint32_t channel; // one direct receiver, zero when idle, UINT32_MAX after notification
    _Atomic int64_t host; // its host process, where the host's wake goes
    _Atomic uint32_t ring;
    _Atomic uint32_t sleeping;
    _Atomic uint32_t fanouts, events_seen, waiters_signaled, scheduler_notifies;
    KernelWakeDirect direct[KERNEL_WAKE_DIRECT];
    _Atomic uint32_t direct_wakes; // notifications handed to a direct sleeper, the relay skipped
} KernelWakeDoorbell;

// In the instance's shared memory (core/instance/instance.h). Pointer-free; zeroed is formatted.
typedef struct {
    KernelWakeDoorbell doorbells[KERNEL_WAKE_DOORBELLS];
    _Atomic int16_t pid_doorbell[KERNEL_PID_MAX]; // slot + 1 for guest pid, 0 when none
} KernelWakeArea;

// What a host thread runs (KernelWakeHost.thread): run(argument). The caller keeps it for as long
// as the thread runs, so that nothing is handed over in flight: a fork between the thread's start
// and its first instruction leaves no block in the child that only the thread would have freed.
typedef struct {
    void (*run)(void *argument);
    void *argument;
} KernelWakeThread;

// What the host does for waking. NULL members, or no host at all: only the notifier's own process
// is woken (a process that is its instance's only one).
typedef struct {
    // Sleeps while *word is `seen` (it may return early). Only a relay thread calls it.
    // A negative timeout waits indefinitely.
    void (*wait)(void *context, _Atomic uint32_t *word, uint32_t seen, int timeout_ms);
    // Wakes whoever of host process `host` sleeps on `word` (a doorbell's ring).
    void (*wake)(void *context, int64_t host, _Atomic uint32_t *word);
    // Optional single wait on a shared word by a guest thread. May return
    // early. Negative duration means no deadline. Uses the same wake as above. Nonzero when the
    // wait ended for a kick of the calling guest thread (HostThread.host_call's EINTR): the thread
    // is wanted back in its engine, and the wait is to end, not to sleep again.
    int (*wait_ns)(void *context, _Atomic uint32_t *word, uint32_t seen, int64_t duration);
    // Runs start->run(start->argument) on a new host thread that takes no guest signal and never
    // ends; `start` is the caller's, for good. 0 or a negative Linux errno.
    int (*thread)(void *context, const KernelWakeThread *start);
    // Whether guest threads may sleep for a point directly (kernel_wake_direct_wait): `wait_ns`
    // is a guest thread's sleep, a guest signal ends it, and `wake` wakes any word of the
    // instance's memory, not only a doorbell's ring.
    uint8_t direct;
} KernelWakeHost;

// One watched point in this process.
typedef struct KernelWakeWatch {
    struct KernelWakeWatch *next, *prev;
    KernelWakePoint *point;
    _Atomic uint32_t in_seen, out_seen; // what the point's counts were when last fanned out
    KernelWaiterQueue queue;
    uint8_t call; // kernel_wake_watch_call's: one call's, on the stack of the thread making it
} KernelWakeWatch;

// The host's default provider (host/linux/host_wake.c and host/win32/wake.c).
// Darwin supplies its provider explicitly when the worker joins the shared instance.
const KernelWakeHost *kernel_wake_host(void);

// What the blocker of a direct sleeper calls back with (kernel_wake_direct_wait).
typedef struct {
    void *wake; // the KernelWake
    KernelWakeDoorbell *bell;
    KernelWakeDirect *slot;
} KernelWakeDirectSleep;

// A process's view. Only the local index uses addresses, never the shared area.
enum {
    KERNEL_WAKE_BUCKET_BITS = 8,
    KERNEL_WAKE_BUCKETS = 1 << KERNEL_WAKE_BUCKET_BITS,
    KERNEL_WAKE_ARMED = 512,
    KERNEL_WAKE_ARMED_SLOTS = 2 * KERNEL_WAKE_ARMED,
};
typedef struct {
    KernelWakeArea *area;
    KernelProcessTable *table; // who this process is (its `self`, and its record's host process)
    // Who it is where there is no table (kernel_wake_set_self): its guest pid and host process.
    int32_t self;
    int64_t self_host;
    const KernelWakeHost *host;
    void *context;
    int32_t pid;   // the guest pid its doorbell is under; 0 until its first arm
    // The list of watches (below the file locks, above the waiter queues' locks): written by watch
    // and unwatch and the relay's pass, read by the fan out that ends every notification, which
    // the threads of a process do beside each other (a send on one socket, a receive on another).
    KernelRwLock lock;
    KernelWakeWatch *watches[KERNEL_WAKE_BUCKETS]; // watches of the same point are adjacent
    // The points this process armed (kernel_wake_arm), which are what a ring of its doorbell can be
    // about: the relay's pass looks at their watches, not at every watch of the process (a server
    // watches thousands of points, and a client's ring is about one). A set: open addressing over
    // KERNEL_WAKE_ARMED_SLOTS, at most KERNEL_WAKE_ARMED points. An arm lists its point whether its
    // bit was set or not: a doorbell taken over from a process that is gone finds bits that one
    // left set. An entry may be stale (its bit cleared, its watch gone); `armed_full` says some
    // were left out, and the next pass looks at every watch and lists them again. Under
    // `armed_lock`, which is taken last.
    KernelMutex armed_lock;
    KernelWakePoint *armed[KERNEL_WAKE_ARMED_SLOTS];
    uint32_t armed_count;
    uint8_t armed_full;
    // An optional process-local service on the same relay. The callback returns the delay until
    // its next check, or -1 when it only needs to run on the next notification.
    KernelWakePoint *service_point;
    int (*service)(void *context);
    void *service_context;
    // What the relay does each time the doorbell rings, before it looks at the watches: take the
    // signals queued for the processes this host process runs (kernel_wake_set_receiver).
    void (*receive)(void *context);
    void *receive_context;
    _Atomic int doorbell; // its index, -1 until the first arm
    _Atomic int relay;    // 0 inactive, 1 thread or scheduler watch, -1 stopping a host thread
    KernelWakeThread relay_start; // what it runs, kept while it does (KernelWakeHost.thread)
    // M:1 (kernel_wake_use_sched): the scheduler that runs the relay between two slices, as a watch
    // of the doorbell's ring and, while the service asks for one, a time queue entry.
    KernelSched *sched;
    // An M:N host with a separate relay thread must rescan parked guest tasks
    // after a watch queue is signaled from that relay.
    KernelSched *notify_sched;
    KernelSchedWatch relay_watch;
    KernelSchedTimer relay_timer;
    // The instance's memory, where every point that a direct sleep names lives at the same offset
    // in each process (kernel_wake_set_shared); size 0: no direct sleep.
    const char *shared_base;
    size_t shared_size;
    // What the wake callback of a direct sleeper's blocker (kernel_wake_direct_wait) is given, one
    // per slot of this process's doorbell: here, not on the sleeper's stack, since a signaler may
    // call the callback just after the sleeper has taken it off its blocker.
    KernelWakeDirectSleep direct_sleeps[KERNEL_WAKE_DIRECT];
} KernelWake;

void kernel_wake_init(KernelWake *wake, KernelWakeArea *area, KernelProcessTable *table, const KernelWakeHost *host,
                      void *context);
// In a fork child that the host's fork copied the parent's memory into: forgets the parent's
// doorbell and relay (threads do not survive fork) and takes its own at its first arm, and the
// watches of calls (kernel_wake_watch_call) that the parent's other threads were making: they are
// on those threads' stacks, which the child's C library may give to its next thread (glibc's does),
// whose own watch would then be linked to itself. Safe when a thread of the parent held the lock at
// the fork.
void kernel_wake_forked(KernelWake *wake);
// At single-threaded startup only, after the process table replaces the initial
// PID. Keep the already running relay and all watcher bits on their original slot.
void kernel_wake_rebind_pid(KernelWake *wake);
void kernel_wake_destroy(KernelWake *wake);
// Where processes have no process table (`table` NULL): this process is guest process `pid`, host
// process `host`. A fork child says so again after kernel_wake_forked.
void kernel_wake_set_self(KernelWake *wake, int32_t pid, int64_t host);
void kernel_wake_set_service(KernelWake *wake, KernelWakePoint *point, int (*service)(void *), void *context);
// Sets what the relay does at every ring (KernelWake.receive), and takes the doorbell and starts
// the relay now: a process that may be sent signals is reachable from its start. Then rings it
// once, for what was sent before the doorbell was there: `receive` runs on the relay, never on
// the caller, which may hold the locks it takes.
void kernel_wake_set_receiver(KernelWake *wake, void (*receive)(void *), void *context);
// The host process runs every guest thread on `sched` (M:1, core/sched/sched.h), and starts no
// thread: the relay is the scheduler's, a watch of the doorbell's ring that does what the relay
// thread does each time it wakes, between two slices. Before the doorbell is taken (the first arm,
// kernel_wake_set_receiver).
void kernel_wake_use_sched(KernelWake *wake, KernelSched *sched);
void kernel_wake_notify_scheduler(KernelWake *wake, KernelSched *sched);
// Rings the doorbell of guest process `pid` if present. Allocated PIDs use the direct
// index. Host-assigned IDs outside its range use a bounded scan.
void kernel_wake_ring_pid(KernelWake *wake, int32_t pid);
// One receiver per process can wait directly on a channel handle. Arm before
// rechecking readiness. A successful notify transfers the duty to poll the
// channel to that receiver. All other notifications still go through the relay.
typedef struct {
    KernelWake *wake;
    KernelWakeDoorbell *bell;
    uint32_t channel;
} KernelChannelWait;

int kernel_wake_channel_arm(KernelWake *wake, uint32_t channel, KernelChannelWait *wait);
int kernel_wake_channel_notify(KernelWake *wake, int32_t pid, uint32_t channel);
void kernel_wake_channel_interrupt(void *context, uint32_t events);
void kernel_wake_channel_wait(KernelChannelWait *wait, int64_t deadline_ns);
void kernel_wake_channel_disarm(KernelChannelWait *wait);

// Rings the doorbell of host process `host`: its relay runs. Nothing when it has none yet (it takes
// what it was sent as it takes one, kernel_wake_set_receiver).
void kernel_wake_ring_host(KernelWake *wake, int64_t host);
// Process `pid` runs in host process `host` now (KernelProcessTable.rehost): its doorbell, if it
// has one, is found by `host` from now on, and rings.
void kernel_wake_rehost(KernelWake *wake, int32_t pid, int64_t host);
// Rings this process's own doorbell, if it has one. Async-signal-safe.
void kernel_wake_ring_self(KernelWake *wake);
// After the last user exits, before joining an embedded host's relay thread.
void kernel_wake_stop_relay(KernelWake *wake);
void kernel_wake_service_arm(KernelWake *wake, int enabled);

// Starts and ends watching `point` (its queue is where this process's waiters sleep).
void kernel_wake_watch(KernelWake *wake, KernelWakeWatch *watch, KernelWakePoint *point);
void kernel_wake_unwatch(KernelWake *wake, KernelWakeWatch *watch);
// The same for a watch that lives no longer than one call of the calling thread, on its stack (or in
// what the call alone frees): a fork child, which has only the thread that forked, has none of them.
void kernel_wake_watch_call(KernelWake *wake, KernelWakeWatch *watch, KernelWakePoint *point);
// For temporary watches on a long-lived point with no independent subscriptions.
// Disarm this process only when the last watch of that point is removed.
void kernel_wake_unwatch_and_disarm(KernelWake *wake, KernelWakeWatch *watch);
// This process may wait for `point`: what it waits for was not ready.
void kernel_wake_arm(KernelWake *wake, KernelWakePoint *point);
// This process no longer needs notifications from `point`.
void kernel_wake_disarm(KernelWake *wake, KernelWakePoint *point);
// The instance's memory is [base, base + size) in this process, laid out alike in every process of
// the instance: a point in it can be named across processes (kernel_wake_direct_wait).
void kernel_wake_set_shared(KernelWake *wake, const void *base, size_t size);
// A guest thread whose wait is for `point` (its blocker on that point's watch's queue, and maybe on
// queues of this process; armed, and found not ready), or with `point` NULL for points of the
// instance's and maybe this process's queues, sleeps here rather than on `blocker`, so that a
// notifier in another process wakes it itself: one host wake-up, as Linux's, where the relay makes
// two (refactor/14-unix-sockets.md, 7.1). With the wake the notifier hands it the relay's part for
// the point it notified, which it does here: that point's queues in this process hear of it, its
// own blocker's among them. 1 when the wait is over: `blocker` signaled, a signal for the thread,
// or `deadline_ns` passed; 0 when it was not taken, or not for long (a slot is held a few
// milliseconds at most): the caller sleeps on `blocker` as it would have.
int kernel_wake_direct_wait(KernelWake *wake, KernelWakePoint *point, KernelThreadBlocker *blocker,
                            int64_t deadline_ns);
// What waiters of `point` wait for changed: GUEST_EVENT_IN, _HUP, _RDHUP and _ERR are the
// readers' side, GUEST_EVENT_OUT (and _HUP, _ERR) the writers'. Call with no lock held but the
// caller's own file locks.
void kernel_wake_notify(KernelWake *wake, KernelWakePoint *point, uint32_t events);

// The doorbell of guest process `pid` is free again: the process is gone.
void kernel_wake_process_gone(KernelWakeArea *area, int32_t pid);

#endif
