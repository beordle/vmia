#include "core/event/park.h"

#include "core/event/epoll.h"
#include "core/event/wake.h"
#include "core/instance/instance.h"
#include "core/sched/sched.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdlib.h>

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

KernelThreadBlocker *kernel_park_blocker(KernelTask *task) {
    KernelPark *park = &task->park;
    if (!park->ready) {
        if (task->sched) kernel_blocker_init_callback(&park->blocker, kernel_sched_blocker_ready, task->sched);
        else kernel_blocker_init(&park->blocker);
        park->ready = 1;
    }
    return &park->blocker;
}

// Grows *items to hold `count` of `size` bytes each.
static int room(void **items, size_t *capacity, size_t count, size_t size) {
    if (count <= *capacity) return 1;
    size_t grown = *capacity ? *capacity : 4;
    while (grown < count) grown *= 2;
    void *bigger = realloc(*items, grown * size);
    if (!bigger) return 0;
    *items = bigger;
    *capacity = grown;
    return 1;
}

KernelParkWait *kernel_park_reserve(KernelTask *task, size_t count) {
    KernelPark *park = &task->park;
    if (park->wait_count) return NULL; // a call parks on one set of waits
    if (!room((void **)&park->waits, &park->wait_capacity, count ? count : 1, sizeof(*park->waits)))
        return NULL;
    KernelThreadBlocker *blocker = kernel_park_blocker(task);
    kernel_blocker_reset(blocker);
    for (size_t i = 0; i < count; ++i) park->waits[i] = (KernelParkWait){.waiter = {.blocker = blocker}};
    return park->waits;
}

KernelHostWait *kernel_park_reserve_native(KernelTask *task, size_t natives) {
    KernelPark *park = &task->park;
    if (park->native_count) return NULL;
    if (!room((void **)&park->natives, &park->native_capacity, natives ? natives : 1, sizeof(*park->natives)))
        return NULL;
    return park->natives;
}

void kernel_park_drop(KernelParkWait *waits, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (waits[i].queue) kernel_wq_remove(waits[i].queue, &waits[i].waiter);
        if (waits[i].kept) waits[i].release(waits[i].kept);
        waits[i].queue = NULL;
        waits[i].kept = NULL;
    }
}

int64_t kernel_park_hold(KernelTask *task, size_t waits, size_t natives, KernelParkNativeWait wait_native,
                         int64_t deadline_ns) {
    KernelPark *park = &task->park;
    if (kernel_signal_deliverable(task)) {
        kernel_park_drop(park->waits, waits);
        return -LINUX_EINTR;
    }
    park->wait_count = waits;
    park->native_count = natives;
    park->wait_native = wait_native;
    park->deadline_ns = deadline_ns;
    return KERNEL_PARK;
}

static int64_t hold_word(KernelTask *task, KernelParkWordWait wait_word, void *context, _Atomic uint32_t *word,
                         uint32_t seen, int64_t deadline_ns) {
    KernelPark *park = &task->park;
    park->wait_word = wait_word;
    park->word_context = context;
    park->word = word;
    park->word_seen = seen;
    park->deadline_ns = deadline_ns;
    return KERNEL_PARK;
}

int64_t kernel_park_hold_word(KernelTask *task, KernelParkWordWait wait_word, void *context, _Atomic uint32_t *word,
                              uint32_t seen, int64_t deadline_ns) {
    if (kernel_signal_deliverable(task)) return -LINUX_EINTR;
    return hold_word(task, wait_word, context, word, seen, deadline_ns);
}

int64_t kernel_park_hold_word_killable(KernelTask *task, KernelParkWordWait wait_word, void *context,
                                       _Atomic uint32_t *word, uint32_t seen, int64_t deadline_ns) {
    if (kernel_signal_fatal_pending(task)) return -LINUX_EINTR;
    return hold_word(task, wait_word, context, word, seen, deadline_ns);
}

int64_t kernel_park_hold_word_uninterruptible(KernelTask *task, KernelParkWordWait wait_word, void *context,
                                              _Atomic uint32_t *word, uint32_t seen, int64_t deadline_ns) {
    return hold_word(task, wait_word, context, word, seen, deadline_ns);
}

void kernel_hold_wait(KernelTask *task, const KernelHoldWait *wait) {
    wait->wait(wait->context, task, wait->word, wait->seen, wait->deadline_ns);
}

int64_t kernel_park_fixed(KernelTask *task, int64_t end) {
    KernelPark *park = &task->park;
    if (park->redo && park->has_timeout) return park->timeout_ns;
    park->timeout_ns = end;
    park->has_timeout = 1;
    return end;
}

int64_t kernel_park_timeout(KernelTask *task, int64_t relative_ns) {
    if (relative_ns < 0) return -1;
    KernelPark *park = &task->park;
    if (park->redo && park->has_timeout) return park->timeout_ns;
    int64_t now = kernel_clock_monotonic_ns();
    return kernel_park_fixed(task, now > INT64_MAX - relative_ns ? INT64_MAX : now + relative_ns);
}

