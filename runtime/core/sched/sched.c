#include "core/sched/sched.h"

#include "core/event/kernel_lock.h"
#include "core/task/clock.h"
#include "core/instance/record_mm.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// How many slices may run before the host is asked what it finished, while threads can run.
enum { POLL_SLICES = 32, MAX_KICK_BATCH = 64 };

KernelSchedModel kernel_sched_model(KernelSchedCaps caps) {
    return caps.can_block ? KERNEL_SCHED_IN_PLACE : KERNEL_SCHED_M_TO_1;
}

void kernel_sched_init(KernelSched *sched, const KernelSchedHost *host, KernelSchedRun run, void *context) {
    *sched = (KernelSched){.host = host, .run = run, .run_context = context};
    kernel_mutex_init(&sched->lock);
    kernel_cond_init(&sched->wakeup);
    atomic_init(&sched->runnable_count, 0);
    atomic_init(&sched->slices, 0);
    atomic_init(&sched->signals_pending, 0);
}

void kernel_sched_destroy(KernelSched *sched) {
    free(sched->natives);
    kernel_cond_destroy(&sched->wakeup);
    kernel_mutex_destroy(&sched->lock);
    *sched = (KernelSched){0};
}

int kernel_sched_has_runnable(const KernelSched *sched) {
    return atomic_load_explicit(&sched->runnable_count, memory_order_relaxed) > 0;
}

int kernel_sched_needs_service(KernelSched *sched) {
    kernel_mutex_lock(&sched->lock);
    int pending = sched->threads > sched->running || sched->timers || sched->watches;
    kernel_mutex_unlock(&sched->lock);
    return pending;
}

static int ready(KernelSchedThread *thread);

// A wall timer may have expired while the host descheduled the worker.
// Never defer an already due timer, signal, freeze or a changed passive word.
uint64_t kernel_sched_remaining(KernelSchedThread *thread, uint64_t budget_ns, uint64_t used_ns) {
    if (!used_ns || used_ns >= budget_ns || thread->lent) return 0;
    KernelSched *sched = thread->sched;
    uint64_t remaining = budget_ns - used_ns;
    kernel_mutex_lock(&sched->lock);
    if (sched->freezing || atomic_load_explicit(&sched->signals_pending, memory_order_acquire) ||
        thread->signals_seen != atomic_load_explicit(&thread->task->process->signal_events, memory_order_acquire))
        remaining = 0;
    for (KernelSchedWatch *w = sched->watches; remaining && w; w = w->next)
        if (atomic_load_explicit(w->word, memory_order_acquire) != w->seen) remaining = 0;
    for (KernelSchedThread *p = sched->passive; remaining && p; p = p->passive_next)
        if (ready(p)) remaining = 0;
    if (remaining && sched->timers) {
        int64_t now = kernel_clock_monotonic_ns();
        int64_t deadline = sched->timers->deadline_ns;
        if (deadline <= now) remaining = 0;
        else if ((uint64_t)(deadline - now) < remaining) remaining = (uint64_t)(deadline - now);
    }
    kernel_mutex_unlock(&sched->lock);
    return remaining;
}

// ---- Lists (caller holds sched->lock) -------------------------------------------------------------

static void unlink_thread(KernelSchedThread **head, KernelSchedThread **tail, KernelSchedThread *thread) {
    if (thread->prev) thread->prev->next = thread->next;
    else *head = thread->next;
    if (thread->next) thread->next->prev = thread->prev;
    else if (tail) *tail = thread->prev;
    thread->next = thread->prev = NULL;
}

// How long a thread runs before another that waits has its turn: Linux's slice (its base_slice on
// a machine of a few CPUs). A thread that slept starts this much behind the others at most.
enum { TURN_NS = 3 * 1000 * 1000 };

// Puts `thread` in the run queue by its virtual_ns: after its equals, or, in the middle of its turn,
// before them.
static void enqueue_locked(KernelSched *sched, KernelSchedThread *thread, int resumes) {
    KernelSchedThread *before = NULL; // the thread it goes in front of
    if (sched->runnable && thread->virtual_ns <= sched->virtual_ns) { // near the head: a woken thread's
        before = sched->runnable;
        while (before && (resumes ? before->virtual_ns < thread->virtual_ns : before->virtual_ns <= thread->virtual_ns))
            before = before->next;
    } else {
        KernelSchedThread *after = sched->runnable_tail;
        while (after && after->virtual_ns > thread->virtual_ns) before = after, after = after->prev;
    }
    thread->state = KERNEL_THREAD_RUNNABLE;
    thread->next = before;
    thread->prev = before ? before->prev : sched->runnable_tail;
    if (thread->prev) thread->prev->next = thread;
    else sched->runnable = thread;
    if (before) before->prev = thread;
    else sched->runnable_tail = thread;
    atomic_fetch_add_explicit(&sched->runnable_count, 1, memory_order_release);
}

