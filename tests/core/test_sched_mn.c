// M:N scheduler unit test (core/sched/sched.h): verifies multi-worker concurrent execution,
// single-poller idle invariant, cross-worker wake_poller & kick_worker preemption, timers,
// word watches, and clean shutdown when all guest threads finish.

#include "core/event/park.h"
#include "core/sched/sched.h"
#include "core/task/clock.h"
#include "core/task/task.h"
#include "core/task/sys_signal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/select.h>
#include <string.h>
#include <unistd.h>

enum { NWORKERS = 4, NTHREADS = 32, SLICES_PER_THREAD = 50, MS = 1000000 };

typedef struct {
    KernelSchedThread sched;
    KernelTask task;
    int id;
    int kind; // 0 = yield loop, 1 = sleep 20ms, 2 = wait word, 3 = spin until kicked
    int slices_left;
    int parked_once;
} MockThread;

// A KernelProcess is large (its tables are fields), too large for a test's stack under
// AddressSanitizer: each check takes this one, zeroed, and uses it alone.
static KernelProcess the_process;
static KernelProcess *fresh_process(void) {
    memset(&the_process, 0, sizeof the_process);
    return &the_process;
}

typedef struct {
    KernelSched *sched;
    _Atomic int total_slices;
    _Atomic int completed;
    _Atomic uint32_t worker_mask;
    _Atomic int poller_in_idle;
    _Atomic int poller_max_concurrent;
    _Atomic int wake_poller_calls;
    _Atomic int kick_calls;
    _Atomic uint32_t kick_flag[NWORKERS];
    _Atomic uint32_t watch_word;
    _Atomic int watch_fired;
    int wake_pipe[2];
} TestEnv;

static void host_idle(void *ctx, const KernelSchedNative *natives, size_t count, int64_t deadline_ns) {
    (void)natives, (void)count;
    TestEnv *env = ctx;
    int cur = atomic_fetch_add(&env->poller_in_idle, 1) + 1;
    int prev = atomic_load(&env->poller_max_concurrent);
    while (cur > prev && !atomic_compare_exchange_weak(&env->poller_max_concurrent, &prev, cur)) {}

    // Wait up to deadline_ns (or 5ms cap) on wake_pipe[0] so wake_poller interrupts immediately.
    int64_t wait_ms = 5;
    if (deadline_ns == 0) wait_ms = 0;
    else if (deadline_ns > 0) {
        int64_t diff_ns = deadline_ns - kernel_clock_monotonic_ns();
        if (diff_ns <= 0) wait_ms = 0;
        else {
            wait_ms = (diff_ns + MS - 1) / MS;
            if (wait_ms > 20) wait_ms = 20;
        }
    }
    if (wait_ms > 0) {
        struct timeval tv = {.tv_sec = (long)(wait_ms / 1000), .tv_usec = (int)((wait_ms % 1000) * 1000)};
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(env->wake_pipe[0], &rfds);
        if (select(env->wake_pipe[0] + 1, &rfds, NULL, NULL, &tv) > 0) {
            char buf[64];
            ssize_t ignored = read(env->wake_pipe[0], buf, sizeof(buf));
            (void)ignored;
        }
    }

    atomic_fetch_sub(&env->poller_in_idle, 1);
}

static void host_wake_poller(void *ctx) {
    TestEnv *env = ctx;
    atomic_fetch_add(&env->wake_poller_calls, 1);
    char b = 1;
    ssize_t ignored = write(env->wake_pipe[1], &b, 1);
    (void)ignored;
}

static void host_kick_worker(void *ctx, uint32_t worker_id) {
    TestEnv *env = ctx;
    atomic_fetch_add(&env->kick_calls, 1);
    if (worker_id < NWORKERS) atomic_store(&env->kick_flag[worker_id], 1);
}

static int dummy_word_wait(void *opaque, struct KernelTask *task, _Atomic uint32_t *word, uint32_t seen,
                           int64_t timeout_ns) {
    (void)opaque, (void)task, (void)word, (void)seen, (void)timeout_ns;
    return 0;
}

static KernelSliceEnd signal_while_parking(void *ctx, KernelSchedThread *thread) {
    int *calls = ctx;
    if (++*calls == 2) return KERNEL_SLICE_GONE;
    thread->task->park.deadline_ns = -1;
    atomic_fetch_add_explicit(&thread->task->process->signal_events, 1, memory_order_release);
    return KERNEL_SLICE_PARKED;
}

