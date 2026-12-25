// A returning worker must leave an owned request queued without delaying unrelated jobs.
#include "check.h"
#include "core/linux_errno.h"
#include "core/snapshot/snapshot.h"
#include "personality/darwin/workqueue.h"
#include "personality/darwin/state.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

static void no_wait(void) { CHECK(0); }

static int sleeps;
static void count_sleep(void) { ++sleeps; }
static void resume(void) {}

typedef struct {
    unsigned char bytes[8192];
    size_t size;
} Image;

static int collect(void *context, const void *data, size_t size) {
    Image *image = context;
    if (size > sizeof(image->bytes) - image->size) return -LINUX_ENOMEM;
    memcpy(image->bytes + image->size, data, size);
    image->size += size;
    return 0;
}

static void check_snapshot(KernelProcess *process, unsigned version) {
    Image image = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &image);
    kernel_darwin_snapshot_save(&writer, process);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    SnapshotReader reader, payload;
    uint32_t type = 0, flags = 0;
    CHECK_EQ(snapshot_reader_init(&reader, image.bytes, image.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &payload), 1);
    CHECK_EQ(type, SNAPSHOT_PERSONALITY_PROCESS);
    CHECK_EQ(flags >> 16, version);
    KernelProcess *copy = calloc(1, sizeof(*copy));
    CHECK(copy != NULL);
    if (!copy) return;
    CHECK_EQ(kernel_darwin_snapshot_restore(&payload, version, copy, NULL, 0), 0);
    CHECK_EQ(payload.position, payload.size);
    CHECK_EQ(kernel_darwin_state(copy)->debug_control_channel, kernel_darwin_state(process)->debug_control_channel);
    CHECK_EQ(memcmp(kernel_darwin_state(copy)->workqueue.pending, kernel_darwin_state(process)->workqueue.pending,
                    sizeof(kernel_darwin_state(copy)->workqueue.pending)), 0);
    kernel_darwin_detach(copy);
    free(copy);
}

static int unexpected_spawn(KernelTask *task, const DarwinThreadStart *start, const DarwinAbiThread *thread) {
    (void)task;
    (void)start;
    (void)thread;
    CHECK(0);
    return -LINUX_EAGAIN;
}

static void check_pools(KernelTask *task) {
    enum { KERNRETURN = 368, RETURN = 4, REQUEST = 0x20, COOPERATIVE = 0x30,
           REUSE = 0x20000, OVERCOMMIT_FLAG = 0x10000, COOPERATIVE_FLAG = 0x1000000 };
    const DarwinHost host = {.thread_start = unexpected_spawn, .unlock_before_wait = no_wait,
                             .lock_after_wait = no_wait};
    DarwinThreadStart start;
    DarwinWorkqueue *queue = &kernel_darwin_state(task->process)->workqueue;
    // At the worker limit all requests must survive until a worker returns.
    queue->opened = 1;
    queue->workers = 64;
    check_snapshot(task->process, 4);
    kernel_darwin_state(task->process)->debug_control_channel = 5;
    check_snapshot(task->process, 4);
    kernel_darwin_state(task->process)->debug_control_channel = 0;
    uint64_t request[8] = {COOPERATIVE, 0, 2, 0x800};
    CHECK_EQ(kernel_darwin_workqueue(task, &host, KERNRETURN, request, &start), -LINUX_ENOTSUP);
    request[2] = 1;
    request[3] |= 0x80000000u;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, KERNRETURN, request, &start), -LINUX_EINVAL);
    request[3] = 0x800;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, KERNRETURN, request, &start), 0);
    request[0] = REQUEST;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, KERNRETURN, request, &start), 0);
    request[3] |= 0x80000000u;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, KERNRETURN, request, &start), 0);
    check_snapshot(task->process, 5);
    const uint64_t ret[8] = {RETURN};
    unsigned seen = 0;
    for (unsigned i = 0; i < 3; ++i) {
        CHECK_EQ(kernel_darwin_workqueue(task, &host, KERNRETURN, ret, &start), 0);
        uint32_t flags = (uint32_t)start.registers[4];
        CHECK_EQ(flags & (REUSE | 7), REUSE | 4);
        CHECK((flags & (COOPERATIVE_FLAG | OVERCOMMIT_FLAG)) != (COOPERATIVE_FLAG | OVERCOMMIT_FLAG));
        seen |= flags & COOPERATIVE_FLAG ? 4 : flags & OVERCOMMIT_FLAG ? 2 : 1;
    }
    CHECK_EQ(seen, 7);
    check_snapshot(task->process, 4);
    queue->opened = queue->workers = 0;
}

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
    if (!process || !task) {
        free(process);
        free(task);
        return 1;
    }
    kernel_locks_init(&process->locks);
    process->memory = &memory;
    process->tasks = task;
    task->process = process;
    CHECK(!kernel_darwin_attach(process) && !kernel_darwin_thread_attach(task, NULL));
    kernel_darwin_thread(task)->stack_bottom = base;
    kernel_darwin_thread(task)->pthread = base + sizeof(stack);
    DarwinWorkqueue *queue = &kernel_darwin_state(process)->workqueue;
    queue->pthread_size = 256;
    check_pools(task);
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
    CHECK_EQ(kernel_darwin_thread(task)->workloop, 0);
    CHECK_EQ(request->pending, 1);
    CHECK_EQ(queue->pending[0][4], 0);

    // On release the pending request runs, even though QoS changed in the meantime.
    stack[0] = role | enqueued | (UINT64_C(4) << 32);
    queue->pending[0][4] = 1;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, WORKQ_KERNRETURN, args, &start), 0);
    CHECK_EQ(kernel_darwin_thread(task)->workloop, base);
    CHECK_EQ(request->pending, 0);

    // A role change invalidates the next request even while the enqueue bit stays set.
    stack[0] = enqueued;
    request->pending = 1;
    kernel_darwin_workqueue_rebuild_index(queue);
    queue->pending[0][4] = 1;
    CHECK_EQ(kernel_darwin_workqueue(task, &host, WORKQ_KERNRETURN, args, &start), 0);
    CHECK_EQ(kernel_darwin_thread(task)->workloop, 0);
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
    kernel_task_release(task);
    kernel_darwin_detach(process);

    kernel_rwlock_destroy(&process->locks.mm);
    kernel_rwlock_destroy(&process->locks.files);
    kernel_mutex_destroy(&process->locks.signals);
    free(task);
    free(process);
    return check_result();
}
