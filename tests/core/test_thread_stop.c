// Stopping a process's other threads (kernel_signal_stop_others, core/task/sys_signal.h) when two stops
// overlap: an execve that ends the other threads while a snapshot's freeze waits for them. Real
// host threads play the guest's; each goes where a worker goes when it reaches the kernel: it
// ends if it is exiting, and otherwise parks (kernel_signal_park). Neither stopper may spin while
// it waits: the CPU time they take stays far below the time they wait.
//
// Then an execve that parks while the other threads end (refactor/35-exec-phases.md, phase B), as
// the dispatcher runs it: the prepared program is the park's until the call runs again, a signal
// with a handler pending meanwhile does not end the wait, and the program comes back whole.

#include "check.h"
#include "core/task/clock.h"
#include "linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/signal.h"
#include "core/event/park.h"
#include "core/event/waiter.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"

#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum { HOLD_MS = 300, PATIENCE_MS = 5000 };

static KernelProcess process;

static int wait_signal(KernelProcess *p, uint32_t seen, int64_t *timeout_ns) {
    struct timespec timeout = {0};
    if (timeout_ns) timeout = (struct timespec){.tv_sec = *timeout_ns / 1000000000, .tv_nsec = *timeout_ns % 1000000000};
    kernel_block_begin_current();
    syscall(SYS_futex, (uint32_t *)&p->signal_events, FUTEX_WAIT_PRIVATE, seen, timeout_ns ? &timeout : NULL, NULL, 0);
    kernel_block_end_current();
    return 0;
}
static void signal_posted(KernelProcess *p) {
    syscall(SYS_futex, (uint32_t *)&p->signal_events, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}
static _Atomic int interrupts;
static void interrupt_task(KernelTask *task) {
    atomic_fetch_add(&interrupts, 1);
    kernel_task_interrupt(task);
}
static void no_default(int signal) { (void)signal; }
static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted, .interrupt = interrupt_task};
static const HostProc host_proc = {.default_action = no_default};
static const Host host = {.thread = &host_thread, .proc = &host_proc};

static int64_t now_ms(void) { return kernel_clock_monotonic_ns() / 1000000; }

static int64_t thread_cpu_ms(void) {
    struct timespec spent;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &spent);
    return (int64_t)spent.tv_sec * 1000 + spent.tv_nsec / 1000000;
}

// The thread an execve ends: asleep in a kernel wait until the freeze wakes it, then parked.
static KernelTask other = {.process = &process, .tid = 102};
static _Atomic int other_asleep, other_ended;

static void *run_other(void *argument) {
    (void)argument;
    KernelThreadBlocker asleep;
    kernel_blocker_init(&asleep);
    kernel_current = &other;
    for (;;) {
        atomic_store(&other_asleep, 1);
        kernel_blocker_wait_interruptible(&asleep, -1);
        kernel_lock_acquire(&other, KSYS_LOCK_SIGNAL);
        if (other.exiting) {
            kernel_task_unlink(&other);
            kernel_lock_release(&other);
            break;
        }
        GuestContext regs = {0};
        kernel_signal_park(&other, &regs);
        kernel_lock_release(&other);
    }
    kernel_blocker_destroy(&asleep);
    atomic_store(&other_ended, 1);
    return NULL;
}

// The snapshot's control thread: a task of its own, outside the thread list.
static KernelTask freezer = {.process = &process};
static _Atomic int frozen;
static int64_t freezer_cpu_ms;

static void *run_freezer(void *argument) {
    (void)argument;
    kernel_current = &freezer;
    int64_t cpu = thread_cpu_ms();
    kernel_lock_acquire(&freezer, KSYS_LOCK_SIGNAL);
    kernel_signal_freeze(&freezer);
    freezer_cpu_ms = thread_cpu_ms() - cpu;
    atomic_store(&frozen, 1);
    kernel_signal_thaw(&process);
    kernel_lock_release(&freezer);
    return NULL;
}

static void wait_for(_Atomic int *flag) {
    int64_t deadline = now_ms() + PATIENCE_MS;
    while (!atomic_load(flag) && now_ms() < deadline) usleep(1000);
    CHECK(atomic_load(flag));
}

