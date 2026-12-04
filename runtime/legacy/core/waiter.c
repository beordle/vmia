#include "waiter.h"
#include "errno_map.h"

#include <string.h>

#ifndef _WIN32
#include <time.h>
#endif

enum { WAITER_NSEC_PER_SEC = 1000000000LL };

int64_t kernel_clock_monotonic_ns(void) {
#ifdef _WIN32
    LARGE_INTEGER counter, freq;
    if (!QueryPerformanceCounter(&counter) || !QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0)
        return 0;
    int64_t sec = counter.QuadPart / freq.QuadPart;
    int64_t rem = counter.QuadPart % freq.QuadPart;
    return sec * WAITER_NSEC_PER_SEC + (int64_t)(((__int128)rem * WAITER_NSEC_PER_SEC) / freq.QuadPart);
#else
    struct timespec ts;
#ifdef __APPLE__
    if (clock_gettime(CLOCK_UPTIME_RAW, &ts) != 0) return 0;
#else
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
#endif
    return (int64_t)ts.tv_sec * WAITER_NSEC_PER_SEC + (int64_t)ts.tv_nsec;
#endif
}

int64_t kernel_clock_realtime_ns(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t ticks = (((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime) -
                     UINT64_C(116444736000000000);
    return (int64_t)(ticks * 100ULL);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * WAITER_NSEC_PER_SEC + (int64_t)ts.tv_nsec;
#endif
}

void kernel_blocker_init(KernelThreadBlocker *b) {
    memset(b, 0, sizeof(*b));
    kernel_mutex_init(&b->lock);
#ifdef _WIN32
    InitializeConditionVariable(&b->cond);
#elif defined(__linux__)
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&b->cond, &attr);
    pthread_condattr_destroy(&attr);
#else
    pthread_cond_init(&b->cond, NULL);
#endif
}

void kernel_blocker_init_callback(KernelThreadBlocker *b, KernelWakeCallback cb, void *ctx) {
    kernel_blocker_init(b);
    b->wake_cb = cb;
    b->wake_ctx = ctx;
}

void kernel_blocker_destroy(KernelThreadBlocker *b) {
#ifndef _WIN32
    pthread_cond_destroy(&b->cond);
#endif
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
#ifdef _WIN32
    WakeConditionVariable(&b->cond);
#else
    pthread_cond_signal(&b->cond);
#endif
    kernel_mutex_unlock(&b->lock);
    if (cb) cb(ctx, events);
}

int kernel_blocker_wait_until(KernelThreadBlocker *b, int64_t deadline_ns) {
    kernel_mutex_lock(&b->lock);
    int result = 0;
    while (!b->signaled) {
        if (deadline_ns < 0) {
#ifdef _WIN32
            if (!SleepConditionVariableSRW(&b->cond, &b->lock, INFINITE, 0)) {
                result = -linux_errno_from_win32(GetLastError());
                break;
            }
#else
            int rc = pthread_cond_wait(&b->cond, &b->lock);
            if (rc) {
                result = -linux_errno_from_posix(rc);
                break;
            }
#endif
        } else {
            int64_t now = kernel_clock_monotonic_ns();
            int64_t rem = deadline_ns - now;
            if (rem <= 0) {
                result = -LINUX_ETIMEDOUT;
                break;
            }
#ifdef _WIN32
            uint64_t ms = (uint64_t)((rem + 999999LL) / 1000000LL);
            if (ms == 0) ms = 1;
            DWORD slice = ms > 0x7fffffffULL ? 0x7fffffffu : (DWORD)ms;
            if (!SleepConditionVariableSRW(&b->cond, &b->lock, slice, 0)) {
                DWORD err = GetLastError();
                if (err == ERROR_TIMEOUT) {
                    if (kernel_clock_monotonic_ns() >= deadline_ns) {
                        result = -LINUX_ETIMEDOUT;
                        break;
                    }
                } else {
                    result = -linux_errno_from_win32(err);
                    break;
                }
            }
#else
#ifdef __linux__
            struct timespec absolute = {
                .tv_sec = (time_t)(deadline_ns / WAITER_NSEC_PER_SEC),
                .tv_nsec = (long)(deadline_ns % WAITER_NSEC_PER_SEC),
            };
            int rc = pthread_cond_timedwait(&b->cond, &b->lock, &absolute);
#else
            struct timespec rel = {
                .tv_sec = (time_t)(rem / WAITER_NSEC_PER_SEC),
                .tv_nsec = (long)(rem % WAITER_NSEC_PER_SEC),
            };
            int rc = pthread_cond_timedwait_relative_np(&b->cond, &b->lock, &rel);
#endif
            if (rc == ETIMEDOUT) {
                if (kernel_clock_monotonic_ns() >= deadline_ns) {
                    result = -LINUX_ETIMEDOUT;
                    break;
                }
            } else if (rc != 0) {
                result = -linux_errno_from_posix(rc);
                break;
            }
#endif
        }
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
