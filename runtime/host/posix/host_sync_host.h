#ifndef ELF_RUNTIME_HOST_POSIX_SYNC_H
#define ELF_RUNTIME_HOST_POSIX_SYNC_H

// Lock and condition-variable types for POSIX hosts (Darwin, Linux). See core/host_sync.h.

#include <pthread.h>
#include <string.h>

#if defined(__linux__) || defined(__APPLE__)
#include <stdatomic.h>
#include <stdint.h>
#endif

typedef pthread_mutex_t KernelMutex;
#ifdef __linux__
typedef _Atomic uint32_t KernelCond;
void kernel_cond_signal(KernelCond *c);
void kernel_cond_broadcast(KernelCond *c);
#else
typedef pthread_cond_t KernelCond;
static inline void kernel_cond_signal(KernelCond *c) { pthread_cond_signal(c); }
static inline void kernel_cond_broadcast(KernelCond *c) { pthread_cond_broadcast(c); }
#endif

static inline void kernel_mutex_init(KernelMutex *m) {
    memset(m, 0, sizeof(*m));
    pthread_mutex_init(m, NULL);
}
static inline void kernel_mutex_destroy(KernelMutex *m) { pthread_mutex_destroy(m); }
static inline void kernel_mutex_lock(KernelMutex *m) { pthread_mutex_lock(m); }
static inline void kernel_mutex_unlock(KernelMutex *m) { pthread_mutex_unlock(m); }
static inline int kernel_mutex_trylock(KernelMutex *m) { return pthread_mutex_trylock(m) == 0; }
// Writers first: a system call that changes the descriptor table or the address space waits for
// the calls under way only, not for every call that comes after it (core/event/kernel_lock.h). No
// reader takes one of these twice.
#if defined(__linux__) || defined(__APPLE__)
// A private word and a host wait on its value: a reader that finds no writer takes
// it with one compare-and-swap and lets go of it with one subtraction, inline. Every file system
// call takes one (`files`), and glibc's rwlock, a call and more atomic operations on each side,
// was a few percent of a single thread's stat.
//
// The word: the readers in the low bits; WRITER while a writer holds it; WAITING while a writer
// waits for it, which holds back new readers; SLEEPERS while anyone sleeps on the futex, so that
// those who let go of it know to wake them; HANDOFF while one waiter that kept losing it is owed it.
//
// Handoff (Linux's rwsem and mutex have one too): a thread that lets the lock go and takes it again
// at once is running, while the waiter it woke has yet to be scheduled, so the waiter can lose it
// every time (a guest thread that mounts and unmounts in a loop starved another's opens on a busy
// 32-CPU host, check L's shadow-mount-race). A waiter that KERNEL_RWLOCK_PATIENCE times woke to find
// it held again (for a reader: by a writer; a writer that only waits for it is ahead of the reader,
// not a loss) sets HANDOFF (once: Linux's mutex does so on its first futile wake): from then
// on no one else takes it, neither a writer nor a new reader, until that waiter has, which clears the
// bit. The owner waits only for the lock's holders, and no holder waits for
// it in turn (the locks are taken in one order, and no reader takes one twice), so it cannot
// deadlock.
typedef struct {
    _Atomic uint32_t word;
} KernelRwLock;

enum {
    KERNEL_RWLOCK_READERS = (1u << 28) - 1,
    KERNEL_RWLOCK_HANDOFF = 1u << 28,
    KERNEL_RWLOCK_WAITING = 1u << 29,
    KERNEL_RWLOCK_WRITER = 1u << 30,
    KERNEL_RWLOCK_SLEEPERS = 1u << 31,
};

enum { KERNEL_RWLOCK_PATIENCE = 1 };

static inline void kernel_rwlock_init(KernelRwLock *l) { atomic_init(&l->word, 0); }
static inline void kernel_rwlock_destroy(KernelRwLock *l) { (void)l; }

