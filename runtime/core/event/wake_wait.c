// Blocking on a wake point (core/event/wake_wait.h).

#include "core/event/wake_wait.h"

#include "core/event/park.h"
#include "core/fd/fd_events.h"
#include "core/linux_errno.h"
#include "core/task/task.h"

#include <stdlib.h>

// The watch of a parked wait: the park's until the wait ends, in the process that parked.
typedef struct {
    KernelWakeWatch watch;
    KernelWake *wake;
} ParkedWatch;

static void unpark_watch(void *object) {
    ParkedWatch *parked = object;
    kernel_wake_unwatch(parked->wake, &parked->watch);
    free(parked);
}

int64_t kernel_wake_wait(KernelWake *wake, KernelWakePoint *point, KernelWakeAttempt attempt, void *context) {
    int64_t result = attempt(context);
    if (result != -LINUX_EAGAIN) return result;
    KernelTask *task = kernel_current;
    if (task && kernel_park_may(task)) {
        ParkedWatch *parked = calloc(1, sizeof(*parked));
        KernelParkWait *wait = parked ? kernel_park_reserve(task, 1) : NULL;
        if (!wait) {
            free(parked);
            return -LINUX_ENOMEM;
        }
        parked->wake = wake;
        kernel_wake_watch(wake, &parked->watch, point);
        *wait = (KernelParkWait){.waiter = wait->waiter, .queue = &parked->watch.queue, .kept = parked,
                                 .release = unpark_watch};
        wait->waiter.interest_mask = GUEST_EVENT_IN | GUEST_EVENT_OUT;
        kernel_wq_add(&parked->watch.queue, &wait->waiter);
        kernel_wake_arm(wake, point); // subscribed and armed before the look (wake.h)
        result = attempt(context);
        if (result != -LINUX_EAGAIN) {
            kernel_park_drop(wait, 1);
            return result;
        }
        return kernel_park_hold(task, 1, 0, NULL, -1);
    }
    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN | GUEST_EVENT_OUT};
    kernel_wake_watch_call(wake, &watch, point);
    kernel_wq_add(&watch.queue, &waiter);
    for (;;) {
        kernel_blocker_reset(&blocker);
        kernel_wake_arm(wake, point);
        result = attempt(context);
        if (result != -LINUX_EAGAIN) break;
        int wait = kernel_blocker_wait_interruptible(&blocker, -1);
        if (wait < 0 && wait != -LINUX_ETIMEDOUT) {
            result = wait;
            break;
        }
    }
    kernel_wq_remove(&watch.queue, &waiter);
    kernel_wake_unwatch(wake, &watch);
    kernel_blocker_destroy(&blocker);
    return result;
}
