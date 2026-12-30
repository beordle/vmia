#ifndef ELF_RUNTIME_CORE_EVENT_PARK_H
#define ELF_RUNTIME_CORE_EVENT_PARK_H

// Park and redo (refactor/34-wasm.md section 7). A system call that has to wait does not sleep
// where it found that out, on its own C stack. It leaves its thread's waiters on the queues it
// waits for and returns KERNEL_PARK; the dispatcher (core/syscall.c, run_call) lets go of the
// call's locks, waits (kernel_park_wait), takes the locks again and runs the whole call again.
// Nothing of the call's stays on a C stack while it waits, which is what a host that cannot block
// a thread needs (M:1, wasm): there the dispatcher returns KERNEL_PARK instead of waiting, and the
// scheduler (core/sched/sched.h) runs another thread until the wait is over.
//
// A wait, whatever waits, is the same four things, which the thread's KernelPark holds:
//   - the queues it waits on, each with a waiter of the thread's (one for a pipe; one or two for
//     each descriptor of a poll), and what keeps each queue alive (an open file);
//   - host resources it waits on too (KernelHostWait: a host file, through the host's poller), or
//     a word in memory the instance shares, until it is no longer what the call saw (wait4's);
//   - when it ends anyway: the call's own timeout, fixed when the call first ran
//     (kernel_park_timeout, as Linux's restart_block), and wake-ups of the call's (a timer);
//   - what it did before it parked (kernel_park_progress), or an object it made that the run
//     again takes back (kernel_park_keep, kernel_park_reclaim: a FIFO's end that waits for the
//     other).
//
// The contract, as KERNEL_RESTART_EXCLUSIVE's: a call returns KERNEL_PARK only before it changed
// anything, or after it recorded what it did. Whatever wakes the thread, the call runs again and
// decides for itself: a signal it can take is the call's to see (kernel_park_hold returns EINTR
// rather than park when there is one), a timeout the call's to find passed.
//
// A fork's child lets go of its other threads' parked calls (kernel_task_release), whose threads it
// does not have: what they kept of the process's own goes with them. What is the instance's, a
// record in its shared memory, is still the parent's waiting thread's: its release looks whose it
// is (the instance's processes->self), as an object's holders are counted by process.
//
// Who may park: the place that knows the call has done nothing it cannot do again says so
// (kernel_park_open), and a wait under it parks; any other wait sleeps where it is. Each wait that
// still sleeps where it is is one a host that cannot block a thread cannot have (34-wasm.md 7.2).

#include "core/event/waiter.h"

#include <stddef.h>
#include <stdint.h>

struct KernelTask;
struct KernelHostWait;

// What a call that does not return yet returns (no Linux errno is so large); with
// KERNEL_RESTART_EXCLUSIVE in core/event/kernel_lock.h.
enum { KERNEL_PARK = -0x7ffe };

// One queue the call waits on, and what keeps it alive (released with release(kept)).
typedef struct KernelParkWait {
    KernelWaiter waiter;
    KernelWaiterQueue *queue; // NULL: the entry only keeps `kept`
    void *kept;
    void (*release)(void *kept);
} KernelParkWait;

// The host's sleep on host resources, the blocker and a deadline (KernelHostPollOps.wait_native).
typedef void (*KernelParkNativeWait)(struct KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker,
                                     int64_t deadline_ns);

// The host's sleep on a word until it is not `seen`, a signal `task` can take, or the monotonic time
// `deadline_ns` (< 0: none): KernelProcessTableHost.wait, HostThread.wait_signal. It lets go of
// what the host holds during a system call itself.
typedef int (*KernelParkWordWait)(void *context, struct KernelTask *task, _Atomic uint32_t *word, uint32_t seen,
                                  int64_t deadline_ns);

// A hold (refactor/35-exec-phases.md, section 4): a thread stopped where it is, out of any system
// call, at a safe point (kernel_signal_hold) or for its tracer, asks the kernel once whether it may
// go on; while it may not, this is what to wait for before it asks again: *word no longer `seen`,
// or the monotonic time `deadline_ns` (< 0: none), by `wait`. A host that sleeps in place does
// that (kernel_hold_wait); a scheduler of M:1 runs another thread meanwhile.
typedef struct KernelHoldWait {
    KernelParkWordWait wait;
    void *context;
    _Atomic uint32_t *word;
    uint32_t seen;
    int64_t deadline_ns;
} KernelHoldWait;