// host/{linux,darwin}/host_sync.c: sleeps while the word is `seen`; wakes all who sleep.
void kernel_rwlock_sleep(KernelRwLock *l, uint32_t seen);
void kernel_rwlock_wake_all(KernelRwLock *l);

static inline void kernel_rwlock_wake(KernelRwLock *l) {
    if (atomic_fetch_and_explicit(&l->word, ~(uint32_t)KERNEL_RWLOCK_SLEEPERS, memory_order_relaxed) &
        KERNEL_RWLOCK_SLEEPERS)
        kernel_rwlock_wake_all(l);
}

// Sleeps until the word changes from `seen`, having said so in it; returns at once when it changed.
static inline void kernel_rwlock_wait(KernelRwLock *l, uint32_t seen, uint32_t flags) {
    uint32_t want = seen | flags | KERNEL_RWLOCK_SLEEPERS;
    if (want == seen || atomic_compare_exchange_weak_explicit(&l->word, &seen, want, memory_order_relaxed,
                                                              memory_order_relaxed))
        kernel_rwlock_sleep(l, want);
}

// A waiter that lost the lock `losses` times claims it (HANDOFF), unless another has. 1: it holds
// the claim now; -1: the word changed from *seen, which is now the word as it is, to be looked at
// again before anyone sleeps on it (it may be free); 0: no claim, *seen unchanged.
static inline int kernel_rwlock_claim(KernelRwLock *l, uint32_t *seen, unsigned losses) {
    if (losses < KERNEL_RWLOCK_PATIENCE || (*seen & KERNEL_RWLOCK_HANDOFF)) return 0;
    if (!atomic_compare_exchange_strong_explicit(&l->word, seen, *seen | KERNEL_RWLOCK_HANDOFF,
                                                 memory_order_relaxed, memory_order_relaxed))
        return -1;
    *seen |= KERNEL_RWLOCK_HANDOFF;
    return 1;
}

static inline void kernel_rwlock_read_lock(KernelRwLock *l) {
    uint32_t seen = atomic_load_explicit(&l->word, memory_order_relaxed);
    unsigned losses = 0;
    int owed = 0; // this reader holds the claim: only a writer that holds the lock keeps it out
    for (;;) {
        uint32_t barred = KERNEL_RWLOCK_WRITER | (owed ? 0 : KERNEL_RWLOCK_WAITING | KERNEL_RWLOCK_HANDOFF);
        if (!(seen & barred)) {
            uint32_t mine = (seen + 1) & ~(uint32_t)(owed ? KERNEL_RWLOCK_HANDOFF : 0);
            if (atomic_compare_exchange_weak_explicit(&l->word, &seen, mine, memory_order_acquire,
                                                      memory_order_relaxed)) {
                // The readers its claim held back may come in beside it. Left asleep, they would wait
                // for a moment without any reader, and readers that overlap need never leave one.
                if (owed && (mine & (KERNEL_RWLOCK_SLEEPERS | KERNEL_RWLOCK_WAITING)) == KERNEL_RWLOCK_SLEEPERS)
                    kernel_rwlock_wake(l);
                return;
            }
            continue;
        }
        int claimed = owed ? 0 : kernel_rwlock_claim(l, &seen, losses);
        if (claimed) {
            owed = claimed > 0;
            continue;
        }
        kernel_rwlock_wait(l, seen, 0);
        seen = atomic_load_explicit(&l->word, memory_order_relaxed);
        // Lost: a writer has it again. Held back by a writer that waits, the reader is behind it.
        if (seen & KERNEL_RWLOCK_WRITER) ++losses;
    }
}

static inline int kernel_rwlock_try_read_lock(KernelRwLock *l) {
    uint32_t seen = atomic_load_explicit(&l->word, memory_order_relaxed);
    while (!(seen & (KERNEL_RWLOCK_WRITER | KERNEL_RWLOCK_WAITING | KERNEL_RWLOCK_HANDOFF)))
        if (atomic_compare_exchange_weak_explicit(&l->word, &seen, seen + 1, memory_order_acquire,
                                                  memory_order_relaxed))
            return 1;
    return 0;
}