static int check_signal_while_parking(void) {
    KernelSched sched;
    KernelProcess *proc = fresh_process();
    KernelTask task = {.process = proc};
    KernelSchedThread thread = {0};
    int calls = 0;
    int64_t deadline;
    kernel_sched_init(&sched, NULL, signal_while_parking, &calls);
    kernel_sched_add(&sched, &thread, &task);
    int woke = kernel_sched_step(&sched, &deadline) == 1 && // NOLINT(misc-redundant-expression): two steps
               kernel_sched_step(&sched, &deadline) == 1 && calls == 2;
    kernel_sched_destroy(&sched);
    return woke;
}

// A wake during a full slice may defer its scan until the slot returns. It must
// still publish the waiter before the scheduler can sleep, including after reset.
static KernelSliceEnd notify_during_slice(void *ctx, KernelSchedThread *thread) {
    MockThread *waiter = ctx;
    if (thread == &waiter->sched) {
        if (++waiter->parked_once == 3) return KERNEL_SLICE_GONE;
        kernel_blocker_reset(&waiter->task.park.blocker);
        return KERNEL_SLICE_PARKED;
    }
    kernel_blocker_signal(&waiter->task.park.blocker, 1);
    kernel_sched_notify(thread->sched);
    return KERNEL_SLICE_GONE;
}

static int check_notify_during_slice(size_t slots) {
    KernelSchedHost host = {.parallelism = slots};
    KernelSched sched;
    KernelProcess *proc = fresh_process();
    MockThread waiter = {.task.process = proc}, sender = {.task.process = proc};
    waiter.task.park.deadline_ns = -1;
    kernel_blocker_init(&waiter.task.park.blocker);
    waiter.task.park.ready = 1;
    kernel_sched_init(&sched, &host, notify_during_slice, &waiter);
    kernel_sched_add(&sched, &waiter.sched, &waiter.task);
    int64_t deadline;
    int ok = kernel_sched_step(&sched, &deadline) == 1;
    for (int i = 0; i < 2 && ok; ++i) {
        kernel_sched_add(&sched, &sender.sched, &sender.task);
        ok = kernel_sched_step(&sched, &deadline) == 1 && kernel_sched_has_runnable(&sched) &&
             kernel_sched_step(&sched, &deadline) == 1 && !kernel_sched_has_runnable(&sched);
    }
    kernel_sched_destroy(&sched);
    kernel_blocker_destroy(&waiter.task.park.blocker);
    return ok && waiter.parked_once == 3;
}

// No generic notify and no word list. Exercise the arm race, coalescing,
// cancellation of an embedded deadline and a signal after the second park.
static KernelSliceEnd direct_slice(void *ctx, KernelSchedThread *st) {
    int *turn = ctx;
    ++*turn;
    if (*turn == 5) return KERNEL_SLICE_GONE;
    KernelThreadBlocker *b = kernel_park_blocker(st->task);
    kernel_blocker_reset(b);
    if (*turn == 1) kernel_blocker_signal(b, 1);
    if (*turn == 2) {
        if (!kernel_park_reserve_native(st->task, 1)) abort();
        st->task->park.native_count = 1;
    } else st->task->park.native_count = 0;
    st->task->park.deadline_ns = *turn == 4 ? 0 : INT64_MAX;
    return KERNEL_SLICE_PARKED;
}

static int check_direct(void) {
    KernelSched sched;
    KernelProcess *process = fresh_process();
    process->mn_sched = &sched;
    KernelTask task = {.process = process};
    KernelSchedThread st;
    int turn = 0;
    int64_t deadline;
    kernel_sched_init(&sched, NULL, direct_slice, &turn);
    kernel_sched_add(&sched, &st, &task);
    int ok = kernel_sched_step(&sched, &deadline) == 1 && kernel_sched_has_runnable(&sched) &&
             !sched.timers && kernel_sched_step(&sched, &deadline) == 1 && !sched.passive &&
             !kernel_sched_has_runnable(&sched) && sched.timers == &st.timer;
    size_t count = 0;
    const KernelSchedNative *native = kernel_sched_natives(&sched, &count);
    ok = ok && sched.native_waits == &st && count == 1 && native[0].blocker == &task.park.blocker;
    kernel_blocker_signal(&task.park.blocker, 1);
    kernel_blocker_signal(&task.park.blocker, 4);
    ok = ok && !sched.native_waits;
    ok = ok && atomic_load(&sched.runnable_count) == 1 && !sched.timers &&
         kernel_sched_step(&sched, &deadline) == 1 && !kernel_sched_has_runnable(&sched);
    kernel_signal_events_changed(process);
    ok = ok && kernel_sched_step(&sched, &deadline) == 1 && !kernel_sched_has_runnable(&sched) &&
         kernel_sched_step(&sched, &deadline) == 1 && turn == 5 && !sched.timers && !sched.threads;
    kernel_park_release(&task);
    kernel_sched_destroy(&sched);
    return ok;
}

