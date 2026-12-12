// KernelThreadBlocker, KernelWaiterQueue and the host_sync.h clocks they sleep on.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/task/sys_signal.h"
#include "core/event/waiter.h"

#include <pthread.h>
#include <time.h>

enum { MS = 1000000 };

static void sleep_ms(int ms) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)ms * MS};
    nanosleep(&ts, NULL);
}

static void *signal_later(void *arg) {
    sleep_ms(20);
    kernel_blocker_signal(arg, GUEST_EVENT_IN);
    return NULL;
}

// Posts SIGUSR1 to the task and wakes it, as a host does from another thread.
static void *interrupt_later(void *arg) {
    KernelTask *task = arg;
    sleep_ms(20);
    kernel_signal_queue_post(&task->pending, &(LinuxSignalfdSiginfo){.ssi_signo = 10, .ssi_code = LINUX_SI_TKILL});
    kernel_task_interrupt(task);
    return NULL;
}

static void check_interruptible(void) {
    KernelProcess process = {0};
    KernelTask task = {.process = &process};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_current = &task;

    // A signal arriving meanwhile ends the wait.
    pthread_t thread;
    pthread_create(&thread, NULL, interrupt_later, &task);
    CHECK_EQ(kernel_blocker_wait_interruptible(&blocker, -1), -LINUX_EINTR);
    pthread_join(thread, NULL);
    CHECK(task.sleeping == NULL);

    // One already pending ends it at once; a blocked one does not.
    CHECK_EQ(kernel_blocker_wait_interruptible(&blocker, -1), -LINUX_EINTR);
    task.signal_mask = UINT64_C(1) << 9;
    CHECK_EQ(kernel_blocker_wait_interruptible(&blocker, kernel_clock_monotonic_ns() + 10 * MS), -LINUX_ETIMEDOUT);
    task.signal_mask = 0;

    // A wait without an EINTR path keeps the signal pending for syscall return.
    CHECK_EQ(kernel_blocker_wait_control(&blocker, kernel_clock_monotonic_ns() + 10 * MS), -LINUX_ETIMEDOUT);
    CHECK_EQ(kernel_signal_deliverable(&task), UINT64_C(1) << 9);
    pthread_create(&thread, NULL, signal_later, &blocker);
    CHECK_EQ(kernel_blocker_wait_control(&blocker, kernel_clock_monotonic_ns() + 1000 * MS), 0);
    pthread_join(thread, NULL);
    CHECK_EQ(blocker.events, GUEST_EVENT_IN);
    kernel_blocker_reset(&blocker);
    atomic_store(&process.freezing, 1);
    CHECK_EQ(kernel_blocker_wait_control(&blocker, kernel_clock_monotonic_ns()), -LINUX_EINTR);
    atomic_store(&process.freezing, 0);
    task.exiting = 1;
    CHECK_EQ(kernel_blocker_wait_control(&blocker, kernel_clock_monotonic_ns()), -LINUX_EINTR);
    task.exiting = 0;
    CHECK(task.sleeping == NULL);

    // Without a current task, the wait is not interruptible.
    kernel_current = NULL;
    CHECK_EQ(kernel_blocker_wait_interruptible(&blocker, kernel_clock_monotonic_ns() + 10 * MS), -LINUX_ETIMEDOUT);
    kernel_blocker_destroy(&blocker);
}

int main(void) {
    check_interruptible();
    int64_t a = kernel_clock_monotonic_ns();
    int64_t b = kernel_clock_monotonic_ns();
    CHECK(a > 0 && b >= a);
    CHECK(kernel_clock_realtime_ns() > INT64_C(1600000000) * 1000000000);

    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);

    // A deadline in the past times out without sleeping.
    CHECK_EQ(kernel_blocker_wait_until(&blocker, kernel_clock_monotonic_ns() - 1), -LINUX_ETIMEDOUT);

    // A timeout is reported only once the deadline has really passed.
    int64_t start = kernel_clock_monotonic_ns();
    CHECK_EQ(kernel_blocker_wait_until(&blocker, start + 30 * MS), -LINUX_ETIMEDOUT);
    CHECK(kernel_clock_monotonic_ns() - start >= 30 * MS);

    // A signal from another thread ends an infinite wait and carries its events.
    pthread_t thread;
    pthread_create(&thread, NULL, signal_later, &blocker);
    CHECK_EQ(kernel_blocker_wait_until(&blocker, -1), 0);
    CHECK_EQ(blocker.events, GUEST_EVENT_IN);
    pthread_join(thread, NULL);

    // Signalled state persists until reset.
    CHECK_EQ(kernel_blocker_wait_until(&blocker, kernel_clock_monotonic_ns() + 1000 * MS), 0);
    kernel_blocker_reset(&blocker);
    CHECK_EQ(kernel_blocker_wait_until(&blocker, kernel_clock_monotonic_ns()), -LINUX_ETIMEDOUT);

    // Wait queues deliver only the events a waiter asked for and bump the edge generations.
    KernelWaiterQueue queue;
    kernel_wq_init(&queue);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_OUT};
    kernel_wq_add(&queue, &waiter);
    uint64_t rd = kernel_wq_gen(&queue, 0), wr = kernel_wq_gen(&queue, 1);
    kernel_wq_notify(&queue, GUEST_EVENT_IN);
    CHECK(!blocker.signaled);
    CHECK(kernel_wq_gen(&queue, 0) == rd + 1 && kernel_wq_gen(&queue, 1) == wr);
    kernel_wq_notify(&queue, GUEST_EVENT_OUT);
    CHECK(blocker.signaled && blocker.events == GUEST_EVENT_OUT);
    CHECK(kernel_wq_gen(&queue, 1) == wr + 1);
    kernel_wq_remove(&queue, &waiter);
    CHECK(!waiter.linked && !queue.head && !queue.tail);
    kernel_wq_destroy(&queue);

    kernel_blocker_destroy(&blocker);
    return check_result();
}
