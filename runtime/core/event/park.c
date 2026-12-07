#include "core/event/park.h"

#include "core/linux_errno.h"
#include "core/task/task.h"

int kernel_park_open(KernelTask *task) {
    if (!task) return 0;
    int was = task->park.open;
    task->park.open = 1;
    return was;
}

void kernel_park_close(KernelTask *task, int was_open) {
    if (task) task->park.open = was_open ? 1 : 0;
}

int kernel_park_may(const KernelTask *task) { return task && task->park.open; }

KernelWaiter *kernel_park_waiter(KernelTask *task, uint32_t interest) {
    KernelPark *park = &task->park;
    if (!park->ready) {
        kernel_blocker_init(&park->blocker);
        park->ready = 1;
    }
    kernel_blocker_reset(&park->blocker);
    park->waiter = (KernelWaiter){.blocker = &park->blocker, .interest_mask = interest};
    return &park->waiter;
}

int64_t kernel_park_hold(KernelTask *task, KernelWaiterQueue *q, int64_t deadline_ns) {
    task->park.queue = q;
    task->park.deadline_ns = deadline_ns;
    return KERNEL_PARK;
}

void kernel_park_keep(KernelTask *task, void *kept, void (*release)(void *kept)) {
    KernelPark *park = &task->park;
    if (park->kept) park->release(park->kept);
    park->kept = kept;
    park->release = release;
}

void kernel_park_progress(KernelTask *task, int64_t done) { task->park.progress = done; }

int64_t kernel_park_redo(const KernelTask *task) {
    return task && task->park.redo && task->park.progress > 0 ? task->park.progress : -1;
}

static void unqueue(KernelPark *park) {
    if (!park->queue) return;
    kernel_wq_remove(park->queue, &park->waiter);
    park->queue = NULL;
}

int kernel_park_wait(KernelTask *task) {
    KernelPark *park = &task->park;
    // As any sleep of the thread's: S in /proc, a context switch for perf (kernel_block_begin);
    // the call holds no lock here.
    kernel_block_begin(task);
    int result = kernel_blocker_wait_interruptible(&park->blocker, park->deadline_ns);
    kernel_block_end(task);
    unqueue(park);
    park->redo = 1;
    return result == -LINUX_EINTR ? result : 0;
}

void kernel_park_done(KernelTask *task) {
    KernelPark *park = &task->park;
    unqueue(park);
    if (park->kept) park->release(park->kept);
    park->kept = NULL;
    park->release = NULL;
    park->progress = 0;
    park->redo = 0;
}

void kernel_park_release(KernelTask *task) {
    KernelPark *park = &task->park;
    kernel_park_done(task);
    if (park->ready) kernel_blocker_destroy(&park->blocker);
    park->ready = 0;
}
