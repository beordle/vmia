#include "core/sched/sched.h"

#include "core/event/kernel_lock.h"
#include "core/task/clock.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// How many slices may run before the host is asked what it finished, while threads can run.
enum { POLL_SLICES = 32 };

KernelSchedModel kernel_sched_model(KernelSchedCaps caps) {
    return caps.can_block ? KERNEL_SCHED_IN_PLACE : KERNEL_SCHED_M_TO_1;
}

void kernel_sched_init(KernelSched *sched, const KernelSchedHost *host, KernelSchedRun run, void *context) {
    *sched = (KernelSched){.host = host, .run = run, .run_context = context};
}

void kernel_sched_destroy(KernelSched *sched) {
    free(sched->natives);
    *sched = (KernelSched){0};
}

// ---- Lists ----------------------------------------------------------------------------------------

static void unlink_thread(KernelSchedThread **head, KernelSchedThread **tail, KernelSchedThread *thread) {
    if (thread->prev) thread->prev->next = thread->next;
    else *head = thread->next;
    if (thread->next) thread->next->prev = thread->prev;
    else if (tail) *tail = thread->prev;
    thread->next = thread->prev = NULL;
}

static void push_runnable(KernelSched *sched, KernelSchedThread *thread) {
    thread->state = KERNEL_THREAD_RUNNABLE;
    thread->next = NULL;
    thread->prev = sched->runnable_tail;
    if (sched->runnable_tail) sched->runnable_tail->next = thread;
    else sched->runnable = thread;
    sched->runnable_tail = thread;
}

static void push_waiting(KernelSched *sched, KernelSchedThread *thread) {
    thread->prev = NULL;
    thread->next = sched->waiting;
    if (sched->waiting) sched->waiting->prev = thread;
    sched->waiting = thread;
}

void kernel_sched_add(KernelSched *sched, KernelSchedThread *thread, KernelTask *task) {
    *thread = (KernelSchedThread){.task = task, .sched = sched};
    task->sched = thread;
    ++sched->threads;
    push_runnable(sched, thread);
}

// ---- The time queue -------------------------------------------------------------------------------

void kernel_sched_timer_cancel(KernelSched *sched, KernelSchedTimer *timer) {
    if (!timer->queued) return;
    for (KernelSchedTimer **link = &sched->timers; *link; link = &(*link)->next) {
        if (*link != timer) continue;
        *link = timer->next;
        break;
    }
    timer->next = NULL;
    timer->queued = 0;
}

void kernel_sched_timer_add(KernelSched *sched, KernelSchedTimer *timer, int64_t deadline_ns,
                            void (*fire)(KernelSchedTimer *timer)) {
    kernel_sched_timer_cancel(sched, timer);
    timer->deadline_ns = deadline_ns;
    timer->fire = fire;
    KernelSchedTimer **link = &sched->timers;
    while (*link && (*link)->deadline_ns <= deadline_ns) link = &(*link)->next; // after equal ones
    timer->next = *link;
    *link = timer;
    timer->queued = 1;
}

static void fire_due(KernelSched *sched, int64_t now) {
    while (sched->timers && sched->timers->deadline_ns <= now) {
        KernelSchedTimer *timer = sched->timers;
        sched->timers = timer->next;
        timer->next = NULL;
        timer->queued = 0;
        timer->fire(timer); // may add timers again
    }
}

// ---- Word watches ---------------------------------------------------------------------------------

void kernel_sched_watch_cancel(KernelSched *sched, KernelSchedWatch *watch) {
    if (!watch->queued) return;
    for (KernelSchedWatch **link = &sched->watches; *link; link = &(*link)->next) {
        if (*link != watch) continue;
        *link = watch->next;
        break;
    }
    watch->next = NULL;
    watch->queued = 0;
}

void kernel_sched_watch_add(KernelSched *sched, KernelSchedWatch *watch, _Atomic uint32_t *word, uint32_t seen,
                            void (*fire)(KernelSchedWatch *watch)) {
    kernel_sched_watch_cancel(sched, watch);
    watch->word = word;
    watch->seen = seen;
    watch->fire = fire;
    watch->next = sched->watches;
    sched->watches = watch;
    watch->queued = 1;
}

// Fires the watches whose word moved; one that a callback adds again waits for the next step.
static void fire_moved(KernelSched *sched) {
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
    while (moved) {
        KernelSchedWatch *watch = moved;
        moved = watch->next;
        watch->next = NULL;
        watch->fire(watch); // may add watches again, this one among them
    }
}

static void thread_due(KernelSchedTimer *timer) {
    KernelSchedThread *thread = (KernelSchedThread *)((char *)timer - offsetof(KernelSchedThread, timer));
    thread->due = 1;
}

// ---- Waits ----------------------------------------------------------------------------------------

static uint32_t signal_events(const KernelTask *task) {
    return atomic_load_explicit(&task->process->signal_events, memory_order_acquire);
}

static int blocker_signaled(KernelThreadBlocker *blocker) {
    kernel_mutex_lock(&blocker->lock);
    int signaled = blocker->signaled;
    kernel_mutex_unlock(&blocker->lock);
    return signaled;
}