static int check_cpu_budget(void) {
    KernelSched sched;
    KernelProcess *process = fresh_process();
    process->mn_sched = &sched;
    KernelTask task = {.process = process};
    KernelSchedThread thread = {.task = &task, .sched = &sched};
    kernel_sched_init(&sched, NULL, NULL, NULL);
    int ok = kernel_sched_remaining(&thread, 4 * MS, MS) == 3 * MS &&
             !kernel_sched_remaining(&thread, 4 * MS, 5 * MS) &&
             !kernel_sched_remaining(&thread, 4 * MS, 0);
    KernelSchedTimer due = {.deadline_ns = kernel_clock_monotonic_ns()};
    sched.timers = &due;
    ok = ok && !kernel_sched_remaining(&thread, 4 * MS, MS);
    sched.timers = NULL;
    thread.lent = 1;
    ok = ok && !kernel_sched_remaining(&thread, 4 * MS, MS);
    thread.lent = 0;
    kernel_signal_events_changed(process);
    ok = ok && !kernel_sched_remaining(&thread, 4 * MS, MS);
    kernel_sched_destroy(&sched);
    return ok;
}

typedef struct {
    KernelSched *sched;
    uint32_t worker_id;
} WorkerArg;

static void *worker_main(void *arg) {
    WorkerArg *wa = arg;
    kernel_sched_run_worker(wa->sched, wa->worker_id);
    return NULL;
}

// A thread that asks for something over and over, giving its turn up each time, while the one it waits
// for works: its worker lets go of its CPU between the turns, and comes back when the work is done.
// With nobody at work its turns follow each other as ever.
typedef struct {
    KernelSchedThread *asks, *works;
    _Atomic int done;
    int turns, after;
} Asking;

static KernelSliceEnd asking_slice(void *context, KernelSchedThread *st) {
    Asking *asking = context;
    if (st == asking->works) {
        usleep(100000);
        atomic_store(&asking->done, 1);
        return KERNEL_SLICE_GONE;
    }
    if (atomic_load(&asking->done)) return ++asking->after < 10000 ? (kernel_sched_give_up(st), KERNEL_SLICE_YIELD) : KERNEL_SLICE_GONE;
    ++asking->turns;
    kernel_sched_give_up(st);
    return KERNEL_SLICE_YIELD;
}

static int check_rest(void) {
    KernelSched sched;
    KernelProcess *process = fresh_process();
    KernelTask tasks[2] = {{.process = process}, {.process = process}};
    KernelSchedThread threads[2];
    Asking asking = {.asks = &threads[1], .works = &threads[0]};
    TestEnv env = {0};
    if (pipe(env.wake_pipe)) return 0;
    process->mn_sched = &sched;
    const KernelSchedHost host = {.caps = {.can_block = 1, .shared_memory = 1}, .idle = host_idle,
                                  .wake_poller = host_wake_poller, .context = &env};
    kernel_sched_init(&sched, &host, asking_slice, &asking);
    kernel_sched_add(&sched, &threads[0], &tasks[0]);
    kernel_sched_add(&sched, &threads[1], &tasks[1]);
    const int64_t began = kernel_clock_monotonic_ns();
    pthread_t workers[2];
    WorkerArg args[2] = {{&sched, 0}, {&sched, 1}};
    for (int i = 0; i < 2; ++i) pthread_create(&workers[i], NULL, worker_main, &args[i]);
    for (int i = 0; i < 2; ++i) pthread_join(workers[i], NULL);
    const int64_t took = kernel_clock_monotonic_ns() - began;
    kernel_sched_destroy(&sched);
    process->mn_sched = NULL;
    close(env.wake_pipe[0]), close(env.wake_pipe[1]);
    // 100 ms of work, at most one turn in 50 us of it; then 10000 turns, which with rests take 500 ms.
    const int ok = asking.turns <= 2100 && asking.after == 10000 && took < 100 * MS + 400 * MS;
    if (!ok) fprintf(stderr, "%d turns beside the work, %d after it, %lld ms\n", asking.turns, asking.after, (long long)(took / MS));
    return ok;
}