static void end_turn(KernelSchedThread *thread) {
    thread->virtual_ns += thread->turn_ns;
    thread->turn_ns = 0;
}

// A thread whose wait is over. What it could have used while it slept it has not saved up, but for
// a turn: it runs before those that are at work, and cannot keep them from running.
static void push_runnable_locked(KernelSched *sched, KernelSchedThread *thread) {
    const uint64_t least = sched->virtual_ns > TURN_NS ? sched->virtual_ns - TURN_NS : 0;
    if (thread->virtual_ns < least) thread->virtual_ns = least;
    enqueue_locked(sched, thread, 0);
}

// A thread whose slice is over and that can run on: it stays at the head until its turn is over,
// unless one that woke has used less.
static void push_ran_locked(KernelSched *sched, KernelSchedThread *thread) {
    int resumes = thread->turn_ns < TURN_NS && !thread->gave_up;
    if (!resumes) end_turn(thread);
    if (thread->gave_up && sched->runnable_tail && thread->virtual_ns < sched->runnable_tail->virtual_ns)
        thread->virtual_ns = sched->runnable_tail->virtual_ns;
    enqueue_locked(sched, thread, resumes);
}

void kernel_sched_give_up(KernelSchedThread *thread) { thread->gave_up = 1; }

// A thread that asks for something over and over and gives its turn up each time (sched_yield, a loop
// around PAUSE) wants another to run. When none of the instance's is there to, the host's other work
// is: on a machine of its own sched_yield would let that run. So after a few such turns the worker
// lets go of its CPU for REST_NS before the next, unless something comes that it can run. Only while
// another thread is running, whose work it can be waiting for.
enum { UNTAKEN_TURNS = 4, REST_NS = 50000, SHORT_TURN_NS = 200000 };

static void count_untaken_locked(const KernelSched *sched, KernelSchedThread *thread, KernelSliceEnd end, int64_t ran_ns) {
    const int untaken = end == KERNEL_SLICE_YIELD && thread->gave_up && ran_ns < SHORT_TURN_NS && !sched->runnable;
    thread->untaken = untaken ? thread->untaken + 1 : 0;
}

static int rests_locked(const KernelSched *sched, const KernelSchedThread *thread) {
    return thread->untaken >= UNTAKEN_TURNS && thread == sched->runnable && !thread->next && sched->running;
}

static void push_running_locked(KernelSched *sched, KernelSchedThread *thread, uint32_t worker_id) {
    thread->state = KERNEL_THREAD_RUNNING;
    thread->worker_id = worker_id;
    thread->slice = ++sched->slices_begun;
    thread->prev = NULL;
    thread->next = sched->running_list;
    if (sched->running_list) sched->running_list->prev = thread;
    sched->running_list = thread;
    ++sched->running;
}

static unsigned signal_slot(const KernelProcess *process) {
    uintptr_t address = (uintptr_t)process;
    return (unsigned)((address >> 6) ^ (address >> 14) ^ (address >> 22)) % 64;
}

void kernel_sched_signal_changed(KernelSched *sched, const KernelProcess *process) {
    atomic_fetch_or_explicit(&sched->signals_pending, UINT64_C(1) << signal_slot(process), memory_order_release);
}

static void push_waiting_locked(KernelSched *sched, KernelSchedThread *thread) {
    KernelProcess *process = thread->task->process;
    KernelSchedThread **head = &sched->waiting[signal_slot(process)];
    thread->prev = NULL;
    thread->next = *head;
    if (*head) (*head)->prev = thread;
    *head = thread;
    const KernelPark *park = &thread->task->park;
    if (thread->state == KERNEL_THREAD_PARKED && park->native_count) {
        thread->native_link = &sched->native_waits;
        thread->native_next = sched->native_waits;
        if (thread->native_next) thread->native_next->native_link = &thread->native_next;
        sched->native_waits = thread;
    }
    if (thread->state == KERNEL_THREAD_HELD || park->wait_word ||
        (process->sched != sched && process->mn_sched != sched) ||
        (park->ready && park->blocker.wake_cb != kernel_sched_blocker_ready)) {
        thread->passive_link = &sched->passive;
        thread->passive_next = sched->passive;
        if (sched->passive) sched->passive->passive_link = &thread->passive_next;
        sched->passive = thread;
    }
}

static void wake_poller_if_needed(KernelSched *sched, int need_poller) {
    if (need_poller && sched->host && sched->host->wake_poller)
        sched->host->wake_poller(sched->host->context);
}