// Whether a parked or held thread is to look again. Early is harmless (the call or the hold looks
// and stops again); late is not.
static int ready(KernelSchedThread *thread) {
    KernelTask *task = thread->task;
    if (thread->due || task->exiting || signal_events(task) != thread->signals_seen) return 1;
    if (thread->state == KERNEL_THREAD_HELD)
        return atomic_load_explicit(thread->hold.word, memory_order_acquire) != thread->hold.seen;
    const KernelPark *park = &task->park;
    if (park->wait_word) return atomic_load_explicit(park->word, memory_order_acquire) != park->word_seen;
    return park->ready && blocker_signaled(&task->park.blocker);
}

// `thread` stopped: it waits, its deadline in the time queue, as S in /proc (kernel_block_begin;
// a held thread lets go of the locks kernel_signal_hold took meanwhile).
static void stop(KernelSched *sched, KernelSchedThread *thread, KernelThreadState state) {
    KernelTask *task = thread->task;
    thread->state = state;
    thread->signals_seen = signal_events(task);
    thread->due = 0;
    int64_t deadline = state == KERNEL_THREAD_HELD ? thread->hold.deadline_ns : task->park.deadline_ns;
    if (deadline >= 0) kernel_sched_timer_add(sched, &thread->timer, deadline, thread_due);
    if (!thread->blocked) {
        kernel_block_begin(task);
        thread->blocked = 1;
    }
    push_waiting(sched, thread);
}

static void wake(KernelSched *sched, KernelSchedThread *thread) {
    unlink_thread(&sched->waiting, NULL, thread);
    kernel_sched_timer_cancel(sched, &thread->timer);
    thread->due = 0;
    push_runnable(sched, thread);
}

static void wake_ready(KernelSched *sched) {
    for (KernelSchedThread *thread = sched->waiting, *next; thread; thread = next) {
        next = thread->next;
        if (ready(thread)) wake(sched, thread);
    }
}

const KernelSchedNative *kernel_sched_natives(KernelSched *sched, size_t *count) {
    size_t used = 0;
    for (KernelSchedThread *thread = sched->waiting; thread; thread = thread->next) {
        KernelPark *park = &thread->task->park;
        if (thread->state != KERNEL_THREAD_PARKED || !park->native_count) continue;
        if (used == sched->native_capacity) {
            size_t grown = used ? used * 2 : 4;
            KernelSchedNative *bigger = realloc(sched->natives, grown * sizeof(*bigger));
            if (!bigger) break; // the rest look again at their deadlines, or once memory allows
            sched->natives = bigger;
            sched->native_capacity = grown;
        }
        sched->natives[used++] = (KernelSchedNative){park->natives, park->native_count, &park->blocker};
    }
    *count = used;
    return sched->natives;
}

// ---- Freezing -------------------------------------------------------------------------------------

void kernel_sched_freeze(KernelSched *sched, KernelProcess *process,
                         void (*frozen)(void *context, KernelProcess *process), void *context) {
    sched->freezing = process;
    sched->frozen = frozen;
    sched->frozen_context = context;
    kernel_signal_freeze_begin(process);
}

static void end_freeze(KernelSched *sched) {
    KernelProcess *process = sched->freezing;
    if (!process || !kernel_signal_frozen(process)) return;
    void (*frozen)(void *, KernelProcess *) = sched->frozen;
    void *context = sched->frozen_context;
    sched->freezing = NULL;
    sched->frozen = NULL;
    frozen(context, process);
}

// ---- Running --------------------------------------------------------------------------------------

int kernel_sched_step(KernelSched *sched, int64_t *deadline_ns) {
    if (!sched->threads) return -1;
    // What may wake a thread first (a timer, a watch, the end of a freeze, which may thaw), then the
    // look.
    fire_due(sched, kernel_clock_monotonic_ns());
    fire_moved(sched);
    end_freeze(sched);
    wake_ready(sched);
    KernelSchedThread *thread = sched->runnable;
    if (!thread) {
        *deadline_ns = sched->timers ? sched->timers->deadline_ns : -1;
        // A word that moved since the look (a callback's change of another's): the host only looks.
        for (KernelSchedWatch *watch = sched->watches; watch; watch = watch->next)
            if (atomic_load_explicit(watch->word, memory_order_acquire) != watch->seen) *deadline_ns = 0;
        return 0;
    }
    unlink_thread(&sched->runnable, &sched->runnable_tail, thread);
    KernelTask *task = thread->task;
    if (thread->blocked) {
        kernel_block_end(task);
        thread->blocked = 0;
    }
    ++sched->slices;
    switch (sched->run(sched->run_context, thread)) {
    case KERNEL_SLICE_YIELD: push_runnable(sched, thread); break;
    case KERNEL_SLICE_PARKED: stop(sched, thread, KERNEL_THREAD_PARKED); break;
    case KERNEL_SLICE_HELD: stop(sched, thread, KERNEL_THREAD_HELD); break;
    case KERNEL_SLICE_GONE:
        kernel_sched_timer_cancel(sched, &thread->timer);
        if (task->sched == thread) task->sched = NULL;
        --sched->threads;
        break;
    }
    return 1;
}

static void idle(KernelSched *sched, int64_t deadline_ns) {
    size_t count;
    const KernelSchedNative *natives = kernel_sched_natives(sched, &count);
    sched->host->idle(sched->host->context, natives, count, deadline_ns);
    sched->slices = 0;
}

void kernel_sched_run(KernelSched *sched) {
    for (;;) {
        int64_t deadline = -1;
        int ran = kernel_sched_step(sched, &deadline);
        if (ran < 0) return;
        if (!ran) idle(sched, deadline);
        else if (sched->slices >= POLL_SLICES) idle(sched, 0);
    }
}