static KernelSliceEnd run_slice(void *ctx, KernelSchedThread *st) {
    TestEnv *env = ctx;
    MockThread *mt = (MockThread *)st;
    uint32_t wid = st->worker_id;
    atomic_fetch_or(&env->worker_mask, 1u << wid);

    if (mt->kind == 0) {
        atomic_fetch_add(&env->total_slices, 1);
        if (--mt->slices_left > 0) return KERNEL_SLICE_YIELD;
        atomic_fetch_add(&env->completed, 1);
        return KERNEL_SLICE_GONE;
    }
    if (mt->kind == 1) {
        if (!mt->parked_once) {
            mt->parked_once = 1;
            mt->task.park = (KernelPark){.deadline_ns = kernel_clock_monotonic_ns() + 20 * MS};
            return KERNEL_SLICE_PARKED;
        }
        if (kernel_clock_monotonic_ns() < mt->task.park.deadline_ns) return KERNEL_SLICE_PARKED;
        atomic_fetch_add(&env->completed, 1);
        return KERNEL_SLICE_GONE;
    }
    if (mt->kind == 2) {
        if (atomic_load(&env->watch_word) == 0) {
            mt->task.park = (KernelPark){
                .wait_word = dummy_word_wait,
                .word = &env->watch_word,
                .word_seen = 0,
                .deadline_ns = -1,
            };
            return KERNEL_SLICE_PARKED;
        }
        atomic_fetch_add(&env->completed, 1);
        return KERNEL_SLICE_GONE;
    }
    if (mt->kind == 3) {
        // Spin briefly until kicked by another worker/controller.
        for (int i = 0; i < 1000000; ++i) {
            if (atomic_load(&env->kick_flag[wid])) {
                atomic_store(&env->kick_flag[wid], 0);
                atomic_fetch_add(&env->completed, 1);
                return KERNEL_SLICE_GONE;
            }
            usleep(50);
        }
        return KERNEL_SLICE_YIELD;
    }
    return KERNEL_SLICE_GONE;
}

static void on_watch_fire(KernelSchedWatch *w) {
    (void)w;
}

static void *kicker_main(void *arg) {
    TestEnv *env = arg;
    usleep(15000);
    // Wake the word-waiter and kick the spinning thread.
    atomic_store(&env->watch_word, 1);
    kernel_sched_kick(env->sched, NULL);
    kernel_sched_notify(env->sched);
    return NULL;
}

// A timer goes away while another worker is in its `fire` (a guest process that ends beside its
// ITIMER_REAL): kernel_sched_timer_end returns once that is over, though `fire` added the timer again.
typedef struct {
    KernelSchedTimer timer;
    KernelSched *sched;
    _Atomic int begun, over;
} SlowTimer;

static void fire_slowly(KernelSchedTimer *timer) {
    SlowTimer *slow = (SlowTimer *)timer;
    atomic_store(&slow->begun, 1);
    usleep(20000);
    kernel_sched_timer_add(slow->sched, timer, kernel_clock_monotonic_ns() + INT64_C(1000) * MS, fire_slowly);
    atomic_store(&slow->over, 1);
}

static void *step_once(void *sched) {
    int64_t deadline = -1;
    kernel_sched_step_worker(sched, 1, &deadline);
    return NULL;
}

static int check_timer_end(void) {
    static KernelSched sched;
    static KernelSchedThread thread;
    static KernelTask task;
    task.process = fresh_process();
    kernel_sched_init(&sched, NULL, NULL, NULL);
    SlowTimer slow = {.sched = &sched};
    // A thread that no worker of this check may run, so that the scheduler has one.
    kernel_sched_add(&sched, &thread, &task);
    kernel_sched_pin(&thread, 2);
    kernel_sched_timer_add(&sched, &slow.timer, 0, fire_slowly);
    pthread_t worker;
    if (pthread_create(&worker, NULL, step_once, &sched)) return 0;
    while (!atomic_load(&slow.begun)) usleep(100);
    kernel_sched_timer_end(&sched, &slow.timer);
    int over = atomic_load(&slow.over) && !slow.timer.queued;
    pthread_join(worker, NULL);
    return over;
}

