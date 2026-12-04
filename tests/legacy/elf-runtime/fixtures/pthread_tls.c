#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

enum { worker_count = 4 };

static _Thread_local unsigned thread_value;
static atomic_uint ready;
static atomic_uint shared_count;

struct worker {
    unsigned id;
    uintptr_t tls_address;
    int ok;
};

#if defined(__aarch64__) && defined(__linux__)
extern uintptr_t yield_with_x18(uintptr_t value);
__asm__(".pushsection .text\n"
        ".p2align 2\n"
        ".global yield_with_x18\n"
        ".type yield_with_x18,%function\n"
        "yield_with_x18:\n"
        "mov x18, x0\n"
        "mov x8, #124\n"  // AArch64 SYS_sched_yield
        "svc #0\n"
        "mov x0, x18\n"
        "ret\n"
        ".size yield_with_x18, . - yield_with_x18\n"
        ".popsection\n");
#endif

static void *test_thread(void *argument) {
    struct worker *worker = argument;
    worker->ok = thread_value == 0;
    thread_value = worker->id;
    worker->tls_address = (uintptr_t)&thread_value;
    atomic_fetch_add(&ready, 1);
    while (atomic_load(&ready) != worker_count + 1) sched_yield();
    worker->ok = worker->ok && thread_value == worker->id;
#if defined(__aarch64__) && defined(__linux__)
    for (unsigned trial = 0; trial < 16; trial++) {
        uintptr_t value = (uintptr_t)worker->id * 100 + trial;
        worker->ok = worker->ok && yield_with_x18(value) == value;
    }
#endif
    atomic_fetch_add(&shared_count, 1);
    return worker;
}

int main(void) {
    struct worker workers[worker_count] = {0};
    pthread_t threads[worker_count];
    thread_value = 99;
    for (unsigned i = 0; i < worker_count; i++) {
        workers[i].id = i + 1;
        int error = pthread_create(&threads[i], NULL, test_thread, &workers[i]);
        if (error) {
            fprintf(stderr, "pthread_create: %d\n", error);
            return 1;
        }
    }
    atomic_fetch_add(&ready, 1);
    for (unsigned i = 0; i < worker_count; i++) {
        void *returned;
        int error = pthread_join(threads[i], &returned);
        if (error || returned != &workers[i] || !workers[i].ok ||
            workers[i].tls_address == (uintptr_t)&thread_value) {
            fprintf(stderr, "worker %u lost TLS or join state (pthread_join = %d)\n", i, error);
            return 1;
        }
        for (unsigned peer = 0; peer < i; peer++) {
            if (workers[i].tls_address == workers[peer].tls_address) {
                fputs("two workers shared a TLS address\n", stderr);
                return 1;
            }
        }
    }
    if (thread_value != 99 || atomic_load(&shared_count) != worker_count) {
        fputs("parent TLS or shared memory state corrupted\n", stderr);
        return 1;
    }
    puts("pthread TLS and join OK");
    return 0;
}
