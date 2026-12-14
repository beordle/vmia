// One snapshot-freeze scenario for every guest architecture, included by a test per architecture
// (test_snapshot_freeze_x86_64.c, test_snapshot_freeze_aarch64.c), which defines first:
//
//   ARCH_ABI                  the architecture's GuestAbi
//   arch_thread_init(i)       sets up thread i's registers (its own, told apart by i)
//   arch_stop(task, i)        where thread i reaches the kernel, as that architecture's workers do:
//                             a safe point or a system call's end, under the SIGNAL class's locks
//   arch_check(record, size, i)  whether a parked thread's THREAD record (GuestAbi.context_encode)
//                             holds thread i's registers
//
// The scenario is a worker on core's locks, as every worker is: guest threads run "guest code" (a
// loop) until the host interrupts them (HostThread.interrupt, which only flags here, as a kick
// would steer), then stop where they reach the kernel. A control thread freezes the process as
// kernel_snapshot_take does (the SIGNAL class's locks, kernel_signal_freeze), finds every
// thread parked with its registers in task->regs, writes each one's THREAD record
// (GuestAbi.context_encode) and reads it back, lets them go on (kernel_signal_thaw), and freezes
// them a second time. Both architectures run it through the same core path.

#include "check.h"
#include "core/event/kernel_lock.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include "abi/guest_abi.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

enum { THREADS = 3 };

static pthread_mutex_t events_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t events = PTHREAD_COND_INITIALIZER;
static KernelProcess process;
static KernelTask tasks[THREADS], control;
static atomic_int kicked[THREADS], progress[THREADS], done;

// HostThread.wait_signal: lets go of the caller's locks while it waits, as a worker's wait does.
static int wait_signal(KernelProcess *p, uint32_t seen, int64_t *timeout_ns) {
    (void)timeout_ns;
    kernel_block_begin_current();
    pthread_mutex_lock(&events_lock);
    while (atomic_load(&p->signal_events) == seen) pthread_cond_wait(&events, &events_lock);
    pthread_mutex_unlock(&events_lock);
    kernel_block_end_current();
    return 0;
}

static void signal_posted(KernelProcess *p) {
    (void)p;
    pthread_mutex_lock(&events_lock);
    pthread_cond_broadcast(&events);
    pthread_mutex_unlock(&events_lock);
}

static void interrupt(KernelTask *task) { atomic_store(&kicked[task - tasks], 1); }
static void default_action(int signal) { (void)signal; }

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted, .interrupt = interrupt};
static const HostProc host_proc = {.default_action = default_action};
static const Host host = {.thread = &host_thread, .proc = &host_proc};

static void *run(void *argument) {
    int i = (int)(intptr_t)argument;
    arch_thread_init(i);
    kernel_current = &tasks[i];
    while (!atomic_load(&done)) {
        while (!atomic_exchange(&kicked[i], 0) && !atomic_load(&done)) atomic_fetch_add(&progress[i], 1);
        arch_stop(&tasks[i], i);
        CHECK_EQ(tasks[i].locks_held, 0u);
    }
    return NULL;
}

static void sleep_ms(int ms) {
    struct timespec pause = {0, ms * 1000000L};
    nanosleep(&pause, NULL);
}

// Freezes the process, checks every thread's parked registers through its THREAD record, thaws it.
static void freeze_and_check(void) {
    kernel_lock_acquire(&control, KSYS_LOCK_SIGNAL);
    const unsigned held = control.locks_held;
    CHECK_EQ(held, KERNEL_HELD_MM_READ | KERNEL_HELD_SIGNALS);
    kernel_signal_freeze(&control);
    CHECK_EQ(control.locks_held, held); // held again once every thread parked
    int before[THREADS] = {0}; // read below even when a thread failed its check
    for (int i = 0; i < THREADS; ++i) {
        KernelTask *task = &tasks[i];
        CHECK(task->parked);
        CHECK(task->regs != NULL);
        if (!task->regs) continue;
        unsigned char record[GUEST_CONTEXT_RECORD_MAX];
        size_t size = ARCH_ABI.context_encode(task->regs, record, sizeof(record));
        CHECK(size <= sizeof(record));
        CHECK(arch_check(record, size, i));
        before[i] = atomic_load(&progress[i]);
    }
    // Frozen: no thread runs.
    sleep_ms(20);
    for (int i = 0; i < THREADS; ++i) CHECK_EQ(atomic_load(&progress[i]), before[i]);
    kernel_signal_thaw(&process);
    kernel_lock_release(&control);
    CHECK_EQ(control.locks_held, 0u);
    // Thawed: every thread goes on.
    for (int i = 0; i < THREADS; ++i) {
        for (int wait = 0; wait < 500 && atomic_load(&progress[i]) == before[i]; ++wait) sleep_ms(2);
        CHECK(atomic_load(&progress[i]) != before[i]);
        CHECK(!tasks[i].parked);
    }
}

static int run_scenario(void) {
    process = (KernelProcess){.machine = ARCH_ABI.machine, .abi = &ARCH_ABI, .host = &host};
    kernel_locks_init(&process.locks);
    control = (KernelTask){.process = &process};
    kernel_current = &control;
    pthread_t threads[THREADS];
    kernel_lock_acquire(&control, KSYS_LOCK_ALL); // as clone links a thread
    for (int i = 0; i < THREADS; ++i) {
        tasks[i] = (KernelTask){.process = &process, .tid = 100 + i};
        kernel_task_link(&tasks[i]);
    }
    kernel_lock_release(&control);
    for (int i = 0; i < THREADS; ++i) pthread_create(&threads[i], NULL, run, (void *)(intptr_t)i);
    sleep_ms(10);
    freeze_and_check();
    freeze_and_check(); // and again, as a second snapshot of the same process
    atomic_store(&done, 1);
    for (int i = 0; i < THREADS; ++i) pthread_join(threads[i], NULL);
    return check_result();
}
