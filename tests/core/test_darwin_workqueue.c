// A returning worker must leave an owned request queued without delaying unrelated jobs.
#include "check.h"
#include "core/task/darwin_workqueue.h"
#include "core/task/task.h"

#include <stdlib.h>

static void no_wait(void) { CHECK(0); }

static int sleeps;
static void count_sleep(void) { ++sleeps; }
static void resume(void) {}

int main(void) {
    enum { WORKQ_KERNRETURN = 368, WORKQ_RETURN = 4, WORKLOOP_FILTER = -17, REQUEST = 1 };
    uint64_t stack[1024] = {0};
    const uint64_t base = (uintptr_t)stack;
    GuestMemory memory = {
        .stack = {.start = {base}, .size = sizeof(stack), .permissions = GUEST_READ | GUEST_WRITE},
        .page_size = 4096,
    };
    KernelProcess *process = calloc(1, sizeof(*process));
    KernelTask *task = calloc(1, sizeof(*task));
    if (!process || !task) return 1;
    kernel_locks_init(&process->locks);
    process->memory = &memory;
    process->tasks = task;
    task->process = process;
    task->darwin.stack_bottom = base;
    task->darwin.pthread = base + sizeof(stack);
    DarwinWorkqueue *queue = &process->darwin.workqueue;
    queue->pthread_size = 256;
    const DarwinHost host = {.unlock_before_wait = no_wait, .lock_after_wait = no_wait};
    DarwinThreadStart start;
    const uint64_t args[8] = {WORKQ_RETURN};
    const uint64_t role = UINT64_C(1) << 37, enqueued = 1;
    DarwinWorkqueueEvent *request = &queue->events[0];
    *request = (DarwinWorkqueueEvent){
        .event = {.ident = base, .filter = WORKLOOP_FILTER, .fflags = REQUEST,
                  .ext = {0, base, UINT64_C(0x3700000001), role | enqueued}},
        .workloop = base, .pending = 1, .enabled = 1,
    };
    kernel_darwin_workqueue_rebuild_index(queue);
    // The enqueue bit can remain set while a synchronous thread owns the queue.
    stack[0] = role | enqueued | 0x17c;
    queue->pending[0][4] = 1;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, WORKQ_KERNRETURN, args, &start), 0);
    CHECK_EQ(task->darwin.workloop, 0);
    CHECK_EQ(request->pending, 1);
    CHECK_EQ(queue->pending[0][4], 0);

    // On release the pending request runs, even though QoS changed in the meantime.
    stack[0] = role | enqueued | (UINT64_C(4) << 32);
    queue->pending[0][4] = 1;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, WORKQ_KERNRETURN, args, &start), 0);
    CHECK_EQ(task->darwin.workloop, base);
    CHECK_EQ(request->pending, 0);

    // A role change invalidates the next request even while the enqueue bit stays set.
    stack[0] = enqueued;
    request->pending = 1;
    kernel_darwin_workqueue_rebuild_index(queue);
    queue->pending[0][4] = 1;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, WORKQ_KERNRETURN, args, &start), 0);
    CHECK_EQ(task->darwin.workloop, 0);
    CHECK_EQ(request->pending, 0);
    CHECK_EQ(queue->pending[0][4], 0);

    // An ordinary pending signal cannot complete WORKQ_RETURN. It must not
    // cause repeated ABI lock round trips before the timer becomes ready.
    enum { TIMER_FILTER = -7, ONESHOT = 0x10, SIGCHLD_LINUX = 17 };
    *request = (DarwinWorkqueueEvent){
        .event = {.ident = 7, .filter = TIMER_FILTER, .flags = ONESHOT},
        .timer_deadline_ns = kernel_clock_monotonic_ns() + 20000000, .enabled = 1,
    };
    kernel_darwin_workqueue_rebuild_index(queue);
    kernel_current = task;
    CHECK_EQ(kernel_signal_queue_post(&process->shared_pending,
                                      &(LinuxSignalfdSiginfo){.ssi_signo = SIGCHLD_LINUX}), 1);
    const DarwinHost waiting = {.unlock_before_wait = count_sleep, .lock_after_wait = resume};
    CHECK_EQ(kernel_darwin_workqueue(task, &waiting, WORKQ_KERNRETURN, args, &start), 0);
    CHECK(sleeps <= 1); // The timer may already be due if the host preempted us.
    CHECK_EQ(start.registers[5], 1);
    CHECK_EQ(kernel_signal_queue_take(&process->shared_pending, UINT64_MAX, NULL), SIGCHLD_LINUX);
    kernel_current = NULL;

    kernel_rwlock_destroy(&process->locks.mm);
    kernel_rwlock_destroy(&process->locks.files);
    kernel_mutex_destroy(&process->locks.signals);
    free(task);
    free(process);
    return check_result();
}