// Sleeps in place for what `wait` says, with the thread's locks let go of meanwhile.
void kernel_hold_wait(struct KernelTask *task, const KernelHoldWait *wait);

typedef struct KernelParkKept {
    void *object;
    void (*release)(void *object);
    const void *tag;
} KernelParkKept;

typedef struct KernelPark {
    KernelThreadBlocker blocker;
    KernelParkWait *waits;
    size_t wait_count, wait_capacity;
    struct KernelHostWait *natives;
    size_t native_count, native_capacity;
    KernelParkNativeWait wait_native;
    KernelParkWordWait wait_word;
    void *word_context;
    _Atomic uint32_t *word;
    uint32_t word_seen;
    KernelParkKept *kept;
    size_t kept_count, kept_capacity;
    int64_t deadline_ns; // monotonic, when the wait ends anyway; < 0 none
    int64_t timeout_ns;  // the call's own end, fixed at its first run (kernel_park_timeout, _fixed)
    int64_t progress;    // kernel_park_progress
    int64_t parts_started; // kernel_park_parts: when the call first ran
    uint32_t part;         // kernel_park_part: the part the call is in
    // What else the wait registered, undone when it ends (kernel_park_finally).
    void (*finish)(void *context, uint64_t value);
    void *finish_context;
    uint64_t finish_value;
    unsigned ready : 1;       // blocker initialized
    unsigned open : 1;        // a wait now may park (kernel_park_open)
    unsigned redo : 1;        // the call runs again after a park
    unsigned has_timeout : 1; // timeout_ns is the call's
    unsigned has_parts : 1;   // part and parts_started are the call's
    // The call parked out of the dispatcher (M:1, core/sched/sched.h): the scheduler waits for it,
    // and its next run settles the park first (kernel_park_resume).
    unsigned away : 1;
} KernelPark;

// Opens and closes the window in which a wait of the current thread parks rather than sleeps.
// kernel_park_open returns whether it was open before, for kernel_park_close.
int kernel_park_open(struct KernelTask *task);
void kernel_park_close(struct KernelTask *task, int was_open);
int kernel_park_may(const struct KernelTask *task);

// The thread's blocker, which the waiters of a park name.
KernelThreadBlocker *kernel_park_blocker(struct KernelTask *task);
// Room for `count` waits (on the thread's blocker), and for `natives` host waits, for the call to
// fill: it adds each waiter to its queue itself, looks once more, and then either parks
// (kernel_park_hold, with how many of each it used) or takes them off (kernel_park_drop). Only
// when no wait is held. NULL without memory.
KernelParkWait *kernel_park_reserve(struct KernelTask *task, size_t count);
struct KernelHostWait *kernel_park_reserve_native(struct KernelTask *task, size_t natives);
// The call parks on the waits and host waits it filled, until deadline_ns (< 0: none) at the
// latest. Returns KERNEL_PARK, or -LINUX_EINTR after dropping them when the thread can take a
// signal now.
int64_t kernel_park_hold(struct KernelTask *task, size_t waits, size_t natives, KernelParkNativeWait wait_native,
                         int64_t deadline_ns);
// The call parks until *word is no longer `seen` (wait_word sleeps on it), or `deadline_ns`
// (monotonic; < 0: none). Returns KERNEL_PARK, or -LINUX_EINTR when the thread can take a signal now.
int64_t kernel_park_hold_word(struct KernelTask *task, KernelParkWordWait wait_word, void *context,
                              _Atomic uint32_t *word, uint32_t seen, int64_t deadline_ns);
// The same for a wait only the thread's end interrupts, as Linux's TASK_KILLABLE (execve's for the
// other threads): -LINUX_EINTR only when the thread is to end (kernel_signal_fatal_pending). A
// signal it could take does not end the wait: the call runs again, and parks again.
int64_t kernel_park_hold_word_killable(struct KernelTask *task, KernelParkWordWait wait_word, void *context,
                                       _Atomic uint32_t *word, uint32_t seen, int64_t deadline_ns);
