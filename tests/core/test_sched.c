// The M:1 scheduler (core/sched/sched.h, refactor/36-scheduler.md): several guest threads of one
// process run on this one host thread, their system calls through the real dispatcher
// (linux_x86_64_syscall), which returns KERNEL_PARK where a 1:1 thread would have waited. No host
// thread sleeps anywhere but in the scheduler's one host primitive (KernelSchedHost.idle): the
// host's in-place waits (HostThread.wait_signal, KernelHostPollOps.wait_native) fail the test.
//
// The guests are lists of steps: a system call, guest code that runs for a number of slices or
// until something happens, or a signal another thread sends. The worker's part (run) is what a
// worker of M:1 does: a safe point first (kernel_signal_hold), then the step; a parked call is
// made again, the same, when the scheduler runs the thread next.
//
//   waits:  a pipe-like wait woken by a writer; a futex wait woken by FUTEX_WAKE; nanosleep and a
//           futex timeout from the time queue; a host resource the idle primitive completes; a
//           signal that ends a parked wait with EINTR.
//   freeze: a snapshot's freeze that the scheduler begins: parked calls end with EINTR and are
//           made again, every thread holds at a safe point, the frozen callback runs once, the
//           thaw releases them, and they finish.
//   execve: execve parks while the other threads (in guest code, in a futex wait, in a pipe-like
//           wait) end, then finishes; nothing they waited with is left.
//   timers: the process's timers (core/task/timer.h) are an entry of the time queue, with no
//           thread: ITIMER_REAL ends a pause with EINTR, a periodic POSIX timer's signals are
//           taken by sigtimedwait in turn, a deleted one posts no more, and none is left queued
//           as the process ends.
//   watches: a word watch fires once its word moves, between two slices, and not before.

#include "check.h"
#include "instance.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"
#include "core/event/epoll.h"
#include "core/event/futex.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/fd/files.h"
#include "core/linux_errno.h"
#include "core/sched/sched.h"
#include "core/task/clock.h"
#include "core/task/signal.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/timer.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { PID = 300, MS = 1000000, CHAN_FD = 0, HOST_FD = 1, SIGUSR1_ = 10 };
enum { NR_READ = 0, NR_WRITE = 1, NR_NANOSLEEP = 35, NR_EXECVE = 59, NR_FUTEX = 202 };
enum { NR_RT_SIGPROCMASK = 14, NR_PAUSE = 34, NR_SETITIMER = 38, NR_RT_SIGTIMEDWAIT = 128, NR_TIMER_CREATE = 222,
       NR_TIMER_SETTIME = 223, NR_TIMER_DELETE = 226 };
enum { SIGUSR2_ = 12, SIGALRM_ = 14, SIG_BLOCK_ = 0, CLOCK_MONOTONIC_ = 1, SI_TIMER_ = -2 };
enum { FUTEX_WAIT_ = 0, FUTEX_WAKE_ = 1, FUTEX_PRIVATE_ = 128 };

// ---- Guest memory ---------------------------------------------------------------------------------

static struct {
    _Alignas(64) uint32_t words[8];
    int64_t sleep[2];   // 30 ms
    int64_t timeout[2]; // 20 ms
    char out[4][8];     // what each send sends
    char in[8][8];      // where each receive receives
    int64_t itimer[4];  // struct itimerval: no interval, 20 ms
    uint64_t usr2;      // a signal set of SIGUSR2
    uint64_t blocked;   // SIGUSR2 and SIGALRM
    int64_t wait[2];    // sigtimedwait's timeout: 200 ms
    int32_t sigevent[16]; // struct sigevent: SIGUSR2, SIGEV_SIGNAL
    int32_t timer_id;
    int64_t itimerspec[4]; // every 5 ms from 5 ms on
    int32_t info[3][32]; // what each sigtimedwait took
} guest;
static GuestRegion region;
static GuestMemory memory;

static uint64_t at(const void *pointer) { return (uint64_t)(uintptr_t)pointer; }

// ---- The host -------------------------------------------------------------------------------------

// The waits a 1:1 host thread makes in place: M:1 never gets there.
static int wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    (void)process, (void)seen, (void)timeout_ns;
    CHECK(!"a host thread waited in place (HostThread.wait_signal)");
    return 0;
}
static void signal_posted(KernelProcess *process) { (void)process; }
static void interrupt_task(KernelTask *task) { (void)task; }
static void no_default(int signal) { (void)signal; }
static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = interrupt_task};
static const HostProc host_proc = {.default_action = no_default};
static const HostTask host_task;
static const Host host = {.thread = &host_thread, .proc = &host_proc, .task = &host_task};

