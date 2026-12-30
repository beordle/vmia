// The host's read-write lock (core/host_sync.h; on Linux host/posix/host_sync_host.h's own, on the
// host's futex): writers alone, readers together, a writer that waits holds back new readers, and
// one that lets go of it and takes it again at once starves no one who waits (the handoff).
#include "../../runtime/core/host_sync.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>

enum { THREADS = 6, ROUNDS = 50000 };

static KernelRwLock lock;
static atomic_int readers_inside, writers_inside;
static long written; // under the write side

static void *churn(void *argument) {
    unsigned index = (unsigned)(uintptr_t)argument;
    for (int round = 0; round < ROUNDS; ++round) {
        if ((round + index) % 8 == 0) {
            kernel_rwlock_write_lock(&lock);
            assert(atomic_fetch_add(&writers_inside, 1) == 0 && atomic_load(&readers_inside) == 0);
            ++written;
            atomic_fetch_sub(&writers_inside, 1);
            kernel_rwlock_write_unlock(&lock);
        } else {
            kernel_rwlock_read_lock(&lock);
            atomic_fetch_add(&readers_inside, 1);
            assert(atomic_load(&writers_inside) == 0);
            atomic_fetch_sub(&readers_inside, 1);
            kernel_rwlock_read_unlock(&lock);
        }
    }
    return NULL;
}

static atomic_int stage;

static void *writer(void *argument) {
    (void)argument;
    kernel_rwlock_write_lock(&lock);
    atomic_store(&stage, 1);
    kernel_rwlock_write_unlock(&lock);
    return NULL;
}

static void *late_reader(void *argument) {
    (void)argument;
    kernel_rwlock_read_lock(&lock);
    // The writer that waited before it came went first.
    assert(atomic_load(&stage) == 1);
    atomic_store(&stage, 2);
    kernel_rwlock_read_unlock(&lock);
    return NULL;
}

// A writer that takes the lock again as soon as it lets go of it: the one it woke has yet to run.
static atomic_int barging;
static void *barger(void *argument) {
    (void)argument;
    while (atomic_load(&barging)) {
        kernel_rwlock_write_lock(&lock);
        ++written;
        kernel_rwlock_write_unlock(&lock);
    }
    return NULL;
}

enum { WAITED = 300 };

// Handoff, step by step: a waiter that wakes to find the lock taken again claims it (HANDOFF), and
// then the one that barged in waits for it. `reading` picks a reader for the waiter.
static atomic_int handed;
static void *owed(void *argument) {
    if (argument) kernel_rwlock_read_lock(&lock);
    else kernel_rwlock_write_lock(&lock);
    atomic_store(&handed, 1);
    if (argument) kernel_rwlock_read_unlock(&lock);
    else kernel_rwlock_write_unlock(&lock);
    return NULL;
}

static void handoff(int reading) {
    for (;;) {
        atomic_store(&handed, 0);
        kernel_rwlock_write_lock(&lock);
        pthread_t waiter;
        assert(!pthread_create(&waiter, NULL, owed, reading ? &lock : NULL));
        // Let it go and take it again while the waiter sleeps for it, until it claims it.
        while (!(atomic_load(&lock.word) & KERNEL_RWLOCK_HANDOFF) && !atomic_load(&handed)) {
            if (!(atomic_load(&lock.word) & KERNEL_RWLOCK_SLEEPERS)) {
                usleep(100);
                continue;
            }
            kernel_rwlock_write_unlock(&lock);
            kernel_rwlock_write_lock(&lock); // may wait, when the waiter took it first
        }
        if (atomic_load(&handed)) { // it won outright: again
            kernel_rwlock_write_unlock(&lock);
            pthread_join(waiter, NULL);
            continue;
        }
        // Owed to the waiter: this writer takes it again only after the waiter has had it.
        kernel_rwlock_write_unlock(&lock);
        kernel_rwlock_write_lock(&lock);
        assert(atomic_load(&handed));
        kernel_rwlock_write_unlock(&lock);
        pthread_join(waiter, NULL);
        return;
    }
}

static int take_again(void) { // the write side, if no one has it
    uint32_t seen = atomic_load(&lock.word);
    while (!(seen & (KERNEL_RWLOCK_READERS | KERNEL_RWLOCK_WRITER | KERNEL_RWLOCK_HANDOFF)))
        if (atomic_compare_exchange_weak(&lock.word, &seen, seen | KERNEL_RWLOCK_WRITER)) return 1;
    return 0;
}