int kernel_park_keep(KernelTask *task, void *object, void (*release)(void *object), const void *tag) {
    KernelPark *park = &task->park;
    if (!room((void **)&park->kept, &park->kept_capacity, park->kept_count + 1, sizeof(*park->kept))) {
        release(object);
        return -LINUX_ENOMEM;
    }
    park->kept[park->kept_count++] = (KernelParkKept){object, release, tag};
    return 0;
}

void *kernel_park_reclaim(KernelTask *task, const void *tag) {
    KernelPark *park = &task->park;
    for (size_t i = 0; i < park->kept_count; ++i) {
        if (park->kept[i].tag != tag) continue;
        void *object = park->kept[i].object;
        park->kept[i] = park->kept[--park->kept_count];
        return object;
    }
    return NULL;
}

void kernel_park_progress(KernelTask *task, int64_t done) { task->park.progress = done; }

int64_t kernel_park_redo(const KernelTask *task) {
    return task && task->park.redo && task->park.progress > 0 ? task->park.progress : -1;
}

int kernel_park_again(const KernelTask *task) { return task && task->park.redo; }

uint32_t kernel_park_parts(KernelTask *task, int64_t *started) {
    KernelPark *park = &task->park;
    if (!park->redo || !park->has_parts) {
        park->part = 0;
        park->parts_started = kernel_clock_monotonic_ns();
        park->has_parts = 1;
    }
    if (started) *started = park->parts_started;
    return park->part;
}

void kernel_park_part(KernelTask *task, uint32_t part) {
    KernelPark *park = &task->park;
    park->part = part;
    park->progress = 0;
    park->has_timeout = 0;
    park->redo = 0;
}

// A wait on queues of points of the instance's (a pipe's or a socket's whose other end another
// process has; an epoll's of them), and maybe on this process's own, sleeps where a notification
// from another process wakes it itself (kernel_wake_direct_wait): for its point, when it has one,
// else for any. Not one that also waits for host resources. Whether it did, and the wait is over.
static int direct(KernelTask *task, KernelPark *park) {
    if (park->wait_word || (park->wait_native && park->native_count) || park->blocker.wake_cb) return 0;
    void *point = NULL;
    int points = 0;
    for (size_t i = 0; i < park->wait_count && points < 2; ++i) {
        KernelWaiterQueue *queue = park->waits[i].queue;
        if (!queue || !queue->wake_point || queue->wake_point == point) continue;
        point = queue->wake_point;
        ++points;
    }
    KernelWake *wake = task->process && task->process->instance ? task->process->instance->wake : NULL;
    return points && wake && kernel_wake_direct_wait(wake, points == 1 ? point : NULL, &park->blocker, park->deadline_ns);
}

void kernel_park_wait(KernelTask *task) {
    KernelPark *park = &task->park;
    // As any sleep of the thread's: S in /proc, a context switch for perf. The dispatcher has let
    // go of the locks it took.
    kernel_block_begin(task);
    if (park->wait_word) park->wait_word(park->word_context, task, park->word, park->word_seen, park->deadline_ns);
    else if (direct(task, park)) (void)0;
    else if (park->wait_native) park->wait_native(park->natives, park->native_count, &park->blocker, park->deadline_ns);
    else kernel_blocker_wait_interruptible(&park->blocker, park->deadline_ns);
    kernel_block_end(task);
}

void kernel_park_finally(KernelTask *task, void (*finish)(void *context, uint64_t value), void *context,
                         uint64_t value) {
    KernelPark *park = &task->park;
    park->finish = finish;
    park->finish_context = context;
    park->finish_value = value;
}

void kernel_park_settle(KernelTask *task) {
    KernelPark *park = &task->park;
    if (park->finish) park->finish(park->finish_context, park->finish_value);
    park->finish = NULL;
    kernel_park_drop(park->waits, park->wait_count);
    park->wait_count = 0;
    park->native_count = 0;
    park->wait_native = NULL;
    park->wait_word = NULL;
    park->word = NULL;
    park->deadline_ns = -1;
    park->redo = 1;
    park->away = 0;
}


void kernel_park_done(KernelTask *task) {
    KernelPark *park = &task->park;
    kernel_park_settle(task);
    while (park->kept_count) {
        KernelParkKept kept = park->kept[--park->kept_count];
        kept.release(kept.object);
    }
    park->progress = 0;
    park->part = 0;
    park->redo = 0;
    park->has_timeout = 0;
    park->has_parts = 0;
}

void kernel_park_release(KernelTask *task) {
    KernelPark *park = &task->park;
    kernel_park_done(task);
    if (park->ready) kernel_blocker_destroy(&park->blocker);
    park->ready = 0;
    free(park->waits);
    free(park->natives);
    free(park->kept);
    *park = (KernelPark){0};
}
