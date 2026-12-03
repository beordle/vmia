#include "waiter.h"
#include "errno_map.h"

#include <string.h>

void kernel_blocker_init(KernelThreadBlocker *b) {
    memset(b, 0, sizeof(*b));
    kernel_mutex_init(&b->lock);
    kernel_cond_init(&b->cond);
}

void kernel_blocker_init_callback(KernelThreadBlocker *b, KernelWakeCallback cb, void *ctx) {
    kernel_blocker_init(b);
    b->wake_cb = cb;
    b->wake_ctx = ctx;
}

void kernel_blocker_destroy(KernelThreadBlocker *b) {
    kernel_cond_destroy(&b->cond);
    kernel_mutex_destroy(&b->lock);
}

void kernel_blocker_reset(KernelThreadBlocker *b) {
    kernel_mutex_lock(&b->lock);
    b->signaled = 0;
    b->events = 0;
    kernel_mutex_unlock(&b->lock);
}

void kernel_blocker_signal(KernelThreadBlocker *b, uint32_t events) {
    KernelWakeCallback cb = NULL;
    void *ctx = NULL;
    kernel_mutex_lock(&b->lock);
    b->signaled = 1;
    b->events |= events;
    cb = b->wake_cb;
    ctx = b->wake_ctx;
    kernel_cond_signal(&b->cond);
    kernel_mutex_unlock(&b->lock);
    if (cb) cb(ctx, events);
}

int kernel_blocker_wait_until(KernelThreadBlocker *b, int64_t deadline_ns) {
    kernel_mutex_lock(&b->lock);
    int result = 0;
    while (!b->signaled) {
        if (deadline_ns < 0) {
            result = kernel_cond_wait(&b->cond, &b->lock);
        } else {
            int64_t rem = deadline_ns - kernel_clock_monotonic_ns();
            result = rem <= 0 ? -LINUX_ETIMEDOUT : kernel_cond_wait_ns(&b->cond, &b->lock, rem);
            // A host timeout can end marginally before the deadline; only the deadline decides.
            if (result == -LINUX_ETIMEDOUT && kernel_clock_monotonic_ns() < deadline_ns) result = 0;
        }
        if (result) break;
    }
    int was_signaled = b->signaled;
    kernel_mutex_unlock(&b->lock);
    return was_signaled ? 0 : result;
}

void kernel_wq_init(KernelWaiterQueue *q) {
    memset(q, 0, sizeof(*q));
    kernel_mutex_init(&q->lock);
    atomic_store_explicit(&q->rd_edge_gen, 0, memory_order_relaxed);
    atomic_store_explicit(&q->wr_edge_gen, 0, memory_order_relaxed);
}

void kernel_wq_destroy(KernelWaiterQueue *q) {
    kernel_mutex_destroy(&q->lock);
}

void kernel_wq_add(KernelWaiterQueue *q, KernelWaiter *w) {
    kernel_mutex_lock(&q->lock);
    if (!w->linked) {
        w->queue = q;
        w->prev = q->tail;
        w->next = NULL;
        if (q->tail) q->tail->next = w;
        else q->head = w;
        q->tail = w;
        w->linked = 1;
    }
    kernel_mutex_unlock(&q->lock);
}

void kernel_wq_remove(KernelWaiterQueue *q, KernelWaiter *w) {
    kernel_mutex_lock(&q->lock);
    if (w->linked && w->queue == q) {
        if (w->prev) w->prev->next = w->next;
        else q->head = w->next;
        if (w->next) w->next->prev = w->prev;
        else q->tail = w->prev;
        w->prev = NULL;
        w->next = NULL;
        w->queue = NULL;
        w->linked = 0;
    }
    kernel_mutex_unlock(&q->lock);
}

void kernel_wq_notify(KernelWaiterQueue *q, uint32_t events) {
    // 0x001=IN, 0x004=OUT, 0x008=ERR, 0x010=HUP, 0x2000=RDHUP
    if (events & (0x001u | 0x008u | 0x010u | 0x2000u))
        atomic_fetch_add_explicit(&q->rd_edge_gen, 1, memory_order_acq_rel);
    if (events & (0x004u | 0x008u | 0x010u))
        atomic_fetch_add_explicit(&q->wr_edge_gen, 1, memory_order_acq_rel);
    kernel_mutex_lock(&q->lock);
    for (KernelWaiter *w = q->head; w; w = w->next) {
        if (!w->interest_mask || (w->interest_mask & events)) {
            if (w->blocker) kernel_blocker_signal(w->blocker, events);
            else if (w->wake_cb) w->wake_cb(w->wake_ctx, events);
        }
    }
    kernel_mutex_unlock(&q->lock);
}

uint64_t kernel_wq_gen(const KernelWaiterQueue *q, int for_write) {
    return for_write ? atomic_load_explicit(&q->wr_edge_gen, memory_order_acquire)
                     : atomic_load_explicit(&q->rd_edge_gen, memory_order_acquire);
}