static void wait_native(KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline_ns) {
    (void)waits, (void)count, (void)blocker, (void)deadline_ns;
    CHECK(!"a host thread waited in place (wait_native)");
}

// The scheduler's host: sleeps till the deadline, and completes the host resource a call waits
// for (HOST_FD) the first time it is asked to watch it.
static struct {
    int idles, watched;
    int host_ready; // HOST_FD has data
} host_side;

static void idle(void *context, const KernelSchedNative *natives, size_t count, int64_t deadline_ns) {
    (void)context;
    ++host_side.idles;
    for (size_t i = 0; i < count; ++i) {
        CHECK_EQ(natives[i].count, 1);
        CHECK_EQ(natives[i].waits[0].events, 1u);
        ++host_side.watched;
        host_side.host_ready = 1;
        kernel_blocker_signal(natives[i].blocker, 1); // its data came
    }
    if (count) return;
    if (deadline_ns < 0) {
        CHECK(!"every thread waits and nothing will wake one"); // looking again would never end
        exit(check_result());
    }
    int64_t left = deadline_ns - kernel_clock_monotonic_ns();
    if (left <= 0) return;
    struct timespec time = {.tv_sec = left / 1000000000, .tv_nsec = left % 1000000000};
    nanosleep(&time, NULL);
}

static const KernelSchedHost sched_host = {.caps = {0}, .idle = idle};

// ---- A pipe-like channel, as a call that parks uses one (core/event/park.h) -----------------------

static struct {
    KernelWaiterQueue readers;
    char data[8];
    size_t used;
} chan;

// read(2) of the channel (CHAN_FD) or of a host resource (HOST_FD): their bytes, parking until
// there are some.
static int64_t receive(KernelTask *task, int fd, char *buffer, size_t size) {
    if (fd == HOST_FD) {
        if (host_side.host_ready) {
            memcpy(buffer, "net", 3);
            return 3;
        }
        KernelHostWait *native = kernel_park_reserve_native(task, 1);
        CHECK(native != NULL);
        KernelParkWait *wait = kernel_park_reserve(task, 0); // resets the blocker the host signals
        CHECK(wait != NULL);
        *native = (KernelHostWait){.events = 1};
        return kernel_park_hold(task, 0, 1, wait_native, -1);
    }
    for (;;) {
        if (chan.used) {
            size_t count = chan.used < size ? chan.used : size;
            memcpy(buffer, chan.data, count);
            memmove(chan.data, chan.data + count, chan.used - count);
            chan.used -= count;
            return (int64_t)count;
        }
        CHECK(kernel_park_may(task));
        KernelParkWait *wait = kernel_park_reserve(task, 1);
        CHECK(wait != NULL);
        wait->queue = &chan.readers;
        kernel_wq_add(&chan.readers, &wait->waiter);
        if (!chan.used) return kernel_park_hold(task, 1, 0, NULL, -1);
        kernel_park_drop(wait, 1); // it came meanwhile: look again
    }
}

static int64_t send(const void *data, size_t size) {
    size_t room = sizeof(chan.data) - chan.used;
    size_t count = size < room ? size : room;
    memcpy(chan.data + chan.used, data, count);
    chan.used += count;
    kernel_wq_notify(&chan.readers, 1);
    return (int64_t)count;
}

static KernelFutexTable futexes;
static int execs;

// The two descriptors, kernel files of the process (core/fd/files.h) that read and write as the
// channel and the host resource do.
static int64_t chan_read(void *obj, void *buf, size_t len, unsigned open_flags) {
    (void)open_flags;
    return receive(kernel_current, (int)(intptr_t)obj, buf, len);
}
static int64_t chan_write(void *obj, const void *buf, size_t len, unsigned open_flags) {
    (void)obj, (void)open_flags;
    return send(buf, len);
}
static const KernelFileOps chan_ops = {.scope = KSCOPE_PROCESS, .read = chan_read, .write = chan_write};
static GuestFdTable table;
static KernelFiles files;

