// One thread's sleep on a wake point (point_sleep.h).

#include "core/event/point_sleep.h"
#include "core/event/park.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

static void sleep_release(void *object) {
    KernelPointSleep *sleep = object;
    if (sleep->release) sleep->release(sleep);
    kernel_wake_unwatch(sleep->wake, &sleep->watch);
    free(sleep);
}

KernelPointSleep *kernel_point_sleep_begin(KernelWake *wake, KernelWakePoint *point, KernelTask *task,
                                           KernelPointSleep *stack, size_t size) {
    assert(size >= sizeof(KernelPointSleep));
    KernelPointSleep *sleep = stack;
    KernelParkWait *wait = NULL;
    if (task && kernel_park_may(task)) {
        KernelPointSleep *heap = calloc(1, size);
        wait = heap ? kernel_park_reserve(task, 1) : NULL;
        if (wait) sleep = heap;
        else free(heap); // short of memory: it sleeps
    }
    memset(sleep, 0, size);
    sleep->wake = wake;
    sleep->point = point;
    sleep->wait = wait;
    // On the stack, the call's own; a parked sleep's outlives the call (kernel_park_reserve).
    if (sleep == stack) kernel_wake_watch_call(wake, &sleep->watch, point);
    else kernel_wake_watch(wake, &sleep->watch, point);
    if (wait) {
        wait->queue = &sleep->watch.queue;
        wait->waiter.interest_mask = GUEST_EVENT_IN;
        kernel_wq_add(wait->queue, &wait->waiter);
        return sleep;
    }
    kernel_blocker_init(&sleep->blocker);
    sleep->waiter = (KernelWaiter){.blocker = &sleep->blocker, .interest_mask = GUEST_EVENT_IN};
    kernel_wq_add(&sleep->watch.queue, &sleep->waiter);
    return sleep;
}

// A parking one looks once: the park's blocker was reset when its wait was reserved.
void kernel_point_sleep_arm(KernelPointSleep *sleep) {
    if (!sleep->wait) kernel_blocker_reset(&sleep->blocker);
    kernel_wake_arm(sleep->wake, sleep->point);
}

int64_t kernel_point_sleep_wait(KernelPointSleep *sleep, KernelTask *task, int64_t deadline) {
    if (sleep->wait) {
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) return -LINUX_ETIMEDOUT;
        int64_t result = kernel_park_hold(task, 1, 0, NULL, deadline);
        if (result != KERNEL_PARK) return result;
        sleep->wait->kept = sleep;
        sleep->wait->release = sleep_release;
        sleep->parked = 1;
        return KERNEL_PARK;
    }
    kernel_block_begin(task);
    int result = kernel_blocker_wait_interruptible(&sleep->blocker, deadline);
    kernel_block_end(task);
    return result;
}

void kernel_point_sleep_end(KernelPointSleep *sleep, const KernelPointSleep *stack) {
    if (sleep->parked) return; // the park lets go of it
    if (sleep->wait) {
        assert(sleep != stack); // only a sleep on the heap has a park's wait
        (void)stack;
        kernel_park_drop(sleep->wait, 1);
        kernel_wake_unwatch(sleep->wake, &sleep->watch);
        free(sleep);
        return;
    }
    kernel_wq_remove(&sleep->watch.queue, &sleep->waiter);
    kernel_wake_unwatch(sleep->wake, &sleep->watch);
    kernel_blocker_destroy(&sleep->blocker);
}
