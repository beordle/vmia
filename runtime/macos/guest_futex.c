#include "guest_futex.h"
#include "darwin_guest.h"

#include <errno.h>
#include <string.h>
#include <time.h>

enum { WAIT = 0, WAKE = 1, REQUEUE = 3, CMP_REQUEUE = 4, WAIT_BITSET = 9, WAKE_BITSET = 10,
       PRIVATE = 128, CLOCK_RT = 256, NANOSECONDS = 1000000000 };

typedef struct FutexWaiter {
    struct FutexWaiter *next;
    uint64_t address;
    unsigned private_key;
    uint32_t mask;
    int woken;
    pthread_cond_t changed;
} FutexWaiter;

static FutexWaiter *waiting;

int darwin_futex_wake(uint64_t address, int count, unsigned private_key, uint32_t mask) {
    int woken = 0;
    for (FutexWaiter *item = waiting; item && woken < count; item = item->next) {
        if (item->address == address && item->private_key == private_key &&
            (item->mask & mask) && !item->woken) {
            item->woken = 1;
            pthread_cond_signal(&item->changed);
            ++woken;
        }
    }
    return woken;
}

static int make_deadline(const GuestMemory *memory, uint64_t address, int absolute,
                         clockid_t clock, struct timespec *deadline) {
    int64_t time[2];
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(time), GUEST_READ) != sizeof(time))
        return -14;
    memcpy(time, guest_memory_data(memory, address), sizeof(time));
    if (time[0] < 0 || time[1] < 0 || time[1] >= NANOSECONDS) return -22;
    *deadline = (struct timespec){time[0], time[1]};
    if (absolute) return 0;
    struct timespec now;
    if (clock_gettime(clock, &now)) return -darwin_linux_errno(errno);
    if (__builtin_add_overflow(deadline->tv_sec, now.tv_sec, &deadline->tv_sec)) return -22;
    deadline->tv_nsec += now.tv_nsec;
    if (deadline->tv_nsec >= NANOSECONDS) {
        deadline->tv_nsec -= NANOSECONDS;
        if (__builtin_add_overflow(deadline->tv_sec, 1, &deadline->tv_sec)) return -22;
    }
    return 0;
}

static int sleep_until(FutexWaiter *waiter, pthread_mutex_t *lock,
                        const struct timespec *deadline, clockid_t clock) {
    if (!deadline) return pthread_cond_wait(&waiter->changed, lock);
    struct timespec now;
    if (clock_gettime(clock, &now)) return errno;
    struct timespec remaining = {deadline->tv_sec - now.tv_sec, deadline->tv_nsec - now.tv_nsec};
    if (remaining.tv_nsec < 0) {
        --remaining.tv_sec;
        remaining.tv_nsec += NANOSECONDS;
    }
    if (remaining.tv_sec < 0 || (!remaining.tv_sec && !remaining.tv_nsec)) return ETIMEDOUT;
    return pthread_cond_timedwait_relative_np(&waiter->changed, lock, &remaining);
}

int64_t darwin_futex(const GuestMemory *memory, pthread_mutex_t *lock, const uint64_t args[6]) {
    uint64_t address = args[0];
    unsigned op = (uint32_t)args[1];
    unsigned command = op & ~(PRIVATE | CLOCK_RT);
    int wait = command == WAIT || command == WAIT_BITSET;
    int requeue = command == REQUEUE || command == CMP_REQUEUE;
    if (!wait && !requeue && command != WAKE && command != WAKE_BITSET) return -38;
    if ((op & CLOCK_RT) && command != WAIT_BITSET) return -38;
    uint32_t mask = command == WAIT_BITSET || command == WAKE_BITSET ? (uint32_t)args[5] : UINT32_MAX;
    if ((address & 3) || !mask) return -22;
    if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
        return -14;
    const uint32_t *word = guest_memory_data(memory, address);
    if (requeue) {
        uint64_t target = args[4];
        int count = (int)(uint32_t)args[2], move = (int)(uint32_t)args[3];
        if ((target & 3) || count < 0 || move < 0) return -22;
        if (guest_memory_prefix(memory, (GuestAddress){target}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
            return -14;
        if (command == CMP_REQUEUE && __atomic_load_n(word, __ATOMIC_SEQ_CST) != (uint32_t)args[5])
            return -11;
        int woken = darwin_futex_wake(address, count, op & PRIVATE, UINT32_MAX);
        int moved = 0;
        for (FutexWaiter *item = waiting; item && moved < move; item = item->next) {
            if (!item->woken && item->address == address && item->private_key == (op & PRIVATE)) {
                item->address = target;
                ++moved;
            }
        }
        return (int64_t)woken + moved;
    }
    if (!wait) {
        int count = (int)(uint32_t)args[2];
        return count < 0 ? -22 : darwin_futex_wake(address, count, op & PRIVATE, mask);
    }

    clockid_t clock = op & CLOCK_RT ? CLOCK_REALTIME : CLOCK_UPTIME_RAW;
    struct timespec deadline;
    if (args[3]) {
        int error = make_deadline(memory, args[3], command == WAIT_BITSET, clock, &deadline);
        if (error) return error;
    }
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) != (uint32_t)args[2]) return -11;
    FutexWaiter waiter = {
        .next = waiting, .address = address, .private_key = op & PRIVATE,
        .mask = mask, .changed = PTHREAD_COND_INITIALIZER,
    };
    waiting = &waiter;
    int error = 0;
    while (!waiter.woken && !error)
        error = sleep_until(&waiter, lock, args[3] ? &deadline : NULL, clock);
    FutexWaiter **link = &waiting;
    while (*link != &waiter) link = &(*link)->next;
    *link = waiter.next;
    pthread_cond_destroy(&waiter.changed);
    if (waiter.woken) return 0;
    return error == ETIMEDOUT ? -110 : -darwin_linux_errno(error);
}