// The freeze begins while `self` runs: the other thread parks, and the freeze waits for `self`.
// Then `self` execs, which ends the parked thread, and takes HOLD_MS to load the new program
// before its call ends, where it parks too. Neither wait spins.
static void test_execve_during_freeze(void) {
    KernelTask *self = kernel_current;
    pthread_t other_thread, freezer_thread;
    pthread_create(&other_thread, NULL, run_other, NULL);
    wait_for(&other_asleep);
    pthread_create(&freezer_thread, NULL, run_freezer, NULL);
    int64_t deadline = now_ms() + PATIENCE_MS;
    for (;;) {
        kernel_lock_acquire(self, KSYS_LOCK_SIGNAL);
        int parked = other.parked;
        kernel_lock_release(self);
        if (parked || now_ms() > deadline) break;
        usleep(1000);
    }
    CHECK(other.parked);

    // execve: the parked thread ends.
    kernel_lock_acquire(self, KSYS_LOCK_ALL);
    int64_t cpu = thread_cpu_ms(), start = now_ms();
    CHECK_EQ(kernel_exec_end_threads(self, &(KernelProgram){0}), 0); // in place: no park window
    int64_t exec_cpu_ms = thread_cpu_ms() - cpu;
    CHECK(process.tasks == self && !self->next_task);
    // Loading the new program, with the locks held, as a worker's execve.
    int before = atomic_load(&interrupts);
    usleep(HOLD_MS * 1000);
    int kicked = atomic_load(&interrupts) - before;
    CHECK(!atomic_load(&frozen));
    // The call ends: this thread parks until the snapshot is taken.
    GuestContext regs = {0};
    kernel_signal_park(self, &regs);
    kernel_lock_release(self);
    pthread_join(freezer_thread, NULL);
    pthread_join(other_thread, NULL);
    CHECK(atomic_load(&frozen));
    CHECK(atomic_load(&other_ended));
    // A spinning waiter takes about all the time it waits.
    int64_t waited = now_ms() - start;
    CHECK(waited >= HOLD_MS);
    CHECK(exec_cpu_ms < 50);
    CHECK(freezer_cpu_ms < waited / 10);
    // The freezer sleeps on the locks the execve holds: it does not interrupt the thread every
    // 10 ms meanwhile.
    CHECK(kicked < HOLD_MS / 20);
}

// A thread the parked execve ends: asleep in a kernel wait, as `other` was.
static KernelTask late = {.process = &process, .tid = 103};
static _Atomic int late_asleep, late_ended;

static void *run_late(void *argument) {
    (void)argument;
    KernelThreadBlocker asleep;
    kernel_blocker_init(&asleep);
    kernel_current = &late;
    for (;;) {
        atomic_store(&late_asleep, 1);
        kernel_blocker_wait_interruptible(&asleep, -1);
        kernel_lock_acquire(&late, KSYS_LOCK_SIGNAL);
        int exiting = late.exiting;
        if (exiting) kernel_task_unlink(&late);
        kernel_lock_release(&late);
        if (exiting) break;
    }
    kernel_blocker_destroy(&asleep);
    atomic_store(&late_ended, 1);
    return NULL;
}

// A prepared program with something of its own to release (kernel_program_release).
static KernelProgram prepared_program(void) {
    KernelProgram program = {0};
    program.exec.argv = calloc(2, sizeof(char *));
    program.exec.argv[0] = strdup("new");
    return program;
}

static void test_execve_parks(void) {
    KernelTask *self = kernel_current;
    kernel_lock_acquire(self, KSYS_LOCK_ALL);
    kernel_task_link(&late);
    kernel_lock_release(self);
    pthread_t late_thread;
    pthread_create(&late_thread, NULL, run_late, NULL);
    wait_for(&late_asleep);
    // A signal the thread can take: a plain wait would end with EINTR, this one does not.
    LinuxSignalfdSiginfo usr1 = {.ssi_signo = 10};
    kernel_signal_queue_post(&self->pending, &usr1);

    KernelProgram program = prepared_program();
    char **argv = program.exec.argv;
    int was_open = kernel_park_open(self);
    kernel_lock_acquire(self, KSYS_LOCK_ALL);
    int64_t result = kernel_exec_end_threads(self, &program);
    CHECK_EQ(result, KERNEL_PARK);
    CHECK(!program.exec.argv); // the park's now
    int rounds = 0;
    int64_t deadline = now_ms() + PATIENCE_MS;
    while (result == KERNEL_PARK && now_ms() < deadline) {
        // The dispatcher: lets go of the locks, waits, takes them again, runs the call again.
        kernel_lock_release(self);
        kernel_park_wait(self);
        kernel_lock_acquire(self, KSYS_LOCK_ALL);
        kernel_park_settle(self);
        CHECK_EQ(kernel_exec_prepared(self, &program), 1);
        CHECK(program.exec.argv == argv);
        result = kernel_exec_end_threads(self, &program);
        ++rounds;
    }
    CHECK_EQ(result, 0);
    CHECK(rounds >= 1);
    CHECK(process.tasks == self && !self->next_task);
    CHECK(program.exec.argv == argv && !strcmp(program.exec.argv[0], "new"));
    kernel_park_done(self);
    kernel_lock_release(self);
    kernel_park_close(self, was_open);
    kernel_program_release(&program);
    pthread_join(late_thread, NULL);
    CHECK(atomic_load(&late_ended));
    kernel_signal_queue_clear(&self->pending);
    kernel_park_release(self);
}

int main(void) {
    process = (KernelProcess){.pid = 100, .machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .host = &host};
    kernel_locks_init(&process.locks, KERNEL_LOCKS_FINE);
    static KernelTask self = {.process = &process, .tid = 100};
    kernel_current = &self;
    kernel_lock_acquire(&self, KSYS_LOCK_ALL);
    kernel_task_link(&self);
    kernel_task_link(&other);
    kernel_lock_release(&self);
    test_execve_during_freeze();
    test_execve_parks();
    return check_result();
}