static inline void kernel_rwlock_read_unlock(KernelRwLock *l) {
    uint32_t left = atomic_fetch_sub_explicit(&l->word, 1, memory_order_release) - 1;
    // The last reader: a writer may be asleep for it.
    if (!(left & KERNEL_RWLOCK_READERS) && (left & KERNEL_RWLOCK_SLEEPERS)) kernel_rwlock_wake(l);
}

static inline void kernel_rwlock_write_lock(KernelRwLock *l) {
    uint32_t seen = 0;
    if (atomic_compare_exchange_strong_explicit(&l->word, &seen, KERNEL_RWLOCK_WRITER, memory_order_acquire,
                                                memory_order_relaxed))
        return;
    unsigned losses = 0;
    int owed = 0; // this writer holds the claim
    for (;;) {
        if (!(seen & (KERNEL_RWLOCK_READERS | KERNEL_RWLOCK_WRITER)) && (owed || !(seen & KERNEL_RWLOCK_HANDOFF))) {
            // Free. Another writer that waits too says so again as it wakes (write_unlock wakes all).
            uint32_t mine =
                (seen & ~(uint32_t)(KERNEL_RWLOCK_WAITING | KERNEL_RWLOCK_HANDOFF)) | KERNEL_RWLOCK_WRITER;
            if (atomic_compare_exchange_weak_explicit(&l->word, &seen, mine, memory_order_acquire,
                                                      memory_order_relaxed))
                return;
            continue;
        }
        int claimed = owed ? 0 : kernel_rwlock_claim(l, &seen, losses);
        if (claimed) {
            owed = claimed > 0;
            continue;
        }
        kernel_rwlock_wait(l, seen, KERNEL_RWLOCK_WAITING);
        seen = atomic_load_explicit(&l->word, memory_order_relaxed);
        if (seen & (KERNEL_RWLOCK_READERS | KERNEL_RWLOCK_WRITER)) ++losses; // lost: it is held again
    }
}

static inline void kernel_rwlock_write_unlock(KernelRwLock *l) {
    uint32_t before = atomic_fetch_and_explicit(&l->word, ~(uint32_t)(KERNEL_RWLOCK_WRITER | KERNEL_RWLOCK_SLEEPERS),
                                                memory_order_release);
    if (before & KERNEL_RWLOCK_SLEEPERS) kernel_rwlock_wake_all(l);
}
#else
typedef pthread_rwlock_t KernelRwLock;

static inline void kernel_rwlock_init(KernelRwLock *l) {
    memset(l, 0, sizeof(*l));
#if defined(__GLIBC__) && defined(__USE_GNU)
    pthread_rwlockattr_t attributes;
    pthread_rwlockattr_init(&attributes);
    pthread_rwlockattr_setkind_np(&attributes, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
    pthread_rwlock_init(l, &attributes);
    pthread_rwlockattr_destroy(&attributes);
#else
    memset(l, 0, sizeof(*l));
    pthread_rwlock_init(l, NULL);
#endif
}
static inline void kernel_rwlock_destroy(KernelRwLock *l) { pthread_rwlock_destroy(l); }
static inline void kernel_rwlock_read_lock(KernelRwLock *l) { pthread_rwlock_rdlock(l); }
static inline int kernel_rwlock_try_read_lock(KernelRwLock *l) { return !pthread_rwlock_tryrdlock(l); }
static inline void kernel_rwlock_read_unlock(KernelRwLock *l) { pthread_rwlock_unlock(l); }
static inline void kernel_rwlock_write_lock(KernelRwLock *l) { pthread_rwlock_wrlock(l); }
static inline void kernel_rwlock_write_unlock(KernelRwLock *l) { pthread_rwlock_unlock(l); }
#endif

#endif