// The worker's tasks (core/host.h): futex on the test's table, and execve.
static int64_t host_futex(KernelTask *task, const uint64_t args[6]) {
    return kernel_futex_op_tid(&futexes, &memory, args, NULL, (uint32_t)task->tid);
}
static int64_t host_execve(KernelTask *task, const uint64_t args[6]) {
    (void)args;
    // Phase B (refactor/35-exec-phases.md): the other threads end first. C is the host's.
    int64_t result = kernel_signal_stop_others(task, KERNEL_STOP_END);
    if (!result) ++execs;
    return result;
}
static const HostTask host_task = {.futex = host_futex, .execve = host_execve};

// ---- Guests ---------------------------------------------------------------------------------------

typedef enum { CALL, SPIN, POST } StepKind;

typedef struct Guest Guest;

typedef struct {
    StepKind kind;
    uint64_t number;
    uint64_t args[6];
    int restart;            // CALL: made again after EINTR, as a libc wrapper's loop
    int slices;             // SPIN: this many slices of guest code (< 0: until `until` is set)
    const _Atomic int *until;
    Guest *to;              // POST: the thread that gets SIGUSR1
} Step;

enum { MAX_STEPS = 6 };

struct Guest {
    KernelSchedThread thread; // first: the scheduler's record is the guest's
    KernelTask *task;
    Step steps[MAX_STEPS];
    size_t count, pc;
    int spun, in_call, holds, ended;
    _Atomic int parks; // a SPIN of another's may wait for the first
    int64_t results[MAX_STEPS];
    GuestContext regs;
};

static KernelSched sched;
static TestInstance test;
static KernelTask tasks[8];
static Guest guests[8];
static size_t guest_count;
static const Guest *latest; // whose slice ran last

static Guest *guest_new(const Step *steps, size_t count) {
    Guest *g = &guests[guest_count];
    *g = (Guest){.count = count};
    memcpy(g->steps, steps, count * sizeof(*steps));
    if (!guest_count) {
        g->task = &test.task;
    } else {
        g->task = &tasks[guest_count];
        *g->task = (KernelTask){.process = &test.process, .tid = PID + (int32_t)guest_count};
    }
    ++guest_count;
    kernel_task_link(g->task);
    kernel_sched_add(&sched, &g->thread, g->task);
    return g;
}

static KernelSliceEnd end(Guest *g) {
    KernelTask *task = g->task;
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    kernel_task_unlink(task); // an execve waiting for it looks again
    kernel_lock_release(task);
    kernel_task_release(task);
    g->ended = 1;
    return KERNEL_SLICE_GONE;
}

// The worker's slice: what a worker of M:1 does with a thread the scheduler gives it.
static int slices;

static KernelSliceEnd run(void *context, KernelSchedThread *thread) {
    latest = (const Guest *)thread;
    (void)context;
    ++slices;
    Guest *g = (Guest *)thread;
    KernelTask *task = g->task;
    kernel_current = task;
    if (!g->in_call) {
        // A safe point: a held thread asks again, any other looks whether it is to stop.
        if (kernel_signal_hold(task, &g->regs, &thread->hold)) {
            ++g->holds;
            return KERNEL_SLICE_HELD;
        }
        kernel_lock_release(task); // what the hold took, if it held
        if (task->exiting || g->pc == g->count) return end(g);
        Step *step = &g->steps[g->pc];
        if (step->kind == SPIN) {
            int done = step->slices < 0 ? atomic_load(step->until) : ++g->spun >= step->slices;
            if (done) g->spun = 0, ++g->pc;
            return KERNEL_SLICE_YIELD;
        }
        if (step->kind == POST) {
            LinuxSignalfdSiginfo info = {.ssi_signo = SIGUSR1_, .ssi_code = LINUX_SI_USER};
            CHECK_EQ(kernel_signal_post(&test.process, step->to->task, HOST_SIGNAL_THREAD, &info), 0);
            ++g->pc;
            return KERNEL_SLICE_YIELD;
        }
    }
    const Step *step = &g->steps[g->pc];
    GuestSyscall call = {.number = step->number, .regs = &g->regs};
    memcpy(call.args, step->args, sizeof(call.args));
    GuestSyscallResult result = linux_x86_64_syscall(task, &call);
    if (result.value == KERNEL_PARK && !result.exited) {
        CHECK_EQ(task->locks_held, 0); // a parked call holds nothing
        g->in_call = 1;
        ++g->parks;
        return KERNEL_SLICE_PARKED;
    }
    g->in_call = 0;
    kernel_lock_release(task);
    if (result.exited) return end(g);
    if (result.value == -LINUX_EINTR && step->restart) return KERNEL_SLICE_YIELD;
    g->results[g->pc++] = result.value;
    return KERNEL_SLICE_YIELD;
}

