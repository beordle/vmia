#include "core/event/waiter.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <string.h>

void kernel_blocker_init(KernelThreadBlocker *b) {
    memset(b, 0, sizeof(*b));
    atomic_init(&b->signaled, 0);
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
    b->events = 0;
    atomic_store_explicit(&b->signaled, 0, memory_order_release);
    kernel_mutex_unlock(&b->lock);
}

void kernel_blocker_signal(KernelThreadBlocker *b, uint32_t events) {
    KernelWakeCallback cb = NULL;
    void *ctx = NULL;
    kernel_mutex_lock(&b->lock);
    if (b->wake_cb && !atomic_load_explicit(&b->signaled, memory_order_relaxed)) {
        b->producer = record_producer;
        b->published_ns = record_producer.identity ? host_clock_monotonic_ns() : 0;
    }
    b->events |= events;
    atomic_store_explicit(&b->signaled, 1, memory_order_release);
    cb = b->wake_cb;
    ctx = b->wake_ctx;
    kernel_cond_signal(&b->cond);
    kernel_mutex_unlock(&b->lock);
    if (cb) cb(ctx, events);
}

static int wait_interrupted(const KernelTask *task, int control_only) {
    if (!control_only) return kernel_signal_deliverable(task) != 0;
    return __atomic_load_n(&task->exiting, __ATOMIC_ACQUIRE) ||
           (kernel_signal_deliverable(task) & KERNEL_SIGNAL_UNBLOCKABLE);
}

// Sleeps until signaled, the deadline passes, or the selected signals interrupt it.
static int wait(KernelThreadBlocker *b, int64_t deadline_ns, KernelTask *task, int control_only) {
    kernel_mutex_lock(&b->lock);
    int result = 0;
    while (!b->signaled) {
        if (task && wait_interrupted(task, control_only)) {
            result = -LINUX_EINTR;
            break;
        }
        int64_t rem = deadline_ns < 0 ? -1 : deadline_ns - kernel_clock_monotonic_ns();
        if (deadline_ns >= 0 && rem <= 0) result = -LINUX_ETIMEDOUT;
        else if (task) result = kernel_cond_wait_guest(&b->cond, &b->lock, task, rem);
        else if (rem < 0) result = kernel_cond_wait(&b->cond, &b->lock);
        else result = kernel_cond_wait_ns(&b->cond, &b->lock, rem);
        // A host timeout can end marginally before the deadline; only the deadline decides.
        if (result == -LINUX_ETIMEDOUT && kernel_clock_monotonic_ns() < deadline_ns) result = 0;
        // A non-deliverable kick (e.g. a signal blocked by this thread or a stale kick) leaves the
        // Linux host's `interrupted` flag latched; clear it via kernel_signal_recalc() (which also
        // forwards blocked process-directed signals to an eligible sibling) before re-sleeping so
        // neither control_only waits (WORKQ_RETURN) nor interruptible waits (select/poll/CFSocket)
        // busy-spin at 100% CPU.
        if (result == -LINUX_EINTR && task &&
            !wait_interrupted(task, control_only) &&
            !atomic_load_explicit(&task->process->freezing, memory_order_acquire)) {
            kernel_mutex_unlock(&b->lock);
            kernel_signal_recalc(task);
            kernel_mutex_lock(&b->lock);
            result = 0;
        }
        if (result) break;
    }
    int was_signaled = b->signaled;
    kernel_mutex_unlock(&b->lock);
    return was_signaled ? 0 : result;
}

int kernel_blocker_wait_until(KernelThreadBlocker *b, int64_t deadline_ns) { return wait(b, deadline_ns, NULL, 0); }

static void lock_sleeping(KernelTask *task) {
    uint32_t idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&task->sleeping_lock, &idle, 1,
                                                  memory_order_acquire, memory_order_relaxed)) {
        do {
#if defined(__x86_64__) || defined(__i386__)
            __asm__ volatile("pause");
#elif defined(__aarch64__)
            __asm__ volatile("yield");
#endif
        } while (atomic_load_explicit(&task->sleeping_lock, memory_order_relaxed));
        idle = 0;
    }
}

static void unlock_sleeping(KernelTask *task) {
    atomic_store_explicit(&task->sleeping_lock, 0, memory_order_release);
}