void kernel_sched_add(KernelSched *sched, KernelSchedThread *thread, KernelTask *task) {
    *thread = (KernelSchedThread){.task = task, .sched = sched};
    task->sched = thread;
    kernel_mutex_lock(&sched->lock);
    ++sched->threads;
    if (task->record.log) task->record.current.since = host_clock_monotonic_ns();
    thread->virtual_ns = sched->virtual_ns; // as one that has run
    push_runnable_locked(sched, thread);
    kernel_cond_signal(&sched->wakeup);
    int need_poller = sched->poller_active;
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, need_poller);
}

// ---- The time queue -------------------------------------------------------------------------------

static void timer_cancel_locked(KernelSched *sched, KernelSchedTimer *timer) {
    if (!timer->queued) return;
    for (KernelSchedTimer **link = &sched->timers; *link; link = &(*link)->next) {
        if (*link != timer) continue;
        *link = timer->next;
        break;
    }
    timer->next = NULL;
    timer->queued = 0;
}

static void timer_add_locked(KernelSched *sched, KernelSchedTimer *timer, int64_t deadline_ns,
                             void (*fire)(KernelSchedTimer *timer)) {
    timer_cancel_locked(sched, timer);
    timer->deadline_ns = deadline_ns;
    timer->fire = fire;
    KernelSchedTimer **link = &sched->timers;
    while (*link && (*link)->deadline_ns <= deadline_ns) link = &(*link)->next; // after equal ones
    timer->next = *link;
    *link = timer;
    timer->queued = 1;
}

void kernel_sched_timer_cancel(KernelSched *sched, KernelSchedTimer *timer) {
    kernel_mutex_lock(&sched->lock);
    timer_cancel_locked(sched, timer);
    kernel_mutex_unlock(&sched->lock);
}

void kernel_sched_timer_add(KernelSched *sched, KernelSchedTimer *timer, int64_t deadline_ns,
                            void (*fire)(KernelSchedTimer *timer)) {
    kernel_mutex_lock(&sched->lock);
    int64_t prev_earliest = sched->timers ? sched->timers->deadline_ns : -1;
    timer_add_locked(sched, timer, deadline_ns, fire);
    int earlier = (prev_earliest < 0 || deadline_ns < prev_earliest);
    int need_poller = earlier && sched->poller_active;
    if (earlier) kernel_cond_broadcast(&sched->wakeup);
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, need_poller);
}

static void check_wait_locked(KernelSched *sched, KernelSchedThread *thread);

void kernel_sched_timer_end(KernelSched *sched, KernelSchedTimer *timer) {
    kernel_mutex_lock(&sched->lock);
    timer_cancel_locked(sched, timer);
    while (timer->firing) {
        kernel_mutex_unlock(&sched->lock);
        host_thread_yield();
        kernel_mutex_lock(&sched->lock);
        timer_cancel_locked(sched, timer); // `fire` may have added it again
    }
    kernel_mutex_unlock(&sched->lock);
}

// Pops due timers under sched->lock and fires each with the lock released. One after another: a timer
// that is off the queue may be added again by another worker at once, which needs its `next`.
static void fire_due_locked(KernelSched *sched, int64_t now) {
    while (sched->timers && sched->timers->deadline_ns <= now) {
        KernelSchedTimer *timer = sched->timers;
        sched->timers = timer->next;
        timer->next = NULL;
        timer->queued = 0;
        // An embedded deadline must never escape this lock: a concurrent
        // notification could rearm or retire its owner before a callback ran.
        if (!timer->fire) {
            KernelSchedThread *thread = (KernelSchedThread *)((char *)timer - offsetof(KernelSchedThread, timer));
            thread->due = 1;
            check_wait_locked(sched, thread);
            continue;
        }
        void (*fire)(KernelSchedTimer *) = timer->fire;
        ++timer->firing;
        kernel_mutex_unlock(&sched->lock);
        fire(timer); // may add timers again
        kernel_mutex_lock(&sched->lock);
        --timer->firing; // kernel_sched_timer_end waits for this
    }
}

// ---- Word watches ---------------------------------------------------------------------------------

static void watch_cancel_locked(KernelSched *sched, KernelSchedWatch *watch) {
    if (!watch->queued) return;
    for (KernelSchedWatch **link = &sched->watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        break;
    }
    watch->next = NULL;
    watch->queued = 0;
}

void kernel_sched_watch_cancel(KernelSched *sched, KernelSchedWatch *watch) {
    kernel_mutex_lock(&sched->lock);
    watch_cancel_locked(sched, watch);
    kernel_mutex_unlock(&sched->lock);
}