// The same for a wait nothing but its end finishes, as Linux's TASK_UNINTERRUPTIBLE (a vfork
// child's execve past the point of no return, for its new worker): always KERNEL_PARK.
int64_t kernel_park_hold_word_uninterruptible(struct KernelTask *task, KernelParkWordWait wait_word, void *context,
                                              _Atomic uint32_t *word, uint32_t seen, int64_t deadline_ns);
// Takes the reserved waits off their queues and lets go of what they keep.
void kernel_park_drop(KernelParkWait *waits, size_t count);

// The call's own timeout, `relative_ns` from when it first ran (< 0: none): the monotonic time it
// ends, the same when it runs again.
int64_t kernel_park_timeout(struct KernelTask *task, int64_t relative_ns);
// The same for a time on a clock of the call's own (a relative sleep's end on CLOCK_BOOTTIME):
// `end` when the call first runs, and that value again when it runs again.
int64_t kernel_park_fixed(struct KernelTask *task, int64_t end);

// What the parked wait registered besides its waiters (epoll's record of a waiter in a shared
// instance): finish(context, value) undoes it when the wait ends, before the waiters come off.
void kernel_park_finally(struct KernelTask *task, void (*finish)(void *context, uint64_t value), void *context,
                         uint64_t value);

// `object` (an open file, the end of a FIFO the call opened) stays the parked call's until the call
// is over, or until its run again takes it back (kernel_park_reclaim with the same tag).
int kernel_park_keep(struct KernelTask *task, void *object, void (*release)(void *object), const void *tag);
void *kernel_park_reclaim(struct KernelTask *task, const void *tag);
void *kernel_park_kept(const struct KernelTask *task, const void *tag); // it stays the park's

// What the parked call did (bytes written, say), which it reads back when it runs again.
void kernel_park_progress(struct KernelTask *task, int64_t done);
// When the call runs again after a park: what it recorded, else -1.
int64_t kernel_park_redo(const struct KernelTask *task);
int kernel_park_again(const struct KernelTask *task);

// A call made of parts, each of which may park with progress of its own (sendmmsg, recvmmsg: a
// message each). kernel_park_parts, where the call begins: the part it parked in, which it goes on
// with when it runs again (0 when it first runs), and in *started (if not NULL) the monotonic time
// it first ran. kernel_park_part, where part `part` begins after the one before ended: what that
// one recorded (its progress, its own timeout) is forgotten, and the new part's waits are a first
// run's. A part that parks then parks the call, with the parts before it done for good.
uint32_t kernel_park_parts(struct KernelTask *task, int64_t *started);
void kernel_park_part(struct KernelTask *task, uint32_t part);

// The dispatcher's part. kernel_park_wait, with no lock of the call's held, waits for a waiter,
// a host resource, a signal for the thread or the deadline. kernel_park_settle, with the locks
// again, takes the waiters off and lets go of what they kept: the call then runs again.
void kernel_park_wait(struct KernelTask *task);
void kernel_park_settle(struct KernelTask *task);
// M:1 (core/sched/sched.h, refactor/36-scheduler.md): instead of kernel_park_wait, the dispatcher
// returns KERNEL_PARK with no lock held and the scheduler runs other threads; the host calls the
// same system call again once the scheduler finds the wait over, and kernel_park_resume, with the
// call's locks, settles it then, as kernel_park_settle after kernel_park_wait. Inline: the
// dispatcher asks on every call.
static inline void kernel_park_resume(KernelPark *park, struct KernelTask *task) {
    if (__builtin_expect(park->away, 0)) kernel_park_settle(task); // clears `away`
}
// Whether the call has anything of a park to end: what the dispatcher asks after every call.
static inline int kernel_park_busy(const KernelPark *park) {
    return park->wait_count || park->kept_count || park->redo || park->has_timeout || park->has_parts ||
           park->finish || park->wait_word || park->away;
}
// The call is over: forgets its progress, parts and timeout, takes off waits a caller left (one that
// got KERNEL_PARK and did not return it) and lets go of what it kept.
void kernel_park_done(struct KernelTask *task);

// The thread ends (kernel_task_release).
void kernel_park_release(struct KernelTask *task);

#endif