static void set_sleeping(KernelTask *task, KernelThreadBlocker *b) {
    lock_sleeping(task);
    task->sleeping = b;
    unlock_sleeping(task);
}

// The sleeper publishes its blocker before it looks for signals under the blocker's lock.
// Hosts can interrupt the wait directly or use kernel_task_interrupt after posting. In the
// latter case the spin lock is taken before the blocker's and keeps the blocker alive.
static int wait_current(KernelThreadBlocker *b, int64_t deadline_ns, int control_only) {
    KernelTask *task = kernel_current;
    if (!task) return wait(b, deadline_ns, NULL, 0);
    set_sleeping(task, b);
    int result = wait(b, deadline_ns, task, control_only);
    set_sleeping(task, NULL);
    return result;
}

int kernel_blocker_wait_interruptible(KernelThreadBlocker *b, int64_t deadline_ns) {
    return wait_current(b, deadline_ns, 0);
}

int kernel_blocker_wait_control(KernelThreadBlocker *b, int64_t deadline_ns) {
    return wait_current(b, deadline_ns, 1);
}

void kernel_blocker_enter_interruptible(KernelThreadBlocker *b) {
    if (kernel_current) set_sleeping(kernel_current, b);
}

void kernel_blocker_leave_interruptible(void) {
    if (kernel_current) set_sleeping(kernel_current, NULL);
}

void kernel_task_interrupt(KernelTask *task) {
    lock_sleeping(task);
    KernelThreadBlocker *b = task->sleeping;
    if (b) {
        kernel_mutex_lock(&b->lock);
        kernel_cond_signal(&b->cond);
        KernelWakeCallback cb = b->wake_cb;
        void *ctx = b->wake_ctx;
        kernel_mutex_unlock(&b->lock);
        if (cb) cb(ctx, 0);
    }
    unlock_sleeping(task);
}

void kernel_wq_init(KernelWaiterQueue *q) {
    memset(q, 0, sizeof(*q));
    kernel_mutex_init(&q->lock);
    atomic_store_explicit(&q->rd_edge_gen, 0, memory_order_relaxed);
    atomic_store_explicit(&q->wr_edge_gen, 0, memory_order_relaxed);
}

void kernel_wq_forked(KernelWaiterQueue *q) {
    kernel_mutex_init(&q->lock);
    q->head = NULL;
    q->tail = NULL;
    atomic_store_explicit(&q->waiter_count, 0, memory_order_relaxed);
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
        atomic_fetch_add_explicit(&q->waiter_count, 1, memory_order_seq_cst);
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
        atomic_fetch_sub_explicit(&q->waiter_count, 1, memory_order_relaxed);
    }
    kernel_mutex_unlock(&q->lock);
}

uint32_t kernel_wq_notify(KernelWaiterQueue *q, uint32_t events) {
    // 0x001=IN, 0x004=OUT, 0x008=ERR, 0x010=HUP, 0x2000=RDHUP
    if (events & (0x001u | 0x008u | 0x010u | 0x2000u))
        atomic_fetch_add_explicit(&q->rd_edge_gen, 1, memory_order_acq_rel);
    if (events & (0x004u | 0x008u | 0x010u))
        atomic_fetch_add_explicit(&q->wr_edge_gen, 1, memory_order_acq_rel);
    // Dekker pair with kernel_wq_add's seq_cst increment of waiter_count before the waiter re-checks readiness.
    atomic_thread_fence(memory_order_seq_cst);
    if (!atomic_load_explicit(&q->waiter_count, memory_order_relaxed)) return 0;
    kernel_mutex_lock(&q->lock);
    uint32_t notified = 0;
    for (KernelWaiter *w = q->head; w; w = w->next) {
        if (!w->interest_mask || (w->interest_mask & events)) {
            ++notified;
            if (w->blocker) kernel_blocker_signal(w->blocker, events);
            else if (w->wake_cb) w->wake_cb(w->wake_ctx, events);
        }
    }
    kernel_mutex_unlock(&q->lock);
    return notified;
}

uint64_t kernel_wq_gen(const KernelWaiterQueue *q, int for_write) {
    return for_write ? atomic_load_explicit(&q->wr_edge_gen, memory_order_acquire)
                     : atomic_load_explicit(&q->rd_edge_gen, memory_order_acquire);
}