void kernel_sched_watch_add(KernelSched *sched, KernelSchedWatch *watch, _Atomic uint32_t *word, uint32_t seen,
                            void (*fire)(KernelSchedWatch *watch)) {
    kernel_mutex_lock(&sched->lock);
    watch_cancel_locked(sched, watch);
    watch->word = word;
    watch->seen = seen;
    watch->fire = fire;
    watch->next = sched->watches;
    sched->watches = watch;
    watch->queued = 1;
    int moved = atomic_load_explicit(word, memory_order_acquire) != seen;
    int need_poller = moved && sched->poller_active;
    if (moved) kernel_cond_broadcast(&sched->wakeup);
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, need_poller);
}

// Fires the watches whose word moved with sched->lock released.
static void fire_moved_locked(KernelSched *sched) {
    KernelSchedWatch *moved = NULL;
    for (KernelSchedWatch **link = &sched->watches; *link;) {
        KernelSchedWatch *watch = *link;
        if (atomic_load_explicit(watch->word, memory_order_acquire) == watch->seen) {
            link = &watch->next;
            continue;
        }
        *link = watch->next;
        watch->queued = 0;
        watch->next = moved;
        moved = watch;
    }
    if (!moved) return;
    kernel_mutex_unlock(&sched->lock);
    while (moved) {
        KernelSchedWatch *watch = moved;
        moved = watch->next;
        watch->next = NULL;
        watch->fire(watch); // may add watches again, this one among them
    }
    kernel_mutex_lock(&sched->lock);
}

// ---- Waits ----------------------------------------------------------------------------------------

static uint32_t signal_events(const KernelTask *task) {
    return atomic_load_explicit(&task->process->signal_events, memory_order_acquire);
}

// Whether a parked or held thread is to look again. Early is harmless (the call or the hold looks
// and stops again); late is not.
static int ready(KernelSchedThread *thread) {
    KernelTask *task = thread->task;
    if (thread->due) return REC_TIMER;
    if (__atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE)) return REC_STOP;
    if (signal_events(task) != thread->signals_seen) return REC_SIGNAL;
    if (thread->state == KERNEL_THREAD_HELD)
        return atomic_load_explicit(thread->hold.word, memory_order_acquire) != thread->hold.seen;
    const KernelPark *park = &task->park;
    if (park->wait_word) return atomic_load_explicit(park->word, memory_order_acquire) != park->word_seen;
    // Only sample the signal bit. Reset, event consumption and callbacks still use
    // the blocker lock, and a parked task cannot destroy it while on this list.
    return park->ready && atomic_load_explicit(&park->blocker.signaled, memory_order_acquire) ? REC_IO : 0;
}

static void stop_locked(KernelSched *sched, KernelSchedThread *thread, KernelThreadState state) {
    KernelTask *task = thread->task;
    thread->state = state;
    thread->due = 0;
    int64_t deadline = state == KERNEL_THREAD_HELD ? thread->hold.deadline_ns : task->park.deadline_ns;
    if (deadline >= 0) timer_add_locked(sched, &thread->timer, deadline, NULL);
    if (task->record.log) record_step(task, state == KERNEL_THREAD_HELD ? REC_HOLD : REC_PARK, deadline);
    push_waiting_locked(sched, thread);
    // A producer can publish while this task is RUNNING, before registration.
    check_wait_locked(sched, thread);
}

static void check_wait_locked(KernelSched *sched, KernelSchedThread *thread) {
    if (thread->polled) return;
    int reason = ready(thread);
    if (!reason) return;
    if (thread->task->record.log) record_step(thread->task, REC_READY, reason);
    unlink_thread(&sched->waiting[signal_slot(thread->task->process)], NULL, thread);
    if (thread->native_link) {
        *thread->native_link = thread->native_next;
        if (thread->native_next) thread->native_next->native_link = thread->native_link;
        thread->native_link = NULL;
        thread->native_next = NULL;
    }
    if (thread->passive_link) {
        *thread->passive_link = thread->passive_next;
        if (thread->passive_next) thread->passive_next->passive_link = thread->passive_link;
        thread->passive_link = NULL;
        thread->passive_next = NULL;
    }
    timer_cancel_locked(sched, &thread->timer);
    thread->due = 0;
    push_runnable_locked(sched, thread);
}

// Wait registration pins the blocker until removal. A late or duplicate
// callback must still find a parked task and a currently asserted level.
void kernel_sched_blocker_ready(void *context, uint32_t events) {
    (void)events;
    KernelSchedThread *thread = context;
    KernelSched *sched = thread->sched;
    kernel_mutex_lock(&sched->lock);
    int poll = 0;
    if (thread->state == KERNEL_THREAD_PARKED) {
        check_wait_locked(sched, thread);
        if (thread->state == KERNEL_THREAD_RUNNABLE) {
            if (thread->pinned) kernel_cond_broadcast(&sched->wakeup);
            else kernel_cond_signal(&sched->wakeup);
        }
        poll = sched->poller_active;
    }
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, poll);
}

