#define _DARWIN_C_SOURCE
#include "guest_futex.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>

struct waiter {
    struct waiter *next;
    uint32_t *address;
    uint32_t mask;
    bool woken;
    const atomic_bool *pending;
    pthread_cond_t condition;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct waiter *waiting;

static long wait_word(uint32_t *address, uint32_t expected, uint32_t mask,
                      const struct timespec *timeout, bool absolute, clockid_t clock,
                      const atomic_bool *pending) {
    struct timespec deadline;
    if (timeout) {
        deadline = *timeout;
        if (deadline.tv_sec < 0 || deadline.tv_nsec < 0 || deadline.tv_nsec >= 1000000000)
            return -22;
        if (!absolute) {
            struct timespec now;
            clock_gettime(clock, &now);
            if (__builtin_add_overflow(deadline.tv_sec, now.tv_sec, &deadline.tv_sec)) return -22;
            deadline.tv_nsec += now.tv_nsec;
            if (deadline.tv_nsec >= 1000000000) {
                deadline.tv_nsec -= 1000000000;
                if (__builtin_add_overflow(deadline.tv_sec, 1, &deadline.tv_sec)) return -22;
            }
        }
    }
    struct waiter self = { .address = address, .mask = mask, .pending = pending,
                           .condition = PTHREAD_COND_INITIALIZER };
    pthread_mutex_lock(&lock);
    if (__atomic_load_n(address, __ATOMIC_SEQ_CST) != expected) {
        pthread_mutex_unlock(&lock);
        return -11;
    }
    self.next = waiting;
    waiting = &self;
    int rc = 0;
    while (!self.woken && !rc) {
        if (pending && atomic_load_explicit(pending, memory_order_acquire)) { rc = EINTR; break; }
        if (timeout) {
            struct timespec now;
            clock_gettime(clock, &now);
            struct timespec left = { .tv_sec = deadline.tv_sec - now.tv_sec,
                                     .tv_nsec = deadline.tv_nsec - now.tv_nsec };
            if (left.tv_nsec < 0) { left.tv_sec--; left.tv_nsec += 1000000000; }
            if (left.tv_sec < 0 || (!left.tv_sec && !left.tv_nsec)) rc = ETIMEDOUT;
            else rc = pthread_cond_timedwait_relative_np(&self.condition, &lock, &left);
        } else {
            rc = pthread_cond_wait(&self.condition, &lock);
        }
    }
    for (struct waiter **link = &waiting; *link; link = &(*link)->next) {
        if (*link == &self) { *link = self.next; break; }
    }
    pthread_mutex_unlock(&lock);
    pthread_cond_destroy(&self.condition);
    if (self.woken) return 0;
    if (rc == EINTR) return -4;
    return rc == ETIMEDOUT ? -110 : -22;
}

long guest_futex(uint32_t *address, unsigned op, uint32_t value,
                 const struct timespec *timeout, uint32_t mask, const atomic_bool *pending) {
    if (!address) return -14;
    if ((uintptr_t)address & 3) return -22;
    unsigned command = op & ~(128u | 256u);
    if ((op & 256) && command != 9) return -38;
    if (command == 0 || command == 1) mask = UINT32_MAX;
    if ((command == 9 || command == 10) && !mask) return -22;
    if (command == 0 || command == 9)
        return wait_word(address, value, mask, timeout, command == 9,
                         (op & 256) ? CLOCK_REALTIME : CLOCK_MONOTONIC, pending);
    if (command != 1 && command != 10) return -38;
    if ((int32_t)value < 0) return -22;
    uint32_t count = 0;
    pthread_mutex_lock(&lock);
    for (struct waiter *item = waiting; item && count < value; item = item->next) {
        if (item->address == address && (item->mask & mask) && !item->woken) {
            item->woken = true;
            pthread_cond_signal(&item->condition);
            count++;
        }
    }
    pthread_mutex_unlock(&lock);
    return count;
}

void guest_futex_interrupt(const atomic_bool *pending) {
    pthread_mutex_lock(&lock);
    for (struct waiter *item = waiting; item; item = item->next) {
        if (item->pending == pending && !item->woken) pthread_cond_signal(&item->condition);
    }
    pthread_mutex_unlock(&lock);
}