int main(void) {
    if (!check_timer_end()) {
        fprintf(stderr, "a timer was let go of while a worker was in it\n");
        return 1;
    }
    if (!check_cpu_budget() || !check_direct()) {
        fprintf(stderr, "CPU budget or directed wake contract failed\n");
        return 1;
    }
    if (!check_notify_during_slice(1) || !check_notify_during_slice(2)) {
        fprintf(stderr, "lost a blocker notification during a slice\n");
        return 1;
    }
    if (!check_signal_while_parking()) {
        fprintf(stderr, "a signal sent just before parking did not wake the waiter\n");
        return 1;
    }
    if (!check_rest()) {
        fprintf(stderr, "a thread that gives its turns up kept its worker's CPU from the one at work\n");
        return 1;
    }
    TestEnv env = {0};
    if (pipe(env.wake_pipe) != 0) return 1;

    KernelSchedHost host = {
        .caps = {.can_block = 1, .shared_memory = 1},
        .idle = host_idle,
        .kick_worker = host_kick_worker,
        .wake_poller = host_wake_poller,
        .context = &env,
    };
    KernelSched sched;
    kernel_sched_init(&sched, &host, run_slice, &env);
    env.sched = &sched;

    KernelProcess *proc = fresh_process();
    atomic_init(&proc->signal_events, 0);

    MockThread threads[NTHREADS + 3];
    memset(threads, 0, sizeof(threads));
    for (int i = 0; i < NTHREADS; ++i) {
        threads[i].id = i;
        threads[i].kind = 0;
        threads[i].slices_left = SLICES_PER_THREAD;
        threads[i].task.process = proc;
        kernel_sched_add(&sched, &threads[i].sched, &threads[i].task);
    }
    // +1 timer sleeper
    threads[NTHREADS].kind = 1;
    threads[NTHREADS].task.process = proc;
    kernel_sched_add(&sched, &threads[NTHREADS].sched, &threads[NTHREADS].task);
    // +1 word waiter
    threads[NTHREADS + 1].kind = 2;
    threads[NTHREADS + 1].task.process = proc;
    kernel_sched_add(&sched, &threads[NTHREADS + 1].sched, &threads[NTHREADS + 1].task);
    // +1 preemptible spinner
    threads[NTHREADS + 2].kind = 3;
    threads[NTHREADS + 2].task.process = proc;
    kernel_sched_add(&sched, &threads[NTHREADS + 2].sched, &threads[NTHREADS + 2].task);

    KernelSchedWatch watch = {0};
    kernel_sched_watch_add(&sched, &watch, &env.watch_word, 0, on_watch_fire);

    if (!kernel_sched_has_runnable(&sched)) {
        fprintf(stderr, "expected runnable threads\n");
        return 2;
    }

    pthread_t workers[NWORKERS], kicker;
    WorkerArg args[NWORKERS];
    for (uint32_t i = 0; i < NWORKERS; ++i) {
        args[i] = (WorkerArg){.sched = &sched, .worker_id = i};
        if (pthread_create(&workers[i], NULL, worker_main, &args[i]) != 0) return 3;
    }
    if (pthread_create(&kicker, NULL, kicker_main, &env) != 0) return 4;

    for (uint32_t i = 0; i < NWORKERS; ++i) pthread_join(workers[i], NULL);
    pthread_join(kicker, NULL);

    int total = atomic_load(&env.total_slices);
    int done = atomic_load(&env.completed);
    int max_poll = atomic_load(&env.poller_max_concurrent);
    uint32_t mask = atomic_load(&env.worker_mask);
    int kicks = atomic_load(&env.kick_calls);

    if (total != NTHREADS * SLICES_PER_THREAD) {
        fprintf(stderr, "total_slices mismatch: %d != %d\n", total, NTHREADS * SLICES_PER_THREAD);
        return 5;
    }
    if (done != NTHREADS + 3) {
        fprintf(stderr, "completed mismatch: %d != %d\n", done, NTHREADS + 3);
        return 6;
    }
    if (max_poll > 1) {
        fprintf(stderr, "single-poller violated: max_concurrent=%d\n", max_poll);
        return 7;
    }
    if (kicks < 1) {
        fprintf(stderr, "expected kick_worker to be called\n");
        return 8;
    }

    kernel_sched_destroy(&sched);
    close(env.wake_pipe[0]);
    close(env.wake_pipe[1]);
    printf("SCHED_MN_OK workers_mask=%#x slices=%d completed=%d max_poller=%d kicks=%d\n",
           mask, total, done, max_poll, kicks);
    return 0;
}