static void wake_ready_locked(KernelSched *sched) {
    uint64_t mask = atomic_load_explicit(&sched->signals_pending, memory_order_acquire);
    if (mask) mask = atomic_exchange_explicit(&sched->signals_pending, 0, memory_order_acquire);
    while (mask) {
        unsigned slot = (unsigned)__builtin_ctzll(mask);
        mask &= mask - 1;
        for (KernelSchedThread *thread = sched->waiting[slot], *next; thread; thread = next) {
            next = thread->next;
            check_wait_locked(sched, thread);
        }
    }
    for (KernelSchedThread *thread = sched->passive, *next; thread; thread = next) {
        next = thread->passive_next;
        check_wait_locked(sched, thread);
    }
}

// While the host borrows a native array its owner cannot resume, even
// on timeout or signal. Recheck those owners once when the borrow ends.
static void finish_poll_locked(KernelSched *sched) {
    sched->poller_active = 0;
    for (KernelSchedThread *thread = sched->native_waits, *next; thread; thread = next) {
        next = thread->native_next;
        if (!thread->polled) continue;
        thread->polled = 0;
        check_wait_locked(sched, thread);
    }
    wake_ready_locked(sched);
}

static const KernelSchedNative *collect_natives_locked(KernelSched *sched, size_t *count) {
    size_t used = 0;
    for (KernelSchedThread *thread = sched->native_waits; thread; thread = thread->native_next) {
        KernelPark *park = &thread->task->park;
        if (thread->state != KERNEL_THREAD_PARKED || !park->native_count) continue;
        if (used == sched->native_capacity) {
            size_t grown = used ? used * 2 : 4;
            KernelSchedNative *bigger = realloc(sched->natives, grown * sizeof(*bigger));
            if (!bigger) break; // the rest look again at their deadlines, or once memory allows
            sched->natives = bigger;
            sched->native_capacity = grown;
        }
        thread->polled = sched->poller_active != 0;
        sched->natives[used++] = (KernelSchedNative){park->natives, park->native_count, &park->blocker};
    }
    *count = used;
    return sched->natives;
}

const KernelSchedNative *kernel_sched_natives(KernelSched *sched, size_t *count) {
    kernel_mutex_lock(&sched->lock);
    const KernelSchedNative *natives = collect_natives_locked(sched, count);
    kernel_mutex_unlock(&sched->lock);
    return natives;
}

// ---- Cross-worker notifications & kicking ---------------------------------------------------------

static int can_run_locked(const KernelSched *sched) {
    return !sched->host || !sched->host->parallelism ||
           sched->running - sched->lent < sched->host->parallelism;
}

void kernel_sched_notify(KernelSched *sched) {
    kernel_mutex_lock(&sched->lock);
    // Direct blockers already queued their owners. A returning worker will
    // check pending signal buckets and passive words under this lock.
    if (!can_run_locked(sched)) {
        kernel_mutex_unlock(&sched->lock);
        return;
    }
    wake_ready_locked(sched);
    if (sched->runnable || !sched->threads || sched->watches) kernel_cond_broadcast(&sched->wakeup);
    int need_poller = sched->poller_active;
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, need_poller);
}

void kernel_sched_kick(KernelSched *sched, const KernelProcess *process) {
    if (!sched->host || !sched->host->kick_worker) return;
    uint32_t workers[MAX_KICK_BATCH];
    size_t n = 0;
    kernel_mutex_lock(&sched->lock);
    for (KernelSchedThread *t = sched->running_list; t && n < MAX_KICK_BATCH; t = t->next) {
        if (!process || t->task->process == process) workers[n++] = t->worker_id;
    }
    kernel_mutex_unlock(&sched->lock);
    for (size_t i = 0; i < n; ++i) sched->host->kick_worker(sched->host->context, workers[i]);
}

int kernel_sched_show(KernelSched *sched, void (*show)(void *context, const KernelSchedThread *thread), void *context) {
    int locked = kernel_mutex_trylock(&sched->lock);
    for (const KernelSchedThread *t = sched->running_list; t; t = t->next) show(context, t);
    for (const KernelSchedThread *t = sched->runnable; t; t = t->next) show(context, t);
    for (size_t slot = 0; slot < sizeof sched->waiting / sizeof *sched->waiting; ++slot)
        for (const KernelSchedThread *t = sched->waiting[slot]; t; t = t->next) show(context, t);
    if (locked) kernel_mutex_unlock(&sched->lock);
    return locked;
}

// Only a parked call's word: its thread waits by the scheduler, never in place.
static int wait_by_scheduler(void *context, KernelTask *task, _Atomic uint32_t *word, uint32_t seen,
                             int64_t deadline_ns) {
    (void)context, (void)task, (void)word, (void)seen, (void)deadline_ns;
    return -LINUX_ENOSYS;
}

