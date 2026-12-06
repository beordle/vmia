// The host's read-write lock (core/host_sync.h; on Linux host/posix/host_sync_host.h's own, on the
// host's futex): writers alone, readers together, and a writer that waits holds back new readers.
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
    kernel_rwlock_destroy(&lock);
    return 0;
}
