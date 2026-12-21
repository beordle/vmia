// How a socket call on the instance's transport waits (transport_wait.h).

#include "transport_wait.h"
#include "../linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/fd/fd_events.h"
#include "core/net/socket.h"
#include "core/task/task.h"

#include <stdlib.h>

// Another wake point a parked call waits on (a full receiver's, a listener's, the pool's): the
// park keeps the watch until the call runs again.
typedef struct {
    KernelWakeWatch watch;
    KernelWake *wake;
} BorrowedWatch;

static void borrowed_release(void *object) {
    BorrowedWatch *borrowed = object;
    kernel_wake_unwatch(borrowed->wake, &borrowed->watch);
    free(borrowed);
}

enum { PARK_DONE = 1, PARK_AGAIN = 0, PARK_SLEEP = -1 };

// One try with the park's waiter on `point`'s watch: PARK_DONE with *result (the try's own, or
// KERNEL_PARK, or -EINTR: a signal is pending), PARK_AGAIN to look at another wake point (*wait),
// or PARK_SLEEP when the call cannot park and sleeps instead.
static int park_try(const KernelTransportWaiter *waiter, KernelWakePoint *point, uint32_t *wait, uint32_t interest,
                    KernelTransportAttempt attempt, void *context, KernelTransportParkable parkable, int64_t deadline,
                    int64_t *result) {
    KernelTask *task = kernel_current;
    KernelTransport *view = waiter->view;
    KernelParkWait *slot = kernel_park_reserve(task, 1);
    if (!slot) return PARK_SLEEP;
    BorrowedWatch *borrowed = NULL;
    KernelWaiterQueue *queue = &waiter->watch->queue;
    if (*wait != waiter->ref) {
        if (!(borrowed = malloc(sizeof(*borrowed)))) return PARK_SLEEP;
        borrowed->wake = view->wake;
        kernel_wake_watch(view->wake, &borrowed->watch, point);
        queue = &borrowed->watch.queue;
    }
    slot->queue = queue;
    slot->waiter.interest_mask = interest | GUEST_EVENT_ERR | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP;
    kernel_wq_add(queue, &slot->waiter);
    kernel_wake_arm(view->wake, point);
    uint32_t again = *wait;
    *result = attempt(context, &again);
    int outcome = *result != -LINUX_EAGAIN ? PARK_DONE : again != *wait ? PARK_AGAIN : PARK_SLEEP;
    if (outcome == PARK_SLEEP && (!parkable || parkable(context))) {
        *result = kernel_park_hold(task, 1, 0, NULL, deadline); // -EINTR takes the waiter off
        if (*result == KERNEL_PARK && borrowed) {
            slot->kept = borrowed;
            slot->release = borrowed_release;
            borrowed = NULL;
        }
        outcome = PARK_DONE;
    } else {
        kernel_park_drop(slot, 1);
    }
    if (borrowed) borrowed_release(borrowed);
    *wait = again;
    return outcome;
}

// When a call that must wait gives up: 0 never waits, -1 waits for ever. A parked call that runs
// again keeps the deadline it began with (kernel_park_fixed).
static int64_t deadline_of(const KernelTransportWaiter *waiter, int nonblock, const KernelTimeval *timeout,
                           uint32_t interest, int parking) {
    if (nonblock) return 0;
    KernelTimeval own;
    if (!timeout) {
        own = kernel_transport_timeout(waiter->view, waiter->ref, interest == GUEST_EVENT_OUT);
        timeout = &own;
    }
    int64_t deadline = guest_socket_timeout_deadline(*timeout);
    return parking && deadline > 0 ? kernel_park_fixed(kernel_current, deadline) : deadline;
}

int64_t kernel_transport_wait(const KernelTransportWaiter *waiter, int nonblock, const KernelTimeval *timeout,
                              uint32_t interest, KernelTransportAttempt attempt, void *context,
                              KernelTransportParkable parkable) {
    int parking = kernel_park_may(kernel_current);
    uint32_t wait = waiter->ref;
    int64_t result = attempt(context, &wait);
    if (result != -LINUX_EAGAIN) return result;
    int64_t deadline = deadline_of(waiter, nonblock, timeout, interest, parking);
    if (!deadline) return result;
    KernelTransport *view = waiter->view;
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    for (;;) {
        if (deadline >= 0 && kernel_clock_monotonic_ns() >= deadline) break;
        KernelWakePoint *point = kernel_transport_point(view, wait);
        if (!point) { // gone meanwhile: try again
            result = attempt(context, &wait);
            if (result != -LINUX_EAGAIN) break;
            continue;
        }
        if (parking) {
            int outcome = park_try(waiter, point, &wait, interest, attempt, context, parkable, deadline, &result);
            if (outcome == PARK_DONE) break;
            if (outcome == PARK_AGAIN) continue;
            parking = 0;
            continue;
        }
        KernelWakeWatch other;
        KernelWaiterQueue *queue = &waiter->watch->queue;
        int borrowed = wait != waiter->ref; // a full receiver's, a listener's, the pool's
        if (borrowed) {
            kernel_wake_watch_call(view->wake, &other, point);
            queue = &other.queue;
        }
        KernelWaiter sleeper = {.blocker = &blocker,
                                .interest_mask = interest | GUEST_EVENT_ERR | GUEST_EVENT_HUP | GUEST_EVENT_RDHUP};
        kernel_blocker_reset(&blocker);
        kernel_wq_add(queue, &sleeper);
        kernel_wake_arm(view->wake, point);
        uint32_t again = wait;
        result = attempt(context, &again);
        int sleep = result == -LINUX_EAGAIN && again == wait;
        int woken = 0;
        if (sleep) {
            const KernelBlockHooks *block = view->block ? view->block : &kernel_block_hooks;
            block->unlock_before_sleep(block->ctx);
            woken = kernel_blocker_wait_interruptible(&blocker, deadline);
            block->lock_after_sleep(block->ctx);
        }
        kernel_wq_remove(queue, &sleeper);
        if (borrowed) kernel_wake_unwatch(view->wake, &other);
        wait = again;
        if (result != -LINUX_EAGAIN) break;
        if (woken == -LINUX_ETIMEDOUT) break; // -EAGAIN
        if (woken < 0) {
            result = woken;
            break;
        }
    }
    kernel_blocker_destroy(&blocker);
    return result;
}