int64_t kernel_sched_barrier(KernelTask *task, int all) {
    KernelSched *sched = task->sched->sched;
    // The slices that ran as the call was first made; those that began since are not waited for.
    const int64_t before = kernel_park_redo(task);
    kernel_mutex_lock(&sched->lock);
    const uint64_t last = before >= 0 ? (uint64_t)before : sched->slices_begun;
    const uint32_t ended = atomic_load_explicit(&sched->slices_ended, memory_order_acquire);
    int runs = 0;
    // A thread that lent its worker is in the kernel, and takes a lock before it leaves.
    for (const KernelSchedThread *t = sched->running_list; t && !runs; t = t->next)
        runs = t->task != task && !t->lent && t->slice <= last && (all || t->task->process == task->process);
    kernel_mutex_unlock(&sched->lock);
    if (!runs) return 0;
    if (before < 0) kernel_sched_kick(sched, all ? NULL : task->process);
    kernel_park_progress(task, (int64_t)last);
    return kernel_park_hold_word_uninterruptible(task, wait_by_scheduler, NULL, &sched->slices_ended, ended, -1);
}

// ---- Freezing -------------------------------------------------------------------------------------

void kernel_sched_freeze(KernelSched *sched, KernelProcess *process,
                         void (*frozen)(void *context, KernelProcess *process), void *context) {
    kernel_mutex_lock(&sched->lock);
    sched->freezing = process;
    sched->frozen = frozen;
    sched->frozen_context = context;
    kernel_mutex_unlock(&sched->lock);

    kernel_signal_freeze_begin(process);
    kernel_sched_kick(sched, process);
    kernel_sched_notify(sched);
}

static void end_freeze_locked(KernelSched *sched) {
    KernelProcess *process = sched->freezing;
    if (!process || !kernel_signal_frozen(process)) return;
    void (*frozen)(void *, KernelProcess *) = sched->frozen;
    void *context = sched->frozen_context;
    sched->freezing = NULL;
    sched->frozen = NULL;
    kernel_mutex_unlock(&sched->lock);
    frozen(context, process);
    kernel_mutex_lock(&sched->lock);
}

// ---- Running --------------------------------------------------------------------------------------

void kernel_sched_lend_worker(KernelTask *task) {
    KernelSchedThread *thread = task ? task->sched : NULL;
    if (!thread || !thread->sched) return;
    KernelSched *sched = thread->sched;
    const KernelSchedHost *host = sched->host;
    if (!host || !host->ensure_workers || !host->parallelism) return;

    // Keep the thread on running_list for kicks, freeze and teardown. Its
    // native stack still owns the request and must finish it exactly once.
    kernel_mutex_lock(&sched->lock);
    if (thread->state != KERNEL_THREAD_RUNNING || thread->lent) {
        kernel_mutex_unlock(&sched->lock);
        return;
    }
    if (task->record.log) record_step(task, REC_LEND, 0);
    thread->lent = 1;
    size_t target = host->parallelism + ++sched->lent;
    int grow = sched->workers_active < target;
    kernel_cond_signal(&sched->wakeup);
    int polling = sched->poller_active;
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, polling);
    if (grow) host->ensure_workers(host->context, target);
}

