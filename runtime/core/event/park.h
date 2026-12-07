#ifndef ELF_RUNTIME_CORE_EVENT_PARK_H
#define ELF_RUNTIME_CORE_EVENT_PARK_H

// Park and redo (refactor/34-wasm.md section 7). A system call that has to wait for a file does
// not sleep where it found that out, on its own C stack. It leaves a waiter of its thread's on the
// file's queue and returns KERNEL_PARK; the dispatcher (core/syscall.c, run_call) lets go of the
// call's locks, waits for that waiter, and runs the whole call again. Nothing of the call's stays
// on a C stack while it waits, which is what a host with one thread for every guest thread (M:1,
// wasm) needs, and the call's locks are not held over the wait.
//
// The contract, as KERNEL_RESTART_EXCLUSIVE's: a call returns KERNEL_PARK only before it changed
// anything, or after it recorded what it did (kernel_park_progress), which the run again then
// carries on from. A waiter is the thread's while the call is parked, and only one: a call parks
// on one queue.
//
// Who may park: the place that knows the call has done nothing it cannot do again says so
// (kernel_park_open), and a wait under it parks; any other wait sleeps where it is. Each wait that
// still sleeps where it is is one a host with one thread cannot have (34-wasm.md section 7.2).

#include "core/event/waiter.h"

#include <stdint.h>

struct KernelTask;

// What a call that does not return yet returns (no Linux errno is so large); with
// KERNEL_RESTART_EXCLUSIVE in core/event/kernel_lock.h.
enum { KERNEL_PARK = -0x7ffe };

typedef struct KernelPark {
    KernelThreadBlocker blocker;
    KernelWaiter waiter;
    KernelWaiterQueue *queue; // the queue the waiter is on, while the call is parked
    int64_t deadline_ns;      // monotonic; < 0 none
    // What the call did before it parked (kernel_park_progress): the run again goes on from there.
    int64_t progress;
    // What keeps q alive while the call is parked: the open file it waits on (kernel_park_keep).
    void *kept;
    void (*release)(void *kept);
    unsigned ready : 1;  // blocker initialized
    unsigned open : 1;   // a wait now may park (kernel_park_open)
    unsigned redo : 1;   // the call runs again after a park
} KernelPark;

// Opens and closes the window in which a wait of the current thread parks rather than sleeps.
// Returns whether it was open before, for kernel_park_close.
int kernel_park_open(struct KernelTask *task);
void kernel_park_close(struct KernelTask *task, int was_open);
int kernel_park_may(const struct KernelTask *task);

// The thread's waiter for a park on q with the given interest; it is not on q yet. The caller adds
// it (kernel_wq_add), looks once more, and either returns KERNEL_PARK (kernel_park_hold) or takes
// it off again (kernel_wq_remove).
KernelWaiter *kernel_park_waiter(struct KernelTask *task, uint32_t interest);
// The call parks: its waiter is on q, and stays there until the wait ends. Returns KERNEL_PARK.
int64_t kernel_park_hold(struct KernelTask *task, KernelWaiterQueue *q, int64_t deadline_ns);

// The parked call's queue belongs to `kept` (an open file), which the call lets go of when it
// returns: the park holds it, through one reference of its own, until the call is over, and lets
// go of it with release(kept).
void kernel_park_keep(struct KernelTask *task, void *kept, void (*release)(void *kept));

// What the parked call did (bytes written, say), which it reads back when it runs again
// (kernel_park_redo) and the wait's end returns if a signal ends it.
void kernel_park_progress(struct KernelTask *task, int64_t done);
// When the call runs again after a park: what it recorded, else -1.
int64_t kernel_park_redo(const struct KernelTask *task);

// The dispatcher's part, with no lock of the call's held: waits for the parked call's waiter, a
// signal for the thread or the deadline, and takes the waiter off its queue. Returns 0 (run the
// call again; a deadline counts as a wake-up) or -LINUX_EINTR.
int kernel_park_wait(struct KernelTask *task);
// Whether the call has anything of a park to end: what the dispatcher asks after every call.
static inline int kernel_park_busy(const KernelPark *park) { return park->queue || park->kept || park->redo; }

// The call is over, parked or not: forgets its progress, and takes a waiter a caller left on its
// queue off (a caller that got KERNEL_PARK and did not return it) and lets go of what it kept.
void kernel_park_done(struct KernelTask *task);

// The thread ends (kernel_task_release).
void kernel_park_release(struct KernelTask *task);

#endif