// Readers the claim held back go in beside the reader it was owed to: they do not wait for a moment
// without any reader, which readers that overlap need never leave.
static atomic_int inside;
static void *stays(void *argument) {
    (void)argument;
    kernel_rwlock_read_lock(&lock);
    atomic_fetch_add(&inside, 1);
    while (atomic_load(&inside) < 3) usleep(100); // a hang here is the failure
    kernel_rwlock_read_unlock(&lock);
    return NULL;
}

static void readers_behind_a_claim(void) {
    for (int round = 0; round < WAITED; ++round) {
        atomic_store(&inside, 0);
        kernel_rwlock_write_lock(&lock);
        pthread_t readers[3];
        for (int i = 0; i < 3; ++i) assert(!pthread_create(&readers[i], NULL, stays, NULL));
        // Until one of them claims it, or all are in.
        while (!(atomic_load(&lock.word) & KERNEL_RWLOCK_HANDOFF) && atomic_load(&inside) < 3) {
            if (!(atomic_load(&lock.word) & KERNEL_RWLOCK_SLEEPERS) || atomic_load(&inside)) {
                usleep(100);
                continue;
            }
            kernel_rwlock_write_unlock(&lock);
            if (!take_again()) break; // they are in, or on their way
        }
        if (atomic_load(&lock.word) & KERNEL_RWLOCK_WRITER) kernel_rwlock_write_unlock(&lock);
        for (int i = 0; i < 3; ++i) pthread_join(readers[i], NULL);
    }
}

static void *waiting_writer(void *argument) {
    (void)argument;
    for (int i = 0; i < WAITED; ++i) {
        kernel_rwlock_write_lock(&lock);
        kernel_rwlock_write_unlock(&lock);
    }
    return NULL;
}

static void *waiting_reader(void *argument) {
    (void)argument;
    for (int i = 0; i < WAITED; ++i) {
        kernel_rwlock_read_lock(&lock);
        kernel_rwlock_read_unlock(&lock);
    }
    return NULL;
}

int main(void) {
    kernel_rwlock_init(&lock);
    kernel_rwlock_read_lock(&lock);
    kernel_rwlock_read_lock(&lock); // two readers (of two calls) at once
    kernel_rwlock_read_unlock(&lock);
    kernel_rwlock_read_unlock(&lock);
    kernel_rwlock_write_lock(&lock);
    kernel_rwlock_write_unlock(&lock);

    // A reader holds it; a writer comes and waits; a reader that comes after waits for the writer.
    kernel_rwlock_read_lock(&lock);
    pthread_t first, second;
    assert(!pthread_create(&first, NULL, writer, NULL));
    // Until the writer says it waits (the tests build for Linux, whose lock is a word of its own).
    while (!(atomic_load(&lock.word) & KERNEL_RWLOCK_WAITING)) usleep(1000);
    assert(!pthread_create(&second, NULL, late_reader, NULL));
    usleep(20000);
    assert(atomic_load(&stage) == 0);
    kernel_rwlock_read_unlock(&lock);
    pthread_join(first, NULL);
    pthread_join(second, NULL);
    assert(atomic_load(&stage) == 2);

    pthread_t threads[THREADS];
    for (uintptr_t i = 0; i < THREADS; ++i) assert(!pthread_create(&threads[i], NULL, churn, (void *)i));
    for (int i = 0; i < THREADS; ++i) pthread_join(threads[i], NULL);
    assert(written == (long)THREADS * ROUNDS / 8);

    handoff(0);
    handoff(1);
    readers_behind_a_claim();

    // Barging writers: a writer and a reader that wait each get the lock all the same (a hang here
    // is the failure; check E's time limit ends it).
    atomic_store(&barging, 1);
    pthread_t bargers[2], waiters[2];
    for (int i = 0; i < 2; ++i) assert(!pthread_create(&bargers[i], NULL, barger, NULL));
    assert(!pthread_create(&waiters[0], NULL, waiting_writer, NULL));
    assert(!pthread_create(&waiters[1], NULL, waiting_reader, NULL));
    for (int i = 0; i < 2; ++i) pthread_join(waiters[i], NULL);
    atomic_store(&barging, 0);
    for (int i = 0; i < 2; ++i) pthread_join(bargers[i], NULL);
    assert(!(atomic_load(&lock.word) & ~(uint32_t)KERNEL_RWLOCK_SLEEPERS)); // nothing held or owed
    kernel_rwlock_destroy(&lock);
    return 0;
}