int kernel_sched_step_worker(KernelSched *sched, uint32_t worker_id, int64_t *deadline_ns) {
    kernel_mutex_lock(&sched->lock);
    if (!sched->threads) {
        kernel_mutex_unlock(&sched->lock);
        return -1;
    }
    int64_t began;
    KernelSchedThread *thread;
    for (int rested = 0;; rested = 1) {
        // What may wake a thread first (a timer, a watch, the end of a freeze, which may thaw), then the
        // look.
        began = kernel_clock_monotonic_ns();
        fire_due_locked(sched, began);
        fire_moved_locked(sched);
        end_freeze_locked(sched);
        wake_ready_locked(sched);
        thread = can_run_locked(sched) ? sched->runnable : NULL;
        while (thread && !kernel_sched_may_run_on(thread, worker_id, began)) thread = thread->next;
        if (!thread || rested || !rests_locked(sched, thread)) break;
        kernel_cond_wait_ns(&sched->wakeup, &sched->lock, REST_NS);
    }
    if (!thread) {
        *deadline_ns = sched->timers ? sched->timers->deadline_ns : -1;
        // A word that moved since the look (a callback's change of another's): the host only looks.
        for (KernelSchedWatch *watch = sched->watches; watch; watch = watch->next)
            if (atomic_load_explicit(watch->word, memory_order_acquire) != watch->seen) *deadline_ns = 0;
        kernel_mutex_unlock(&sched->lock);
        return 0;
    }
    unlink_thread(&sched->runnable, &sched->runnable_tail, thread);
    atomic_fetch_sub_explicit(&sched->runnable_count, 1, memory_order_relaxed);
    push_running_locked(sched, thread, worker_id);
    if (thread->pinned_until && thread->pinned_until <= began) kernel_sched_unpin(thread);
    if (thread->virtual_ns > sched->virtual_ns) sched->virtual_ns = thread->virtual_ns;
    thread->gave_up = 0;
    unsigned depth = thread->task->record.log ? (unsigned)atomic_load(&sched->runnable_count) : 0;
    int more_runnable = (sched->runnable != NULL);
    int need_poller = more_runnable && sched->poller_active;
    if (more_runnable) kernel_cond_signal(&sched->wakeup);
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, need_poller);

    KernelTask *task = thread->task;
    if (task->record.log) record_step(task, REC_RUN, worker_id);
    if (thread->blocked) {
        kernel_block_end(task);
        thread->blocked = 0;
    }
    atomic_fetch_add_explicit(&sched->slices, 1, memory_order_relaxed);
    // Catch a signal arriving after a syscall checks for it but before the thread joins the wait list.
    thread->signals_seen = signal_events(task);
    int account = sched->host && sched->host->cpu_worker;
    thread->slice_reason = 0;
    if (account) kernel_cpu_slice_begin(task, sched->host->cpu_worker());
    KernelSliceEnd end;
    if (task->record.log || record_producer.identity) {
        RecordProducer previous = record_producer;
        const RecordEvent *e = &task->record.current;
        record_producer = task->record.log ?
            (RecordProducer){task->record.log->session, e->identity, e->pid, e->tid} : (RecordProducer){0};
        MmMetrics metrics = {.owner = task};
        if (task->record.log && task->record.log->full) metrics.clock_ns = host_clock_monotonic_ns;
        MmMetrics *outer = mm_metrics;
        mm_metrics = task->record.log ? &metrics : NULL;
        end = sched->run(sched->run_context, thread);
        mm_metrics = outer;
        record_producer = previous;
        if (end != KERNEL_SLICE_GONE) record_vma(task, &metrics);
    } else end = sched->run(sched->run_context, thread);
    if (account && end != KERNEL_SLICE_GONE) {
        uint64_t cpu_ns = kernel_cpu_slice_end(task);
        if (task->record.log) {
            unsigned reason = end == KERNEL_SLICE_PARKED ? REC_SLICE_PARK :
                              end == KERNEL_SLICE_HELD ? REC_SLICE_HOLD : thread->slice_reason;
            record_slice(task, cpu_ns, reason, depth);
        }
    }
    // A sched_yield its worker did not end the slice at is over with the slice.
    if (end != KERNEL_SLICE_GONE) task->yield_slice = 0;
    if ((end == KERNEL_SLICE_PARKED || end == KERNEL_SLICE_HELD) && !thread->blocked) {
        kernel_block_begin(task);
        thread->blocked = 1;
    }

    const int64_t ran_ns = end == KERNEL_SLICE_GONE ? 0 : kernel_clock_monotonic_ns() - began;
    kernel_mutex_lock(&sched->lock);
    // A thread that lent its worker waited meanwhile: that is no CPU time of its.
    if (ran_ns > 0 && !thread->lent) {
        thread->turn_ns += (uint64_t)ran_ns;
        thread->cpu_ns += (uint64_t)ran_ns;
    }
    unlink_thread(&sched->running_list, NULL, thread);
    --sched->running;
    atomic_fetch_add_explicit(&sched->slices_ended, 1, memory_order_release);
    if (thread->lent) {
        thread->lent = 0;
        --sched->lent;
    }
    if (end != KERNEL_SLICE_GONE) count_untaken_locked(sched, thread, end, ran_ns);
    switch (end) {
    case KERNEL_SLICE_YIELD:
        if (task->record.log) record_step(task, REC_YIELD, 0);
        push_ran_locked(sched, thread);
        break;
    case KERNEL_SLICE_PARKED:
    case KERNEL_SLICE_HELD:
        end_turn(thread);
        stop_locked(sched, thread, end == KERNEL_SLICE_PARKED ? KERNEL_THREAD_PARKED : KERNEL_THREAD_HELD);
        break;
    case KERNEL_SLICE_GONE:
        if (task->record.log) record_end(task);
        timer_cancel_locked(sched, &thread->timer);
        if (task->sched == thread) task->sched = NULL;
        --sched->threads;
        break;
    }
    // Collect passive changes before the last worker can go idle.
    wake_ready_locked(sched);
    int wake_others = (sched->runnable != NULL || sched->threads == 0);
    // One worker alone may run a pinned thread: the head of the queue, or this one, which may have been
    // pinned to another in its slice.
    const int pinned = (sched->runnable && sched->runnable->pinned) || (end == KERNEL_SLICE_YIELD && thread->pinned);
    if (!sched->threads || pinned)
        kernel_cond_broadcast(&sched->wakeup);
    else if (sched->runnable && can_run_locked(sched)) kernel_cond_signal(&sched->wakeup);
    need_poller = sched->poller_active &&
                  (wake_others || (end == KERNEL_SLICE_PARKED && task->park.native_count) ||
                   (end != KERNEL_SLICE_GONE && thread->timer.queued && sched->timers == &thread->timer));
    // Publish after every touch of `thread` so another worker reaping KERNEL_SLICE_GONE cannot
    // free `thread` while this worker is still detaching it from the scheduler.
    if (end == KERNEL_SLICE_GONE) atomic_store_explicit(&thread->gone_done, 1, memory_order_release);
    kernel_mutex_unlock(&sched->lock);
    wake_poller_if_needed(sched, need_poller);
    return 1;
}

