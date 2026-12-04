#define _DARWIN_C_SOURCE
#include "guest_signals.h"
#include "guest_futex.h"

#include <errno.h>
#include <signal.h>
#include <string.h>

enum { linux_sigkill = 9, linux_sigstop = 19, linux_sigcount = 64, linux_rtmin = 32 };
enum { no_defer = 0x40000000, reset_hand = 0x80000000u, restorer = 0x04000000 };
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct guest_signal_state *threads;
static struct guest_signal_action actions[linux_sigcount + 1];

static uint64_t bit(unsigned signal) { return (uint64_t)1 << (signal - 1); }

static uint64_t maskable(uint64_t signals) { return signals & ~(bit(linux_sigkill) | bit(linux_sigstop)); }

static void refresh(struct guest_signal_state *state) {
    atomic_store_explicit(&state->deliverable, (state->pending & ~state->blocked) != 0, memory_order_release);
}

static int ignored(unsigned signal) {
    uintptr_t handler = actions[signal].handler;
    return handler == 1 || (!handler && (signal == 17 || signal == 18 || signal == 23 || signal == 28));
}

void guest_signal_add(struct guest_signal_state *state, unsigned tid, pthread_t host, uint64_t blocked) {
    state->tid = tid;
    state->host = host;
    state->blocked = blocked;
    atomic_init(&state->deliverable, 0);
    pthread_mutex_lock(&lock);
    state->next = threads;
    threads = state;
    pthread_mutex_unlock(&lock);
}

void guest_signal_remove(struct guest_signal_state *state) {
    pthread_mutex_lock(&lock);
    for (struct guest_signal_state **link = &threads; *link; link = &(*link)->next) {
        if (*link == state) { *link = state->next; break; }
    }
    pthread_mutex_unlock(&lock);
}

long guest_signal_send(int tgid, int tid, int signal) {
    if (tgid <= 0 || tid <= 0 || signal < 0 || signal > linux_sigcount) return -22;
    if (tgid != 1) return -3;
    if (signal >= linux_rtmin || (signal >= linux_sigstop && signal <= 22)) return -38;
    pthread_mutex_lock(&lock);
    struct guest_signal_state *target = threads;
    while (target && target->tid != (unsigned)tid) target = target->next;
    if (!target) { pthread_mutex_unlock(&lock); return -3; }
    if (signal && (!ignored(signal) || (target->blocked & bit(signal)))) {
        target->pending |= bit(signal);
        refresh(target);
        pthread_cond_broadcast(&changed);
        if (target->pending & ~target->blocked) {
            guest_futex_interrupt(&target->deliverable);
            pthread_kill(target->host, SIGUSR2);
        }
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

long guest_signal_mask(struct guest_signal_state *state, unsigned how, const uint64_t *next,
                       uint64_t *old, size_t size) {
    if (size != sizeof(uint64_t) || (next && how > 2)) return -22;
    uint64_t value = next ? maskable(*next) : 0;
    pthread_mutex_lock(&lock);
    if (old) *old = state->blocked;
    if (next) {
        if (how == 0) state->blocked |= value;
        if (how == 1) state->blocked &= ~value;
        if (how == 2) state->blocked = value;
        refresh(state);
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

long guest_signal_action(unsigned signal, const struct guest_signal_action *next,
                         struct guest_signal_action *old, size_t size) {
    if (size != sizeof(uint64_t) || !signal || signal > linux_sigcount ||
        (next && (signal == linux_sigkill || signal == linux_sigstop))) return -22;
    struct guest_signal_action action;
    if (next) {
        action = *next;
        if (action.handler > 1 && (action.flags & ~(uintptr_t)(no_defer | reset_hand | restorer))) return -38;
        action.mask = maskable(action.mask);
    }
    pthread_mutex_lock(&lock);
    if (old) *old = actions[signal];
    if (next) {
        actions[signal] = action;
        if (ignored(signal)) {
            for (struct guest_signal_state *thread = threads; thread; thread = thread->next) {
                thread->pending &= ~bit(signal);
                refresh(thread);
            }
        }
    }
    pthread_mutex_unlock(&lock);
    return 0;
}

long guest_signal_pending(struct guest_signal_state *state, uint64_t *pending, size_t size) {
    if (size != sizeof(uint64_t)) return -22;
    if (!pending) return -14;
    pthread_mutex_lock(&lock);
    *pending = state->pending & state->blocked;
    pthread_mutex_unlock(&lock);
    return 0;
}

long guest_signal_wait(struct guest_signal_state *state, const uint64_t *mask, void *info,
                       const struct timespec *timeout, size_t size) {
    if (size != sizeof(uint64_t)) return -22;
    if (!mask) return -14;
    uint64_t selected = maskable(*mask);
    struct timespec deadline;
    if (timeout) {
        struct timespec duration = *timeout;
        if (duration.tv_sec < 0 || duration.tv_nsec < 0 || duration.tv_nsec >= 1000000000) return -22;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        if (__builtin_add_overflow(deadline.tv_sec, duration.tv_sec, &deadline.tv_sec)) return -22;
        deadline.tv_nsec += duration.tv_nsec;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_nsec -= 1000000000;
            if (__builtin_add_overflow(deadline.tv_sec, 1, &deadline.tv_sec)) return -22;
        }
    }
    pthread_mutex_lock(&lock);
    long result = -11;
    while (!(state->pending & selected)) {
        if (state->pending & ~state->blocked) { result = -4; break; }
        if (!timeout) { pthread_cond_wait(&changed, &lock); continue; }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        struct timespec left = { .tv_sec = deadline.tv_sec - now.tv_sec,
                                 .tv_nsec = deadline.tv_nsec - now.tv_nsec };
        if (left.tv_nsec < 0) { left.tv_sec--; left.tv_nsec += 1000000000; }
        if (left.tv_sec < 0 || (!left.tv_sec && !left.tv_nsec)) break;
        pthread_cond_timedwait_relative_np(&changed, &lock, &left);
    }
    if (state->pending & selected) {
        result = __builtin_ctzll(state->pending & selected) + 1;
        state->pending &= ~bit((unsigned)result);
        refresh(state);
        if (info) {
            // Linux arm64 siginfo_t is 128 bytes. SI_TKILL carries virtual PID and UID.
            int32_t fields[32] = { (int32_t)result, 0, -6, 0, 1, 1000 };
            memcpy(info, fields, sizeof(fields));
        }
    }
    pthread_mutex_unlock(&lock);
    return result;
}

int guest_signal_take(struct guest_signal_state *state, struct guest_signal_action *action,
                      uint64_t *oldmask) {
    if (!atomic_load_explicit(&state->deliverable, memory_order_acquire)) return 0;
    pthread_mutex_lock(&lock);
    unsigned result = 0;
    while (state->pending & ~state->blocked) {
        unsigned signal = __builtin_ctzll(state->pending & ~state->blocked) + 1;
        state->pending &= ~bit(signal);
        if (ignored(signal)) continue;
        *action = actions[signal];
        *oldmask = state->blocked;
        state->blocked |= action->mask;
        if (!(action->flags & no_defer)) state->blocked |= maskable(bit(signal));
        if (action->flags & reset_hand) actions[signal] = (struct guest_signal_action){ 0 };
        result = signal;
        break;
    }
    refresh(state);
    pthread_mutex_unlock(&lock);
    return (int)result;
}