static void start(void) {
    memset(&guest, 0, sizeof(guest));
    region = (GuestRegion){.start = {at(&guest)}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    guest.sleep[1] = 30 * MS;
    guest.timeout[1] = 20 * MS;
    guest.itimer[3] = 20000; // it_value.tv_usec
    guest.usr2 = UINT64_C(1) << (SIGUSR2_ - 1);
    guest.blocked = guest.usr2 | UINT64_C(1) << (SIGALRM_ - 1);
    guest.wait[1] = 200 * MS;
    guest.sigevent[2] = SIGUSR2_; // sigev_signo; sigev_notify 0: SIGEV_SIGNAL
    guest.itimerspec[1] = 5 * MS; // it_interval
    guest.itimerspec[3] = 5 * MS; // it_value
    test_instance_start(&test, PID);
    test.process.host = &host;
    test.process.abi = &guest_abi_x86_64;
    test.process.machine = GUEST_X86_64;
    test.process.memory = &memory;
    test.process.sched = &sched; // its timers are the time queue's
    kernel_locks_init(&test.process.locks);
    guest_fd_table_init(&table);
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    CHECK_EQ(guest_fd_add(&table, (GuestFdResource){.kind = GUEST_FILE_KERNEL, .ops = &chan_ops,
                                                   .metadata = (void *)(intptr_t)CHAN_FD}, 0), CHAN_FD);
    CHECK_EQ(guest_fd_add(&table, (GuestFdResource){.kind = GUEST_FILE_KERNEL, .ops = &chan_ops,
                                                   .metadata = (void *)(intptr_t)HOST_FD}, 0), HOST_FD);
    test.process.files = &files;
    kernel_futex_init(&futexes);
    kernel_wq_init(&chan.readers);
    chan.used = 0;
    host_side = (__typeof__(host_side)){0};
    execs = 0;
    guest_count = 0;
    slices = 0;
    CHECK_EQ(kernel_sched_model(sched_host.caps), KERNEL_SCHED_M_TO_1);
    kernel_sched_init(&sched, &sched_host, run, NULL);
}

static void finish(void) {
    for (size_t i = 0; i < guest_count; ++i) CHECK(guests[i].ended);
    CHECK(test.process.tasks == NULL);
    if (test.process.timers) { // the process ends: its timers go, and the time queue holds none of theirs
        kernel_timers_release(&test.process);
        kernel_timers_end(&test.process, NULL);
        CHECK(test.process.timers == NULL);
    }
    CHECK(sched.timers == NULL);
    kernel_sched_destroy(&sched);
    kernel_files_release(&files);
    guest_fd_table_close_all(&table);
    kernel_wq_destroy(&chan.readers);
    kernel_local_instance_destroy(&test.local);
    kernel_current = NULL;
}

static Step call(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    return (Step){.kind = CALL, .number = number, .args = {a0, a1, a2, a3}};
}
static Step futex(uint32_t *word, int op, uint32_t value, const int64_t *timeout) {
    return call(NR_FUTEX, at(word), (uint64_t)(op | FUTEX_PRIVATE_), value, timeout ? at(timeout) : 0);
}
static Step spin(int slices) { return (Step){.kind = SPIN, .slices = slices}; }

// ---- The scenarios --------------------------------------------------------------------------------

static void test_waits(void) {
    start();
    int64_t began = kernel_clock_monotonic_ns();
    memcpy(guest.out[0], "hi", 2);
    // A reads the channel before anyone wrote it.
    Guest *a = guest_new((Step[]){call(NR_READ, 0, at(guest.in[0]), 8, 0)}, 1);
    // B writes it after some guest code, then waits on words[0] until C wakes it.
    Guest *b = guest_new((Step[]){spin(3), call(NR_WRITE, 0, at(guest.out[0]), 2, 0),
                                  futex(&guest.words[0], FUTEX_WAIT_, 0, NULL)}, 3);
    // C sleeps 30 ms, then wakes B, once B waits: the word does not change, so an earlier wake would be
    // lost, and on a slow machine the 30 ms can be over before B's wait begins.
    Guest *c = guest_new((Step[]){call(NR_NANOSLEEP, at(guest.sleep), 0, 0, 0),
                                  {.kind = SPIN, .slices = -1, .until = &b->parks},
                                  futex(&guest.words[0], FUTEX_WAKE_, 1, NULL)}, 3);
    // D waits for a host resource, which the idle primitive completes.
    Guest *d = guest_new((Step[]){call(NR_READ, HOST_FD, at(guest.in[1]), 8, 0)}, 1);
    // E's futex wait times out after 20 ms.
    Guest *e = guest_new((Step[]){futex(&guest.words[1], FUTEX_WAIT_, 0, guest.timeout)}, 1);
    // F waits on words[2] for good; G's signal, which F has a handler for, ends the wait.
    test.process.actions[SIGUSR1_ - 1].handler = 0x1000;
    Guest *f = guest_new((Step[]){futex(&guest.words[2], FUTEX_WAIT_, 0, NULL)}, 1);
    guest_new((Step[]){spin(5), {.kind = POST, .to = f}}, 2);

    kernel_sched_run(&sched);

    CHECK_EQ(a->results[0], 2);
    CHECK(!memcmp(guest.in[0], "hi", 2));
    CHECK(a->parks >= 1);
    CHECK_EQ(b->results[1], 2);
    CHECK_EQ(b->results[2], 0); // woken, the word unchanged
    CHECK(b->parks >= 1);
    CHECK_EQ(c->results[0], 0);
    CHECK_EQ(c->results[2], 1); // it woke B
    CHECK_EQ(d->results[0], 3);
    CHECK(!memcmp(guest.in[1], "net", 3));
    CHECK_EQ(host_side.watched, 1);
    CHECK_EQ(e->results[0], -LINUX_ETIMEDOUT);
    CHECK_EQ(f->results[0], -LINUX_EINTR);
    CHECK(f->parks >= 1);
    CHECK(kernel_clock_monotonic_ns() - began >= 30 * MS);
    // Nothing spun while every thread waited: a few slices, a few idles. Whether the idle primitive
    // slept is the clock's to say, not the scheduler's: on a slow machine (ThreadSanitizer) C's 30 ms
    // can be over before every thread waits, and the timer then fires with no sleep at all.
    CHECK(host_side.idles <= 10);
    CHECK(slices < 100);
    finish();
}

// The frozen callback: every thread is held at a safe point, with its registers.
static int frozen_calls;
static _Atomic int thawed;

static void frozen(void *context, KernelProcess *process) {
    (void)context;
    ++frozen_calls;
    size_t held = 0;
    for (KernelTask *task = process->tasks; task; task = task->next_task) {
        CHECK(task->parked);
        CHECK(task->regs != NULL);
        CHECK_EQ(task->locks_held, 0);
        ++held;
    }
    CHECK_EQ(held, 3);
    atomic_store(&thawed, 1);
    kernel_signal_thaw(process);
}

static void freeze_soon(KernelSchedTimer *timer) {
    (void)timer;
    kernel_sched_freeze(&sched, &test.process, frozen, NULL);
}

static void test_freeze(void) {
    start();
    frozen_calls = 0;
    atomic_store(&thawed, 0);
    memcpy(guest.out[1], "x", 1);
    // P reads the channel; R waits on words[3]; Q runs guest code until the thaw, then writes the
    // channel and wakes R. The freeze comes while P and R are parked and Q runs.
    Step receive_again = call(NR_READ, 0, at(guest.in[2]), 8, 0);
    receive_again.restart = 1;
    Guest *p = guest_new(&receive_again, 1);
    Step wait_again = futex(&guest.words[3], FUTEX_WAIT_, 0, NULL);
    wait_again.restart = 1;
    Guest *r = guest_new(&wait_again, 1);
    Guest *q = guest_new((Step[]){{.kind = SPIN, .slices = -1, .until = &thawed},
                                  call(NR_WRITE, 0, at(guest.out[1]), 1, 0),
                                  futex(&guest.words[3], FUTEX_WAKE_, 1, NULL)}, 3);
    KernelSchedTimer timer = {0};
    kernel_sched_timer_add(&sched, &timer, kernel_clock_monotonic_ns() + 5 * MS, freeze_soon);

    kernel_sched_run(&sched);

    CHECK_EQ(frozen_calls, 1);
    CHECK(!atomic_load(&test.process.freezing));
    CHECK(p->holds >= 1 && r->holds >= 1 && q->holds >= 1);
    CHECK(p->parks >= 2); // before the freeze, and after it
    CHECK_EQ(p->results[0], 1);
    CHECK_EQ(guest.in[2][0], 'x');
    CHECK_EQ(r->results[0], 0);
    CHECK_EQ(q->results[1], 1);
    CHECK_EQ(q->results[2], 1);
    finish();
}

static void test_execve(void) {
    start();
    Guest *s1 = guest_new((Step[]){spin(1000000)}, 1);                           // in guest code
    Guest *s2 = guest_new((Step[]){futex(&guest.words[4], FUTEX_WAIT_, 0, NULL)}, 1); // a futex wait
    Guest *s3 = guest_new((Step[]){call(NR_READ, 0, at(guest.in[3]), 8, 0)}, 1);  // the channel
    // M runs guest code until the last of them waits, then execve: the others end first.
    Guest *m = guest_new((Step[]){{.kind = SPIN, .slices = -1, .until = &s3->parks},
                                  call(NR_EXECVE, 0, 0, 0, 0)}, 2);

    kernel_sched_run(&sched);

    CHECK_EQ(execs, 1);
    CHECK_EQ(m->results[1], 0);
    CHECK(m->parks >= 1);
    CHECK(s1->ended && s2->ended && s3->ended);
    CHECK_EQ(s1->pc, 0); // ended in guest code
    CHECK(s2->parks >= 1 && s3->parks >= 1);
    CHECK(chan.readers.head == NULL); // no waiter of S3's left on the channel
    CHECK(!kernel_futex_has_waiter_in_range(&futexes, at(&guest.words[4]), 4));
    finish();
}

// Who runs next (refactor/36-scheduler.md section 3): two threads at work have turns of 3 ms, not a
// slice each; one that yields runs a slice and has its turn after the others'; one that wakes runs
// before those at work.
static void test_turns(void) {
    start();
    static _Atomic int stop;
    atomic_store(&stop, 0);
    Guest *a = guest_new((Step[]){{.kind = SPIN, .slices = -1, .until = &stop}}, 1);
    Guest *b = guest_new((Step[]){{.kind = SPIN, .slices = -1, .until = &stop}}, 1);
    // Z sleeps 30 ms while they work: it runs at the next slice's end once it is due.
    Guest *z = guest_new((Step[]){call(NR_NANOSLEEP, at(guest.sleep), 0, 0, 0)}, 1);
    // They work for 80 ms of this host thread's CPU time: on a busy host the clock moves on while neither
    // runs, and 80 ms of it may hold a turn or two.
    const int64_t began = kernel_clock_monotonic_ns();
    const int64_t used = host_thread_cpu_ns();
    unsigned switches = 0, steps = 0, late = 0;
    int64_t deadline, slept = 0;
    const Guest *last = NULL;
    while (!atomic_load(&stop) && kernel_sched_step(&sched, &deadline) == 1) {
        const int64_t now = kernel_clock_monotonic_ns();
        if (last && latest != last && latest != z && last != z) ++switches;
        if (!slept && atomic_load(&z->parks)) slept = now;
        if (slept && now - slept > 30 * MS && !z->ended && latest != z) ++late;
        last = latest;
        ++steps;
        if (host_thread_cpu_ns() - used > 80 * MS) atomic_store(&stop, 1);
    }
    CHECK(z->ended);
    CHECK(late <= 2); // the slice in which it came due, and what the clock moves between two looks
    // A turn is 3 ms by the clock.
    CHECK(switches >= 2 && switches <= (kernel_clock_monotonic_ns() - began) / (3 * MS) + 1);
    CHECK(steps > 10 * switches);
    kernel_sched_run(&sched);
    CHECK(a->ended && b->ended);
    finish();
}

static void test_timers(void) {
    start();
    int64_t began = kernel_clock_monotonic_ns();
    test.process.actions[SIGALRM_ - 1].handler = 0x1000;
    // A: ITIMER_REAL in 20 ms, then pause, which SIGALRM ends. It blocks SIGUSR2, which is B's to take: the
    // process's signal goes to a thread that does not block it.
    Guest *a = guest_new((Step[]){call(NR_RT_SIGPROCMASK, SIG_BLOCK_, at(&guest.usr2), 0, 8),
                                  call(NR_SETITIMER, 0, at(guest.itimer), 0, 0), call(NR_PAUSE, 0, 0, 0, 0)}, 3);
    // B: blocks SIGUSR2 (and SIGALRM, which is A's to take), makes a POSIX timer of it every 5 ms, takes three of its signals with
    // sigtimedwait, deletes it, and waits 30 ms for one more, which does not come.
    Step take[3];
    for (int i = 0; i < 3; ++i)
        take[i] = call(NR_RT_SIGTIMEDWAIT, at(&guest.usr2), at(guest.info[i]), at(guest.wait), 8);
    Guest *b = guest_new((Step[]){call(NR_RT_SIGPROCMASK, SIG_BLOCK_, at(&guest.blocked), 0, 8),
                                  call(NR_TIMER_CREATE, CLOCK_MONOTONIC_, at(guest.sigevent), at(&guest.timer_id), 0),
                                  call(NR_TIMER_SETTIME, 0, 0, at(guest.itimerspec), 0), take[0], take[1], take[2]}, 6);

    kernel_sched_run(&sched);

    CHECK_EQ(a->results[0], 0);
    CHECK_EQ(a->results[1], 0);
    CHECK_EQ(a->results[2], -LINUX_EINTR);
    CHECK(kernel_clock_monotonic_ns() - began >= 20 * MS);
    for (int i = 0; i < 3; ++i) {
        CHECK_EQ(b->results[3 + i], SIGUSR2_);
        CHECK_EQ(guest.info[i][0], SIGUSR2_); // si_signo
        CHECK_EQ(guest.info[i][2], SI_TIMER_); // si_code
    }
    CHECK(test.process.timers != NULL);
    CHECK(sched.timers != NULL); // the periodic timer's entry, still queued

    // The same process deletes it: nothing more comes, and the entry leaves the queue once it fires.
    guest.wait[1] = 30 * MS;
    Guest *c = guest_new((Step[]){call(NR_TIMER_DELETE, (uint64_t)guest.timer_id, 0, 0, 0),
                                  call(NR_RT_SIGTIMEDWAIT, at(&guest.usr2), at(guest.info[0]), at(guest.wait), 8)}, 2);
    c->task->signal_mask = guest.usr2;
    kernel_signal_queue_clear(&test.process.shared_pending); // what came after B's last take
    kernel_sched_run(&sched);
    CHECK_EQ(c->results[0], 0);
    CHECK_EQ(c->results[1], -LINUX_EAGAIN);
    // The waits were the idle primitive's, not spinning (whether it slept is the clock's: see test_waits).
    CHECK(host_side.idles <= 20);
    finish();
}

// A word watch fires between two slices once its word moves, and only then.
static _Atomic uint32_t watched_word;
static int watch_fired;
static void watch_fire(KernelSchedWatch *watch) {
    (void)watch;
    ++watch_fired;
}
static void move_word(KernelSchedTimer *timer) {
    (void)timer;
    atomic_fetch_add(&watched_word, 1);
}

static void test_watches(void) {
    start();
    KernelSchedWatch watch = {0};
    kernel_sched_watch_add(&sched, &watch, &watched_word, atomic_load(&watched_word), watch_fire);
    KernelSchedTimer timer = {0};
    kernel_sched_timer_add(&sched, &timer, kernel_clock_monotonic_ns() + 10 * MS, move_word);
    guest_new((Step[]){call(NR_NANOSLEEP, at(guest.sleep), 0, 0, 0)}, 1); // 30 ms
    kernel_sched_run(&sched);
    CHECK_EQ(watch_fired, 1);
    CHECK(!watch.queued);
    CHECK(sched.watches == NULL);
    finish();
}

// The model is the host's capability: a host that can block keeps 1:1.
static void test_model(void) {
    CHECK_EQ(kernel_sched_model((KernelSchedCaps){.can_block = 1, .shared_memory = 1}), KERNEL_SCHED_IN_PLACE);
    CHECK_EQ(kernel_sched_model((KernelSchedCaps){.can_block = 1}), KERNEL_SCHED_IN_PLACE);
    CHECK_EQ(kernel_sched_model((KernelSchedCaps){.shared_memory = 1}), KERNEL_SCHED_M_TO_1);
    CHECK_EQ(kernel_sched_model((KernelSchedCaps){0}), KERNEL_SCHED_M_TO_1);
}

int main(void) {
    test_model();
    test_waits();
    test_freeze();
    test_execve();
    test_timers();
    test_turns();
    test_watches();
    return check_result();
}