int kernel_sched_step(KernelSched *sched, int64_t *deadline_ns) {
    return kernel_sched_step_worker(sched, 0, deadline_ns);
}

static void poll_if_free(KernelSched *sched, int64_t deadline_ns) {
    if (!sched->host || !sched->host->idle) return;
    kernel_mutex_lock(&sched->lock);
    if (sched->poller_active) {
        kernel_mutex_unlock(&sched->lock);
        return;
    }
    sched->poller_active = 1;
    size_t count = 0;
    const KernelSchedNative *natives = collect_natives_locked(sched, &count);
    atomic_store_explicit(&sched->slices, 0, memory_order_relaxed);
    kernel_mutex_unlock(&sched->lock);

    sched->host->idle(sched->host->context, natives, count, deadline_ns);

    kernel_mutex_lock(&sched->lock);
    finish_poll_locked(sched);
    if (sched->runnable || !sched->threads) kernel_cond_broadcast(&sched->wakeup);
    kernel_mutex_unlock(&sched->lock);
}

void kernel_sched_run_worker(KernelSched *sched, uint32_t worker_id) {
    kernel_mutex_lock(&sched->lock);
    ++sched->workers_active;
    kernel_mutex_unlock(&sched->lock);

    for (;;) {
        int64_t deadline = -1;
        int ran = kernel_sched_step_worker(sched, worker_id, &deadline);
        if (ran < 0) break;
        if (ran > 0) {
            if (sched->host && sched->host->idle &&
                atomic_load_explicit(&sched->slices, memory_order_relaxed) >= POLL_SLICES) {
                poll_if_free(sched, 0);
            }
            continue;
        }
        // ran == 0: no runnable thread right now.
        kernel_mutex_lock(&sched->lock);
        if (!sched->threads) {
            kernel_mutex_unlock(&sched->lock);
            break;
        }
        if (sched->runnable && can_run_locked(sched)) {
            kernel_mutex_unlock(&sched->lock);
            continue;
        }
        // A concurrent park can have advanced the earliest deadline since step.
        if (sched->timers && (deadline < 0 || sched->timers->deadline_ns < deadline))
            deadline = sched->timers->deadline_ns;
        // Single-poller model (2A): at most one idle worker polls host->idle(); other idle workers
        // sleep on sched->wakeup until new runnable work arrives or all threads finish.
        if (!sched->poller_active && sched->host && sched->host->idle) {
            sched->poller_active = 1;
            size_t count = 0;
            const KernelSchedNative *natives = collect_natives_locked(sched, &count);
            atomic_store_explicit(&sched->slices, 0, memory_order_relaxed);
            kernel_mutex_unlock(&sched->lock);

            sched->host->idle(sched->host->context, natives, count, deadline);

            kernel_mutex_lock(&sched->lock);
            finish_poll_locked(sched);
            if (sched->runnable || !sched->threads) kernel_cond_broadcast(&sched->wakeup);
            kernel_mutex_unlock(&sched->lock);
            continue;
        }
        if (deadline >= 0) {
            int64_t wait_ns = deadline - kernel_clock_monotonic_ns();
            if (wait_ns > 0) kernel_cond_wait_ns(&sched->wakeup, &sched->lock, wait_ns);
        } else {
            kernel_cond_wait(&sched->wakeup, &sched->lock);
        }
        kernel_mutex_unlock(&sched->lock);
    }

    kernel_mutex_lock(&sched->lock);
    --sched->workers_active;
    kernel_cond_broadcast(&sched->wakeup);
    kernel_mutex_unlock(&sched->lock);
}

void kernel_sched_run(KernelSched *sched) {
    kernel_sched_run_worker(sched, 0);
}
